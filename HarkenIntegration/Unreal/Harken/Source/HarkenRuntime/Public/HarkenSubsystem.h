#pragma once

#include "Containers/Ticker.h"
#include "CoreMinimal.h"
#include "Subsystems/GameInstanceSubsystem.h"

#include <atomic>

#include "HarkenSubsystem.generated.h"

class FHarkenUpdateThread;
class UAudioComponent;
class UHarkenOutputSound;
class USoundSubmix;
struct FHarkenNative;
struct FHarkenOutputGate;
struct FHarkenPreparedPack;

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

USTRUCT(BlueprintType)
struct FHarkenOutputStats
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken") EHarkenSessionState SessionState = EHarkenSessionState::Stopped;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") EHarkenContentState ContentState = EHarkenContentState::None;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 SessionGeneration = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 AudioDeviceId = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") FString ContentDirectory;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") FString ContentIdentity;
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
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int32 MaxRenderMicros = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 UpdateCalls = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") float MaxUpdateIntervalMs = 0.0f;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") float MaxGameFrameMs = 0.0f;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") bool bSchedulingCountersAvailable = false;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 DeadlineMissQuanta = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 LateConsumedEvents = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 NotificationDrops = 0;
};

DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FHarkenContentActivatedSignature, bool, bSucceeded, const FString&, Error);

UCLASS()
class HARKENRUNTIME_API UHarkenSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	UHarkenSubsystem();
	virtual ~UHarkenSubsystem() override;

	virtual void Deinitialize() override;

	UFUNCTION(BlueprintPure, Category = "Harken", meta = (WorldContext = "WorldContextObject"))
	static UHarkenSubsystem* Get(const UObject* WorldContextObject);

	UFUNCTION(BlueprintPure, Category = "Harken")
	static FString GetDefaultPlatformDirectoryName();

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
	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool ActivatePackDirectory(const FString& Directory, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool ActivatePackDirectoryAsync(const FString& Directory, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	void CancelContentActivation();

	// Registers an external streaming media file through UFS and Core's callback stream source API.
	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool RegisterStreamMedia(const FString& SoundId, const FString& FilePath, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool UnregisterStreamMedia(const FString& SoundId, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool PostAction(const FString& ActionId, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool SetVariableValue(const FString& VariableId, float Value, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool SetVariableLabel(const FString& VariableId, const FString& LabelId, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	FHarkenOutputStats GetOutputStats() const;

	UPROPERTY(BlueprintAssignable, Category = "Harken")
	FHarkenContentActivatedSignature OnContentActivated;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Harken")
	int32 LeadBlocks = 8;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Harken")
	float UpdateIntervalMs = 5.0f;

private:
	bool Tick(float DeltaSeconds);
	bool StartSessionInternal(FString& OutError);
	bool ActivatePackDirectoryInternal(const FString& Directory, FString& OutError);
	bool ActivatePreparedPacks(TArray<FHarkenPreparedPack>& Packs, const FString& Directory, FString& OutError);
	void FinishAsyncActivation(bool bPrepared, TArray<FHarkenPreparedPack> Packs, FString PrepareError, FString Directory);
	bool PostActionInternal(const FString& ActionId, FString& OutError);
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
	TUniquePtr<FHarkenUpdateThread> UpdateThread;
	EHarkenSessionState State = EHarkenSessionState::Stopped;
	EHarkenContentState ContentState = EHarkenContentState::None;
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
	FString ContentIdentity;
	int32 SessionSampleRate = 0;
	int32 SessionChannels = 0;
	int32 SessionBlockFrames = 0;
	bool bSawGameFrame = false;
	double LastGameFrameSeconds = 0.0;
	float MaxGameFrameMs = 0.0f;
};
