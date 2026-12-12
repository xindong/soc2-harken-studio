#pragma once

#include "CoreMinimal.h"

#include "HarkenTypes.generated.h"

// Canonical 128-bit Harken object identity. Stored as canonical lowercase UUID text so
// UAsset serialization, diffs, and Blueprint/AngelScript bindings never rely on FGuid byte layout.
USTRUCT(BlueprintType)
struct HARKENRUNTIME_API FHarkenObjectId
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Harken")
	FString CanonicalId;

	FHarkenObjectId() = default;
	explicit FHarkenObjectId(const FString& InId);

	bool IsValid() const;
	bool TryToParts(uint64& OutHigh, uint64& OutLow) const;
	FString ToCanonicalString() const;

	bool operator==(const FHarkenObjectId& Other) const;
	bool operator!=(const FHarkenObjectId& Other) const { return !(*this == Other); }

	static bool ParseParts(const FString& Text, uint64& OutHigh, uint64& OutLow);
	static FString FormatParts(uint64 High, uint64 Low);
	static FHarkenObjectId FromParts(uint64 High, uint64 Low);
	static FHarkenObjectId MasterBusId();
};

FORCEINLINE uint32 GetTypeHash(const FHarkenObjectId& Id)
{
	uint64 High = 0;
	uint64 Low = 0;
	if (Id.TryToParts(High, Low))
	{
		return HashCombine(::GetTypeHash(High), ::GetTypeHash(Low));
	}
	return GetTypeHash(Id.CanonicalId);
}

USTRUCT(BlueprintType)
struct HARKENRUNTIME_API FHarkenVariableLabelInfo
{
	GENERATED_BODY()

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken")
	FHarkenObjectId LabelId;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken")
	FString DisplayName;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken")
	int32 Anchor = 0;
};

USTRUCT(BlueprintType)
struct HARKENRUNTIME_API FHarkenFiringHandle
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int64 Value = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 SessionGeneration = 0;

	bool IsValid() const { return Value != 0 && SessionGeneration > 0; }
	void Reset()
	{
		Value = 0;
		SessionGeneration = 0;
	}
};

USTRUCT(BlueprintType)
struct HARKENRUNTIME_API FHarkenSeekTicket
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int64 Value = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 SessionGeneration = 0;

	bool IsValid() const { return Value != 0 && SessionGeneration > 0; }
	void Reset()
	{
		Value = 0;
		SessionGeneration = 0;
	}
};

USTRUCT(BlueprintType)
struct HARKENRUNTIME_API FHarkenEmitterHandle
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int64 Value = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 SessionGeneration = 0;

	bool IsValid() const { return Value != 0 && SessionGeneration > 0; }
	void Reset()
	{
		Value = 0;
		SessionGeneration = 0;
	}
};

USTRUCT(BlueprintType)
struct HARKENRUNTIME_API FHarkenPackLeaseHandle
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int64 Value = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 SessionGeneration = 0;

	bool IsValid() const { return Value != 0 && SessionGeneration > 0; }
	void Reset()
	{
		Value = 0;
		SessionGeneration = 0;
	}
};

UENUM(BlueprintType)
enum class EHarkenFiringState : uint8
{
	Unknown,
	Active,
	Stopping,
	TerminalRetained,
	Released,
};

UENUM(BlueprintType)
enum class EHarkenFiringOutcome : uint8
{
	Pending,
	Succeeded,
	SucceededWithStepFailure,
	Failed,
	Cancelled,
};

UENUM(BlueprintType)
enum class EHarkenFiringTerminalReason : uint8
{
	None,
	Natural,
	StopRequested,
	WorldReplaced,
	TransportReset,
	TargetGone,
	Capacity,
	Deadline,
	GenerationExhausted,
	MediaNotReady,
	CapabilityUnavailable,
	RuntimeError,
};

USTRUCT(BlueprintType)
struct HARKENRUNTIME_API FHarkenFiringInfo
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	EHarkenFiringState State = EHarkenFiringState::Unknown;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	EHarkenFiringOutcome Outcome = EHarkenFiringOutcome::Pending;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	EHarkenFiringTerminalReason TerminalReason = EHarkenFiringTerminalReason::None;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	FHarkenObjectId ActionId;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 LivePlayableCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 DirectStepCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 DirectStepTerminalCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 ChildFiringCount = 0;
};

UENUM(BlueprintType)
enum class EHarkenSeekMode : uint8
{
	Absolute,
	Relative,
};

UENUM(BlueprintType)
enum class EHarkenSeekState : uint8
{
	Unknown,
	Accepted,
	Applied,
	Cancelled,
};

USTRUCT(BlueprintType)
struct HARKENRUNTIME_API FHarkenSeekInfo
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	EHarkenSeekState State = EHarkenSeekState::Unknown;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 ResultCode = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 TargetCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 AppliedCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 CancelledCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int64 MinimumAppliedSourceFrame = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int64 MaximumAppliedSourceFrame = 0;
};

USTRUCT(BlueprintType)
struct HARKENRUNTIME_API FHarkenVariableState
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	bool bFound = false;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	bool bHasEmitterOverride = false;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	bool bResolvedFromEmitter = false;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	float CurrentValue = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	float DefaultValue = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	float RangeMin = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	float RangeMax = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category = "Harken")
	int32 PendingCount = 0;
};
