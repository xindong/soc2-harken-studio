#include "HarkenSubsystem.h"

#include "Algo/Sort.h"
#include "AudioDevice.h"
#include "AudioDeviceManager.h"
#include "Async/Async.h"
#include "Components/AudioComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HarkenFileSource.h"
#include "HarkenLog.h"
#include "HarkenNative.h"
#include "HarkenOutput.h"
#include "HarkenUpdateThread.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "Misc/SecureHash.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Sound/SoundSubmix.h"

struct FHarkenPreparedPack
{
	FString VirtualPath;
	TArray<uint8> InspectBytes;
	uint64 InspectedByteCount = 0;
	VnObjectId RootAction{};
	uint64 StableId = 0;
	FString Digest;
	bool bInit = false;
};

namespace
{
TWeakObjectPtr<UHarkenSubsystem> GActiveSession;

constexpr double kStreamRegisterTimeoutSeconds = 5.0;
constexpr float kStreamPollIntervalSeconds = 0.002f;

bool ParseObjectId(const FString& Text, VnObjectId& OutId)
{
	FGuid Guid;
	if (!FGuid::Parse(Text, Guid) || !Guid.IsValid())
	{
		return false;
	}
	OutId.high = (static_cast<uint64>(Guid.A) << 32) | Guid.B;
	OutId.low = (static_cast<uint64>(Guid.C) << 32) | Guid.D;
	return true;
}

VnPackByteSpan MakeSpan(const TArray<uint8>& Bytes)
{
	VnPackByteSpan Span{};
	Span.structSize = sizeof(Span);
	Span.bytes = Bytes.GetData();
	Span.byteCount = static_cast<uint64>(Bytes.Num());
	return Span;
}

FString DescribePackError(const FHarkenNative* Native, VnResult Code)
{
	if (Code == VN_PACK_INCOMPATIBLE)
	{
		return FString::Printf(TEXT("incompatible pack schema (%d); runtime supports pack format %u..%u"),
			static_cast<int32>(Code), Native->PackFormatOldest, Native->PackFormatNewest);
	}
	if (Code == VN_BAD_PACK)
	{
		return FString::Printf(TEXT("malformed or incompatible pack (%d); runtime supports pack format %u..%u"),
			static_cast<int32>(Code), Native->PackFormatOldest, Native->PackFormatNewest);
	}
	return FString::Printf(TEXT("error %d"), static_cast<int32>(Code));
}

FString DescribeStreamError(VnResult Code)
{
	if (Code == VN_BAD_STREAM_FILE)
	{
		return FString::Printf(TEXT("unreadable or malformed stream media (%d)"), static_cast<int32>(Code));
	}
	if (Code == VN_IN_USE)
	{
		return FString::Printf(TEXT("stream sound identity is already registered (%d)"), static_cast<int32>(Code));
	}
	if (Code == VN_UNKNOWN_ID)
	{
		return FString::Printf(TEXT("stream sound identity is not registered (%d)"), static_cast<int32>(Code));
	}
	return FString::Printf(TEXT("error %d"), static_cast<int32>(Code));
}

bool ValidateCompanionMetadata(const FHarkenNative* Native, const FString& CompanionPath, bool bInit,
	VnObjectId& OutRootAction, FString& OutError, const std::atomic<bool>* Abandoned)
{
	FString CompanionText;
	if (!HarkenFileSource::ReadFileText(CompanionPath, CompanionText, OutError, Abandoned))
	{
		if (Abandoned == nullptr || !Abandoned->load())
		{
			OutError = FString::Printf(TEXT("Missing or unreadable companion JSON %s."), *CompanionPath);
		}
		return false;
	}

	TSharedPtr<FJsonObject> Companion;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(CompanionText), Companion) || !Companion.IsValid())
	{
		OutError = FString::Printf(TEXT("Malformed companion JSON %s."), *CompanionPath);
		return false;
	}

	double RawVersion = 0.0;
	if (!Companion->TryGetNumberField(TEXT("packMetadataVersion"), RawVersion) ||
		RawVersion < 0.0 || FMath::FloorToDouble(RawVersion) != RawVersion || RawVersion > static_cast<double>(MAX_uint32))
	{
		OutError = FString::Printf(TEXT("Companion %s is missing a valid integer packMetadataVersion."), *CompanionPath);
		return false;
	}

	const uint32 MetadataVersion = static_cast<uint32>(RawVersion);
	if (MetadataVersion < Native->PackFormatOldest || MetadataVersion > Native->PackFormatNewest)
	{
		OutError = FString::Printf(
			TEXT("Incompatible packMetadataVersion %u in %s; runtime supports %u..%u."),
			MetadataVersion, *CompanionPath, Native->PackFormatOldest, Native->PackFormatNewest);
		return false;
	}

	if (!bInit)
	{
		FString ActionId;
		if (!Companion->TryGetStringField(TEXT("guid"), ActionId) || !ParseObjectId(ActionId, OutRootAction))
		{
			OutError = FString::Printf(TEXT("Cannot read the Action identity from %s."), *CompanionPath);
			return false;
		}
	}
	return true;
}

bool LoadUfsPacks(const FHarkenNative* Native, const FString& Directory, TArray<FHarkenPreparedPack>& OutPacks,
	FString& OutError, const std::atomic<bool>* Abandoned = nullptr)
{
	FString VirtualDirectory;
	bool bIsContentRelative = false;
	if (!HarkenFileSource::ResolveContentPath(Directory, VirtualDirectory, bIsContentRelative, OutError))
	{
		return false;
	}

	TArray<FString> FileNames;
	if (!HarkenFileSource::ListDirectoryFiles(VirtualDirectory, FileNames, OutError))
	{
		return false;
	}

	TMap<FString, FString> PackFiles;
	TMap<FString, FString> CompanionFiles;
	TArray<FString> PackKeys;
	TArray<FString> CompanionKeys;

	for (const FString& FileName : FileNames)
	{
		const FString Extension = FPaths::GetExtension(FileName, false);
		const FString BaseName = FPaths::GetBaseFilename(FileName);
		const FString Key = BaseName.ToLower();
		if (Extension.Equals(TEXT("bytes"), ESearchCase::IgnoreCase))
		{
			PackFiles.Add(Key, FileName);
			PackKeys.Add(Key);
		}
		else if (Extension.Equals(TEXT("json"), ESearchCase::IgnoreCase))
		{
			CompanionFiles.Add(Key, FileName);
			CompanionKeys.Add(Key);
		}
	}

	PackKeys.Sort();
	CompanionKeys.Sort();

	// Reject orphan companion files whose corresponding .bytes pack is missing before playback.
	for (const FString& CompanionKey : CompanionKeys)
	{
		if (!PackFiles.Contains(CompanionKey))
		{
			const FString CompanionPath = FPaths::Combine(VirtualDirectory, CompanionFiles[CompanionKey]);
			FString CompanionText;
			TSharedPtr<FJsonObject> Json;
			if (HarkenFileSource::ReadFileText(CompanionPath, CompanionText, OutError, Abandoned) &&
				FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(CompanionText), Json) &&
				Json.IsValid() && Json->HasField(TEXT("packMetadataVersion")))
			{
				const FString ExpectedPackPath = FPaths::ChangeExtension(CompanionPath, TEXT("bytes"));
				OutError = FString::Printf(TEXT("Missing pack file %s for companion %s."), *ExpectedPackPath, *CompanionPath);
				return false;
			}
			if (Abandoned != nullptr && Abandoned->load())
			{
				OutError = TEXT("Content activation was cancelled.");
				return false;
			}
		}
	}

	for (const FString& PackKey : PackKeys)
	{
		if (Abandoned != nullptr && Abandoned->load())
		{
			OutError = TEXT("Content activation was cancelled.");
			return false;
		}

		const FString& PackFileName = PackFiles[PackKey];
		FHarkenPreparedPack Pack;
		Pack.VirtualPath = FPaths::Combine(VirtualDirectory, PackFileName);
		Pack.bInit = PackKey == TEXT("init");

		const FString* CompanionFileName = CompanionFiles.Find(PackKey);
		if (CompanionFileName == nullptr)
		{
			const FString ExpectedCompanionPath = FPaths::ChangeExtension(Pack.VirtualPath, TEXT("json"));
			OutError = FString::Printf(TEXT("Missing companion JSON %s for pack %s."), *ExpectedCompanionPath, *Pack.VirtualPath);
			return false;
		}

		const FString CompanionPath = FPaths::Combine(VirtualDirectory, *CompanionFileName);
		if (!ValidateCompanionMetadata(Native, CompanionPath, Pack.bInit, Pack.RootAction, OutError, Abandoned))
		{
			return false;
		}

		if (!HarkenFileSource::ReadFileBytes(Pack.VirtualPath, Pack.InspectBytes, OutError, Abandoned))
		{
			return false;
		}
		if (Pack.InspectBytes.IsEmpty())
		{
			OutError = FString::Printf(TEXT("Pack file %s is empty."), *Pack.VirtualPath);
			return false;
		}
		Pack.InspectedByteCount = static_cast<uint64>(Pack.InspectBytes.Num());
		OutPacks.Add(MoveTemp(Pack));
	}

	const int32 InitIndex = OutPacks.IndexOfByPredicate([](const FHarkenPreparedPack& Pack) { return Pack.bInit; });
	if (InitIndex == INDEX_NONE)
	{
		OutError = FString::Printf(TEXT("No Init.bytes in %s."), *VirtualDirectory);
		return false;
	}
	OutPacks.Swap(0, InitIndex);
	return true;
}

// Inspection may run on a worker. It reads engine state on entry, so each Core call holds the Core lock;
// an abandoned load is checked under that lock and no longer enters the Core, which would stall the
// update thread of a later session.
bool InspectUfsPacks(const FHarkenNative* Native, TArray<FHarkenPreparedPack>& Packs, FString& OutError,
	const std::atomic<bool>* Abandoned = nullptr)
{
	for (FHarkenPreparedPack& Pack : Packs)
	{
		VnPackInspectDescV1 Inspect{};
		Inspect.structSize = sizeof(Inspect);
		Inspect.pack = MakeSpan(Pack.InspectBytes);
		if (!Pack.bInit)
		{
			Inspect.init = MakeSpan(Packs[0].InspectBytes);
			Inspect.rootActionId = Pack.RootAction;
		}
		Inspect.maxInputBytes = static_cast<uint64>(Pack.InspectBytes.Num()) + static_cast<uint64>(Packs[0].InspectBytes.Num()) + 4096;
		VnPackInspectReportV1 Report{};
		Report.structSize = sizeof(Report);
		VnResult Inspected;
		{
			HarkenInspectionsInProgress().fetch_add(1);
			ON_SCOPE_EXIT { HarkenInspectionsInProgress().fetch_sub(1); };
			{
				// Held per pack so the update thread can run between packs.
				FScopeLock Lock(&HarkenCoreLock());
				if (Abandoned != nullptr && Abandoned->load())
				{
					OutError = TEXT("Content activation was cancelled.");
					return false;
				}
				Inspected = Native->InspectCanonicalPack(&Inspect, &Report);
			}
		}
		if (Inspected != VN_OK)
		{
			OutError = FString::Printf(TEXT("Inspecting %s failed: %s."),
				*Pack.VirtualPath, *DescribePackError(Native, Inspected));
			return false;
		}
		Pack.StableId = Report.packStableId;
		FMD5 Md5;
		Md5.Update(Pack.InspectBytes.GetData(), Pack.InspectBytes.Num());
		FMD5Hash Hash;
		Hash.Set(Md5);
		Pack.Digest = LexToString(Hash);
	}

	// Release temporary inspection buffers now that Core will read Packs on demand through UFS byte sources.
	for (FHarkenPreparedPack& Pack : Packs)
	{
		Pack.InspectBytes.Empty();
	}

	Algo::Sort(MakeArrayView(Packs.GetData() + 1, Packs.Num() - 1),
		[](const FHarkenPreparedPack& Left, const FHarkenPreparedPack& Right) { return Left.StableId < Right.StableId; });
	return true;
}
}

UHarkenSubsystem::UHarkenSubsystem() = default;

UHarkenSubsystem::~UHarkenSubsystem() = default;

UHarkenSubsystem* UHarkenSubsystem::Get(const UObject* WorldContextObject)
{
	if (GEngine == nullptr || WorldContextObject == nullptr)
	{
		return nullptr;
	}
	const UWorld* World = GEngine->GetWorldFromContextObject(WorldContextObject, EGetWorldErrorMode::ReturnNull);
	const UGameInstance* GameInstance = World != nullptr ? World->GetGameInstance() : nullptr;
	return GameInstance != nullptr ? GameInstance->GetSubsystem<UHarkenSubsystem>() : nullptr;
}

FString UHarkenSubsystem::GetDefaultPlatformDirectoryName()
{
#if PLATFORM_WINDOWS
	return TEXT("Windows");
#elif PLATFORM_MAC
	return TEXT("macOS");
#elif PLATFORM_IOS
	return TEXT("iOS");
#elif PLATFORM_ANDROID
	return TEXT("Android");
#else
	return TEXT("Linux");
#endif
}

void UHarkenSubsystem::Deinitialize()
{
	bDeinitializing = true;
	StopSession();
	Super::Deinitialize();
}

bool UHarkenSubsystem::StartSession(FString& OutError)
{
	// A refused call must not replace the reason a session or its content failed.
	const bool bHeldFailure = State == EHarkenSessionState::Failed || ContentState == EHarkenContentState::Failed;
	const bool bSucceeded = StartSessionInternal(OutError);
	if (bSucceeded)
	{
		UE_LOG(LogHarken, Log, TEXT("Session %d started: %d Hz, %d channels, block %d frames, lead %d blocks."), Generation, SessionSampleRate, SessionChannels, SessionBlockFrames, LeadBlocks);
	}
	else
	{
		if (!bHeldFailure)
		{
			LastError = OutError;
		}
		UE_LOG(LogHarken, Error, TEXT("StartSession failed: %s"), *OutError);
	}
	return bSucceeded;
}

bool UHarkenSubsystem::StartSessionInternal(FString& OutError)
{
	OutError.Reset();
	if (State == EHarkenSessionState::Running)
	{
		return true;
	}
	if (State == EHarkenSessionState::Suspended || State == EHarkenSessionState::Failed)
	{
		OutError = TEXT("Stop the Harken session before starting a new one.");
		return false;
	}
	if (GActiveSession.IsValid() && GActiveSession.Get() != this)
	{
		State = EHarkenSessionState::Refused;
		OutError = TEXT("Another Harken session is active in this process.");
		return false;
	}

	Native = FHarkenNative::Load(OutError);
	if (Native == nullptr)
	{
		State = EHarkenSessionState::Failed;
		return false;
	}

	FAudioDeviceHandle Device;
	if (const UGameInstance* GameInstance = GetGameInstance())
	{
		if (const UWorld* World = GameInstance->GetWorld())
		{
			Device = World->GetAudioDevice();
		}
	}
	if (!Device.IsValid() && GEngine != nullptr)
	{
		Device = GEngine->GetMainAudioDevice();
	}
	if (!Device.IsValid())
	{
		OutError = TEXT("No Unreal audio device is available.");
		State = EHarkenSessionState::Failed;
		return false;
	}

	VnConfig Config{};
	Config.structSize = sizeof(Config);
	Config.deviceMode = VN_DEVICE_HOST;
	Config.sampleRate = static_cast<uint32>(Device->GetSampleRate());
	Config.mixChannelLayout = VN_CHANNEL_LAYOUT_STEREO;
	Config.deviceChannelLayout = VN_CHANNEL_LAYOUT_STEREO;
	Config.scheduleLeadBlocks = static_cast<uint32>(FMath::Max(LeadBlocks, 0));
	VnHostOutputFormatV1 Format{};
	Format.structSize = sizeof(Format);
	{
		// Covers Init through the format query: a background load of an earlier session may still be running.
		FScopeLock Lock(&HarkenCoreLock());
		const VnResult Initialized = Native->Init(&Config);
		if (Initialized != VN_OK)
		{
			OutError = FString::Printf(TEXT("Vn_Init failed with %d."), static_cast<int32>(Initialized));
			State = EHarkenSessionState::Failed;
			return false;
		}
		bCoreInitialized = true;

		const VnResult Queried = Native->QueryHostOutputFormat(&Format);
		if (Queried != VN_OK)
		{
			Native->Term();
			bCoreInitialized = false;
			OutError = FString::Printf(TEXT("Vn_QueryHostOutputFormat failed with %d."), static_cast<int32>(Queried));
			State = EHarkenSessionState::Failed;
			return false;
		}
	}
	SessionSampleRate = static_cast<int32>(Format.sampleRate);
	SessionChannels = static_cast<int32>(Format.channelCount);
	SessionBlockFrames = static_cast<int32>(Format.blockFrames);
	SessionDeviceId = Device.GetDeviceID();

	++Generation;
	ContentState = EHarkenContentState::None;
	ContentDirectory.Reset();
	ContentIdentity.Reset();
	LastError.Reset();
	bHostSuspended = false;
	bApplicationInBackground = false;

	Gate = MakeShared<FHarkenOutputGate, ESPMode::ThreadSafe>();
	Gate->Native = Native;
	Gate->Generation = Generation;
	Gate->SessionSampleRate = SessionSampleRate;

	OutputSound = NewObject<UHarkenOutputSound>(this);
	OutputSound->Configure(SessionSampleRate, SessionChannels, Gate);

	HarkenSubmix = NewObject<USoundSubmix>(this, TEXT("HarkenSubmix"), RF_Transient);
	Device->RegisterSoundSubmix(HarkenSubmix, true);
	OutputSound->SoundSubmixObject = HarkenSubmix;

	OutputComponent = NewObject<UAudioComponent>(this);
	OutputComponent->bAutoDestroy = false;
	OutputComponent->bStopWhenOwnerDestroyed = false;
	OutputComponent->bAllowSpatialization = false;
	OutputComponent->bIsUISound = true;
	OutputComponent->bAlwaysPlay = true;
	OutputComponent->bIgnoreForFlushing = true;
	OutputComponent->AudioDeviceID = Device.GetDeviceID();
	OutputComponent->SetSound(OutputSound);
	OutputComponent->Play();

	bSawGameFrame = false;
	MaxGameFrameMs = 0.0f;
	UpdateThread = MakeUnique<FHarkenUpdateThread>(Native, FMath::Max(UpdateIntervalMs, 1.0f) / 1000.0f);
	if (!UpdateThread->IsRunning())
	{
		StopSession();
		OutError = TEXT("The Harken update thread could not be created.");
		State = EHarkenSessionState::Failed;
		return false;
	}
	TickHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateUObject(this, &UHarkenSubsystem::Tick));
	BackgroundHandle = FCoreDelegates::ApplicationWillEnterBackgroundDelegate.AddUObject(this, &UHarkenSubsystem::OnApplicationBackground);
	ForegroundHandle = FCoreDelegates::ApplicationHasEnteredForegroundDelegate.AddUObject(this, &UHarkenSubsystem::OnApplicationForeground);
	GActiveSession = this;
	State = EHarkenSessionState::Running;
	RefreshOutputGate();
	return true;
}

// Order matters: refuse new work, revoke the output and wait for generator calls in flight, stop the
// control thread, and only then terminate the Core.
void UHarkenSubsystem::StopSession()
{
	const bool bWasLoading = ContentState == EHarkenContentState::Loading;
	InvalidateActivation();
	if (State == EHarkenSessionState::Running || State == EHarkenSessionState::Suspended)
	{
		State = EHarkenSessionState::Failed;
	}
	if (TickHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
		TickHandle.Reset();
	}
	FCoreDelegates::ApplicationWillEnterBackgroundDelegate.Remove(BackgroundHandle);
	FCoreDelegates::ApplicationHasEnteredForegroundDelegate.Remove(ForegroundHandle);
	BackgroundHandle.Reset();
	ForegroundHandle.Reset();

	if (Gate.IsValid())
	{
		Gate->Close();
		Gate->bFinished.store(true, std::memory_order_relaxed);
	}
	if (OutputComponent != nullptr)
	{
		OutputComponent->Stop();
	}
	UpdateThread.Reset();
	if (bCoreInitialized && Native != nullptr)
	{
		FScopeLock Lock(&HarkenCoreLock());
		Native->Term();
	}
	bCoreInitialized = false;
	ReleaseOutputObjects();
	Gate.Reset();
	if (GActiveSession.Get() == this)
	{
		GActiveSession.Reset();
	}
	++Generation;
	ContentState = EHarkenContentState::None;
	ContentDirectory.Reset();
	ContentIdentity.Reset();
	bHostSuspended = false;
	bApplicationInBackground = false;
	State = EHarkenSessionState::Stopped;
	if (bWasLoading && !bDeinitializing)
	{
		OnContentActivated.Broadcast(false, TEXT("The session was stopped while the content was loading."));
	}
}

void UHarkenSubsystem::ReleaseOutputObjects()
{
	if (HarkenSubmix != nullptr && GEngine != nullptr && GEngine->GetAudioDeviceManager() != nullptr)
	{
		FAudioDeviceHandle Device = GEngine->GetAudioDeviceManager()->GetAudioDevice(SessionDeviceId);
		if (Device.IsValid())
		{
			Device->UnregisterSoundSubmix(HarkenSubmix, false);
		}
	}
	OutputComponent = nullptr;
	OutputSound = nullptr;
	HarkenSubmix = nullptr;
}

void UHarkenSubsystem::SuspendSession()
{
	if (State == EHarkenSessionState::Running || State == EHarkenSessionState::Suspended)
	{
		bHostSuspended = true;
		ApplySuspendReasons();
	}
}

void UHarkenSubsystem::ResumeSession()
{
	bHostSuspended = false;
	ApplySuspendReasons();
}

void UHarkenSubsystem::OnApplicationBackground()
{
	if (State == EHarkenSessionState::Running || State == EHarkenSessionState::Suspended)
	{
		bApplicationInBackground = true;
		ApplySuspendReasons();
	}
}

void UHarkenSubsystem::OnApplicationForeground()
{
	bApplicationInBackground = false;
	ApplySuspendReasons();
}

// The session runs only when neither the caller nor the application lifecycle holds it suspended.
void UHarkenSubsystem::ApplySuspendReasons()
{
	const bool bShouldSuspend = bHostSuspended || bApplicationInBackground;
	if (State == EHarkenSessionState::Running && bShouldSuspend)
	{
		State = EHarkenSessionState::Suspended;
		RefreshOutputGate();
		UE_LOG(LogHarken, Log, TEXT("Session %d suspended."), Generation);
	}
	else if (State == EHarkenSessionState::Suspended && !bShouldSuspend)
	{
		State = EHarkenSessionState::Running;
		RefreshOutputGate();
		UE_LOG(LogHarken, Log, TEXT("Session %d resumed."), Generation);
	}
}

// Rendering is enabled only while the session runs and content is ready; otherwise the generator writes silence
// and the Core sample clock stays where it is.
void UHarkenSubsystem::RefreshOutputGate()
{
	if (!Gate.IsValid())
	{
		return;
	}
	if (State == EHarkenSessionState::Running && ContentState == EHarkenContentState::Ready &&
		!Gate->bFaulted.load(std::memory_order_acquire))
	{
		Gate->bOpen.store(true, std::memory_order_seq_cst);
		// The audio thread may latch a fault between the check above and the store; close again so a fault is never reopened.
		if (Gate->bFaulted.load(std::memory_order_seq_cst))
		{
			Gate->bOpen.store(false, std::memory_order_seq_cst);
		}
	}
	else
	{
		Gate->Close();
	}
}

void UHarkenSubsystem::FailSession(const FString& Reason)
{
	if (State != EHarkenSessionState::Running && State != EHarkenSessionState::Suspended)
	{
		return;
	}
	const bool bWasLoading = ContentState == EHarkenContentState::Loading;
	InvalidateActivation();
	if (bWasLoading)
	{
		ContentState = EHarkenContentState::None;
	}
	LastError = Reason;
	State = EHarkenSessionState::Failed;
	RefreshOutputGate();
	UE_LOG(LogHarken, Error, TEXT("Session %d failed: %s Stop the session and start a new one."), Generation, *Reason);
	if (bWasLoading)
	{
		OnContentActivated.Broadcast(false, Reason);
	}
}

bool UHarkenSubsystem::Tick(float DeltaSeconds)
{
	const double Now = FPlatformTime::Seconds();
	if (bSawGameFrame)
	{
		MaxGameFrameMs = FMath::Max(MaxGameFrameMs, static_cast<float>((Now - LastGameFrameSeconds) * 1000.0));
	}
	bSawGameFrame = true;
	LastGameFrameSeconds = Now;

	if (Gate.IsValid() && (State == EHarkenSessionState::Running || State == EHarkenSessionState::Suspended))
	{
		if (Gate->bFaulted.load(std::memory_order_acquire))
		{
			FailSession(Gate->FaultKind.load(std::memory_order_relaxed) == FHarkenOutputGate::FaultSampleRate
				? FString::Printf(TEXT("The audio generator sample rate %d Hz does not match the session rate %d Hz."), Gate->GeneratorSampleRate.load(std::memory_order_relaxed), SessionSampleRate)
				: FString::Printf(TEXT("Vn_RenderHostOutput failed with %d."), Gate->FaultResult.load(std::memory_order_relaxed)));
		}
		else
		{
			FAudioDeviceHandle Device = GEngine != nullptr && GEngine->GetAudioDeviceManager() != nullptr
				? GEngine->GetAudioDeviceManager()->GetAudioDevice(SessionDeviceId)
				: FAudioDeviceHandle();
			const int32 GeneratorRate = Gate->GeneratorSampleRate.load(std::memory_order_relaxed);
			if (!Device.IsValid())
			{
				FailSession(TEXT("The audio device the session was bound to is gone."));
			}
			else if (static_cast<int32>(Device->GetSampleRate()) != SessionSampleRate ||
				(GeneratorRate != 0 && GeneratorRate != SessionSampleRate))
			{
				FailSession(FString::Printf(TEXT("The audio device sample rate changed from %d Hz."), SessionSampleRate));
			}
		}
	}
	return true;
}

bool UHarkenSubsystem::RequireRunning(FString& OutError) const
{
	if (State == EHarkenSessionState::Running)
	{
		return true;
	}
	OutError = State == EHarkenSessionState::Suspended ? TEXT("The Harken session is suspended.")
		: State == EHarkenSessionState::Failed ? TEXT("The Harken session failed; stop it and start a new one.")
		: TEXT("The Harken session is not running.");
	return false;
}

bool UHarkenSubsystem::RequireContent(FString& OutError) const
{
	if (ContentState != EHarkenContentState::Ready)
	{
		OutError = TEXT("No content is activated for this session.");
		return false;
	}
	return true;
}

bool UHarkenSubsystem::ActivatePackDirectory(const FString& Directory, FString& OutError)
{
	const bool bSucceeded = ActivatePackDirectoryInternal(Directory, OutError);
	if (bSucceeded)
	{
		UE_LOG(LogHarken, Log, TEXT("Activated packs from %s."), *Directory);
	}
	else
	{
		// Only an attempt that ran may replace a held failure reason; a running session is the one that runs it.
		if (State == EHarkenSessionState::Running ||
			(State != EHarkenSessionState::Failed && ContentState != EHarkenContentState::Failed))
		{
			LastError = OutError;
		}
		UE_LOG(LogHarken, Error, TEXT("ActivatePackDirectory failed: %s"), *OutError);
	}
	return bSucceeded;
}

bool UHarkenSubsystem::ActivatePackDirectoryInternal(const FString& Directory, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (ContentState == EHarkenContentState::Ready)
	{
		OutError = TEXT("Content is already activated for this session.");
		return false;
	}
	if (ContentState == EHarkenContentState::Loading)
	{
		OutError = TEXT("Content is already being activated for this session.");
		return false;
	}
	TArray<FHarkenPreparedPack> Packs;
	if (!LoadUfsPacks(Native, Directory, Packs, OutError) || !InspectUfsPacks(Native, Packs, OutError))
	{
		ContentState = EHarkenContentState::Failed;
		return false;
	}
	return ActivatePreparedPacks(Packs, Directory, OutError);
}

bool UHarkenSubsystem::ActivatePackDirectoryAsync(const FString& Directory, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (ContentState == EHarkenContentState::Ready || ContentState == EHarkenContentState::Loading)
	{
		OutError = ContentState == EHarkenContentState::Ready ? TEXT("Content is already activated for this session.")
			: TEXT("Content is already being activated for this session.");
		return false;
	}

	ContentState = EHarkenContentState::Loading;
	InvalidateActivation();
	const uint32 Token = ActivationToken;
	ActivationAbandoned = MakeShared<std::atomic<bool>, ESPMode::ThreadSafe>(false);
	TSharedPtr<std::atomic<bool>, ESPMode::ThreadSafe> Abandoned = ActivationAbandoned;
	const int32 StartGeneration = Generation;
	const FHarkenNative* LocalNative = Native;
	TWeakObjectPtr<UHarkenSubsystem> Weak(this);
	Async(EAsyncExecution::ThreadPool, [Weak, Directory, Token, StartGeneration, LocalNative, Abandoned]()
	{
		TArray<FHarkenPreparedPack> Packs;
		FString Error;
		const bool bPrepared = LoadUfsPacks(LocalNative, Directory, Packs, Error, Abandoned.Get()) &&
			InspectUfsPacks(LocalNative, Packs, Error, Abandoned.Get());
		AsyncTask(ENamedThreads::GameThread, [Weak, Directory, Token, StartGeneration, bPrepared, Packs = MoveTemp(Packs), Error]() mutable
		{
			UHarkenSubsystem* Self = Weak.Get();
			if (Self == nullptr || Self->ActivationToken != Token || Self->Generation != StartGeneration)
			{
				return;
			}
			Self->FinishAsyncActivation(bPrepared, MoveTemp(Packs), Error, Directory);
		});
	});
	return true;
}

void UHarkenSubsystem::FinishAsyncActivation(bool bPrepared, TArray<FHarkenPreparedPack> Packs, FString PrepareError, FString Directory)
{
	FString Error = PrepareError;
	const bool bSessionLive = State == EHarkenSessionState::Running || State == EHarkenSessionState::Suspended;
	const bool bSucceeded = bSessionLive && bPrepared && ActivatePreparedPacks(Packs, Directory, Error);
	if (!bSucceeded)
	{
		if (Error.IsEmpty())
		{
			RequireRunning(Error);
		}
		ContentState = EHarkenContentState::Failed;
		LastError = Error;
		UE_LOG(LogHarken, Error, TEXT("ActivatePackDirectoryAsync failed: %s"), *Error);
	}
	else
	{
		UE_LOG(LogHarken, Log, TEXT("Activated packs from %s."), *Directory);
	}
	OnContentActivated.Broadcast(bSucceeded, Error);
}

void UHarkenSubsystem::InvalidateActivation()
{
	++ActivationToken;
	if (ActivationAbandoned.IsValid())
	{
		ActivationAbandoned->store(true);
		ActivationAbandoned.Reset();
	}
}

void UHarkenSubsystem::CancelContentActivation()
{
	InvalidateActivation();
	if (ContentState == EHarkenContentState::Loading)
	{
		ContentState = EHarkenContentState::None;
		OnContentActivated.Broadcast(false, TEXT("Content activation was cancelled."));
	}
}

bool UHarkenSubsystem::ActivatePreparedPacks(TArray<FHarkenPreparedPack>& Packs, const FString& Directory, FString& OutError)
{
	TArray<VnCanonicalPackSetMemberV2> Members;
	TArray<VnCanonicalPackSetMemberResultV1> Results;
	FString Identity;
	for (const FHarkenPreparedPack& Pack : Packs)
	{
		Identity += FString::Printf(TEXT("%s%016llx:%s"), Identity.IsEmpty() ? TEXT("") : TEXT(","), static_cast<unsigned long long>(Pack.StableId), *Pack.Digest);
	}

	TArray<TUniquePtr<FHarkenUfsByteSource>> OwnedSources;
	TArray<VnByteSourceDescV1> SourceDescs;
	OwnedSources.Reserve(Packs.Num());
	SourceDescs.Reserve(Packs.Num());

	for (const FHarkenPreparedPack& Pack : Packs)
	{
		TUniquePtr<FHarkenUfsByteSource> Source = FHarkenUfsByteSource::Open(Pack.VirtualPath, OutError);
		if (!Source.IsValid())
		{
			ContentState = EHarkenContentState::Failed;
			return false;
		}
		if (Source->GetByteLength() != Pack.InspectedByteCount)
		{
			OutError = FString::Printf(TEXT("Pack file %s changed size between inspection (%llu) and activation (%llu)."),
				*Pack.VirtualPath,
				static_cast<unsigned long long>(Pack.InspectedByteCount),
				static_cast<unsigned long long>(Source->GetByteLength()));
			ContentState = EHarkenContentState::Failed;
			return false;
		}

		SourceDescs.Add(Source->MakeDesc());
		OwnedSources.Add(MoveTemp(Source));

		VnCanonicalPackSetMemberV2 Member{};
		Member.structSize = sizeof(Member);
		Member.operation = VN_PACK_MEMBER_CONTENT;
		Member.source.structSize = sizeof(Member.source);
		Member.source.flags = VN_CANONICAL_PACK_SET_MEMBER_BYTE_SOURCE;
		Member.source.packStableId = Pack.StableId;
		Member.source.packKind = Pack.bInit ? VN_CANONICAL_PACK_SET_MEMBER_INIT : VN_CANONICAL_PACK_SET_MEMBER_CONTENT;
		Member.source.providerUserData = &SourceDescs.Last();
		Members.Add(Member);

		VnCanonicalPackSetMemberResultV1 Result{};
		Result.structSize = sizeof(Result);
		Results.Add(Result);
	}

	VnCanonicalPackSetActivationDescV2 Activation{};
	Activation.structSize = sizeof(Activation);
	Activation.setRevision = 1;
	Activation.memberCount = static_cast<uint32>(Members.Num());
	Activation.memberStructSize = sizeof(VnCanonicalPackSetMemberV2);
	Activation.members = Members.GetData();
	Activation.outputMemberCapacity = static_cast<uint32>(Results.Num());
	Activation.outputMemberStructSize = sizeof(VnCanonicalPackSetMemberResultV1);
	Activation.outputMembers = Results.GetData();
	VnCanonicalPackSetActivationReportV1 Report{};
	Report.structSize = sizeof(Report);

	VnResult Activated;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Activated = Native->ActivateCanonicalPackSet(&Activation, &Report);
	}
	if (Activated != VN_OK)
	{
		OutError = FString::Printf(TEXT("Activating %d packs from %s failed: %s."),
			Members.Num(), *Directory, *DescribePackError(Native, Activated));
		ContentState = EHarkenContentState::Failed;
		return false;
	}

	// Ownership transferred to Core on VN_OK; Core invokes ReleaseCallback after all readers drain.
	for (TUniquePtr<FHarkenUfsByteSource>& Source : OwnedSources)
	{
		(void)Source.Release();
	}

	LastError.Reset();
	ContentDirectory = Directory;
	ContentIdentity = Identity;
	ContentState = EHarkenContentState::Ready;
	RefreshOutputGate();
	return true;
}

bool UHarkenSubsystem::RegisterStreamMedia(const FString& SoundId, const FString& FilePath, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}

	VnSoundId ParsedSoundId{};
	if (!ParseObjectId(SoundId, ParsedSoundId))
	{
		OutError = FString::Printf(TEXT("'%s' is not a valid stream Sound identity."), *SoundId);
		return false;
	}

	FString VirtualPath;
	bool bIsContentRelative = false;
	if (!HarkenFileSource::ResolveContentPath(FilePath, VirtualPath, bIsContentRelative, OutError))
	{
		return false;
	}

	TUniquePtr<FHarkenUfsByteSource> Source = FHarkenUfsByteSource::Open(VirtualPath, OutError);
	if (!Source.IsValid())
	{
		if (State != EHarkenSessionState::Failed && ContentState != EHarkenContentState::Failed)
		{
			LastError = OutError;
		}
		UE_LOG(LogHarken, Error, TEXT("RegisterStreamMedia failed: %s"), *OutError);
		return false;
	}

	const VnByteSourceDescV1 Desc = Source->MakeDesc();
	VnStreamSourceRequest Request = 0;
	VnResult Begun = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Begun = Native->BeginStreamSource(ParsedSoundId, VN_STREAM_SOURCE_REGISTER, &Desc, &Request);
	}
	if (Begun != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_BeginStreamSource for %s failed: %s."),
			*VirtualPath, *DescribeStreamError(Begun));
		if (State != EHarkenSessionState::Failed && ContentState != EHarkenContentState::Failed)
		{
			LastError = OutError;
		}
		UE_LOG(LogHarken, Error, TEXT("RegisterStreamMedia failed: %s"), *OutError);
		return false;
	}

	// Core owns the byte source lease once BeginStreamSource returns VN_OK.
	(void)Source.Release();

	const double Deadline = FPlatformTime::Seconds() + kStreamRegisterTimeoutSeconds;
	VnStreamSourceInfoV1 Info{};
	Info.structSize = sizeof(Info);

	while (true)
	{
		VnResult Queried = VN_OK;
		{
			FScopeLock Lock(&HarkenCoreLock());
			Queried = Native->QueryStreamSource(Request, &Info);
		}
		if (Queried != VN_OK)
		{
			FScopeLock Lock(&HarkenCoreLock());
			Native->CancelStreamSource(Request);
			OutError = FString::Printf(TEXT("Vn_QueryStreamSource for %s failed with %d."),
				*VirtualPath, static_cast<int32>(Queried));
			break;
		}
		if (Info.state == VN_STREAM_SOURCE_READY)
		{
			VnResult Committed = VN_OK;
			{
				FScopeLock Lock(&HarkenCoreLock());
				Committed = Native->CommitStreamSource(Request);
				if (Committed != VN_OK)
				{
					Native->CancelStreamSource(Request);
				}
			}
			if (Committed == VN_OK)
			{
				UE_LOG(LogHarken, Log, TEXT("Registered stream media %s for Sound %s."), *VirtualPath, *SoundId);
				return true;
			}
			OutError = FString::Printf(TEXT("Vn_CommitStreamSource for %s failed: %s."),
				*VirtualPath, *DescribeStreamError(Committed));
			break;
		}
		if (Info.state == VN_STREAM_SOURCE_FAILED)
		{
			{
				FScopeLock Lock(&HarkenCoreLock());
				Native->CancelStreamSource(Request);
			}
			OutError = FString::Printf(TEXT("Stream media validation failed for %s: %s."),
				*VirtualPath, *DescribeStreamError(Info.result));
			break;
		}
		if (FPlatformTime::Seconds() >= Deadline)
		{
			{
				FScopeLock Lock(&HarkenCoreLock());
				Native->CancelStreamSource(Request);
			}
			OutError = FString::Printf(TEXT("Timed out preparing stream media %s."), *VirtualPath);
			break;
		}
		FPlatformProcess::Sleep(kStreamPollIntervalSeconds);
	}

	if (State != EHarkenSessionState::Failed && ContentState != EHarkenContentState::Failed)
	{
		LastError = OutError;
	}
	UE_LOG(LogHarken, Error, TEXT("RegisterStreamMedia failed: %s"), *OutError);
	return false;
}

bool UHarkenSubsystem::UnregisterStreamMedia(const FString& SoundId, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}

	VnSoundId ParsedSoundId{};
	if (!ParseObjectId(SoundId, ParsedSoundId))
	{
		OutError = FString::Printf(TEXT("'%s' is not a valid stream Sound identity."), *SoundId);
		return false;
	}

	VnResult Result = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Result = Native->UnregisterStreamFile(ParsedSoundId);
	}
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_UnregisterStreamFile for %s failed: %s."),
			*SoundId, *DescribeStreamError(Result));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::PostAction(const FString& ActionId, FString& OutError)
{
	const bool bSucceeded = PostActionInternal(ActionId, OutError);
	if (bSucceeded)
	{
		UE_LOG(LogHarken, Log, TEXT("Posted Action %s."), *ActionId);
	}
	else
	{
		// The reason a session or its content failed outlives the refusals that follow it.
		if (State != EHarkenSessionState::Failed && ContentState != EHarkenContentState::Failed)
		{
			LastError = OutError;
		}
		UE_LOG(LogHarken, Error, TEXT("PostAction failed: %s"), *OutError);
	}
	return bSucceeded;
}

bool UHarkenSubsystem::PostActionInternal(const FString& ActionId, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError) || !RequireContent(OutError))
	{
		return false;
	}
	VnPostActionDesc Desc{};
	Desc.structSize = sizeof(Desc);
	if (!ParseObjectId(ActionId, Desc.actionId))
	{
		OutError = FString::Printf(TEXT("'%s' is not an Action identity."), *ActionId);
		return false;
	}
	VnActionFiringHandle Firing = 0;
	FScopeLock Lock(&HarkenCoreLock());
	const VnResult Posted = Native->PostAction(&Desc, &Firing);
	if (Posted != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_PostAction failed with %d."), static_cast<int32>(Posted));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::SetVariableValue(const FString& VariableId, float Value, FString& OutError)
{
	OutError.Reset();
	VnObjectId Variable{};
	if (!RequireRunning(OutError) || !RequireContent(OutError))
	{
		return false;
	}
	if (!ParseObjectId(VariableId, Variable))
	{
		OutError = FString::Printf(TEXT("'%s' is not a Variable identity."), *VariableId);
		return false;
	}
	FScopeLock Lock(&HarkenCoreLock());
	const VnResult Written = Native->SetValue(Variable, Value);
	if (Written != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetValue failed with %d."), static_cast<int32>(Written));
		LastError = OutError;
		UE_LOG(LogHarken, Error, TEXT("SetVariableValue failed: %s"), *OutError);
		return false;
	}
	return true;
}

bool UHarkenSubsystem::SetVariableLabel(const FString& VariableId, const FString& LabelId, FString& OutError)
{
	OutError.Reset();
	VnObjectId Variable{};
	VnObjectId Label{};
	if (!RequireRunning(OutError) || !RequireContent(OutError))
	{
		return false;
	}
	if (!ParseObjectId(VariableId, Variable) || !ParseObjectId(LabelId, Label))
	{
		OutError = TEXT("The Variable or label identity is not a valid id.");
		return false;
	}
	FScopeLock Lock(&HarkenCoreLock());
	const VnResult Written = Native->SetValueByLabelId(Variable, Label, 0);
	if (Written != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetValueByLabelId failed with %d."), static_cast<int32>(Written));
		LastError = OutError;
		UE_LOG(LogHarken, Error, TEXT("SetVariableLabel failed: %s"), *OutError);
		return false;
	}
	return true;
}

FHarkenOutputStats UHarkenSubsystem::GetOutputStats() const
{
	FHarkenOutputStats Stats;
	Stats.SessionState = State;
	Stats.ContentState = ContentState;
	Stats.SessionGeneration = Generation;
	Stats.AudioDeviceId = static_cast<int32>(SessionDeviceId);
	Stats.ContentDirectory = ContentDirectory;
	Stats.ContentIdentity = ContentIdentity;
	Stats.LastError = LastError;
	if (Native != nullptr)
	{
		Stats.SupportedPackFormatMin = static_cast<int32>(Native->PackFormatOldest);
		Stats.SupportedPackFormatMax = static_cast<int32>(Native->PackFormatNewest);
	}
	Stats.SessionSampleRate = SessionSampleRate;
	Stats.SessionChannels = SessionChannels;
	Stats.SessionBlockFrames = SessionBlockFrames;
	Stats.LeadBlocks = LeadBlocks;
	Stats.MaxGameFrameMs = MaxGameFrameMs;
	if (UpdateThread.IsValid())
	{
		Stats.UpdateCalls = UpdateThread->UpdateCalls();
		Stats.MaxUpdateIntervalMs = UpdateThread->MaxIntervalMs();
	}
	if (Gate.IsValid())
	{
		Stats.GeneratorSampleRate = Gate->GeneratorSampleRate.load(std::memory_order_relaxed);
		Stats.GeneratorChannels = Gate->GeneratorChannels.load(std::memory_order_relaxed);
		Stats.GeneratorFramesPerCallback = Gate->GeneratorFramesPerCallback.load(std::memory_order_relaxed);
		Stats.RenderCalls = Gate->RenderCalls.load(std::memory_order_relaxed);
		Stats.FailedRenderCalls = Gate->FailedRenderCalls.load(std::memory_order_relaxed);
		Stats.RenderedFrames = Gate->RenderedFrames.load(std::memory_order_relaxed);
		Stats.LastRequestFrames = Gate->LastRequestFrames.load(std::memory_order_relaxed);
		Stats.MaxRequestFrames = Gate->MaxRequestFrames.load(std::memory_order_relaxed);
		Stats.MinRequestFrames = Stats.RenderCalls > 0 ? Gate->MinRequestFrames.load(std::memory_order_relaxed) : 0;
		Stats.LastRenderMicros = Gate->LastRenderMicros.load(std::memory_order_relaxed);
		Stats.MaxRenderMicros = Gate->MaxRenderMicros.load(std::memory_order_relaxed);
	}
	if (bCoreInitialized && Native != nullptr && Native->CaptureSnapshot != nullptr)
	{
		TUniquePtr<VnSnapshot> Snapshot = MakeUnique<VnSnapshot>();
		FMemory::Memzero(Snapshot.Get(), sizeof(VnSnapshot));
		Snapshot->structSize = sizeof(VnSnapshot);
		// Never queues behind an inspection, which may start at any moment: the lock is only ever tried.
		// While no inspection is announced the other holders are brief, so the read retries for a bounded time.
		FCriticalSection& CoreLock = HarkenCoreLock();
		bool bLocked = CoreLock.TryLock();
		const double RetryUntil = FPlatformTime::Seconds() + 0.002;
		while (!bLocked && HarkenInspectionsInProgress().load() == 0 && FPlatformTime::Seconds() < RetryUntil)
		{
			FPlatformProcess::YieldThread();
			bLocked = CoreLock.TryLock();
		}
		if (bLocked)
		{
			ON_SCOPE_EXIT { CoreLock.Unlock(); };
			if (Native->CaptureSnapshot(Snapshot.Get()) == VN_OK)
			{
				Stats.bSchedulingCountersAvailable = true;
				Stats.DeadlineMissQuanta = static_cast<int64>(Snapshot->deadlineMissQuanta);
				Stats.LateConsumedEvents = static_cast<int64>(Snapshot->lateConsumedEvents);
				Stats.NotificationDrops = static_cast<int64>(Snapshot->notificationDropCount);
			}
		}
	}
	return Stats;
}
