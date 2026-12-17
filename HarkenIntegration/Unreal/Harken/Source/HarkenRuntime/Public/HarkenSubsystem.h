#pragma once

#include "Containers/Ticker.h"
#include "CoreMinimal.h"
#include "HarkenAssets.h"
#include "HarkenTypes.h"
#include "Misc/Optional.h"
#include "Subsystems/GameInstanceSubsystem.h"
#include "Templates/Function.h"

#include <atomic>

#include "HarkenSubsystem.generated.h"

class FAudioDevice;
class FHarkenNullPullThread;
class FHarkenUpdateThread;
class UAudioComponent;
class UHarkenOutputSound;
class USoundSubmix;
class UWorld;
struct FHarkenInspectedDirectory;
struct FHarkenNative;
struct FHarkenOutputGate;
#if WITH_EDITOR
struct FHarkenPackReuseCache;
#endif

UENUM(BlueprintType)
enum class EHarkenSessionState : uint8
{
	Stopped,
	Running,
	Suspended,
	Failed,
	Refused,
};

UENUM(BlueprintType)
enum class EHarkenContentState : uint8
{
	None,
	Loading,
	Ready,
	Failed,
};

UENUM(BlueprintType)
enum class EHarkenOutputMode : uint8
{
	None,
	AudioMixer,
	CommandLineNull,
	UeNullFallback,
};

USTRUCT(BlueprintType)
struct FHarkenOutputStats
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken") EHarkenSessionState SessionState = EHarkenSessionState::Stopped;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") EHarkenContentState ContentState = EHarkenContentState::None;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") EHarkenOutputMode OutputMode = EHarkenOutputMode::None;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") bool bNullAudioCommandLineActive = false;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") bool bUeUsingNullDevice = false;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 SessionGeneration = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 AudioDeviceId = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") FString ContentDirectory;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") FString ContentIdentity;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") FString ActiveProjectId;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 ActiveSetRevision = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") FString LastError;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 SupportedPackFormatMin = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 SupportedPackFormatMax = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 SessionSampleRate = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 SessionChannels = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 SessionBlockFrames = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 LeadBlocks = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 GeneratorSampleRate = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 GeneratorChannels = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 GeneratorFramesPerCallback = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 RenderCalls = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 FailedRenderCalls = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 RenderedFrames = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 LastRequestFrames = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 MinRequestFrames = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 MaxRequestFrames = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 LastRenderMicros = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") float AvgRenderMicros = 0.0f;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 P99RenderMicros = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 MaxRenderMicros = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 UpdateCalls = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") float AvgUpdateIntervalMs = 0.0f;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") float MaxUpdateIntervalMs = 0.0f;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") float MaxGameFrameMs = 0.0f;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") bool bSchedulingCountersAvailable = false;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 DeadlineMissQuanta = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 LateConsumedEvents = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 NotificationDrops = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 CoreAudioCpuLastUs = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 CoreAudioCpuPeakUs = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 CoreUpdateCpuLastUs = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 CoreUpdateCpuPeakUs = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 CoreArenaHighWaterBytes = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 ActiveVoiceCount = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 VoiceHighWater = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 ActiveEmitterCount = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 ActiveFiringCount = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 AutoReapFiringCount = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 ActiveSeekTicketCount = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 ActivePackLeaseCount = 0;
};

DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FHarkenContentActivatedSignature, bool, bSucceeded, const FString&, Error);
#if WITH_EDITOR
DECLARE_MULTICAST_DELEGATE_ThreeParams(FHarkenContentHotReloadedSignature, bool /*bSucceeded*/, bool /*bDeferred*/, const FString& /*ErrorOrSummary*/);
#endif

UCLASS()
class HARKENRUNTIME_API UHarkenSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	UHarkenSubsystem();
	// Out-of-line so HarkenSubsystem.gen.cpp does not instantiate TUniquePtr destructors for forward-declared types.
	UHarkenSubsystem(FVTableHelper& Helper);
	virtual ~UHarkenSubsystem() override;

	virtual void Deinitialize() override;

	UFUNCTION(BlueprintPure, Category = "Harken", meta = (WorldContext = "WorldContextObject"))
	static UHarkenSubsystem* Get(const UObject* WorldContextObject);

	UFUNCTION(BlueprintPure, Category = "Harken")
	static FString GetDefaultPlatformDirectoryName();

	// True when the process was launched with -HarkenNullAudio (self-paced null pull output without a physical device).
	UFUNCTION(BlueprintPure, Category = "Harken")
	static bool IsNullAudioCommandLineEnabled();

	// C++-only overrides used by automated tests to exercise null-audio mode and UE passive NullDevice transitions
	// deterministically without mutating the process command line or unplugging hardware.
	void SetNullAudioModeOverride(TOptional<bool> InOverride);
	void SetUeNullDeviceProbeOverride(TFunction<bool(FAudioDevice*)> InProbe);

	// Composes an explicit publication directory (<RootDirectory>/<Platform>[/<Language>]).
	UFUNCTION(BlueprintPure, Category = "Harken|Content")
	static bool ResolvePublicationDirectory(const FString& RootDirectory, const FString& PlatformOverride,
		const FString& Language, FString& OutDirectory, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool StartSession(FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	void StopSession();

	UFUNCTION(BlueprintCallable, Category = "Harken")
	void SuspendSession();

	UFUNCTION(BlueprintCallable, Category = "Harken")
	void ResumeSession();

	UFUNCTION(BlueprintPure, Category = "Harken")
	EHarkenSessionState GetSessionState() const { return State; }

	UFUNCTION(BlueprintPure, Category = "Harken")
	EHarkenContentState GetContentState() const { return ContentState; }

	UFUNCTION(BlueprintPure, Category = "Harken")
	FString GetLastError() const { return LastError; }

	// Accepts a Project Content relative UFS path (e.g. "Harken/Sample/macOS" or "/Game/Harken/Sample/macOS")
	// or an absolute directory path for editor verification. All reads go through UFS and Core byte sources.
	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool ActivatePackDirectory(const FString& Directory, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool ActivatePackDirectoryAsync(const FString& Directory, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool ActivatePublication(const FString& RootDirectory, const FString& PlatformOverride,
		const FString& Language, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool ActivatePublicationAsync(const FString& RootDirectory, const FString& PlatformOverride,
		const FString& Language, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	void CancelContentActivation();

	// Resource leases prevent active content from being unloaded while callers or active firings hold it.
	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool AcquirePackDirectoryLease(const UObject* OwnerContext, const FString& Directory,
		FHarkenPackLeaseHandle& OutLease, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool AcquirePackAssetLease(const UObject* OwnerContext, const UHarkenPack* Pack,
		FHarkenPackLeaseHandle& OutLease, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool AcquireActionPackLease(const UObject* OwnerContext, const UHarkenAction* Action,
		FHarkenPackLeaseHandle& OutLease, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool ReleasePackLease(const FHarkenPackLeaseHandle& Lease, FString& OutError);

	// Unloads the active canonical pack set only if no leases and no live firings remain.
	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool UnloadContentIfUnused(FString& OutError);

	// Reference asset validation against the active session / pack set.
	UFUNCTION(BlueprintPure, Category = "Harken|Content")
	bool ValidatePackAsset(const UHarkenPack* Pack, FString& OutError) const;

	UFUNCTION(BlueprintPure, Category = "Harken|Content")
	bool ValidateActionAsset(const UHarkenAction* Action, FString& OutError) const;

	UFUNCTION(BlueprintPure, Category = "Harken|Content")
	bool ValidateVariableAsset(const UHarkenVariable* Variable, FString& OutError) const;

	UFUNCTION(BlueprintPure, Category = "Harken|Content")
	bool ValidateBusAsset(const UHarkenBus* Bus, FString& OutError) const;

	// Registers an external streaming media file through UFS and Core's callback stream source API.
	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool RegisterStreamMedia(const FString& SoundId, const FString& FilePath, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Content")
	bool UnregisterStreamMedia(const FString& SoundId, FString& OutError);

	// Fire-and-forget Action submission (firing handle is automatically reaped once terminal).
	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool PostAction(const FString& ActionId, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool PostActionAsset(const UHarkenAction* Action, FString& OutError);

	// Explicit handle-bearing Action submission with optional Emitter and owner lifetime binding.
	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool PostActionWithHandle(const UHarkenAction* Action, const FHarkenEmitterHandle& Emitter,
		const UObject* OwnerContext, FHarkenFiringHandle& OutHandle, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool PostActionByIdWithHandle(const FString& ActionId, const FHarkenEmitterHandle& Emitter,
		const UObject* OwnerContext, FHarkenFiringHandle& OutHandle, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool StopActionFiring(const FHarkenFiringHandle& Handle, int32 FadeMs, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool QueryActionFiring(const FHarkenFiringHandle& Handle, FHarkenFiringInfo& OutInfo, FString& OutError);

	UFUNCTION(BlueprintPure, Category = "Harken|Playback")
	bool IsActionFiringActive(const FHarkenFiringHandle& Handle) const;

	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool ReleaseActionFiring(const FHarkenFiringHandle& Handle, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool SeekActionFiring(const FHarkenFiringHandle& Handle, double PositionMs, EHarkenSeekMode Mode,
		FHarkenSeekTicket& OutTicket, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool QueryActionSeek(const FHarkenSeekTicket& Ticket, FHarkenSeekInfo& OutInfo, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool ReleaseActionSeek(const FHarkenSeekTicket& Ticket, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Playback")
	bool StopAll(int32 FadeMs, FString& OutError);

	// Spatial emitter lifecycle (UE cm Z-up transforms converted at the single HarkenSpatial boundary).
	UFUNCTION(BlueprintCallable, Category = "Harken|Spatial")
	bool CreateEmitter(const UObject* OwnerContext, const FTransform& InitialTransform, float DistanceScale,
		FHarkenEmitterHandle& OutHandle, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Spatial")
	bool DestroyEmitter(const FHarkenEmitterHandle& Handle, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Spatial")
	bool StopEmitter(const FHarkenEmitterHandle& Handle, int32 FadeMs, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Spatial")
	bool SetEmitterTransform(const FHarkenEmitterHandle& Handle, const FTransform& Transform, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Spatial")
	bool SetEmitterDistanceScale(const FHarkenEmitterHandle& Handle, float Scale, FString& OutError);

	// Explicitly pushes a UE-space listener transform and optional distance-attenuation reference point.
	UFUNCTION(BlueprintCallable, Category = "Harken|Spatial")
	bool SyncListenerTransform(const FTransform& ListenerTransform, bool bHasDistanceReferenceOverride,
		const FVector& DistanceReferenceLocation, FString& OutError);

	// Global Variable assignment (clears emitter-local overrides per Core semantics).
	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool SetVariableValue(const FString& VariableId, float Value, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool SetVariableLabel(const FString& VariableId, const FString& LabelId, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool SetVariableAssetValue(const UHarkenVariable* Variable, float Value, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool SetVariableAssetLabel(const UHarkenVariable* Variable, const FString& LabelNameOrId, FString& OutError);

	// Emitter-local Variable overrides (does not mutate global value or other emitters).
	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool SetEmitterVariableValue(const FHarkenEmitterHandle& Emitter, const UHarkenVariable* Variable,
		float Value, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool SetEmitterVariableValueById(const FHarkenEmitterHandle& Emitter, const FString& VariableId,
		float Value, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool SetEmitterVariableLabel(const FHarkenEmitterHandle& Emitter, const UHarkenVariable* Variable,
		const FString& LabelNameOrId, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool SetEmitterVariableLabelById(const FHarkenEmitterHandle& Emitter, const FString& VariableId,
		const FString& LabelId, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool QueryVariableState(const FString& VariableId, const FHarkenEmitterHandle& Emitter,
		FHarkenVariableState& OutState, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Variable")
	bool QueryVariableAssetState(const UHarkenVariable* Variable, const FHarkenEmitterHandle& Emitter,
		FHarkenVariableState& OutState, FString& OutError);

	// Bus control.
	UFUNCTION(BlueprintCallable, Category = "Harken|Bus")
	bool SetBusVolume(const UHarkenBus* Bus, float VolumeDb, int32 RampMs, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Bus")
	bool SetBusVolumeById(const FString& BusId, float VolumeDb, int32 RampMs, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Bus")
	bool SetBusMute(const UHarkenBus* Bus, bool bMuted, int32 FadeMs, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken|Bus")
	bool SetBusMuteById(const FString& BusId, bool bMuted, int32 FadeMs, FString& OutError);

	// Runs one maintenance pass (reaps terminal firings, cleans stale owners, applies deferred unloads).
	UFUNCTION(BlueprintCallable, Category = "Harken")
	void RunMaintenancePass();

	UFUNCTION(BlueprintCallable, Category = "Harken")
	FHarkenOutputStats GetOutputStats() const;

#if WITH_EDITOR
	// Editor-only PIE Pack hot-reload entrypoints. Never compiled into packaged game builds.
	FString GetActiveContentVirtualDirectory() const;
	bool HotReloadActivePackDirectory(FString& OutError, bool* OutDeferred = nullptr);
	bool HotReloadActivePackDirectoryAsync(FString& OutError);
	const FString& GetLastHotReloadError() const { return LastHotReloadError; }
	int32 GetHotReloadCount() const { return HotReloadCount; }
	bool HasPendingDeferredHotReload() const { return bPendingDeferredHotReload; }
	FHarkenContentHotReloadedSignature& OnContentHotReloaded() { return ContentHotReloadedDelegate; }
#endif

	UPROPERTY(BlueprintAssignable, Category = "Harken")
	FHarkenContentActivatedSignature OnContentActivated;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Harken")
	int32 LeadBlocks = 8;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Harken")
	float UpdateIntervalMs = 5.0f;

private:
	struct FTrackedEmitter
	{
		uint64 NativeHandle = 0;
		TWeakObjectPtr<const UObject> OwnerObject;
		TWeakObjectPtr<UWorld> OwnerWorld;
		bool bHasExplicitOwner = false;
	};

	struct FTrackedFiring
	{
		uint64 NativeHandle = 0;
		TWeakObjectPtr<const UObject> OwnerObject;
		TWeakObjectPtr<UWorld> OwnerWorld;
		bool bHasExplicitOwner = false;
	};

	struct FTrackedSeekTicket
	{
		uint64 NativeTicket = 0;
		uint64 ParentFiringHandle = 0;
		TWeakObjectPtr<const UObject> OwnerObject;
		TWeakObjectPtr<UWorld> OwnerWorld;
		bool bHasExplicitOwner = false;
	};

	struct FTrackedPackLease
	{
		int64 LeaseId = 0;
		FString VirtualDirectory;
		TWeakObjectPtr<const UObject> OwnerObject;
		TWeakObjectPtr<UWorld> OwnerWorld;
		bool bHasExplicitOwner = false;
	};

	bool Tick(float DeltaSeconds);
	bool StartSessionInternal(FString& OutError);
	bool ActivatePackDirectoryInternal(const FString& Directory, FString& OutError);
	bool ActivateInspectedDirectory(const FHarkenInspectedDirectory& Inspected, FString& OutError);
	void FinishAsyncActivation(bool bPrepared, FHarkenInspectedDirectory Inspected, FString PrepareError);
	bool UnloadCanonicalPackSetInternal(FString& OutError);
	bool PostActionCore(const FString& ActionId, uint64 NativeEmitter, uint64& OutNativeFiring, FString& OutError);
	bool ResolveEmitterHandle(const FHarkenEmitterHandle& Emitter, bool bAllowEmpty, uint64& OutNativeEmitter, FString& OutError) const;
	bool ResolveLabelId(const UHarkenVariable* Variable, const FString& LabelNameOrId, FHarkenObjectId& OutLabelId, FString& OutError) const;
	bool ValidatePackAssetMetadata(const UHarkenPack* Pack, FString& OutError) const;
	bool HasLiveFirings() const;
	void ReapAutoFirings();
	void CleanupStaleOwners();
	void CleanupWorldResources(UWorld* World);
	void OnWorldBeginTearDown(UWorld* World);
	void UpdateListenerFromAudioDevice(FAudioDevice* Device);
	void UpdateUeNullDeviceState(FAudioDevice* Device);
	bool ShouldUseNullAudioMode() const;
	void ClearAllTrackedResourcesInCore();
	bool RequireRunning(FString& OutError) const;
	// Refuses before taking the Core lock: nothing can be addressed until content is activated.
	bool RequireContent(FString& OutError) const;
	void RefreshOutputGate();
	void ApplySuspendReasons();
	void OnApplicationBackground();
	void OnApplicationForeground();
	void FailSession(const FString& Reason);
	void InvalidateActivation();
	void ReleaseOutputObjects();
	void ResetActiveContentMetadata();
#if WITH_EDITOR
	void InvalidateHotReload();
	void UpdateInspectionCache(const FHarkenInspectedDirectory& Inspected);
	bool ApplyHotReloadInspectedDirectory(const FHarkenInspectedDirectory& Inspected, bool& OutDeferred, FString& OutError);
	void FinishAsyncHotReload(bool bPrepared, FHarkenInspectedDirectory Inspected, FString PrepareError);
#endif

	UPROPERTY(Transient)
	TObjectPtr<UHarkenOutputSound> OutputSound;

	UPROPERTY(Transient)
	TObjectPtr<UAudioComponent> OutputComponent;

	UPROPERTY(Transient)
	TObjectPtr<USoundSubmix> HarkenSubmix;

	const FHarkenNative* Native = nullptr;
	TSharedPtr<FHarkenOutputGate, ESPMode::ThreadSafe> Gate;
	FTSTicker::FDelegateHandle TickHandle;
	FDelegateHandle BackgroundHandle;
	FDelegateHandle ForegroundHandle;
	FDelegateHandle WorldTearDownHandle;
	TUniquePtr<FHarkenNullPullThread> NullPullThread;
	TUniquePtr<FHarkenUpdateThread> UpdateThread;
	EHarkenSessionState State = EHarkenSessionState::Stopped;
	EHarkenContentState ContentState = EHarkenContentState::None;
	bool bNullAudioActive = false;
	bool bUeUsingNullDevice = false;
	TOptional<bool> NullAudioModeOverride;
	TFunction<bool(FAudioDevice*)> UeNullDeviceProbeOverride;
	bool bCoreInitialized = false;
	bool bDeinitializing = false;
	bool bHostSuspended = false;
	bool bApplicationInBackground = false;
	int32 Generation = 0;
	uint32 ActivationToken = 0;
	// Set once the pending background activation is abandoned, so that it stops entering the Core.
	TSharedPtr<std::atomic<bool>, ESPMode::ThreadSafe> ActivationAbandoned;
	uint32 SessionDeviceId = 0;
	FString LastError;
	FString ContentDirectory;
	FString ContentVirtualDirectory;
	FString ContentIdentity;
	FHarkenObjectId ActiveProjectId;
	uint64 ActiveInitHandle = 0;
	uint64 ActiveInitPackStableId = 0;
	uint64 ActiveSetRevision = 0;
	TMap<uint64, uint64> ActiveMemberHandles;
	TMap<uint64, uint64> ActivePackContentHashes;
	TSet<FHarkenObjectId> ActiveActionIds;
	TSet<FHarkenObjectId> ActiveVariableIds;
	bool bContentManagedByLeases = false;
	bool bPendingUnloadWhenIdle = false;
	int64 NextLeaseId = 1;
	TArray<uint64> AutoReapFirings;
	TArray<uint64> AutoReapSeekTickets;
	TMap<uint64, FTrackedFiring> TrackedFirings;
	TMap<uint64, FTrackedSeekTicket> TrackedSeekTickets;
	TMap<uint64, FTrackedEmitter> TrackedEmitters;
	TMap<int64, FTrackedPackLease> TrackedLeases;
	uint64 ListenerDistanceRefEmitter = 0;
	bool bListenerDistanceRefActive = false;
	int32 SessionSampleRate = 0;
	int32 SessionChannels = 0;
	int32 SessionBlockFrames = 0;
	bool bSawGameFrame = false;
	double LastGameFrameSeconds = 0.0;
	float MaxGameFrameMs = 0.0f;
#if WITH_EDITOR
	uint32 HotReloadToken = 0;
	TSharedPtr<std::atomic<bool>, ESPMode::ThreadSafe> HotReloadAbandoned;
	TUniquePtr<FHarkenPackReuseCache> ActiveInspectionCache;
	bool bPendingDeferredHotReload = false;
	int32 PendingDeferredHotReloadGeneration = 0;
	FString PendingDeferredHotReloadDirectory;
	FString LastHotReloadError;
	int32 HotReloadCount = 0;
	FHarkenContentHotReloadedSignature ContentHotReloadedDelegate;
#endif
};
