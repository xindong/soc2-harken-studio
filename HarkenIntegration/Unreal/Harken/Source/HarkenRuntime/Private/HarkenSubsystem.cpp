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
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "HarkenLog.h"
#include "HAL/PlatformProcess.h"
#include "HarkenNative.h"
#include "HarkenOutput.h"
#include "HarkenUpdateThread.h"
#include "Misc/CoreDelegates.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "Misc/SecureHash.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Sound/SoundSubmix.h"

struct FHarkenLoosePack
{
	FString Path;
	TArray<uint8> Bytes;
	TArray<ANSICHAR> Utf8Path;
	VnObjectId RootAction{};
	uint64 StableId = 0;
	FString Digest;
	bool bInit = false;
};

namespace
{
TWeakObjectPtr<UHarkenSubsystem> GActiveSession;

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

// The inspected bytes are handed to the Core as an immutable byte source, so the Core reads exactly what was
// inspected and does no file I/O while it holds the control lock.
struct FPackBytes
{
	TArray<uint8> Bytes;
};

int32 ReadPackBytes(void* UserData, uint64 Offset, void* Destination, uint32 Count, uint32* OutRead, const VnReadCancellationViewV1*)
{
	const FPackBytes* Pack = static_cast<const FPackBytes*>(UserData);
	const uint64 Length = static_cast<uint64>(Pack->Bytes.Num());
	if (Offset >= Length || Count == 0)
	{
		return VN_BYTE_READ_IO_ERROR;
	}
	const uint32 Available = static_cast<uint32>(FMath::Min<uint64>(Count, Length - Offset));
	FMemory::Memcpy(Destination, Pack->Bytes.GetData() + Offset, Available);
	*OutRead = Available;
	return VN_BYTE_READ_OK;
}

void ReleasePackBytes(void* UserData)
{
	delete static_cast<FPackBytes*>(UserData);
}

VnPackByteSpan MakeSpan(const TArray<uint8>& Bytes)
{
	VnPackByteSpan Span{};
	Span.structSize = sizeof(Span);
	Span.bytes = Bytes.GetData();
	Span.byteCount = static_cast<uint64>(Bytes.Num());
	return Span;
}

bool LoadLoosePacks(const FString& Directory, TArray<FHarkenLoosePack>& OutPacks, FString& OutError)
{
	TArray<FString> Names;
	IFileManager::Get().FindFiles(Names, *FPaths::Combine(Directory, TEXT("*.bytes")), true, false);
	Names.Sort();

	for (const FString& Name : Names)
	{
		FHarkenLoosePack Pack;
		Pack.Path = FPaths::ConvertRelativePathToFull(FPaths::Combine(Directory, Name));
		Pack.bInit = FPaths::GetBaseFilename(Name) == TEXT("Init");
		if (!FFileHelper::LoadFileToArray(Pack.Bytes, *Pack.Path))
		{
			OutError = FString::Printf(TEXT("Cannot read %s."), *Pack.Path);
			return false;
		}
		if (!Pack.bInit)
		{
			FString CompanionText;
			TSharedPtr<FJsonObject> Companion;
			FString ActionId;
			const FString CompanionPath = FPaths::ChangeExtension(Pack.Path, TEXT("json"));
			if (!FFileHelper::LoadFileToString(CompanionText, *CompanionPath) ||
				!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(CompanionText), Companion) ||
				!Companion.IsValid() || !Companion->TryGetStringField(TEXT("guid"), ActionId) ||
				!ParseObjectId(ActionId, Pack.RootAction))
			{
				OutError = FString::Printf(TEXT("Cannot read the Action identity from %s."), *CompanionPath);
				return false;
			}
		}
		const FTCHARToUTF8 Utf8(*Pack.Path);
		Pack.Utf8Path.Append(Utf8.Get(), Utf8.Length());
		Pack.Utf8Path.Add('\0');
		OutPacks.Add(MoveTemp(Pack));
	}

	const int32 InitIndex = OutPacks.IndexOfByPredicate([](const FHarkenLoosePack& Pack) { return Pack.bInit; });
	if (InitIndex == INDEX_NONE)
	{
		OutError = FString::Printf(TEXT("No Init.bytes in %s."), *Directory);
		return false;
	}
	OutPacks.Swap(0, InitIndex);
	return true;
}

// Inspection may run on a worker. It reads engine state on entry, so each Core call holds the Core lock;
// an abandoned load is checked under that lock and no longer enters the Core, which would stall the
// update thread of a later session.
bool InspectLoosePacks(const FHarkenNative* Native, TArray<FHarkenLoosePack>& Packs, FString& OutError, const std::atomic<bool>* Abandoned = nullptr)
{
	for (FHarkenLoosePack& Pack : Packs)
	{
		VnPackInspectDescV1 Inspect{};
		Inspect.structSize = sizeof(Inspect);
		Inspect.pack = MakeSpan(Pack.Bytes);
		if (!Pack.bInit)
		{
			Inspect.init = MakeSpan(Packs[0].Bytes);
			Inspect.rootActionId = Pack.RootAction;
		}
		Inspect.maxInputBytes = static_cast<uint64>(Pack.Bytes.Num()) + static_cast<uint64>(Packs[0].Bytes.Num()) + 4096;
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
			OutError = FString::Printf(TEXT("Inspecting %s failed with %d."), *Pack.Path, static_cast<int32>(Inspected));
			return false;
		}
		Pack.StableId = Report.packStableId;
		FMD5 Md5;
		Md5.Update(Pack.Bytes.GetData(), Pack.Bytes.Num());
		FMD5Hash Hash;
		Hash.Set(Md5);
		Pack.Digest = LexToString(Hash);
	}
	Algo::Sort(MakeArrayView(Packs.GetData() + 1, Packs.Num() - 1),
		[](const FHarkenLoosePack& Left, const FHarkenLoosePack& Right) { return Left.StableId < Right.StableId; });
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
	TArray<FHarkenLoosePack> Packs;
	if (!LoadLoosePacks(Directory, Packs, OutError) || !InspectLoosePacks(Native, Packs, OutError))
	{
		ContentState = EHarkenContentState::Failed;
		return false;
	}
	return ActivateLoosePacks(Packs, Directory, OutError);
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
		TArray<FHarkenLoosePack> Packs;
		FString Error;
		const bool bPrepared = LoadLoosePacks(Directory, Packs, Error) && InspectLoosePacks(LocalNative, Packs, Error, Abandoned.Get());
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

void UHarkenSubsystem::FinishAsyncActivation(bool bPrepared, TArray<FHarkenLoosePack> Packs, FString PrepareError, FString Directory)
{
	FString Error = PrepareError;
	const bool bSessionLive = State == EHarkenSessionState::Running || State == EHarkenSessionState::Suspended;
	const bool bSucceeded = bSessionLive && bPrepared && ActivateLoosePacks(Packs, Directory, Error);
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

bool UHarkenSubsystem::ActivateLoosePacks(TArray<FHarkenLoosePack>& Packs, const FString& Directory, FString& OutError)
{
	TArray<VnCanonicalPackSetMemberV2> Members;
	TArray<VnCanonicalPackSetMemberResultV1> Results;
	FString Identity;
	for (const FHarkenLoosePack& Pack : Packs)
	{
		Identity += FString::Printf(TEXT("%s%016llx:%s"), Identity.IsEmpty() ? TEXT("") : TEXT(","), static_cast<unsigned long long>(Pack.StableId), *Pack.Digest);
	}
	TArray<FPackBytes*> Owned;
	TArray<VnByteSourceDescV1> Sources;
	Sources.Reserve(Packs.Num());
	for (FHarkenLoosePack& Pack : Packs)
	{
		FPackBytes* Holder = new FPackBytes{MoveTemp(Pack.Bytes)};
		Owned.Add(Holder);
		VnByteSourceDescV1 Source{};
		Source.structSize = sizeof(Source);
		Source.byteLength = static_cast<uint64>(Holder->Bytes.Num());
		Source.userData = Holder;
		Source.readAt = &ReadPackBytes;
		Source.release = &ReleasePackBytes;
		Sources.Add(Source);

		VnCanonicalPackSetMemberV2 Member{};
		Member.structSize = sizeof(Member);
		Member.operation = VN_PACK_MEMBER_CONTENT;
		Member.source.structSize = sizeof(Member.source);
		Member.source.flags = VN_CANONICAL_PACK_SET_MEMBER_BYTE_SOURCE;
		Member.source.packStableId = Pack.StableId;
		Member.source.packKind = Pack.bInit ? VN_CANONICAL_PACK_SET_MEMBER_INIT : VN_CANONICAL_PACK_SET_MEMBER_CONTENT;
		Member.source.providerUserData = &Sources.Last();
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
		for (FPackBytes* Holder : Owned)
		{
			delete Holder;
		}
		OutError = FString::Printf(TEXT("Activating %d packs from %s failed with %d."), Members.Num(), *Directory, static_cast<int32>(Activated));
		ContentState = EHarkenContentState::Failed;
		return false;
	}
	LastError.Reset();
	ContentDirectory = Directory;
	ContentIdentity = Identity;
	ContentState = EHarkenContentState::Ready;
	RefreshOutputGate();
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
