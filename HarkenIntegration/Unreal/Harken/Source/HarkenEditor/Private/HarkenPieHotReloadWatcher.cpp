#include "HarkenPieHotReloadWatcher.h"

#include "DirectoryWatcherModule.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformTime.h"
#include "HarkenSubsystem.h"
#include "IDirectoryWatcher.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY_STATIC(LogHarkenEditorHotReload, Log, All);

namespace
{
UHarkenSubsystem* FindActivePieHarkenSubsystem()
{
	if (GEngine == nullptr)
	{
		return nullptr;
	}
	for (const FWorldContext& Context : GEngine->GetWorldContexts())
	{
		if (Context.WorldType == EWorldType::PIE && Context.World() != nullptr)
		{
			if (UHarkenSubsystem* Subsystem = UHarkenSubsystem::Get(Context.World()))
			{
				const EHarkenSessionState SessionState = Subsystem->GetSessionState();
				if (SessionState == EHarkenSessionState::Running || SessionState == EHarkenSessionState::Suspended)
				{
					return Subsystem;
				}
			}
		}
	}
	return nullptr;
}
}

FHarkenPieHotReloadWatcher::~FHarkenPieHotReloadWatcher()
{
	Shutdown();
}

void FHarkenPieHotReloadWatcher::Startup()
{
	if (IsRunningCommandlet())
	{
		return;
	}

	PostPieStartedHandle = FEditorDelegates::PostPIEStarted.AddRaw(this, &FHarkenPieHotReloadWatcher::HandlePostPIEStarted);
	EndPieHandle = FEditorDelegates::EndPIE.AddRaw(this, &FHarkenPieHotReloadWatcher::HandleEndPIE);
}

void FHarkenPieHotReloadWatcher::Shutdown()
{
	if (PostPieStartedHandle.IsValid())
	{
		FEditorDelegates::PostPIEStarted.Remove(PostPieStartedHandle);
		PostPieStartedHandle.Reset();
	}
	if (EndPieHandle.IsValid())
	{
		FEditorDelegates::EndPIE.Remove(EndPieHandle);
		EndPieHandle.Reset();
	}
	if (TickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(TickerHandle);
		TickerHandle.Reset();
	}
	StopWatchingDirectory();
	bPieActive = false;
	WatchedSubsystem.Reset();
}

bool FHarkenPieHotReloadWatcher::IsRelevantPublishedFile(const FString& FilePath)
{
	const FString Extension = FPaths::GetExtension(FilePath, false);
	return Extension.Equals(TEXT("bytes"), ESearchCase::IgnoreCase) ||
		Extension.Equals(TEXT("json"), ESearchCase::IgnoreCase);
}

bool FHarkenPieHotReloadWatcher::CheckPairedDirectoryReady(
	const FString& DirectoryPath, FString& OutStabilitySignature, FString& OutIncompleteReason)
{
	OutStabilitySignature.Reset();
	OutIncompleteReason.Reset();

	if (DirectoryPath.IsEmpty() || !IFileManager::Get().DirectoryExists(*DirectoryPath))
	{
		OutIncompleteReason = FString::Printf(TEXT("Published directory does not exist: %s"), *DirectoryPath);
		return false;
	}

	TArray<FString> FileNames;
	IFileManager::Get().FindFiles(FileNames, *FPaths::Combine(DirectoryPath, TEXT("*")), true, false);
	FileNames.Sort();

	TMap<FString, FString> BytesByStem;
	TMap<FString, FString> JsonByStem;
	TArray<FString> RelevantFiles;
	for (const FString& FileName : FileNames)
	{
		const FString Extension = FPaths::GetExtension(FileName, false);
		const FString Stem = FPaths::GetBaseFilename(FileName).ToLower();
		if (Extension.Equals(TEXT("bytes"), ESearchCase::IgnoreCase))
		{
			BytesByStem.Add(Stem, FileName);
			RelevantFiles.Add(FileName);
		}
		else if (Extension.Equals(TEXT("json"), ESearchCase::IgnoreCase))
		{
			JsonByStem.Add(Stem, FileName);
			RelevantFiles.Add(FileName);
		}
	}

	if (!BytesByStem.Contains(TEXT("init")) || !JsonByStem.Contains(TEXT("init")))
	{
		OutIncompleteReason = TEXT("Init.bytes / Init.json pair is not both present yet.");
		return false;
	}

	for (const TPair<FString, FString>& Pair : BytesByStem)
	{
		if (!JsonByStem.Contains(Pair.Key))
		{
			OutIncompleteReason = FString::Printf(TEXT("Missing paired companion JSON for %s."), *Pair.Value);
			return false;
		}
	}

	for (const TPair<FString, FString>& Pair : JsonByStem)
	{
		if (!BytesByStem.Contains(Pair.Key))
		{
			const FString JsonPath = FPaths::Combine(DirectoryPath, Pair.Value);
			FString JsonText;
			if (FFileHelper::LoadFileToString(JsonText, *JsonPath) &&
				JsonText.Contains(TEXT("\"packMetadataVersion\"")))
			{
				OutIncompleteReason = FString::Printf(TEXT("Missing paired .bytes pack for %s."), *Pair.Value);
				return false;
			}
			RelevantFiles.Remove(Pair.Value);
		}
	}

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	RelevantFiles.Sort();
	for (const FString& FileName : RelevantFiles)
	{
		const FString FullPath = FPaths::Combine(DirectoryPath, FileName);
		const FFileStatData Stat = PlatformFile.GetStatData(*FullPath);
		if (!Stat.bIsValid || Stat.bIsDirectory || Stat.FileSize <= 0)
		{
			OutIncompleteReason = FString::Printf(TEXT("File %s is empty or not readable yet."), *FileName);
			return false;
		}
		TUniquePtr<IFileHandle> Handle(PlatformFile.OpenRead(*FullPath));
		if (!Handle.IsValid())
		{
			OutIncompleteReason = FString::Printf(TEXT("File %s is still locked for writing."), *FileName);
			return false;
		}
		OutStabilitySignature += FString::Printf(TEXT("%s:%lld:%lld;"),
			*FileName,
			static_cast<long long>(Stat.FileSize),
			static_cast<long long>(Stat.ModificationTime.GetTicks()));
	}
	return true;
}

void FHarkenPieHotReloadWatcher::HandlePostPIEStarted(bool /*bIsSimulating*/)
{
	bPieActive = true;
	RefreshWatchedTarget();
	if (!TickerHandle.IsValid())
	{
		TickerHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateRaw(this, &FHarkenPieHotReloadWatcher::HandleTick), 0.10f);
	}
}

void FHarkenPieHotReloadWatcher::HandleEndPIE(bool /*bIsSimulating*/)
{
	bPieActive = false;
	if (TickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(TickerHandle);
		TickerHandle.Reset();
	}
	StopWatchingDirectory();
	WatchedSubsystem.Reset();
}

void FHarkenPieHotReloadWatcher::StopWatchingDirectory()
{
	if (DirectoryWatcherHandle.IsValid() && !WatchedDirectory.IsEmpty())
	{
		if (FDirectoryWatcherModule* WatcherModule = FModuleManager::GetModulePtr<FDirectoryWatcherModule>(TEXT("DirectoryWatcher")))
		{
			if (IDirectoryWatcher* Watcher = WatcherModule->Get())
			{
				Watcher->UnregisterDirectoryChangedCallback_Handle(WatchedDirectory, DirectoryWatcherHandle);
			}
		}
	}
	DirectoryWatcherHandle.Reset();
	WatchedDirectory.Reset();
	bPendingReload = false;
	LastChangeTimeSeconds = 0.0;
	FirstUnreadyTimeSeconds = 0.0;
	LastObservedStabilitySignature.Reset();
	StableObservationCount = 0;
}

void FHarkenPieHotReloadWatcher::RefreshWatchedTarget()
{
	if (!bPieActive)
	{
		StopWatchingDirectory();
		WatchedSubsystem.Reset();
		return;
	}

	UHarkenSubsystem* ActiveSubsystem = FindActivePieHarkenSubsystem();
	if (ActiveSubsystem == nullptr)
	{
		StopWatchingDirectory();
		WatchedSubsystem.Reset();
		return;
	}

	const FString VirtualDir = ActiveSubsystem->GetActiveContentVirtualDirectory();
	if (VirtualDir.IsEmpty())
	{
		StopWatchingDirectory();
		WatchedSubsystem = ActiveSubsystem;
		return;
	}

	FString FullDir = FPaths::ConvertRelativePathToFull(VirtualDir);
	FPaths::NormalizeDirectoryName(FullDir);
	if (!IFileManager::Get().DirectoryExists(*FullDir))
	{
		StopWatchingDirectory();
		WatchedSubsystem = ActiveSubsystem;
		return;
	}

	if (WatchedSubsystem.Get() == ActiveSubsystem &&
		WatchedDirectory.Equals(FullDir, ESearchCase::IgnoreCase) &&
		DirectoryWatcherHandle.IsValid())
	{
		return;
	}

	StopWatchingDirectory();
	WatchedSubsystem = ActiveSubsystem;

	FDirectoryWatcherModule& WatcherModule = FModuleManager::LoadModuleChecked<FDirectoryWatcherModule>(TEXT("DirectoryWatcher"));
	IDirectoryWatcher* Watcher = WatcherModule.Get();
	if (Watcher == nullptr)
	{
		UE_LOG(LogHarkenEditorHotReload, Warning, TEXT("DirectoryWatcher unavailable; PIE hot-reload disabled."));
		return;
	}

	IDirectoryWatcher::FDirectoryChanged Callback =
		IDirectoryWatcher::FDirectoryChanged::CreateRaw(this, &FHarkenPieHotReloadWatcher::HandleDirectoryChanged);
	if (Watcher->RegisterDirectoryChangedCallback_Handle(FullDir, Callback, DirectoryWatcherHandle))
	{
		WatchedDirectory = FullDir;
		UE_LOG(LogHarkenEditorHotReload, Log, TEXT("Watching Harken published directory for PIE hot-reload: %s"), *WatchedDirectory);
	}
	else
	{
		UE_LOG(LogHarkenEditorHotReload, Warning, TEXT("Failed to watch Harken published directory: %s"), *FullDir);
	}
}

void FHarkenPieHotReloadWatcher::HandleDirectoryChanged(const TArray<FFileChangeData>& FileChanges)
{
	bool bRelevantChange = false;
	for (const FFileChangeData& Change : FileChanges)
	{
		if (IsRelevantPublishedFile(Change.Filename))
		{
			bRelevantChange = true;
			break;
		}
	}
	if (!bRelevantChange)
	{
		return;
	}

	bPendingReload = true;
	LastChangeTimeSeconds = FPlatformTime::Seconds();
	FirstUnreadyTimeSeconds = 0.0;
	LastObservedStabilitySignature.Reset();
	StableObservationCount = 0;
}

bool FHarkenPieHotReloadWatcher::HandleTick(float /*DeltaSeconds*/)
{
	if (!bPieActive)
	{
		StopWatchingDirectory();
		WatchedSubsystem.Reset();
		TickerHandle.Reset();
		return false;
	}

	RefreshWatchedTarget();

	if (!bPendingReload || WatchedDirectory.IsEmpty())
	{
		return true;
	}

	UHarkenSubsystem* Subsystem = WatchedSubsystem.Get();
	if (Subsystem == nullptr || Subsystem->GetSessionState() == EHarkenSessionState::Stopped)
	{
		StopWatchingDirectory();
		return true;
	}

	const double Now = FPlatformTime::Seconds();
	if ((Now - LastChangeTimeSeconds) < kDebounceSeconds)
	{
		return true;
	}

	FString StabilitySignature;
	FString IncompleteReason;
	const bool bReady = CheckPairedDirectoryReady(WatchedDirectory, StabilitySignature, IncompleteReason);
	if (bReady)
	{
		if (StabilitySignature == LastObservedStabilitySignature)
		{
			++StableObservationCount;
		}
		else
		{
			LastObservedStabilitySignature = StabilitySignature;
			StableObservationCount = 1;
			return true;
		}
	}
	else
	{
		LastObservedStabilitySignature.Reset();
		StableObservationCount = 0;
		if (FirstUnreadyTimeSeconds <= 0.0)
		{
			FirstUnreadyTimeSeconds = Now;
		}
		if ((Now - FirstUnreadyTimeSeconds) < kSettleTimeoutSeconds)
		{
			return true;
		}
		UE_LOG(LogHarkenEditorHotReload, Warning,
			TEXT("Published directory remained incomplete after %.2fs (%s); forwarding to hot-reload for explicit error reporting."),
			kSettleTimeoutSeconds, *IncompleteReason);
	}

	bPendingReload = false;
	FirstUnreadyTimeSeconds = 0.0;
	LastObservedStabilitySignature.Reset();
	StableObservationCount = 0;

	FString ReloadError;
	if (!Subsystem->HotReloadActivePackDirectoryAsync(ReloadError))
	{
		UE_LOG(LogHarkenEditorHotReload, Error, TEXT("Failed to schedule PIE hot-reload for %s: %s"),
			*WatchedDirectory, *ReloadError);
	}
	return true;
}
