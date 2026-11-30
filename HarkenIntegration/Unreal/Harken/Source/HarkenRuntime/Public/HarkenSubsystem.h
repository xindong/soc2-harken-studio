#pragma once

#include "Containers/Ticker.h"
#include "CoreMinimal.h"
#include "Subsystems/GameInstanceSubsystem.h"

#include "HarkenSubsystem.generated.h"

class UAudioComponent;
class UHarkenOutputSound;
struct FHarkenNative;
struct FHarkenOutputGate;

UENUM(BlueprintType)
enum class EHarkenSessionState : uint8
{
	Stopped,
	Running,
	Failed,
};

USTRUCT(BlueprintType)
struct FHarkenOutputStats
{
	GENERATED_BODY()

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
	UPROPERTY(BlueprintReadOnly, Category = "Harken") bool bSchedulingCountersAvailable = false;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 DeadlineMissQuanta = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 LateConsumedEvents = 0;
	UPROPERTY(BlueprintReadOnly, Category = "Harken") int64 NotificationDrops = 0;
};

UCLASS()
class HARKENRUNTIME_API UHarkenSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	virtual void Deinitialize() override;

	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool StartSession(FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	void StopSession();

	UFUNCTION(BlueprintPure, Category = "Harken")
	EHarkenSessionState GetSessionState() const { return State; }

	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool ActivatePackDirectory(const FString& Directory, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	bool PostAction(const FString& ActionId, FString& OutError);

	UFUNCTION(BlueprintCallable, Category = "Harken")
	FHarkenOutputStats GetOutputStats() const;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Harken")
	int32 LeadBlocks = 8;

private:
	bool Tick(float DeltaSeconds);
	bool StartSessionInternal(FString& OutError);
	bool ActivatePackDirectoryInternal(const FString& Directory, FString& OutError);
	bool PostActionInternal(const FString& ActionId, FString& OutError);

	UPROPERTY(Transient)
	TObjectPtr<UHarkenOutputSound> OutputSound;

	UPROPERTY(Transient)
	TObjectPtr<UAudioComponent> OutputComponent;

	const FHarkenNative* Native = nullptr;
	TSharedPtr<FHarkenOutputGate, ESPMode::ThreadSafe> Gate;
	FTSTicker::FDelegateHandle TickHandle;
	EHarkenSessionState State = EHarkenSessionState::Stopped;
	bool bContentActivated = false;
	int32 SessionSampleRate = 0;
	int32 SessionChannels = 0;
	int32 SessionBlockFrames = 0;
	int64 UpdateCalls = 0;
	double LastUpdateSeconds = 0.0;
	float MaxUpdateIntervalMs = 0.0f;
};
