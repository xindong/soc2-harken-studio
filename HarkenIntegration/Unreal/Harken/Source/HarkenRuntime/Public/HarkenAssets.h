#pragma once

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "HarkenTypes.h"

#include "HarkenAssets.generated.h"

// Reference assets store only authored/published identity, ownership, and display metadata.
// They never hold runtime handles, active firing state, variable values, or bus volumes.

UCLASS(BlueprintType)
class HARKENRUNTIME_API UHarkenPack : public UDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Identity")
	FHarkenObjectId ProjectId;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Identity")
	FString PackStableIdHex;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Identity")
	FString InitPackStableIdHex;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Display")
	FString DisplayName;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString Platform;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString Language;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString PublicationDirectory;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString PackFileName;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString CompanionFileName;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	int64 ContentRevision = 0;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString ContentHashHex;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString InitContentHashHex;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	int32 PackMetadataVersion = 0;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	bool bIsInitPack = false;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	bool bStale = false;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	TArray<TSoftObjectPtr<UHarkenPack>> Dependencies;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	TArray<FString> ExternalMediaFiles;

	bool TryGetPackStableId(uint64& OutStableId) const;
	bool TryGetInitPackStableId(uint64& OutStableId) const;
	bool TryGetContentHash(uint64& OutHash) const;
	bool TryGetInitContentHash(uint64& OutHash) const;

	static FString FormatHex64(uint64 Value);
	static bool ParseHex64(const FString& HexText, uint64& OutValue);

#if WITH_EDITOR
	virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& Context) override;
#endif
};

UCLASS(BlueprintType)
class HARKENRUNTIME_API UHarkenAction : public UDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Identity")
	FHarkenObjectId ProjectId;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Identity")
	FHarkenObjectId ActionId;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Display")
	FString DisplayName;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString PublicationDirectory;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	TSoftObjectPtr<UHarkenPack> OwningPack;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	int32 PackMetadataVersion = 0;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	bool bStale = false;

#if WITH_EDITOR
	virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& Context) override;
#endif
};

UCLASS(BlueprintType)
class HARKENRUNTIME_API UHarkenVariable : public UDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Identity")
	FHarkenObjectId ProjectId;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Identity")
	FHarkenObjectId VariableId;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Display")
	FString DisplayName;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString PublicationDirectory;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	TSoftObjectPtr<UHarkenPack> OwningPack;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	int32 PackMetadataVersion = 0;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Authoring")
	float RangeMin = 0.0f;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Authoring")
	float RangeMax = 1.0f;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Authoring")
	float DefaultValue = 0.0f;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Authoring")
	TArray<FHarkenVariableLabelInfo> Labels;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	bool bStale = false;

	UFUNCTION(BlueprintPure, Category = "Harken")
	bool FindLabelIdByName(const FString& LabelName, FHarkenObjectId& OutLabelId) const;

#if WITH_EDITOR
	virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& Context) override;
#endif
};

UCLASS(BlueprintType)
class HARKENRUNTIME_API UHarkenBus : public UDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Identity")
	FHarkenObjectId ProjectId;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Identity")
	FHarkenObjectId BusId;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Display")
	FString DisplayName;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	FString PublicationDirectory;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	TSoftObjectPtr<UHarkenPack> OwningPack;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	bool bIsMasterBus = false;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Harken|Publication")
	bool bStale = false;

#if WITH_EDITOR
	virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& Context) override;
#endif
};
