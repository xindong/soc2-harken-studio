#include "HarkenSubsystem.h"

#include "Async/Async.h"
#include "AudioDevice.h"
#include "AudioDeviceManager.h"
#include "AudioMixer.h"
#include "AudioMixerDevice.h"
#include "AudioThread.h"
#include "Components/AudioComponent.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HarkenFileSource.h"
#include "HarkenLog.h"
#include "HarkenNative.h"
#include "HarkenOutput.h"
#include "HarkenPackInspection.h"
#include "HarkenSpatial.h"
#include "HarkenUpdateThread.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "Sound/SoundSubmix.h"
#include "UObject/Package.h"

namespace
{
TWeakObjectPtr<UHarkenSubsystem> GActiveSession;

constexpr double kStreamRegisterTimeoutSeconds = 5.0;
constexpr float kStreamPollIntervalSeconds = 0.002f;
constexpr int32 kNullAudioSampleRate = 48000;
constexpr int32 kNullAudioPullFrames = 512;

// UE 5.8 exposes IAudioMixerPlatformInterface::bIsUsingNullDevice only as protected; use a standard
// pointer-to-base-member probe so Harken can detect passive StartRunningNullDevice() fallback
// without modifying Unreal Engine source.
struct FHarkenNullDeviceMemberProbe : Audio::IAudioMixerPlatformInterface
{
	static bool Read(const Audio::IAudioMixerPlatformInterface* Platform)
	{
		if (Platform == nullptr)
		{
			return false;
		}
		constexpr FThreadSafeBool Audio::IAudioMixerPlatformInterface::* Member =
			&FHarkenNullDeviceMemberProbe::bIsUsingNullDevice;
		return static_cast<bool>(Platform->*Member);
	}
};

bool IsAudioDeviceUsingNullOutput(FAudioDevice* Device)
{
	if (Device == nullptr)
	{
		return false;
	}
	const Audio::FMixerDevice* MixerDevice = static_cast<const Audio::FMixerDevice*>(Device);
	return HarkenIsMixerPlatformUsingNullDevice(MixerDevice->GetAudioMixerPlatform());
}

bool ParseNativeObjectId(const FString& Text, VnObjectId& OutId)
{
	uint64 High = 0;
	uint64 Low = 0;
	if (!FHarkenObjectId::ParseParts(Text, High, Low))
	{
		OutId.high = 0;
		OutId.low = 0;
		return false;
	}
	OutId.high = High;
	OutId.low = Low;
	return true;
}

bool IsCurrentPlatformOrUnspecified(const FString& AssetPlatform)
{
	const FString Trimmed = AssetPlatform.TrimStartAndEnd();
	return Trimmed.IsEmpty()
		|| Trimmed.Equals(UHarkenSubsystem::GetDefaultPlatformDirectoryName(), ESearchCase::IgnoreCase);
}

// Remaps a trailing "/<AssetPlatform>[/<Language>]" segment to the running platform so shared reference assets
// synced on one desktop platform can lease the matching pack set on another platform.
bool TryRemapPublicationDirectoryForCurrentPlatform(const UHarkenPack* Pack, FString& OutDirectory)
{
	if (Pack == nullptr)
	{
		return false;
	}
	OutDirectory = Pack->PublicationDirectory.TrimStartAndEnd();
	if (IsCurrentPlatformOrUnspecified(Pack->Platform))
	{
		return false;
	}
	FString RemapError;
	return HarkenPackInspection::RemapPublicationDirectoryForPlatform(
		Pack->PublicationDirectory,
		Pack->Platform,
		Pack->Language,
		UHarkenSubsystem::GetDefaultPlatformDirectoryName(),
		OutDirectory,
		RemapError);
}

VnObjectId ToNativeObjectId(const FHarkenObjectId& Id)
{
	VnObjectId Result{};
	uint64 High = 0;
	uint64 Low = 0;
	if (Id.TryToParts(High, Low))
	{
		Result.high = High;
		Result.low = Low;
	}
	return Result;
}

VnVec3 ToVnVec3(const FVector3f& Value)
{
	VnVec3 Result{};
	Result.x = Value.X;
	Result.y = Value.Y;
	Result.z = Value.Z;
	return Result;
}

UWorld* ResolveOwnerWorld(const UObject* OwnerContext)
{
	if (OwnerContext == nullptr)
	{
		return nullptr;
	}
	// GameInstance and GameInstanceSubsystems span map loads and transient startup worlds,
	// so their leases and handles must not be torn down when an individual UWorld ends.
	if (OwnerContext->IsA<UGameInstance>() || OwnerContext->IsA<UGameInstanceSubsystem>())
	{
		return nullptr;
	}
	if (UWorld* DirectWorld = const_cast<UWorld*>(Cast<UWorld>(OwnerContext)))
	{
		return DirectWorld;
	}
	if (GEngine != nullptr)
	{
		if (UWorld* ContextWorld = GEngine->GetWorldFromContextObject(OwnerContext, EGetWorldErrorMode::ReturnNull))
		{
			return ContextWorld;
		}
	}
	return OwnerContext->GetWorld();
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

EHarkenFiringState ToFiringState(VnActionFiringState State)
{
	switch (State)
	{
	case VN_ACTION_FIRING_ACTIVE: return EHarkenFiringState::Active;
	case VN_ACTION_FIRING_STOPPING: return EHarkenFiringState::Stopping;
	case VN_ACTION_FIRING_TERMINAL_RETAINED: return EHarkenFiringState::TerminalRetained;
	default: return EHarkenFiringState::Unknown;
	}
}

EHarkenFiringOutcome ToFiringOutcome(VnActionFiringOutcome Outcome)
{
	switch (Outcome)
	{
	case VN_ACTION_OUTCOME_PENDING: return EHarkenFiringOutcome::Pending;
	case VN_ACTION_OUTCOME_SUCCEEDED: return EHarkenFiringOutcome::Succeeded;
	case VN_ACTION_OUTCOME_SUCCEEDED_WITH_STEP_FAILURE: return EHarkenFiringOutcome::SucceededWithStepFailure;
	case VN_ACTION_OUTCOME_FAILED: return EHarkenFiringOutcome::Failed;
	case VN_ACTION_OUTCOME_CANCELLED: return EHarkenFiringOutcome::Cancelled;
	default: return EHarkenFiringOutcome::Pending;
	}
}

EHarkenFiringTerminalReason ToTerminalReason(VnActionTerminalReason Reason)
{
	switch (Reason)
	{
	case VN_ACTION_TERMINAL_NONE: return EHarkenFiringTerminalReason::None;
	case VN_ACTION_TERMINAL_NATURAL: return EHarkenFiringTerminalReason::Natural;
	case VN_ACTION_TERMINAL_STOP_REQUESTED: return EHarkenFiringTerminalReason::StopRequested;
	case VN_ACTION_TERMINAL_WORLD_REPLACED: return EHarkenFiringTerminalReason::WorldReplaced;
	case VN_ACTION_TERMINAL_TRANSPORT_RESET: return EHarkenFiringTerminalReason::TransportReset;
	case VN_ACTION_TERMINAL_TARGET_GONE: return EHarkenFiringTerminalReason::TargetGone;
	case VN_ACTION_TERMINAL_CAPACITY: return EHarkenFiringTerminalReason::Capacity;
	case VN_ACTION_TERMINAL_DEADLINE: return EHarkenFiringTerminalReason::Deadline;
	case VN_ACTION_TERMINAL_GENERATION_EXHAUSTED: return EHarkenFiringTerminalReason::GenerationExhausted;
	case VN_ACTION_TERMINAL_MEDIA_NOT_READY: return EHarkenFiringTerminalReason::MediaNotReady;
	case VN_ACTION_TERMINAL_CAPABILITY_UNAVAILABLE: return EHarkenFiringTerminalReason::CapabilityUnavailable;
	case VN_ACTION_TERMINAL_RUNTIME_ERROR: return EHarkenFiringTerminalReason::RuntimeError;
	default: return EHarkenFiringTerminalReason::None;
	}
}

EHarkenSeekState ToSeekState(VnActionSeekState State)
{
	switch (State)
	{
	case VN_ACTION_SEEK_ACCEPTED: return EHarkenSeekState::Accepted;
	case VN_ACTION_SEEK_APPLIED: return EHarkenSeekState::Applied;
	case VN_ACTION_SEEK_CANCELLED: return EHarkenSeekState::Cancelled;
	default: return EHarkenSeekState::Unknown;
	}
}
}

UHarkenSubsystem::UHarkenSubsystem() = default;

UHarkenSubsystem::UHarkenSubsystem(FVTableHelper& Helper)
	: Super(Helper)
{
}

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

bool HarkenIsMixerPlatformUsingNullDevice(const Audio::IAudioMixerPlatformInterface* Platform)
{
	return FHarkenNullDeviceMemberProbe::Read(Platform);
}

bool UHarkenSubsystem::IsNullAudioCommandLineEnabled()
{
	return FParse::Param(FCommandLine::Get(), TEXT("HarkenNullAudio"));
}

void UHarkenSubsystem::SetNullAudioModeOverride(TOptional<bool> InOverride)
{
	NullAudioModeOverride = InOverride;
}

void UHarkenSubsystem::SetUeNullDeviceProbeOverride(TFunction<bool(FAudioDevice*)> InProbe)
{
	UeNullDeviceProbeOverride = MoveTemp(InProbe);
}

bool UHarkenSubsystem::ShouldUseNullAudioMode() const
{
	return NullAudioModeOverride.IsSet() ? NullAudioModeOverride.GetValue() : IsNullAudioCommandLineEnabled();
}

void UHarkenSubsystem::UpdateUeNullDeviceState(FAudioDevice* Device)
{
	const bool bObservedNull = UeNullDeviceProbeOverride
		? UeNullDeviceProbeOverride(Device)
		: IsAudioDeviceUsingNullOutput(Device);
	if (bObservedNull == bUeUsingNullDevice)
	{
		return;
	}
	bUeUsingNullDevice = bObservedNull;
	if (bUeUsingNullDevice)
	{
		UE_LOG(LogHarken, Warning,
			TEXT("Unreal AudioMixer fell back to NullDevice on AudioDevice %u (no physical audio output; Harken session %d continues rendering silently)."),
			SessionDeviceId, Generation);
	}
	else
	{
		UE_LOG(LogHarken, Display,
			TEXT("Unreal AudioMixer recovered physical audio output on AudioDevice %u for Harken session %d."),
			SessionDeviceId, Generation);
	}
}

bool UHarkenSubsystem::ResolvePublicationDirectory(const FString& RootDirectory, const FString& PlatformOverride,
	const FString& Language, FString& OutDirectory, FString& OutError)
{
	return HarkenPackInspection::ResolvePublicationDirectory(RootDirectory, PlatformOverride, Language, OutDirectory, OutError);
}

void UHarkenSubsystem::Deinitialize()
{
	bDeinitializing = true;
	StopSession();
	Super::Deinitialize();
}

void UHarkenSubsystem::ResetActiveContentMetadata()
{
	ContentDirectory.Reset();
	ContentVirtualDirectory.Reset();
	ContentIdentity.Reset();
	ActiveProjectId = FHarkenObjectId();
	ActiveInitHandle = 0;
	ActiveInitPackStableId = 0;
	ActiveSetRevision = 0;
	ActiveMemberHandles.Empty();
	ActivePackContentHashes.Empty();
	ActiveActionIds.Empty();
	ActiveVariableIds.Empty();
	bContentManagedByLeases = false;
	bPendingUnloadWhenIdle = false;
#if WITH_EDITOR
	InvalidateHotReload();
	ActiveInspectionCache.Reset();
	bPendingDeferredHotReload = false;
	PendingDeferredHotReloadGeneration = 0;
	PendingDeferredHotReloadDirectory.Reset();
	LastHotReloadError.Reset();
	HotReloadCount = 0;
#endif
}

bool UHarkenSubsystem::StartSession(FString& OutError)
{
	// A refused call must not replace the reason a session or its content failed.
	const bool bHeldFailure = State == EHarkenSessionState::Failed || ContentState == EHarkenContentState::Failed;
	const bool bSucceeded = StartSessionInternal(OutError);
	if (bSucceeded)
	{
		UE_LOG(LogHarken, Log, TEXT("Session %d started (%s): %d Hz, %d channels, block %d frames, lead %d blocks."),
			Generation, bNullAudioActive ? TEXT("NullAudio") : TEXT("AudioMixer"),
			SessionSampleRate, SessionChannels, SessionBlockFrames, LeadBlocks);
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

	const bool bUseNullAudio = ShouldUseNullAudioMode();
	FAudioDeviceHandle Device;
	if (!bUseNullAudio)
	{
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
	}

	VnConfig Config{};
	Config.structSize = sizeof(Config);
	Config.deviceMode = VN_DEVICE_HOST;
	Config.sampleRate = bUseNullAudio
		? static_cast<uint32>(kNullAudioSampleRate)
		: static_cast<uint32>(Device->GetSampleRate());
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
	SessionDeviceId = bUseNullAudio ? 0u : Device.GetDeviceID();
	bNullAudioActive = bUseNullAudio;
	bUeUsingNullDevice = false;

	++Generation;
	ContentState = EHarkenContentState::None;
	ResetActiveContentMetadata();
	AutoReapFirings.Empty();
	AutoReapSeekTickets.Empty();
	TrackedFirings.Empty();
	TrackedSeekTickets.Empty();
	TrackedEmitters.Empty();
	TrackedLeases.Empty();
	ListenerDistanceRefEmitter = 0;
	bListenerDistanceRefActive = false;
	LastError.Reset();
	bHostSuspended = false;
	bApplicationInBackground = false;

	Gate = MakeShared<FHarkenOutputGate, ESPMode::ThreadSafe>();
	Gate->Native = Native;
	Gate->Generation = Generation;
	Gate->SessionSampleRate = SessionSampleRate;

	if (bUseNullAudio)
	{
		NullPullThread = MakeUnique<FHarkenNullPullThread>(
			Gate.ToSharedRef(), SessionSampleRate, SessionChannels, kNullAudioPullFrames);
		if (!NullPullThread->IsRunning())
		{
			StopSession();
			OutError = TEXT("The Harken null audio pull thread could not be created.");
			State = EHarkenSessionState::Failed;
			return false;
		}
	}
	else
	{
		OutputSound = NewObject<UHarkenOutputSound>(this);
		OutputSound->Configure(SessionSampleRate, SessionChannels, Gate);

		// Outer must stay outside the GameInstance hierarchy: FMixerDevice::LoadSoundSubmix roots
		// registered submixes, which would otherwise trip EndPlayMap's !IsRooted() assert on PIE stop.
		HarkenSubmix = NewObject<USoundSubmix>(
			GetTransientPackage(),
			MakeUniqueObjectName(GetTransientPackage(), USoundSubmix::StaticClass(), TEXT("HarkenSubmix")),
			RF_Transient);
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
	}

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
	WorldTearDownHandle = FWorldDelegates::OnWorldBeginTearDown.AddUObject(this, &UHarkenSubsystem::OnWorldBeginTearDown);
	GActiveSession = this;
	State = EHarkenSessionState::Running;
	RefreshOutputGate();
	if (!bUseNullAudio)
	{
		UpdateUeNullDeviceState(Device.GetAudioDevice());
		UpdateListenerFromAudioDevice(Device.GetAudioDevice());
	}
	return true;
}

void UHarkenSubsystem::ClearAllTrackedResourcesInCore()
{
	if (bCoreInitialized && Native != nullptr)
	{
		FScopeLock Lock(&HarkenCoreLock());
		for (const uint64 Ticket : AutoReapSeekTickets)
		{
			Native->ReleaseActionSeek(Ticket);
		}
		for (const TPair<uint64, FTrackedSeekTicket>& Pair : TrackedSeekTickets)
		{
			Native->ReleaseActionSeek(Pair.Key);
		}
		for (const uint64 Handle : AutoReapFirings)
		{
			Native->ReleaseActionFiring(Handle);
		}
		for (const TPair<uint64, FTrackedFiring>& Pair : TrackedFirings)
		{
			Native->StopActionFiring(Pair.Key, 0);
			Native->ReleaseActionFiring(Pair.Key);
		}
		if (bListenerDistanceRefActive)
		{
			Native->SetListenerDistanceReference(0);
		}
		if (ListenerDistanceRefEmitter != 0)
		{
			Native->DestroyEmitter(ListenerDistanceRefEmitter);
		}
		for (const TPair<uint64, FTrackedEmitter>& Pair : TrackedEmitters)
		{
			Native->StopEmitter(Pair.Key, 0);
			Native->DestroyEmitter(Pair.Key);
		}
	}

	AutoReapFirings.Empty();
	AutoReapSeekTickets.Empty();
	TrackedFirings.Empty();
	TrackedSeekTickets.Empty();
	TrackedEmitters.Empty();
	TrackedLeases.Empty();
	ListenerDistanceRefEmitter = 0;
	bListenerDistanceRefActive = false;
}

// Order matters: refuse new work, revoke the output and wait for generator calls in flight, stop the
// control thread, release tracked Core resources, and only then terminate the Core.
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
	FWorldDelegates::OnWorldBeginTearDown.Remove(WorldTearDownHandle);
	BackgroundHandle.Reset();
	ForegroundHandle.Reset();
	WorldTearDownHandle.Reset();

	if (Gate.IsValid())
	{
		Gate->Close();
		Gate->bFinished.store(true, std::memory_order_relaxed);
	}
	NullPullThread.Reset();
	if (OutputComponent != nullptr)
	{
		OutputComponent->Stop();
	}
	UpdateThread.Reset();
	ClearAllTrackedResourcesInCore();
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
	ResetActiveContentMetadata();
	bHostSuspended = false;
	bApplicationInBackground = false;
	bNullAudioActive = false;
	bUeUsingNullDevice = false;
	SessionDeviceId = 0;
	State = EHarkenSessionState::Stopped;
	if (bWasLoading && !bDeinitializing)
	{
		OnContentActivated.Broadcast(false, TEXT("The session was stopped while the content was loading."));
	}
}

void UHarkenSubsystem::ReleaseOutputObjects()
{
	USoundSubmix* SubmixToRelease = HarkenSubmix.Get();
	OutputComponent = nullptr;
	OutputSound = nullptr;
	HarkenSubmix = nullptr;

	if (SubmixToRelease == nullptr)
	{
		return;
	}

	bool bDispatchedUnregister = false;
	if (GEngine != nullptr && GEngine->GetAudioDeviceManager() != nullptr)
	{
		FAudioDeviceHandle Device = GEngine->GetAudioDeviceManager()->GetAudioDevice(SessionDeviceId);
		if (Device.IsValid())
		{
			Device->UnregisterSoundSubmix(SubmixToRelease, false);
			bDispatchedUnregister = true;
		}
	}

	TWeakObjectPtr<USoundSubmix> SubmixWeak = SubmixToRelease;
	auto ClearSubmixRoot = [SubmixWeak]()
	{
		if (SubmixWeak.IsValid() && SubmixWeak->IsRooted())
		{
			SubmixWeak->RemoveFromRoot();
		}
	};

	if (bDispatchedUnregister && IsAudioThreadRunning())
	{
		// Queue behind UnregisterSoundSubmix on the audio thread so UnloadSoundSubmix completes
		// before removing the root flag on the game thread.
		FAudioThread::RunCommandOnAudioThread([ClearSubmixRoot]()
		{
			AsyncTask(ENamedThreads::GameThread, ClearSubmixRoot);
		});
	}
	else
	{
		ClearSubmixRoot();
	}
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
	if (State == EHarkenSessionState::Running || State == EHarkenSessionState::Suspended)
	{
		bHostSuspended = false;
		ApplySuspendReasons();
	}
}

void UHarkenSubsystem::OnApplicationBackground()
{
	bApplicationInBackground = true;
	ApplySuspendReasons();
}

void UHarkenSubsystem::OnApplicationForeground()
{
	bApplicationInBackground = false;
	ApplySuspendReasons();
}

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

void UHarkenSubsystem::ReapAutoFirings()
{
	if (!bCoreInitialized || Native == nullptr || (AutoReapFirings.IsEmpty() && AutoReapSeekTickets.IsEmpty()))
	{
		return;
	}

	FScopeLock Lock(&HarkenCoreLock());
	for (int32 Index = AutoReapSeekTickets.Num() - 1; Index >= 0; --Index)
	{
		const uint64 Ticket = AutoReapSeekTickets[Index];
		VnActionSeekInfoV1 Info{};
		Info.structSize = sizeof(Info);
		const VnResult Queried = Native->QueryActionSeek(Ticket, &Info);
		if (Queried != VN_OK || Info.state != VN_ACTION_SEEK_ACCEPTED)
		{
			if (Queried == VN_OK)
			{
				const VnResult Released = Native->ReleaseActionSeek(Ticket);
				if (Released == VN_IN_USE)
				{
					continue;
				}
			}
			AutoReapSeekTickets.RemoveAtSwap(Index, EAllowShrinking::No);
		}
	}
	for (int32 Index = AutoReapFirings.Num() - 1; Index >= 0; --Index)
	{
		const uint64 Handle = AutoReapFirings[Index];
		VnActionFiringInfo Info{};
		Info.structSize = sizeof(Info);
		const VnResult Queried = Native->QueryActionFiring(Handle, &Info);
		if (Queried != VN_OK || Info.state == VN_ACTION_FIRING_TERMINAL_RETAINED)
		{
			if (Queried == VN_OK)
			{
				const VnResult Released = Native->ReleaseActionFiring(Handle);
				if (Released == VN_IN_USE)
				{
					continue;
				}
			}
			AutoReapFirings.RemoveAtSwap(Index, EAllowShrinking::No);
		}
	}
}

bool UHarkenSubsystem::HasLiveFirings() const
{
	if (!bCoreInitialized || Native == nullptr)
	{
		return false;
	}
	if (AutoReapFirings.IsEmpty() && TrackedFirings.IsEmpty())
	{
		return false;
	}

	FScopeLock Lock(&HarkenCoreLock());
	for (const uint64 Handle : AutoReapFirings)
	{
		VnActionFiringInfo Info{};
		Info.structSize = sizeof(Info);
		if (Native->QueryActionFiring(Handle, &Info) == VN_OK &&
			Info.state != VN_ACTION_FIRING_TERMINAL_RETAINED)
		{
			return true;
		}
	}
	for (const TPair<uint64, FTrackedFiring>& Pair : TrackedFirings)
	{
		VnActionFiringInfo Info{};
		Info.structSize = sizeof(Info);
		if (Native->QueryActionFiring(Pair.Key, &Info) == VN_OK &&
			Info.state != VN_ACTION_FIRING_TERMINAL_RETAINED)
		{
			return true;
		}
	}
	return false;
}

void UHarkenSubsystem::CleanupStaleOwners()
{
	TArray<uint64> StaleTickets;
	for (const TPair<uint64, FTrackedSeekTicket>& Pair : TrackedSeekTickets)
	{
		if (Pair.Value.bHasExplicitOwner && Pair.Value.OwnerObject.IsStale())
		{
			StaleTickets.Add(Pair.Key);
		}
	}

	TArray<uint64> StaleFirings;
	for (const TPair<uint64, FTrackedFiring>& Pair : TrackedFirings)
	{
		if (Pair.Value.bHasExplicitOwner && Pair.Value.OwnerObject.IsStale())
		{
			StaleFirings.Add(Pair.Key);
		}
	}

	TArray<uint64> StaleEmitters;
	for (const TPair<uint64, FTrackedEmitter>& Pair : TrackedEmitters)
	{
		if (Pair.Value.bHasExplicitOwner && Pair.Value.OwnerObject.IsStale())
		{
			StaleEmitters.Add(Pair.Key);
		}
	}

	TArray<int64> StaleLeases;
	for (const TPair<int64, FTrackedPackLease>& Pair : TrackedLeases)
	{
		if (Pair.Value.bHasExplicitOwner && Pair.Value.OwnerObject.IsStale())
		{
			StaleLeases.Add(Pair.Key);
		}
	}

	if (bCoreInitialized && Native != nullptr &&
		(!StaleTickets.IsEmpty() || !StaleFirings.IsEmpty() || !StaleEmitters.IsEmpty()))
	{
		FScopeLock Lock(&HarkenCoreLock());
		for (const uint64 Ticket : StaleTickets)
		{
			if (Native->ReleaseActionSeek(Ticket) == VN_IN_USE)
			{
				AutoReapSeekTickets.AddUnique(Ticket);
			}
			TrackedSeekTickets.Remove(Ticket);
		}
		for (const uint64 Firing : StaleFirings)
		{
			Native->StopActionFiring(Firing, 0);
			const VnResult ReleaseResult = Native->ReleaseActionFiring(Firing);
			if (ReleaseResult == VN_IN_USE)
			{
				AutoReapFirings.AddUnique(Firing);
			}
			TrackedFirings.Remove(Firing);
		}
		for (const uint64 Emitter : StaleEmitters)
		{
			Native->StopEmitter(Emitter, 0);
			Native->DestroyEmitter(Emitter);
			TrackedEmitters.Remove(Emitter);
		}
	}
	else
	{
		for (const uint64 Ticket : StaleTickets) { TrackedSeekTickets.Remove(Ticket); }
		for (const uint64 Firing : StaleFirings) { TrackedFirings.Remove(Firing); }
		for (const uint64 Emitter : StaleEmitters) { TrackedEmitters.Remove(Emitter); }
	}

	for (const int64 LeaseId : StaleLeases)
	{
		TrackedLeases.Remove(LeaseId);
	}
	if (!StaleLeases.IsEmpty() && TrackedLeases.IsEmpty() && bContentManagedByLeases)
	{
		bPendingUnloadWhenIdle = true;
	}
}

void UHarkenSubsystem::CleanupWorldResources(UWorld* World)
{
	if (World == nullptr)
	{
		return;
	}

	TArray<uint64> WorldTickets;
	for (const TPair<uint64, FTrackedSeekTicket>& Pair : TrackedSeekTickets)
	{
		if (Pair.Value.OwnerWorld.Get() == World)
		{
			WorldTickets.Add(Pair.Key);
		}
	}

	TArray<uint64> WorldFirings;
	for (const TPair<uint64, FTrackedFiring>& Pair : TrackedFirings)
	{
		if (Pair.Value.OwnerWorld.Get() == World)
		{
			WorldFirings.Add(Pair.Key);
		}
	}

	TArray<uint64> WorldEmitters;
	for (const TPair<uint64, FTrackedEmitter>& Pair : TrackedEmitters)
	{
		if (Pair.Value.OwnerWorld.Get() == World)
		{
			WorldEmitters.Add(Pair.Key);
		}
	}

	TArray<int64> WorldLeases;
	for (const TPair<int64, FTrackedPackLease>& Pair : TrackedLeases)
	{
		if (Pair.Value.OwnerWorld.Get() == World)
		{
			WorldLeases.Add(Pair.Key);
		}
	}

	if (bCoreInitialized && Native != nullptr &&
		(!WorldTickets.IsEmpty() || !WorldFirings.IsEmpty() || !WorldEmitters.IsEmpty()))
	{
		FScopeLock Lock(&HarkenCoreLock());
		for (const uint64 Ticket : WorldTickets)
		{
			if (Native->ReleaseActionSeek(Ticket) == VN_IN_USE)
			{
				AutoReapSeekTickets.AddUnique(Ticket);
			}
			TrackedSeekTickets.Remove(Ticket);
		}
		for (const uint64 Firing : WorldFirings)
		{
			Native->StopActionFiring(Firing, 0);
			const VnResult ReleaseResult = Native->ReleaseActionFiring(Firing);
			if (ReleaseResult == VN_IN_USE)
			{
				AutoReapFirings.AddUnique(Firing);
			}
			TrackedFirings.Remove(Firing);
		}
		for (const uint64 Emitter : WorldEmitters)
		{
			Native->StopEmitter(Emitter, 0);
			Native->DestroyEmitter(Emitter);
			TrackedEmitters.Remove(Emitter);
		}
	}
	else
	{
		for (const uint64 Ticket : WorldTickets) { TrackedSeekTickets.Remove(Ticket); }
		for (const uint64 Firing : WorldFirings) { TrackedFirings.Remove(Firing); }
		for (const uint64 Emitter : WorldEmitters) { TrackedEmitters.Remove(Emitter); }
	}

	for (const int64 LeaseId : WorldLeases)
	{
		TrackedLeases.Remove(LeaseId);
	}
	if (!WorldLeases.IsEmpty() && TrackedLeases.IsEmpty() && bContentManagedByLeases)
	{
		bPendingUnloadWhenIdle = true;
		FString UnloadError;
		if (!HasLiveFirings())
		{
			UnloadCanonicalPackSetInternal(UnloadError);
		}
	}
}

void UHarkenSubsystem::OnWorldBeginTearDown(UWorld* World)
{
	CleanupWorldResources(World);
}

void UHarkenSubsystem::UpdateListenerFromAudioDevice(FAudioDevice* Device)
{
	if (!bCoreInitialized || Native == nullptr || Device == nullptr || State != EHarkenSessionState::Running)
	{
		return;
	}

	// Guard against empty ListenerProxies: GetListenerPosition asserts if ListenerIndex >= ListenerProxies.Num().
	FTransform ListenerTransform;
	if (!Device->GetListenerTransform(0, ListenerTransform))
	{
		return;
	}

	FVector OverridePos = FVector::ZeroVector;
	FVector BasePos = FVector::ZeroVector;
	Device->GetListenerPosition(0, OverridePos, true);
	Device->GetListenerPosition(0, BasePos, false);
	const bool bHasDistanceRefOverride = !OverridePos.Equals(BasePos, KINDA_SMALL_NUMBER);

	FString IgnoredError;
	SyncListenerTransform(ListenerTransform, bHasDistanceRefOverride, OverridePos, IgnoredError);
}

bool UHarkenSubsystem::SyncListenerTransform(const FTransform& ListenerTransform,
	bool bHasDistanceReferenceOverride, const FVector& DistanceReferenceLocation, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}

	FVector3f HkPos = FVector3f::ZeroVector;
	FVector3f HkForward = FVector3f(0.0f, 0.0f, -1.0f);
	FVector3f HkUp = FVector3f(0.0f, 1.0f, 0.0f);
	if (!HarkenSpatial::UnrealTransformToHarkenBasis(ListenerTransform, HkPos, HkForward, HkUp))
	{
		OutError = TEXT("Listener transform contains non-finite values.");
		return false;
	}

	FVector3f HkRefPos = FVector3f::ZeroVector;
	if (bHasDistanceReferenceOverride && !HarkenSpatial::UnrealPositionToHarken(DistanceReferenceLocation, HkRefPos))
	{
		OutError = TEXT("Listener distance reference location contains non-finite values.");
		return false;
	}

	FScopeLock Lock(&HarkenCoreLock());
	const VnResult ListenerResult = Native->SetListener(ToVnVec3(HkPos), ToVnVec3(HkForward), ToVnVec3(HkUp));
	if (ListenerResult != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetListener failed with %d."), static_cast<int32>(ListenerResult));
		return false;
	}

	if (bHasDistanceReferenceOverride)
	{
		if (ListenerDistanceRefEmitter == 0)
		{
			VnEmitterHandle RefHandle = 0;
			const VnResult Created = Native->CreateEmitter(&RefHandle);
			if (Created != VN_OK)
			{
				OutError = FString::Printf(TEXT("Vn_CreateEmitter for listener distance reference failed with %d."), static_cast<int32>(Created));
				return false;
			}
			ListenerDistanceRefEmitter = RefHandle;
		}
		const VnResult PosResult = Native->SetEmitterPosition(ListenerDistanceRefEmitter, ToVnVec3(HkRefPos));
		if (PosResult != VN_OK)
		{
			OutError = FString::Printf(TEXT("Vn_SetEmitterPosition for listener distance reference failed with %d."), static_cast<int32>(PosResult));
			return false;
		}
		const VnResult RefResult = Native->SetListenerDistanceReference(ListenerDistanceRefEmitter);
		if (RefResult != VN_OK)
		{
			OutError = FString::Printf(TEXT("Vn_SetListenerDistanceReference failed with %d."), static_cast<int32>(RefResult));
			return false;
		}
		bListenerDistanceRefActive = true;
	}
	else if (bListenerDistanceRefActive)
	{
		const VnResult ClearResult = Native->SetListenerDistanceReference(0);
		if (ClearResult != VN_OK)
		{
			OutError = FString::Printf(TEXT("Vn_SetListenerDistanceReference(0) failed with %d."), static_cast<int32>(ClearResult));
			return false;
		}
		bListenerDistanceRefActive = false;
	}
	return true;
}

void UHarkenSubsystem::RunMaintenancePass()
{
	if (!bCoreInitialized)
	{
		return;
	}
	ReapAutoFirings();
	CleanupStaleOwners();
	if (bPendingUnloadWhenIdle && TrackedLeases.IsEmpty() && !HasLiveFirings())
	{
		FString UnloadError;
		if (!UnloadCanonicalPackSetInternal(UnloadError))
		{
			UE_LOG(LogHarken, Warning, TEXT("Deferred content unload failed: %s"), *UnloadError);
		}
	}
#if WITH_EDITOR
	if (bPendingDeferredHotReload &&
		PendingDeferredHotReloadGeneration == Generation &&
		ContentState == EHarkenContentState::Ready &&
		TrackedLeases.IsEmpty() &&
		!HasLiveFirings())
	{
		const FString DeferredDir = PendingDeferredHotReloadDirectory;
		bPendingDeferredHotReload = false;
		PendingDeferredHotReloadGeneration = 0;
		PendingDeferredHotReloadDirectory.Reset();
		if (DeferredDir.Equals(ContentVirtualDirectory, ESearchCase::IgnoreCase))
		{
			FString DeferredError;
			bool bStillDeferred = false;
			if (!HotReloadActivePackDirectory(DeferredError, &bStillDeferred))
			{
				UE_LOG(LogHarken, Warning, TEXT("Deferred Harken hot-reload failed: %s"), *DeferredError);
			}
		}
	}
#endif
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
		else if (bNullAudioActive)
		{
			if (State == EHarkenSessionState::Running)
			{
				RunMaintenancePass();
			}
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
			else
			{
				UpdateUeNullDeviceState(Device.GetAudioDevice());
				if (State == EHarkenSessionState::Running)
				{
					RunMaintenancePass();
					UpdateListenerFromAudioDevice(Device.GetAudioDevice());
				}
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
	InvalidateActivation();
	RunMaintenancePass();

	if (ActiveInitHandle != 0 && (!TrackedLeases.IsEmpty() || HasLiveFirings()))
	{
		OutError = FString::Printf(
			TEXT("Cannot replace active Harken content while %d lease(s) or live firings are still active."),
			TrackedLeases.Num());
		return false;
	}

	FHarkenInspectedDirectory Inspected;
	if (!HarkenPackInspection::InspectDirectory(Directory, Inspected, OutError))
	{
		ContentState = EHarkenContentState::Failed;
		return false;
	}
	return ActivateInspectedDirectory(Inspected, OutError);
}

bool UHarkenSubsystem::ActivatePackDirectoryAsync(const FString& Directory, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (ContentState == EHarkenContentState::Loading)
	{
		OutError = TEXT("Content is already loading for this session.");
		return false;
	}
	RunMaintenancePass();
	if (ActiveInitHandle != 0 && (!TrackedLeases.IsEmpty() || HasLiveFirings()))
	{
		OutError = FString::Printf(
			TEXT("Cannot replace active Harken content while %d lease(s) or live firings are still active."),
			TrackedLeases.Num());
		return false;
	}

	InvalidateActivation();
	const uint32 Token = ActivationToken;
	const int32 RequestGeneration = Generation;
	TSharedPtr<std::atomic<bool>, ESPMode::ThreadSafe> Abandoned = MakeShared<std::atomic<bool>, ESPMode::ThreadSafe>(false);
	ActivationAbandoned = Abandoned;
	ContentState = EHarkenContentState::Loading;
	RefreshOutputGate();

	TWeakObjectPtr<UHarkenSubsystem> WeakThis(this);
	AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask, [WeakThis, Directory, Token, RequestGeneration, Abandoned]()
	{
		FHarkenInspectedDirectory Inspected;
		FString PrepareError;
		const bool bPrepared = HarkenPackInspection::InspectDirectory(Directory, Inspected, PrepareError, Abandoned.Get());
		AsyncTask(ENamedThreads::GameThread, [WeakThis, bPrepared, Inspected = MoveTemp(Inspected), PrepareError = MoveTemp(PrepareError), Token, RequestGeneration]() mutable
		{
			UHarkenSubsystem* Subsystem = WeakThis.Get();
			if (Subsystem == nullptr || Subsystem->Generation != RequestGeneration || Subsystem->ActivationToken != Token)
			{
				return;
			}
			Subsystem->FinishAsyncActivation(bPrepared, MoveTemp(Inspected), MoveTemp(PrepareError));
		});
	});
	return true;
}

bool UHarkenSubsystem::ActivatePublication(const FString& RootDirectory, const FString& PlatformOverride,
	const FString& Language, FString& OutError)
{
	FString Directory;
	if (!ResolvePublicationDirectory(RootDirectory, PlatformOverride, Language, Directory, OutError))
	{
		return false;
	}
	return ActivatePackDirectory(Directory, OutError);
}

bool UHarkenSubsystem::ActivatePublicationAsync(const FString& RootDirectory, const FString& PlatformOverride,
	const FString& Language, FString& OutError)
{
	FString Directory;
	if (!ResolvePublicationDirectory(RootDirectory, PlatformOverride, Language, Directory, OutError))
	{
		return false;
	}
	return ActivatePackDirectoryAsync(Directory, OutError);
}

void UHarkenSubsystem::FinishAsyncActivation(bool bPrepared, FHarkenInspectedDirectory Inspected, FString PrepareError)
{
	ActivationAbandoned.Reset();
	if ((State != EHarkenSessionState::Running && State != EHarkenSessionState::Suspended) ||
		ContentState != EHarkenContentState::Loading)
	{
		return;
	}
	FString Error = PrepareError;
	bool bSucceeded = false;
	if (bPrepared)
	{
		if (ActiveInitHandle != 0 && (!TrackedLeases.IsEmpty() || HasLiveFirings()))
		{
			Error = FString::Printf(
				TEXT("Cannot replace active Harken content while %d lease(s) or live firings are still active."),
				TrackedLeases.Num());
			ContentState = EHarkenContentState::Ready;
			RefreshOutputGate();
		}
		else
		{
			bSucceeded = ActivateInspectedDirectory(Inspected, Error);
		}
	}
	else
	{
		ContentState = EHarkenContentState::Failed;
	}
	if (bSucceeded)
	{
		UE_LOG(LogHarken, Log, TEXT("Activated packs from %s."), *Inspected.RequestedDirectory);
	}
	else
	{
		LastError = Error;
		UE_LOG(LogHarken, Error, TEXT("ActivatePackDirectoryAsync failed: %s"), *Error);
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
#if WITH_EDITOR
	InvalidateHotReload();
#endif
}

void UHarkenSubsystem::CancelContentActivation()
{
	InvalidateActivation();
	if (ContentState == EHarkenContentState::Loading)
	{
		ContentState = ActiveInitHandle != 0 ? EHarkenContentState::Ready : EHarkenContentState::None;
		RefreshOutputGate();
		OnContentActivated.Broadcast(false, TEXT("Content activation was cancelled."));
	}
}

bool UHarkenSubsystem::UnloadCanonicalPackSetInternal(FString& OutError)
{
	OutError.Reset();
	if (ActiveInitHandle == 0)
	{
		ContentState = EHarkenContentState::None;
		ResetActiveContentMetadata();
		RefreshOutputGate();
		return true;
	}
	if (!bCoreInitialized || Native == nullptr)
	{
		ContentState = EHarkenContentState::None;
		ResetActiveContentMetadata();
		return true;
	}

	VnCanonicalPackSetUnloadDescV1 Unload{};
	Unload.structSize = sizeof(Unload);
	Unload.flags = 0;
	Unload.expectedInitHandle = ActiveInitHandle;
	Unload.baseSetRevision = ActiveSetRevision;
	Unload.unloadRevision = ActiveSetRevision + 1;

	VnResult Result = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Result = Native->UnloadCanonicalPackSet(&Unload);
	}
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_UnloadCanonicalPackSetV1 failed with %d."), static_cast<int32>(Result));
		return false;
	}

	ContentState = EHarkenContentState::None;
	ResetActiveContentMetadata();
	RefreshOutputGate();
	return true;
}

bool UHarkenSubsystem::ActivateInspectedDirectory(const FHarkenInspectedDirectory& Inspected, FString& OutError)
{
	if (ActiveInitHandle != 0 && ActiveInitPackStableId != Inspected.InitPackStableId)
	{
		if (!UnloadCanonicalPackSetInternal(OutError))
		{
			ContentState = EHarkenContentState::Failed;
			return false;
		}
	}

	TArray<VnCanonicalPackSetMemberV2> Members;
	TArray<VnCanonicalPackSetMemberResultV1> Results;
	FString Identity;
	for (const FHarkenInspectedPack& Pack : Inspected.Packs)
	{
		Identity += FString::Printf(TEXT("%s%016llx:%s"), Identity.IsEmpty() ? TEXT("") : TEXT(","),
			static_cast<unsigned long long>(Pack.PackStableId), *Pack.Digest);
	}

	TArray<TUniquePtr<FHarkenUfsByteSource>> OwnedSources;
	TArray<VnByteSourceDescV1> SourceDescs;
	OwnedSources.Reserve(Inspected.Packs.Num());
	SourceDescs.Reserve(Inspected.Packs.Num());

	for (const FHarkenInspectedPack& Pack : Inspected.Packs)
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
		Member.source.packStableId = Pack.PackStableId;
		Member.source.expectedHandle = ActiveInitHandle != 0 ? ActiveMemberHandles.FindRef(Pack.PackStableId) : 0;
		Member.source.packKind = Pack.bInit ? VN_CANONICAL_PACK_SET_MEMBER_INIT : VN_CANONICAL_PACK_SET_MEMBER_CONTENT;
		Member.source.providerUserData = &SourceDescs.Last();
		Members.Add(Member);

		VnCanonicalPackSetMemberResultV1 Result{};
		Result.structSize = sizeof(Result);
		Results.Add(Result);
	}

	VnCanonicalPackSetActivationDescV2 Activation{};
	Activation.structSize = sizeof(Activation);
	Activation.expectedCurrentInitHandle = ActiveInitHandle;
	Activation.baseSetRevision = ActiveSetRevision;
	Activation.setRevision = ActiveInitHandle == 0 ? 1 : (ActiveSetRevision + 1);
	Activation.memberCount = static_cast<uint32>(Members.Num());
	Activation.memberStructSize = sizeof(VnCanonicalPackSetMemberV2);
	Activation.members = Members.GetData();
	Activation.outputMemberCapacity = static_cast<uint32>(Results.Num());
	Activation.outputMemberStructSize = sizeof(VnCanonicalPackSetMemberResultV1);
	Activation.outputMembers = Results.GetData();
	VnCanonicalPackSetActivationReportV1 Report{};
	Report.structSize = sizeof(Report);

	VnResult Activated = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Activated = Native->ActivateCanonicalPackSet(&Activation, &Report);
	}
	if (Activated != VN_OK)
	{
		OutError = FString::Printf(TEXT("Activating %d packs from %s failed: %s."),
			Members.Num(), *Inspected.RequestedDirectory, *DescribePackError(Native, Activated));
		ContentState = EHarkenContentState::Failed;
		return false;
	}

	// Ownership transferred to Core on VN_OK; Core invokes ReleaseCallback after all readers drain.
	for (TUniquePtr<FHarkenUfsByteSource>& Source : OwnedSources)
	{
		(void)Source.Release();
	}

	LastError.Reset();
	ContentDirectory = Inspected.RequestedDirectory;
	ContentVirtualDirectory = Inspected.VirtualDirectory;
	ContentIdentity = Identity;
	ActiveProjectId = Inspected.ProjectId;
	ActiveInitHandle = Report.initHandle;
	ActiveInitPackStableId = Inspected.InitPackStableId;
	ActiveSetRevision = Report.resultSetRevision;
	ActiveMemberHandles.Empty();
	for (const VnCanonicalPackSetMemberResultV1& MemberResult : Results)
	{
		ActiveMemberHandles.Add(MemberResult.packStableId, MemberResult.handle);
	}
	ActivePackContentHashes.Empty();
	ActiveActionIds.Empty();
	ActiveVariableIds.Empty();
	for (const FHarkenInspectedPack& Pack : Inspected.Packs)
	{
		ActivePackContentHashes.Add(Pack.PackStableId, Pack.ContentHash);
		if (!Pack.bInit && Pack.RootActionId.IsValid())
		{
			ActiveActionIds.Add(Pack.RootActionId);
		}
	}
	for (const FHarkenInspectedVariable& Variable : Inspected.Variables)
	{
		if (Variable.VariableId.IsValid())
		{
			ActiveVariableIds.Add(Variable.VariableId);
		}
	}
	bPendingUnloadWhenIdle = false;
	ContentState = EHarkenContentState::Ready;
#if WITH_EDITOR
	UpdateInspectionCache(Inspected);
#endif
	RefreshOutputGate();
	return true;
}

#if WITH_EDITOR
void UHarkenSubsystem::InvalidateHotReload()
{
	++HotReloadToken;
	if (HotReloadAbandoned.IsValid())
	{
		HotReloadAbandoned->store(true);
		HotReloadAbandoned.Reset();
	}
}

void UHarkenSubsystem::UpdateInspectionCache(const FHarkenInspectedDirectory& Inspected)
{
	TUniquePtr<FHarkenPackReuseCache> Cache = MakeUnique<FHarkenPackReuseCache>();
	Cache->ProjectId = Inspected.ProjectId;
	Cache->InitPackStableId = Inspected.InitPackStableId;
	Cache->InitContentHash = Inspected.InitContentHash;
	Cache->Variables = Inspected.Variables;
	for (const FHarkenInspectedPack& Pack : Inspected.Packs)
	{
		FHarkenInspectedPack Copy = Pack;
		Copy.bUnchangedFromCache = false;
		Cache->PacksByLowerFileName.Add(Copy.PackFileName.ToLower(), MoveTemp(Copy));
	}
	ActiveInspectionCache = MoveTemp(Cache);
}

FString UHarkenSubsystem::GetActiveContentVirtualDirectory() const
{
	if ((State == EHarkenSessionState::Running || State == EHarkenSessionState::Suspended) &&
		ContentState == EHarkenContentState::Ready &&
		ActiveInitHandle != 0)
	{
		return ContentVirtualDirectory;
	}
	return FString();
}

bool UHarkenSubsystem::HotReloadActivePackDirectory(FString& OutError, bool* OutDeferred)
{
	OutError.Reset();
	if (OutDeferred != nullptr)
	{
		*OutDeferred = false;
	}
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (ContentState != EHarkenContentState::Ready || ActiveInitHandle == 0 || ContentVirtualDirectory.IsEmpty())
	{
		OutError = TEXT("No active Harken pack set is loaded to hot-reload.");
		return false;
	}

	InvalidateHotReload();
	RunMaintenancePass();
	if (ContentState != EHarkenContentState::Ready || ActiveInitHandle == 0 || ContentVirtualDirectory.IsEmpty())
	{
		OutError = TEXT("No active Harken pack set is loaded to hot-reload.");
		return false;
	}

	FHarkenInspectedDirectory Inspected;
	if (!HarkenPackInspection::InspectDirectory(
			ContentDirectory, Inspected, OutError, nullptr, ActiveInspectionCache.Get()))
	{
		LastHotReloadError = OutError;
		LastError = OutError;
		UE_LOG(LogHarken, Error, TEXT("Harken hot-reload inspection failed (previous pack set rev %lld retained): %s"),
			static_cast<long long>(ActiveSetRevision), *OutError);
		ContentHotReloadedDelegate.Broadcast(false, false, OutError);
		return false;
	}

	bool bDeferred = false;
	const bool bSucceeded = ApplyHotReloadInspectedDirectory(Inspected, bDeferred, OutError);
	if (OutDeferred != nullptr)
	{
		*OutDeferred = bDeferred;
	}
	ContentHotReloadedDelegate.Broadcast(bSucceeded, bDeferred, bSucceeded ? FString() : OutError);
	return bSucceeded;
}

bool UHarkenSubsystem::HotReloadActivePackDirectoryAsync(FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (ContentState != EHarkenContentState::Ready || ActiveInitHandle == 0 || ContentDirectory.IsEmpty())
	{
		OutError = TEXT("No active Harken pack set is loaded to hot-reload.");
		return false;
	}

	InvalidateHotReload();
	const uint32 Token = HotReloadToken;
	const int32 RequestGeneration = Generation;
	const FString TargetRequestDirectory = ContentDirectory;
	TSharedPtr<std::atomic<bool>, ESPMode::ThreadSafe> Abandoned = MakeShared<std::atomic<bool>, ESPMode::ThreadSafe>(false);
	HotReloadAbandoned = Abandoned;

	TSharedPtr<FHarkenPackReuseCache, ESPMode::ThreadSafe> CacheCopy;
	if (ActiveInspectionCache.IsValid())
	{
		CacheCopy = MakeShared<FHarkenPackReuseCache, ESPMode::ThreadSafe>(*ActiveInspectionCache);
	}

	TWeakObjectPtr<UHarkenSubsystem> WeakThis(this);
	AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask,
		[WeakThis, TargetRequestDirectory, Token, RequestGeneration, Abandoned, CacheCopy]()
		{
			FHarkenInspectedDirectory Inspected;
			FString PrepareError;
			const bool bPrepared = HarkenPackInspection::InspectDirectory(
				TargetRequestDirectory, Inspected, PrepareError, Abandoned.Get(), CacheCopy.Get());
			AsyncTask(ENamedThreads::GameThread,
				[WeakThis, bPrepared, Inspected = MoveTemp(Inspected), PrepareError = MoveTemp(PrepareError), Token, RequestGeneration]() mutable
				{
					UHarkenSubsystem* Subsystem = WeakThis.Get();
					if (Subsystem == nullptr || Subsystem->Generation != RequestGeneration || Subsystem->HotReloadToken != Token)
					{
						return;
					}
					Subsystem->FinishAsyncHotReload(bPrepared, MoveTemp(Inspected), MoveTemp(PrepareError));
				});
		});
	return true;
}

void UHarkenSubsystem::FinishAsyncHotReload(bool bPrepared, FHarkenInspectedDirectory Inspected, FString PrepareError)
{
	HotReloadAbandoned.Reset();
	if ((State != EHarkenSessionState::Running && State != EHarkenSessionState::Suspended) ||
		ContentState != EHarkenContentState::Ready || ActiveInitHandle == 0)
	{
		return;
	}

	if (!bPrepared)
	{
		LastHotReloadError = PrepareError;
		LastError = PrepareError;
		UE_LOG(LogHarken, Error, TEXT("Harken async hot-reload failed (previous pack set rev %lld retained): %s"),
			static_cast<long long>(ActiveSetRevision), *PrepareError);
		ContentHotReloadedDelegate.Broadcast(false, false, PrepareError);
		return;
	}

	bool bDeferred = false;
	FString ApplyError;
	const bool bSucceeded = ApplyHotReloadInspectedDirectory(Inspected, bDeferred, ApplyError);
	ContentHotReloadedDelegate.Broadcast(bSucceeded, bDeferred, bSucceeded ? FString() : ApplyError);
}

bool UHarkenSubsystem::ApplyHotReloadInspectedDirectory(const FHarkenInspectedDirectory& Inspected,
	bool& OutDeferred, FString& OutError)
{
	OutDeferred = false;
	OutError.Reset();

	if ((State != EHarkenSessionState::Running && State != EHarkenSessionState::Suspended) ||
		ContentState != EHarkenContentState::Ready || ActiveInitHandle == 0 || Native == nullptr)
	{
		OutError = TEXT("No active Harken pack set is loaded to hot-reload.");
		return false;
	}

	if (!Inspected.VirtualDirectory.Equals(ContentVirtualDirectory, ESearchCase::IgnoreCase))
	{
		OutError = FString::Printf(
			TEXT("Hot-reload directory '%s' does not match active content directory '%s'."),
			*Inspected.VirtualDirectory, *ContentVirtualDirectory);
		LastHotReloadError = OutError;
		LastError = OutError;
		return false;
	}

	FString Identity;
	for (const FHarkenInspectedPack& Pack : Inspected.Packs)
	{
		Identity += FString::Printf(TEXT("%s%016llx:%s"), Identity.IsEmpty() ? TEXT("") : TEXT(","),
			static_cast<unsigned long long>(Pack.PackStableId), *Pack.Digest);
	}

	if (Identity.Equals(ContentIdentity, ESearchCase::CaseSensitive))
	{
		if (!LastHotReloadError.IsEmpty() && LastError == LastHotReloadError)
		{
			LastError.Reset();
		}
		LastHotReloadError.Reset();
		return true;
	}

	ReapAutoFirings();
	CleanupStaleOwners();
	const bool bHasActiveUsers = (!TrackedLeases.IsEmpty() || HasLiveFirings());

	// Check whether any active pack is being removed or InitPackStableId changed.
	const bool bInitIdentityChanged = (ActiveInitPackStableId != Inspected.InitPackStableId);
	bool bRemovesActivePack = false;
	if (!bInitIdentityChanged)
	{
		TSet<uint64> IncomingStableIds;
		for (const FHarkenInspectedPack& Pack : Inspected.Packs)
		{
			IncomingStableIds.Add(Pack.PackStableId);
		}
		for (const TPair<uint64, uint64>& ActiveMember : ActiveMemberHandles)
		{
			if (!IncomingStableIds.Contains(ActiveMember.Key))
			{
				bRemovesActivePack = true;
				break;
			}
		}
	}

	if ((bInitIdentityChanged || bRemovesActivePack) && bHasActiveUsers)
	{
		bPendingDeferredHotReload = true;
		PendingDeferredHotReloadGeneration = Generation;
		PendingDeferredHotReloadDirectory = ContentVirtualDirectory;
		OutDeferred = true;
		if (!LastHotReloadError.IsEmpty() && LastError == LastHotReloadError)
		{
			LastError.Reset();
		}
		LastHotReloadError.Reset();
		UE_LOG(LogHarken, Log,
			TEXT("Deferred Harken hot-reload (%s) until %d lease(s) and live firings finish; keeping revision %lld active."),
			bInitIdentityChanged ? TEXT("Init identity changed") : TEXT("pack removed"),
			TrackedLeases.Num(),
			static_cast<long long>(ActiveSetRevision));
		return true;
	}

	if (bInitIdentityChanged)
	{
		// Safe because bHasActiveUsers is false; unload old Init then activate new set.
		if (!UnloadCanonicalPackSetInternal(OutError))
		{
			LastHotReloadError = OutError;
			LastError = OutError;
			UE_LOG(LogHarken, Error, TEXT("Harken hot-reload unload failed (previous pack set retained): %s"), *OutError);
			return false;
		}
		const uint64 PriorRevision = ActiveSetRevision;
		if (!ActivateInspectedDirectory(Inspected, OutError))
		{
			LastHotReloadError = OutError;
			LastError = OutError;
			return false;
		}
		++HotReloadCount;
		LastHotReloadError.Reset();
		UE_LOG(LogHarken, Log, TEXT("Hot-reloaded packs (new Init) from %s (revision %lld -> %lld)."),
			*ContentDirectory, static_cast<long long>(PriorRevision), static_cast<long long>(ActiveSetRevision));
		return true;
	}

	// Same InitPackStableId: replace changed/added members atomically via Vn_ActivateCanonicalPackSetV2
	// using VN_PACK_MEMBER_KEEP for unchanged packs. Core retains resource tokens for any live voices
	// until they drain, and if activation fails the existing active pack set remains completely intact.
	TArray<VnCanonicalPackSetMemberV2> Members;
	TArray<VnCanonicalPackSetMemberResultV1> Results;
	TArray<TUniquePtr<FHarkenUfsByteSource>> OwnedSources;
	TArray<VnByteSourceDescV1> SourceDescs;
	Members.Reserve(Inspected.Packs.Num());
	Results.Reserve(Inspected.Packs.Num());
	OwnedSources.Reserve(Inspected.Packs.Num());
	SourceDescs.Reserve(Inspected.Packs.Num());

	int32 KeptCount = 0;
	int32 ReplacedCount = 0;
	for (const FHarkenInspectedPack& Pack : Inspected.Packs)
	{
		const uint64 ExpectedHandle = ActiveMemberHandles.FindRef(Pack.PackStableId);
		VnCanonicalPackSetMemberV2 Member{};
		Member.structSize = sizeof(Member);
		Member.source.structSize = sizeof(Member.source);
		Member.source.packStableId = Pack.PackStableId;
		Member.source.expectedHandle = ExpectedHandle;
		Member.source.packKind = Pack.bInit ? VN_CANONICAL_PACK_SET_MEMBER_INIT : VN_CANONICAL_PACK_SET_MEMBER_CONTENT;

		if (Pack.bUnchangedFromCache && ExpectedHandle != 0)
		{
			Member.operation = VN_PACK_MEMBER_KEEP;
			Member.source.flags = 0;
			Member.source.providerUserData = nullptr;
			++KeptCount;
		}
		else
		{
			TUniquePtr<FHarkenUfsByteSource> Source = FHarkenUfsByteSource::Open(Pack.VirtualPath, OutError);
			if (!Source.IsValid())
			{
				LastHotReloadError = OutError;
				LastError = OutError;
				UE_LOG(LogHarken, Error, TEXT("Harken hot-reload failed to open %s (previous pack set rev %lld retained): %s"),
					*Pack.VirtualPath, static_cast<long long>(ActiveSetRevision), *OutError);
				return false;
			}
			if (Source->GetByteLength() != Pack.InspectedByteCount)
			{
				OutError = FString::Printf(TEXT("Pack file %s changed size between inspection (%llu) and hot-reload (%llu)."),
					*Pack.VirtualPath,
					static_cast<unsigned long long>(Pack.InspectedByteCount),
					static_cast<unsigned long long>(Source->GetByteLength()));
				LastHotReloadError = OutError;
				LastError = OutError;
				UE_LOG(LogHarken, Error, TEXT("Harken hot-reload aborted (previous pack set rev %lld retained): %s"),
					static_cast<long long>(ActiveSetRevision), *OutError);
				return false;
			}
			SourceDescs.Add(Source->MakeDesc());
			OwnedSources.Add(MoveTemp(Source));
			Member.operation = VN_PACK_MEMBER_CONTENT;
			Member.source.flags = VN_CANONICAL_PACK_SET_MEMBER_BYTE_SOURCE;
			Member.source.providerUserData = &SourceDescs.Last();
			++ReplacedCount;
		}

		Members.Add(Member);
		VnCanonicalPackSetMemberResultV1 Result{};
		Result.structSize = sizeof(Result);
		Results.Add(Result);
	}

	VnCanonicalPackSetActivationDescV2 Activation{};
	Activation.structSize = sizeof(Activation);
	Activation.expectedCurrentInitHandle = ActiveInitHandle;
	Activation.baseSetRevision = ActiveSetRevision;
	Activation.setRevision = ActiveSetRevision + 1;
	Activation.memberCount = static_cast<uint32>(Members.Num());
	Activation.memberStructSize = sizeof(VnCanonicalPackSetMemberV2);
	Activation.members = Members.GetData();
	Activation.outputMemberCapacity = static_cast<uint32>(Results.Num());
	Activation.outputMemberStructSize = sizeof(VnCanonicalPackSetMemberResultV1);
	Activation.outputMembers = Results.GetData();

	VnCanonicalPackSetActivationReportV1 Report{};
	Report.structSize = sizeof(Report);

	VnResult Activated = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Activated = Native->ActivateCanonicalPackSet(&Activation, &Report);
	}
	if (Activated != VN_OK)
	{
		OutError = FString::Printf(TEXT("Hot-reloading %d packs from %s failed: %s."),
			Members.Num(), *ContentDirectory, *DescribePackError(Native, Activated));
		LastHotReloadError = OutError;
		LastError = OutError;
		UE_LOG(LogHarken, Error, TEXT("Harken hot-reload failed (previous pack set rev %lld retained): %s"),
			static_cast<long long>(ActiveSetRevision), *OutError);
		return false;
	}

	// Ownership transferred to Core on VN_OK; Core retains old pack resources until in-flight voices drain.
	for (TUniquePtr<FHarkenUfsByteSource>& Source : OwnedSources)
	{
		(void)Source.Release();
	}

	const uint64 PriorRevision = ActiveSetRevision;
	LastError.Reset();
	LastHotReloadError.Reset();
	bPendingDeferredHotReload = false;
	PendingDeferredHotReloadGeneration = 0;
	PendingDeferredHotReloadDirectory.Reset();
	ContentIdentity = Identity;
	ActiveProjectId = Inspected.ProjectId;
	ActiveInitHandle = Report.initHandle;
	ActiveInitPackStableId = Inspected.InitPackStableId;
	ActiveSetRevision = Report.resultSetRevision;
	ActiveMemberHandles.Empty();
	for (const VnCanonicalPackSetMemberResultV1& MemberResult : Results)
	{
		ActiveMemberHandles.Add(MemberResult.packStableId, MemberResult.handle);
	}
	ActivePackContentHashes.Empty();
	ActiveActionIds.Empty();
	ActiveVariableIds.Empty();
	for (const FHarkenInspectedPack& Pack : Inspected.Packs)
	{
		ActivePackContentHashes.Add(Pack.PackStableId, Pack.ContentHash);
		if (!Pack.bInit && Pack.RootActionId.IsValid())
		{
			ActiveActionIds.Add(Pack.RootActionId);
		}
	}
	for (const FHarkenInspectedVariable& Variable : Inspected.Variables)
	{
		if (Variable.VariableId.IsValid())
		{
			ActiveVariableIds.Add(Variable.VariableId);
		}
	}
	++HotReloadCount;
	UpdateInspectionCache(Inspected);
	RefreshOutputGate();
	UE_LOG(LogHarken, Log,
		TEXT("Hot-reloaded packs from %s (revision %lld -> %lld, %d kept, %d replaced/added)."),
		*ContentDirectory,
		static_cast<long long>(PriorRevision),
		static_cast<long long>(ActiveSetRevision),
		KeptCount,
		ReplacedCount);
	return true;
}
#endif // WITH_EDITOR

bool UHarkenSubsystem::AcquirePackDirectoryLease(const UObject* OwnerContext, const FString& Directory,
	FHarkenPackLeaseHandle& OutLease, FString& OutError)
{
	OutLease.Reset();
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	RunMaintenancePass();

	FString TargetVirtualDirectory;
	bool bIsContentRelative = false;
	if (!HarkenFileSource::ResolveContentPath(Directory, TargetVirtualDirectory, bIsContentRelative, OutError))
	{
		return false;
	}

	const bool bAlreadyActiveSameDir = (ContentState == EHarkenContentState::Ready &&
		ContentVirtualDirectory.Equals(TargetVirtualDirectory, ESearchCase::IgnoreCase));
	if (!bAlreadyActiveSameDir)
	{
		if (!ActivatePackDirectory(Directory, OutError))
		{
			return false;
		}
	}

	const int64 LeaseId = NextLeaseId++;
	FTrackedPackLease Lease;
	Lease.LeaseId = LeaseId;
	Lease.VirtualDirectory = ContentVirtualDirectory;
	Lease.OwnerObject = OwnerContext;
	Lease.OwnerWorld = ResolveOwnerWorld(OwnerContext);
	Lease.bHasExplicitOwner = (OwnerContext != nullptr);
	TrackedLeases.Add(LeaseId, MoveTemp(Lease));
	bContentManagedByLeases = true;
	bPendingUnloadWhenIdle = false;

	OutLease.Value = LeaseId;
	OutLease.SessionGeneration = Generation;
	return true;
}

bool UHarkenSubsystem::ValidatePackAssetMetadata(const UHarkenPack* Pack, FString& OutError) const
{
	OutError.Reset();
	if (Pack == nullptr)
	{
		OutError = TEXT("Harken pack reference is null.");
		return false;
	}
	if (Pack->bStale)
	{
		OutError = FString::Printf(TEXT("Harken pack '%s' is marked stale (removed from publication)."), *Pack->GetPathName());
		return false;
	}
	if (!Pack->ProjectId.IsValid())
	{
		OutError = FString::Printf(TEXT("Harken pack '%s' has no valid ProjectId."), *Pack->GetPathName());
		return false;
	}
	uint64 PackStableId = 0;
	if (!Pack->TryGetPackStableId(PackStableId))
	{
		OutError = FString::Printf(TEXT("Harken pack '%s' has no valid PackStableId."), *Pack->GetPathName());
		return false;
	}
	if (Pack->PublicationDirectory.TrimStartAndEnd().IsEmpty())
	{
		OutError = FString::Printf(TEXT("Harken pack '%s' has no PublicationDirectory."), *Pack->GetPathName());
		return false;
	}
	if (Native != nullptr && Pack->PackMetadataVersion > 0)
	{
		const uint32 Version = static_cast<uint32>(Pack->PackMetadataVersion);
		if (Version < Native->PackFormatOldest || Version > Native->PackFormatNewest)
		{
			OutError = FString::Printf(
				TEXT("Harken pack '%s' uses incompatible packMetadataVersion %u; runtime supports %u..%u."),
				*Pack->GetPathName(), Version, Native->PackFormatOldest, Native->PackFormatNewest);
			return false;
		}
	}
	for (const TSoftObjectPtr<UHarkenPack>& DepPtr : Pack->Dependencies)
	{
		if (DepPtr.IsNull())
		{
			continue;
		}
		const UHarkenPack* Dep = DepPtr.LoadSynchronous();
		if (Dep == nullptr)
		{
			OutError = FString::Printf(TEXT("Harken pack '%s' references missing dependency '%s'."),
				*Pack->GetPathName(), *DepPtr.ToString());
			return false;
		}
		if (Dep->bStale)
		{
			OutError = FString::Printf(TEXT("Harken pack '%s' depends on stale pack '%s'."),
				*Pack->GetPathName(), *Dep->GetPathName());
			return false;
		}
		if (Dep->ProjectId != Pack->ProjectId)
		{
			OutError = FString::Printf(TEXT("Harken pack '%s' depends on pack '%s' from a different project."),
				*Pack->GetPathName(), *Dep->GetPathName());
			return false;
		}
	}
	return true;
}

bool UHarkenSubsystem::AcquirePackAssetLease(const UObject* OwnerContext, const UHarkenPack* Pack,
	FHarkenPackLeaseHandle& OutLease, FString& OutError)
{
	OutLease.Reset();
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (!ValidatePackAssetMetadata(Pack, OutError))
	{
		return false;
	}
	FString LeaseDirectory = Pack->PublicationDirectory;
	TryRemapPublicationDirectoryForCurrentPlatform(Pack, LeaseDirectory);
	if (!AcquirePackDirectoryLease(OwnerContext, LeaseDirectory, OutLease, OutError))
	{
		return false;
	}
	if (!ValidatePackAsset(Pack, OutError))
	{
		FString ReleaseErr;
		ReleasePackLease(OutLease, ReleaseErr);
		OutLease.Reset();
		return false;
	}
	return true;
}

bool UHarkenSubsystem::AcquireActionPackLease(const UObject* OwnerContext, const UHarkenAction* Action,
	FHarkenPackLeaseHandle& OutLease, FString& OutError)
{
	OutLease.Reset();
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (Action == nullptr)
	{
		OutError = TEXT("Harken Action reference is null.");
		return false;
	}
	if (Action->bStale)
	{
		OutError = FString::Printf(TEXT("Harken Action '%s' is marked stale (removed from publication)."), *Action->GetPathName());
		return false;
	}

	const UHarkenPack* OwningPack = Action->OwningPack.IsNull() ? nullptr : Action->OwningPack.LoadSynchronous();
	if (!Action->OwningPack.IsNull() && OwningPack == nullptr)
	{
		OutError = FString::Printf(TEXT("Harken Action '%s' references missing owning pack '%s'."),
			*Action->GetPathName(), *Action->OwningPack.ToString());
		return false;
	}

	if (OwningPack != nullptr)
	{
		if (!AcquirePackAssetLease(OwnerContext, OwningPack, OutLease, OutError))
		{
			return false;
		}
	}
	else
	{
		if (Action->PublicationDirectory.TrimStartAndEnd().IsEmpty())
		{
			OutError = FString::Printf(TEXT("Harken Action '%s' has neither OwningPack nor PublicationDirectory."), *Action->GetPathName());
			return false;
		}
		if (!AcquirePackDirectoryLease(OwnerContext, Action->PublicationDirectory, OutLease, OutError))
		{
			return false;
		}
	}

	if (!ValidateActionAsset(Action, OutError))
	{
		FString ReleaseErr;
		ReleasePackLease(OutLease, ReleaseErr);
		OutLease.Reset();
		return false;
	}
	return true;
}

bool UHarkenSubsystem::ReleasePackLease(const FHarkenPackLeaseHandle& Lease, FString& OutError)
{
	OutError.Reset();
	if (!Lease.IsValid() || Lease.SessionGeneration != Generation)
	{
		OutError = TEXT("Pack lease handle is invalid or belongs to an earlier session.");
		return false;
	}
	if (TrackedLeases.Remove(Lease.Value) == 0)
	{
		OutError = TEXT("Pack lease handle is unknown or already released.");
		return false;
	}
	ReapAutoFirings();
	if (TrackedLeases.IsEmpty() && bContentManagedByLeases)
	{
		if (!HasLiveFirings())
		{
			return UnloadCanonicalPackSetInternal(OutError);
		}
		bPendingUnloadWhenIdle = true;
	}
	return true;
}

bool UHarkenSubsystem::UnloadContentIfUnused(FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	ReapAutoFirings();
	CleanupStaleOwners();
	if (ActiveInitHandle == 0)
	{
		ContentState = EHarkenContentState::None;
		RefreshOutputGate();
		return true;
	}
	if (!TrackedLeases.IsEmpty() || HasLiveFirings())
	{
		OutError = FString::Printf(
			TEXT("Cannot unload Harken content while %d lease(s) or live firings are still active."),
			TrackedLeases.Num());
		return false;
	}
	return UnloadCanonicalPackSetInternal(OutError);
}

bool UHarkenSubsystem::ValidatePackAsset(const UHarkenPack* Pack, FString& OutError) const
{
	if (!ValidatePackAssetMetadata(Pack, OutError))
	{
		return false;
	}
	if (!RequireContent(OutError))
	{
		return false;
	}
	if (Pack->ProjectId != ActiveProjectId)
	{
		OutError = FString::Printf(TEXT("Project mismatch for pack '%s': asset project %s does not match active project %s."),
			*Pack->GetPathName(), *Pack->ProjectId.ToCanonicalString(), *ActiveProjectId.ToCanonicalString());
		return false;
	}
	if (IsCurrentPlatformOrUnspecified(Pack->Platform))
	{
		uint64 PackStableId = 0;
		Pack->TryGetPackStableId(PackStableId);
		if (!ActivePackContentHashes.Contains(PackStableId))
		{
			OutError = FString::Printf(TEXT("Pack '%s' (%s) is not loaded in the active pack set."),
				*Pack->GetPathName(), *Pack->PackStableIdHex);
			return false;
		}
	}
	// ContentHashHex drift is intentionally not a runtime blocker: volume/mix republishes preserve
	// ProjectId, PackMetadataVersion, PackStableId, and Action/Variable IDs so artists can iterate
	// without re-syncing reference assets. Strict hash auditing remains in Editor ValidateHarkenAssets.
	return true;
}

bool UHarkenSubsystem::ValidateActionAsset(const UHarkenAction* Action, FString& OutError) const
{
	OutError.Reset();
	if (Action == nullptr)
	{
		OutError = TEXT("Harken Action reference is null.");
		return false;
	}
	if (Action->bStale)
	{
		OutError = FString::Printf(TEXT("Harken Action '%s' is marked stale (removed from publication)."), *Action->GetPathName());
		return false;
	}
	if (!Action->ActionId.IsValid())
	{
		OutError = FString::Printf(TEXT("Harken Action '%s' has no valid ActionId."), *Action->GetPathName());
		return false;
	}
	if (!Action->ProjectId.IsValid())
	{
		OutError = FString::Printf(TEXT("Harken Action '%s' has no valid ProjectId."), *Action->GetPathName());
		return false;
	}
	if (Native != nullptr && Action->PackMetadataVersion > 0)
	{
		const uint32 Version = static_cast<uint32>(Action->PackMetadataVersion);
		if (Version < Native->PackFormatOldest || Version > Native->PackFormatNewest)
		{
			OutError = FString::Printf(
				TEXT("Harken Action '%s' uses incompatible packMetadataVersion %u; runtime supports %u..%u."),
				*Action->GetPathName(), Version, Native->PackFormatOldest, Native->PackFormatNewest);
			return false;
		}
	}
	if (!RequireContent(OutError))
	{
		return false;
	}
	if (Action->ProjectId != ActiveProjectId)
	{
		OutError = FString::Printf(TEXT("Project mismatch for Action '%s': asset project %s does not match active project %s."),
			*Action->GetPathName(), *Action->ProjectId.ToCanonicalString(), *ActiveProjectId.ToCanonicalString());
		return false;
	}
	if (!Action->OwningPack.IsNull())
	{
		const UHarkenPack* OwningPack = Action->OwningPack.LoadSynchronous();
		if (OwningPack == nullptr)
		{
			OutError = FString::Printf(TEXT("Harken Action '%s' references missing owning pack '%s'."),
				*Action->GetPathName(), *Action->OwningPack.ToString());
			return false;
		}
		if (!ValidatePackAsset(OwningPack, OutError))
		{
			return false;
		}
	}
	if (!ActiveActionIds.Contains(Action->ActionId))
	{
		OutError = FString::Printf(TEXT("Harken Action '%s' (%s) is not present in the active pack set."),
			*Action->GetPathName(), *Action->ActionId.ToCanonicalString());
		return false;
	}
	return true;
}

bool UHarkenSubsystem::ValidateVariableAsset(const UHarkenVariable* Variable, FString& OutError) const
{
	OutError.Reset();
	if (Variable == nullptr)
	{
		OutError = TEXT("Harken Variable reference is null.");
		return false;
	}
	if (Variable->bStale)
	{
		OutError = FString::Printf(TEXT("Harken Variable '%s' is marked stale (removed from publication)."), *Variable->GetPathName());
		return false;
	}
	if (!Variable->VariableId.IsValid())
	{
		OutError = FString::Printf(TEXT("Harken Variable '%s' has no valid VariableId."), *Variable->GetPathName());
		return false;
	}
	if (!Variable->ProjectId.IsValid())
	{
		OutError = FString::Printf(TEXT("Harken Variable '%s' has no valid ProjectId."), *Variable->GetPathName());
		return false;
	}
	if (Native != nullptr && Variable->PackMetadataVersion > 0)
	{
		const uint32 Version = static_cast<uint32>(Variable->PackMetadataVersion);
		if (Version < Native->PackFormatOldest || Version > Native->PackFormatNewest)
		{
			OutError = FString::Printf(
				TEXT("Harken Variable '%s' uses incompatible packMetadataVersion %u; runtime supports %u..%u."),
				*Variable->GetPathName(), Version, Native->PackFormatOldest, Native->PackFormatNewest);
			return false;
		}
	}
	if (!RequireContent(OutError))
	{
		return false;
	}
	if (Variable->ProjectId != ActiveProjectId)
	{
		OutError = FString::Printf(TEXT("Project mismatch for Variable '%s': asset project %s does not match active project %s."),
			*Variable->GetPathName(), *Variable->ProjectId.ToCanonicalString(), *ActiveProjectId.ToCanonicalString());
		return false;
	}
	if (!Variable->OwningPack.IsNull())
	{
		const UHarkenPack* OwningPack = Variable->OwningPack.LoadSynchronous();
		if (OwningPack == nullptr)
		{
			OutError = FString::Printf(TEXT("Harken Variable '%s' references missing owning pack '%s'."),
				*Variable->GetPathName(), *Variable->OwningPack.ToString());
			return false;
		}
		if (!ValidatePackAsset(OwningPack, OutError))
		{
			return false;
		}
	}
	if (!ActiveVariableIds.Contains(Variable->VariableId))
	{
		OutError = FString::Printf(TEXT("Harken Variable '%s' (%s) is not present in the active pack set."),
			*Variable->GetPathName(), *Variable->VariableId.ToCanonicalString());
		return false;
	}
	return true;
}

bool UHarkenSubsystem::ValidateBusAsset(const UHarkenBus* Bus, FString& OutError) const
{
	OutError.Reset();
	if (Bus == nullptr)
	{
		OutError = TEXT("Harken Bus reference is null.");
		return false;
	}
	if (Bus->bStale)
	{
		OutError = FString::Printf(TEXT("Harken Bus '%s' is marked stale (removed from publication)."), *Bus->GetPathName());
		return false;
	}
	if (!Bus->BusId.IsValid())
	{
		OutError = FString::Printf(TEXT("Harken Bus '%s' has no valid BusId."), *Bus->GetPathName());
		return false;
	}
	if (!RequireContent(OutError))
	{
		return false;
	}
	if (!Bus->bIsMasterBus && Bus->ProjectId.IsValid() && Bus->ProjectId != ActiveProjectId)
	{
		OutError = FString::Printf(TEXT("Project mismatch for Bus '%s': asset project %s does not match active project %s."),
			*Bus->GetPathName(), *Bus->ProjectId.ToCanonicalString(), *ActiveProjectId.ToCanonicalString());
		return false;
	}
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
	if (!ParseNativeObjectId(SoundId, ParsedSoundId))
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
	if (!ParseNativeObjectId(SoundId, ParsedSoundId))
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

bool UHarkenSubsystem::ResolveEmitterHandle(const FHarkenEmitterHandle& Emitter, bool bAllowEmpty,
	uint64& OutNativeEmitter, FString& OutError) const
{
	OutNativeEmitter = 0;
	if (!Emitter.IsValid())
	{
		if (bAllowEmpty && Emitter.Value == 0 && Emitter.SessionGeneration == 0)
		{
			return true;
		}
		OutError = TEXT("Emitter handle is invalid.");
		return false;
	}
	if (Emitter.SessionGeneration != Generation)
	{
		OutError = TEXT("Emitter handle belongs to an earlier session.");
		return false;
	}
	const uint64 NativeHandle = static_cast<uint64>(Emitter.Value);
	if (!TrackedEmitters.Contains(NativeHandle))
	{
		OutError = TEXT("Emitter handle is unknown or already destroyed.");
		return false;
	}
	OutNativeEmitter = NativeHandle;
	return true;
}

bool UHarkenSubsystem::PostActionCore(const FString& ActionId, uint64 NativeEmitter,
	uint64& OutNativeFiring, FString& OutError)
{
	OutError.Reset();
	OutNativeFiring = 0;
	if (!RequireRunning(OutError) || !RequireContent(OutError))
	{
		return false;
	}
	VnPostActionDesc Desc{};
	Desc.structSize = sizeof(Desc);
	if (!ParseNativeObjectId(ActionId, Desc.actionId))
	{
		OutError = FString::Printf(TEXT("'%s' is not an Action identity."), *ActionId);
		return false;
	}
	Desc.emitter = NativeEmitter;
	VnActionFiringHandle Firing = 0;
	{
		FScopeLock Lock(&HarkenCoreLock());
		const VnResult Posted = Native->PostAction(&Desc, &Firing);
		if (Posted != VN_OK)
		{
			OutError = FString::Printf(TEXT("Vn_PostAction failed with %d."), static_cast<int32>(Posted));
			return false;
		}
	}
	OutNativeFiring = Firing;
	return true;
}

bool UHarkenSubsystem::PostAction(const FString& ActionId, FString& OutError)
{
	uint64 Firing = 0;
	const bool bSucceeded = PostActionCore(ActionId, 0, Firing, OutError);
	if (bSucceeded)
	{
		if (Firing != 0)
		{
			AutoReapFirings.Add(Firing);
		}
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

bool UHarkenSubsystem::PostActionAsset(const UHarkenAction* Action, FString& OutError)
{
	if (!RequireRunning(OutError) || !ValidateActionAsset(Action, OutError))
	{
		if (State != EHarkenSessionState::Failed && ContentState != EHarkenContentState::Failed)
		{
			LastError = OutError;
		}
		UE_LOG(LogHarken, Error, TEXT("PostActionAsset failed: %s"), *OutError);
		return false;
	}
	return PostAction(Action->ActionId.ToCanonicalString(), OutError);
}

bool UHarkenSubsystem::PostActionWithHandle(const UHarkenAction* Action, const FHarkenEmitterHandle& Emitter,
	const UObject* OwnerContext, FHarkenFiringHandle& OutHandle, FString& OutError)
{
	OutHandle.Reset();
	if (!RequireRunning(OutError) || !ValidateActionAsset(Action, OutError))
	{
		if (State != EHarkenSessionState::Failed && ContentState != EHarkenContentState::Failed)
		{
			LastError = OutError;
		}
		UE_LOG(LogHarken, Error, TEXT("PostActionWithHandle failed: %s"), *OutError);
		return false;
	}
	return PostActionByIdWithHandle(Action->ActionId.ToCanonicalString(), Emitter, OwnerContext, OutHandle, OutError);
}

bool UHarkenSubsystem::PostActionByIdWithHandle(const FString& ActionId, const FHarkenEmitterHandle& Emitter,
	const UObject* OwnerContext, FHarkenFiringHandle& OutHandle, FString& OutError)
{
	OutHandle.Reset();
	uint64 NativeEmitter = 0;
	if (!RequireRunning(OutError) || !RequireContent(OutError) ||
		!ResolveEmitterHandle(Emitter, true, NativeEmitter, OutError))
	{
		return false;
	}

	uint64 Firing = 0;
	if (!PostActionCore(ActionId, NativeEmitter, Firing, OutError))
	{
		if (State != EHarkenSessionState::Failed && ContentState != EHarkenContentState::Failed)
		{
			LastError = OutError;
		}
		UE_LOG(LogHarken, Error, TEXT("PostActionByIdWithHandle failed: %s"), *OutError);
		return false;
	}

	if (Firing != 0)
	{
		FTrackedFiring Entry;
		Entry.NativeHandle = Firing;
		Entry.OwnerObject = OwnerContext;
		Entry.OwnerWorld = ResolveOwnerWorld(OwnerContext);
		Entry.bHasExplicitOwner = (OwnerContext != nullptr);
		TrackedFirings.Add(Firing, MoveTemp(Entry));
		OutHandle.Value = static_cast<int64>(Firing);
		OutHandle.SessionGeneration = Generation;
	}
	return true;
}

bool UHarkenSubsystem::StopActionFiring(const FHarkenFiringHandle& Handle, int32 FadeMs, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (!Handle.IsValid() || Handle.SessionGeneration != Generation)
	{
		OutError = TEXT("Action firing handle is invalid or belongs to an earlier session.");
		return false;
	}
	const uint64 NativeHandle = static_cast<uint64>(Handle.Value);
	if (!TrackedFirings.Contains(NativeHandle))
	{
		OutError = TEXT("Action firing handle is unknown or already released.");
		return false;
	}
	VnResult Result = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Result = Native->StopActionFiring(NativeHandle, static_cast<uint32>(FMath::Max(FadeMs, 0)));
	}
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_StopActionFiring failed with %d."), static_cast<int32>(Result));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::QueryActionFiring(const FHarkenFiringHandle& Handle, FHarkenFiringInfo& OutInfo, FString& OutError)
{
	OutError.Reset();
	OutInfo = FHarkenFiringInfo();
	if (!bCoreInitialized || Native == nullptr)
	{
		OutError = TEXT("The Harken session is not initialized.");
		return false;
	}
	if (!Handle.IsValid() || Handle.SessionGeneration != Generation)
	{
		OutInfo.State = EHarkenFiringState::Released;
		OutError = TEXT("Action firing handle is invalid or belongs to an earlier session.");
		return false;
	}
	const uint64 NativeHandle = static_cast<uint64>(Handle.Value);
	if (!TrackedFirings.Contains(NativeHandle))
	{
		OutInfo.State = EHarkenFiringState::Released;
		OutError = TEXT("Action firing handle is unknown or already released.");
		return false;
	}

	VnActionFiringInfo Info{};
	Info.structSize = sizeof(Info);
	VnResult Result = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Result = Native->QueryActionFiring(NativeHandle, &Info);
	}
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_QueryActionFiring failed with %d."), static_cast<int32>(Result));
		return false;
	}

	OutInfo.State = ToFiringState(Info.state);
	OutInfo.Outcome = ToFiringOutcome(Info.outcome);
	OutInfo.TerminalReason = ToTerminalReason(Info.terminalReason);
	OutInfo.ActionId = FHarkenObjectId::FromParts(Info.actionId.high, Info.actionId.low);
	OutInfo.LivePlayableCount = static_cast<int32>(Info.livePlayableCount);
	OutInfo.DirectStepCount = static_cast<int32>(Info.directStepCount);
	OutInfo.DirectStepTerminalCount = static_cast<int32>(Info.directStepTerminalCount);
	OutInfo.ChildFiringCount = static_cast<int32>(Info.childFiringCount);
	return true;
}

bool UHarkenSubsystem::IsActionFiringActive(const FHarkenFiringHandle& Handle) const
{
	if (!bCoreInitialized || Native == nullptr || !Handle.IsValid() || Handle.SessionGeneration != Generation)
	{
		return false;
	}
	const uint64 NativeHandle = static_cast<uint64>(Handle.Value);
	if (!TrackedFirings.Contains(NativeHandle))
	{
		return false;
	}
	VnActionFiringInfo Info{};
	Info.structSize = sizeof(Info);
	FScopeLock Lock(&HarkenCoreLock());
	return Native->QueryActionFiring(NativeHandle, &Info) == VN_OK &&
		Info.state != VN_ACTION_FIRING_TERMINAL_RETAINED;
}

bool UHarkenSubsystem::ReleaseActionFiring(const FHarkenFiringHandle& Handle, FString& OutError)
{
	OutError.Reset();
	if (!Handle.IsValid() || Handle.SessionGeneration != Generation)
	{
		OutError = TEXT("Action firing handle is invalid or belongs to an earlier session.");
		return false;
	}
	const uint64 NativeHandle = static_cast<uint64>(Handle.Value);
	if (TrackedFirings.Remove(NativeHandle) == 0)
	{
		OutError = TEXT("Action firing handle is unknown or already released.");
		return false;
	}

	// Release any seek tickets still attached to this firing handle.
	TArray<uint64> OrphanTickets;
	for (const TPair<uint64, FTrackedSeekTicket>& Pair : TrackedSeekTickets)
	{
		if (Pair.Value.ParentFiringHandle == NativeHandle)
		{
			OrphanTickets.Add(Pair.Key);
		}
	}

	VnResult Result = VN_OK;
	if (bCoreInitialized && Native != nullptr)
	{
		FScopeLock Lock(&HarkenCoreLock());
		for (const uint64 Ticket : OrphanTickets)
		{
			if (Native->ReleaseActionSeek(Ticket) == VN_IN_USE)
			{
				AutoReapSeekTickets.AddUnique(Ticket);
			}
			TrackedSeekTickets.Remove(Ticket);
		}
		Result = Native->ReleaseActionFiring(NativeHandle);
	}
	else
	{
		for (const uint64 Ticket : OrphanTickets)
		{
			TrackedSeekTickets.Remove(Ticket);
		}
	}

	if (Result == VN_IN_USE)
	{
		// Firing is still active or fading out; defer native release until Core marks it TerminalRetained.
		AutoReapFirings.AddUnique(NativeHandle);
	}
	else if (Result != VN_OK && Result != VN_STALE_HANDLE)
	{
		OutError = FString::Printf(TEXT("Vn_ReleaseActionFiring failed with %d."), static_cast<int32>(Result));
		return false;
	}

	if (bPendingUnloadWhenIdle && TrackedLeases.IsEmpty() && !HasLiveFirings())
	{
		FString UnloadError;
		UnloadCanonicalPackSetInternal(UnloadError);
	}
	return true;
}

bool UHarkenSubsystem::SeekActionFiring(const FHarkenFiringHandle& Handle, double PositionMs,
	EHarkenSeekMode Mode, FHarkenSeekTicket& OutTicket, FString& OutError)
{
	OutTicket.Reset();
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (!Handle.IsValid() || Handle.SessionGeneration != Generation)
	{
		OutError = TEXT("Action firing handle is invalid or belongs to an earlier session.");
		return false;
	}
	const uint64 NativeHandle = static_cast<uint64>(Handle.Value);
	const FTrackedFiring* Tracked = TrackedFirings.Find(NativeHandle);
	if (Tracked == nullptr)
	{
		OutError = TEXT("Action firing handle is unknown or already released.");
		return false;
	}

	VnActionSeekDescV1 Desc{};
	Desc.structSize = sizeof(Desc);
	Desc.firing = NativeHandle;
	Desc.positionMs = PositionMs;
	Desc.mode = (Mode == EHarkenSeekMode::Relative) ? VN_ACTION_SEEK_RELATIVE : VN_ACTION_SEEK_ABSOLUTE;

	VnActionSeekTicket Ticket = 0;
	VnResult Result = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Result = Native->SeekActionFiring(&Desc, &Ticket);
	}
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SeekActionFiring failed with %d."), static_cast<int32>(Result));
		return false;
	}

	FTrackedSeekTicket Entry;
	Entry.NativeTicket = Ticket;
	Entry.ParentFiringHandle = NativeHandle;
	Entry.OwnerObject = Tracked->OwnerObject;
	Entry.OwnerWorld = Tracked->OwnerWorld;
	Entry.bHasExplicitOwner = Tracked->bHasExplicitOwner;
	TrackedSeekTickets.Add(Ticket, MoveTemp(Entry));

	OutTicket.Value = static_cast<int64>(Ticket);
	OutTicket.SessionGeneration = Generation;
	return true;
}

bool UHarkenSubsystem::QueryActionSeek(const FHarkenSeekTicket& Ticket, FHarkenSeekInfo& OutInfo, FString& OutError)
{
	OutError.Reset();
	OutInfo = FHarkenSeekInfo();
	if (!bCoreInitialized || Native == nullptr)
	{
		OutError = TEXT("The Harken session is not initialized.");
		return false;
	}
	if (!Ticket.IsValid() || Ticket.SessionGeneration != Generation)
	{
		OutError = TEXT("Seek ticket is invalid or belongs to an earlier session.");
		return false;
	}
	const uint64 NativeTicket = static_cast<uint64>(Ticket.Value);
	if (!TrackedSeekTickets.Contains(NativeTicket))
	{
		OutError = TEXT("Seek ticket is unknown or already released.");
		return false;
	}

	VnActionSeekInfoV1 Info{};
	Info.structSize = sizeof(Info);
	VnResult Result = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Result = Native->QueryActionSeek(NativeTicket, &Info);
	}
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_QueryActionSeek failed with %d."), static_cast<int32>(Result));
		return false;
	}

	OutInfo.State = ToSeekState(Info.state);
	OutInfo.ResultCode = static_cast<int32>(Info.result);
	OutInfo.TargetCount = static_cast<int32>(Info.targetCount);
	OutInfo.AppliedCount = static_cast<int32>(Info.appliedCount);
	OutInfo.CancelledCount = static_cast<int32>(Info.cancelledCount);
	OutInfo.MinimumAppliedSourceFrame = static_cast<int64>(Info.minimumAppliedSourceFrame);
	OutInfo.MaximumAppliedSourceFrame = static_cast<int64>(Info.maximumAppliedSourceFrame);
	return true;
}

bool UHarkenSubsystem::ReleaseActionSeek(const FHarkenSeekTicket& Ticket, FString& OutError)
{
	OutError.Reset();
	if (!Ticket.IsValid() || Ticket.SessionGeneration != Generation)
	{
		OutError = TEXT("Seek ticket is invalid or belongs to an earlier session.");
		return false;
	}
	const uint64 NativeTicket = static_cast<uint64>(Ticket.Value);
	if (TrackedSeekTickets.Remove(NativeTicket) == 0)
	{
		OutError = TEXT("Seek ticket is unknown or already released.");
		return false;
	}
	if (bCoreInitialized && Native != nullptr)
	{
		FScopeLock Lock(&HarkenCoreLock());
		const VnResult Result = Native->ReleaseActionSeek(NativeTicket);
		if (Result == VN_IN_USE)
		{
			// Seek is still VN_ACTION_SEEK_ACCEPTED; defer native release until Core applies or cancels it.
			AutoReapSeekTickets.AddUnique(NativeTicket);
		}
		else if (Result != VN_OK && Result != VN_STALE_HANDLE)
		{
			OutError = FString::Printf(TEXT("Vn_ReleaseActionSeek failed with %d."), static_cast<int32>(Result));
			return false;
		}
	}
	return true;
}

bool UHarkenSubsystem::StopAll(int32 FadeMs, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	VnResult Result = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Result = Native->StopAll(static_cast<uint32>(FMath::Max(FadeMs, 0)));
	}
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_StopAll failed with %d."), static_cast<int32>(Result));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::CreateEmitter(const UObject* OwnerContext, const FTransform& InitialTransform,
	float DistanceScale, FHarkenEmitterHandle& OutHandle, FString& OutError)
{
	OutHandle.Reset();
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	if (!FMath::IsFinite(DistanceScale) || DistanceScale <= 0.0f)
	{
		OutError = TEXT("Emitter DistanceScale must be positive and finite.");
		return false;
	}

	FVector3f HkPos = FVector3f::ZeroVector;
	FVector3f HkForward = FVector3f(0.0f, 0.0f, -1.0f);
	FVector3f HkUp = FVector3f(0.0f, 1.0f, 0.0f);
	if (!HarkenSpatial::UnrealTransformToHarkenBasis(InitialTransform, HkPos, HkForward, HkUp))
	{
		OutError = TEXT("Emitter initial transform contains non-finite values.");
		return false;
	}

	VnEmitterHandle NativeHandle = 0;
	{
		FScopeLock Lock(&HarkenCoreLock());
		const VnResult Created = Native->CreateEmitter(&NativeHandle);
		if (Created != VN_OK)
		{
			OutError = FString::Printf(TEXT("Vn_CreateEmitter failed with %d."), static_cast<int32>(Created));
			return false;
		}
		const VnResult PosRes = Native->SetEmitterPosition(NativeHandle, ToVnVec3(HkPos));
		const VnResult OrientRes = Native->SetEmitterOrientation(NativeHandle, ToVnVec3(HkForward));
		const VnResult ScaleRes = Native->SetEmitterDistanceScale(NativeHandle, DistanceScale);
		if (PosRes != VN_OK || OrientRes != VN_OK || ScaleRes != VN_OK)
		{
			Native->DestroyEmitter(NativeHandle);
			OutError = FString::Printf(TEXT("Failed to initialize emitter transform/scale (pos=%d, orient=%d, scale=%d)."),
				static_cast<int32>(PosRes), static_cast<int32>(OrientRes), static_cast<int32>(ScaleRes));
			return false;
		}
	}

	FTrackedEmitter Entry;
	Entry.NativeHandle = NativeHandle;
	Entry.OwnerObject = OwnerContext;
	Entry.OwnerWorld = ResolveOwnerWorld(OwnerContext);
	Entry.bHasExplicitOwner = (OwnerContext != nullptr);
	TrackedEmitters.Add(NativeHandle, MoveTemp(Entry));

	OutHandle.Value = static_cast<int64>(NativeHandle);
	OutHandle.SessionGeneration = Generation;
	return true;
}

bool UHarkenSubsystem::DestroyEmitter(const FHarkenEmitterHandle& Handle, FString& OutError)
{
	OutError.Reset();
	uint64 NativeHandle = 0;
	if (!ResolveEmitterHandle(Handle, false, NativeHandle, OutError))
	{
		return false;
	}
	TrackedEmitters.Remove(NativeHandle);
	if (bCoreInitialized && Native != nullptr)
	{
		FScopeLock Lock(&HarkenCoreLock());
		const VnResult Result = Native->DestroyEmitter(NativeHandle);
		if (Result != VN_OK && Result != VN_STALE_HANDLE)
		{
			OutError = FString::Printf(TEXT("Vn_DestroyEmitter failed with %d."), static_cast<int32>(Result));
			return false;
		}
	}
	return true;
}

bool UHarkenSubsystem::StopEmitter(const FHarkenEmitterHandle& Handle, int32 FadeMs, FString& OutError)
{
	OutError.Reset();
	uint64 NativeHandle = 0;
	if (!RequireRunning(OutError) || !ResolveEmitterHandle(Handle, false, NativeHandle, OutError))
	{
		return false;
	}
	VnResult Result = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Result = Native->StopEmitter(NativeHandle, static_cast<uint32>(FMath::Max(FadeMs, 0)));
	}
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_StopEmitter failed with %d."), static_cast<int32>(Result));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::SetEmitterTransform(const FHarkenEmitterHandle& Handle, const FTransform& Transform, FString& OutError)
{
	OutError.Reset();
	uint64 NativeHandle = 0;
	if (!RequireRunning(OutError) || !ResolveEmitterHandle(Handle, false, NativeHandle, OutError))
	{
		return false;
	}

	FVector3f HkPos = FVector3f::ZeroVector;
	FVector3f HkForward = FVector3f(0.0f, 0.0f, -1.0f);
	FVector3f HkUp = FVector3f(0.0f, 1.0f, 0.0f);
	if (!HarkenSpatial::UnrealTransformToHarkenBasis(Transform, HkPos, HkForward, HkUp))
	{
		OutError = TEXT("Emitter transform contains non-finite values.");
		return false;
	}

	FScopeLock Lock(&HarkenCoreLock());
	const VnResult PosRes = Native->SetEmitterPosition(NativeHandle, ToVnVec3(HkPos));
	if (PosRes != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetEmitterPosition failed with %d."), static_cast<int32>(PosRes));
		return false;
	}
	const VnResult OrientRes = Native->SetEmitterOrientation(NativeHandle, ToVnVec3(HkForward));
	if (OrientRes != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetEmitterOrientation failed with %d."), static_cast<int32>(OrientRes));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::SetEmitterDistanceScale(const FHarkenEmitterHandle& Handle, float Scale, FString& OutError)
{
	OutError.Reset();
	uint64 NativeHandle = 0;
	if (!RequireRunning(OutError) || !ResolveEmitterHandle(Handle, false, NativeHandle, OutError))
	{
		return false;
	}
	if (!FMath::IsFinite(Scale) || Scale <= 0.0f)
	{
		OutError = TEXT("Emitter DistanceScale must be positive and finite.");
		return false;
	}
	FScopeLock Lock(&HarkenCoreLock());
	const VnResult Result = Native->SetEmitterDistanceScale(NativeHandle, Scale);
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetEmitterDistanceScale failed with %d."), static_cast<int32>(Result));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::ResolveLabelId(const UHarkenVariable* Variable, const FString& LabelNameOrId,
	FHarkenObjectId& OutLabelId, FString& OutError) const
{
	OutLabelId = FHarkenObjectId();
	if (Variable != nullptr && Variable->FindLabelIdByName(LabelNameOrId, OutLabelId))
	{
		return true;
	}
	FHarkenObjectId Parsed(LabelNameOrId);
	if (Parsed.IsValid())
	{
		OutLabelId = Parsed;
		return true;
	}
	OutError = FString::Printf(TEXT("'%s' is neither a known label name nor a valid label identity."), *LabelNameOrId);
	return false;
}

bool UHarkenSubsystem::SetVariableValue(const FString& VariableId, float Value, FString& OutError)
{
	OutError.Reset();
	VnObjectId Variable{};
	if (!RequireRunning(OutError) || !RequireContent(OutError))
	{
		return false;
	}
	if (!ParseNativeObjectId(VariableId, Variable))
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
	if (!ParseNativeObjectId(VariableId, Variable) || !ParseNativeObjectId(LabelId, Label))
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

bool UHarkenSubsystem::SetVariableAssetValue(const UHarkenVariable* Variable, float Value, FString& OutError)
{
	if (!RequireRunning(OutError) || !ValidateVariableAsset(Variable, OutError))
	{
		return false;
	}
	return SetVariableValue(Variable->VariableId.ToCanonicalString(), Value, OutError);
}

bool UHarkenSubsystem::SetVariableAssetLabel(const UHarkenVariable* Variable, const FString& LabelNameOrId, FString& OutError)
{
	if (!RequireRunning(OutError) || !ValidateVariableAsset(Variable, OutError))
	{
		return false;
	}
	FHarkenObjectId LabelId;
	if (!ResolveLabelId(Variable, LabelNameOrId, LabelId, OutError))
	{
		return false;
	}
	return SetVariableLabel(Variable->VariableId.ToCanonicalString(), LabelId.ToCanonicalString(), OutError);
}

bool UHarkenSubsystem::SetEmitterVariableValue(const FHarkenEmitterHandle& Emitter, const UHarkenVariable* Variable,
	float Value, FString& OutError)
{
	if (!RequireRunning(OutError) || !ValidateVariableAsset(Variable, OutError))
	{
		return false;
	}
	return SetEmitterVariableValueById(Emitter, Variable->VariableId.ToCanonicalString(), Value, OutError);
}

bool UHarkenSubsystem::SetEmitterVariableValueById(const FHarkenEmitterHandle& Emitter, const FString& VariableId,
	float Value, FString& OutError)
{
	OutError.Reset();
	uint64 NativeEmitter = 0;
	if (!RequireRunning(OutError) || !RequireContent(OutError) ||
		!ResolveEmitterHandle(Emitter, false, NativeEmitter, OutError))
	{
		return false;
	}
	VnObjectId Variable{};
	if (!ParseNativeObjectId(VariableId, Variable))
	{
		OutError = FString::Printf(TEXT("'%s' is not a Variable identity."), *VariableId);
		return false;
	}
	FScopeLock Lock(&HarkenCoreLock());
	const VnResult Written = Native->SetEmitterValue(NativeEmitter, Variable, Value);
	if (Written != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetEmitterValue failed with %d."), static_cast<int32>(Written));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::SetEmitterVariableLabel(const FHarkenEmitterHandle& Emitter, const UHarkenVariable* Variable,
	const FString& LabelNameOrId, FString& OutError)
{
	if (!RequireRunning(OutError) || !ValidateVariableAsset(Variable, OutError))
	{
		return false;
	}
	FHarkenObjectId LabelId;
	if (!ResolveLabelId(Variable, LabelNameOrId, LabelId, OutError))
	{
		return false;
	}
	return SetEmitterVariableLabelById(Emitter, Variable->VariableId.ToCanonicalString(), LabelId.ToCanonicalString(), OutError);
}

bool UHarkenSubsystem::SetEmitterVariableLabelById(const FHarkenEmitterHandle& Emitter, const FString& VariableId,
	const FString& LabelId, FString& OutError)
{
	OutError.Reset();
	uint64 NativeEmitter = 0;
	if (!RequireRunning(OutError) || !RequireContent(OutError) ||
		!ResolveEmitterHandle(Emitter, false, NativeEmitter, OutError))
	{
		return false;
	}
	VnObjectId Variable{};
	VnObjectId Label{};
	if (!ParseNativeObjectId(VariableId, Variable) || !ParseNativeObjectId(LabelId, Label))
	{
		OutError = TEXT("The Variable or label identity is not a valid id.");
		return false;
	}
	FScopeLock Lock(&HarkenCoreLock());
	const VnResult Written = Native->SetValueByLabelId(Variable, Label, NativeEmitter);
	if (Written != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetValueByLabelId failed with %d."), static_cast<int32>(Written));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::QueryVariableState(const FString& VariableId, const FHarkenEmitterHandle& Emitter,
	FHarkenVariableState& OutState, FString& OutError)
{
	OutError.Reset();
	OutState = FHarkenVariableState();
	uint64 NativeEmitter = 0;
	if (!RequireRunning(OutError) || !RequireContent(OutError) ||
		!ResolveEmitterHandle(Emitter, true, NativeEmitter, OutError))
	{
		return false;
	}
	VnVariableQueryDescV1 Desc{};
	Desc.structSize = sizeof(Desc);
	if (!ParseNativeObjectId(VariableId, Desc.variableId))
	{
		OutError = FString::Printf(TEXT("'%s' is not a Variable identity."), *VariableId);
		return false;
	}
	Desc.emitter = NativeEmitter;

	VnVariableQueryResultV1 Result{};
	Result.structSize = sizeof(Result);
	VnResult Queried = VN_OK;
	{
		FScopeLock Lock(&HarkenCoreLock());
		Queried = Native->QueryVariable(&Desc, &Result);
	}
	if (Queried != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_QueryVariable failed with %d."), static_cast<int32>(Queried));
		return false;
	}

	OutState.bFound = true;
	OutState.bHasEmitterOverride = Result.hasEmitterOverride != 0;
	OutState.bResolvedFromEmitter = Result.scope != 0;
	OutState.CurrentValue = Result.currentValue;
	OutState.DefaultValue = Result.defaultValue;
	OutState.RangeMin = Result.rangeMin;
	OutState.RangeMax = Result.rangeMax;
	OutState.PendingCount = static_cast<int32>(Result.pendingCount);
	return true;
}

bool UHarkenSubsystem::QueryVariableAssetState(const UHarkenVariable* Variable, const FHarkenEmitterHandle& Emitter,
	FHarkenVariableState& OutState, FString& OutError)
{
	OutState = FHarkenVariableState();
	if (!RequireRunning(OutError) || !ValidateVariableAsset(Variable, OutError))
	{
		return false;
	}
	return QueryVariableState(Variable->VariableId.ToCanonicalString(), Emitter, OutState, OutError);
}

bool UHarkenSubsystem::SetBusVolume(const UHarkenBus* Bus, float VolumeDb, int32 RampMs, FString& OutError)
{
	if (!RequireRunning(OutError) || !ValidateBusAsset(Bus, OutError))
	{
		return false;
	}
	return SetBusVolumeById(Bus->BusId.ToCanonicalString(), VolumeDb, RampMs, OutError);
}

bool UHarkenSubsystem::SetBusVolumeById(const FString& BusId, float VolumeDb, int32 RampMs, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	VnBusId Bus{};
	if (!ParseNativeObjectId(BusId, Bus))
	{
		OutError = FString::Printf(TEXT("'%s' is not a Bus identity."), *BusId);
		return false;
	}
	FScopeLock Lock(&HarkenCoreLock());
	const VnResult Result = Native->SetBusVolume(Bus, VolumeDb, static_cast<uint32>(FMath::Max(RampMs, 0)));
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetBusVolume failed with %d."), static_cast<int32>(Result));
		return false;
	}
	return true;
}

bool UHarkenSubsystem::SetBusMute(const UHarkenBus* Bus, bool bMuted, int32 FadeMs, FString& OutError)
{
	if (!RequireRunning(OutError) || !ValidateBusAsset(Bus, OutError))
	{
		return false;
	}
	return SetBusMuteById(Bus->BusId.ToCanonicalString(), bMuted, FadeMs, OutError);
}

bool UHarkenSubsystem::SetBusMuteById(const FString& BusId, bool bMuted, int32 FadeMs, FString& OutError)
{
	OutError.Reset();
	if (!RequireRunning(OutError))
	{
		return false;
	}
	VnBusId Bus{};
	if (!ParseNativeObjectId(BusId, Bus))
	{
		OutError = FString::Printf(TEXT("'%s' is not a Bus identity."), *BusId);
		return false;
	}
	FScopeLock Lock(&HarkenCoreLock());
	const VnResult Result = Native->SetBusMute(Bus, bMuted ? 1u : 0u, static_cast<uint32>(FMath::Max(FadeMs, 0)));
	if (Result != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_SetBusMute failed with %d."), static_cast<int32>(Result));
		return false;
	}
	return true;
}

FHarkenOutputStats UHarkenSubsystem::GetOutputStats() const
{
	FHarkenOutputStats Stats;
	Stats.SessionState = State;
	Stats.ContentState = ContentState;
	Stats.bNullAudioCommandLineActive = bNullAudioActive;
	Stats.bUeUsingNullDevice = bUeUsingNullDevice;
	if (State == EHarkenSessionState::Stopped || State == EHarkenSessionState::Refused)
	{
		Stats.OutputMode = EHarkenOutputMode::None;
	}
	else if (bNullAudioActive)
	{
		Stats.OutputMode = EHarkenOutputMode::CommandLineNull;
	}
	else if (bUeUsingNullDevice)
	{
		Stats.OutputMode = EHarkenOutputMode::UeNullFallback;
	}
	else
	{
		Stats.OutputMode = EHarkenOutputMode::AudioMixer;
	}
	Stats.SessionGeneration = Generation;
	Stats.AudioDeviceId = static_cast<int32>(SessionDeviceId);
	Stats.ContentDirectory = ContentDirectory;
	Stats.ContentIdentity = ContentIdentity;
	Stats.ActiveProjectId = ActiveProjectId.ToCanonicalString();
	Stats.ActiveSetRevision = static_cast<int64>(ActiveSetRevision);
	Stats.LastError = LastError;
	Stats.ActiveEmitterCount = TrackedEmitters.Num();
	Stats.ActiveFiringCount = TrackedFirings.Num();
	Stats.AutoReapFiringCount = AutoReapFirings.Num();
	Stats.ActiveSeekTicketCount = TrackedSeekTickets.Num() + AutoReapSeekTickets.Num();
	Stats.ActivePackLeaseCount = TrackedLeases.Num();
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
		Stats.AvgUpdateIntervalMs = UpdateThread->AvgIntervalMs();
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
		Stats.AvgRenderMicros = Gate->ComputeAvgRenderMicros();
		Stats.P99RenderMicros = Gate->ComputeP99RenderMicros();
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
				Stats.CoreAudioCpuLastUs = static_cast<int32>(Snapshot->audioCpuLastUs);
				Stats.CoreAudioCpuPeakUs = static_cast<int32>(Snapshot->audioCpuPeakUs);
				Stats.CoreUpdateCpuLastUs = static_cast<int32>(Snapshot->updateCpuLastUs);
				Stats.CoreUpdateCpuPeakUs = static_cast<int32>(Snapshot->updateCpuPeakUs);
				Stats.CoreArenaHighWaterBytes = static_cast<int64>(Snapshot->arenaHighWaterBytes);
				Stats.ActiveVoiceCount = static_cast<int32>(Snapshot->activeVoiceCount);
				Stats.VoiceHighWater = static_cast<int32>(Snapshot->voiceHighWater);
			}
		}
	}
	return Stats;
}
