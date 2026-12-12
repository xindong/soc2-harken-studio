#pragma once

#include "CoreMinimal.h"
#include "HarkenTypes.h"
#include "Kismet/BlueprintFunctionLibrary.h"

#include "HarkenAssetSyncLibrary.generated.h"

UENUM(BlueprintType)
enum class EHarkenSyncSeverity : uint8
{
	Info,
	Warning,
	Error,
};

USTRUCT(BlueprintType)
struct HARKENEDITOR_API FHarkenSyncIssue
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	EHarkenSyncSeverity Severity = EHarkenSyncSeverity::Info;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	FString ObjectPath;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	FString Message;
};

USTRUCT(BlueprintType)
struct HARKENEDITOR_API FHarkenSyncReport
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	bool bSucceeded = false;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	FHarkenObjectId ProjectId;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	FString PublicationDirectory;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	FString Platform;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	FString Language;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	int32 CreatedCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	int32 UpdatedCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	int32 RenamedCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	int32 StaleMarkedCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	TArray<FHarkenSyncIssue> Issues;

	bool HasErrors() const;
	FString FormatSummary() const;
};

UCLASS()
class HARKENEDITOR_API UHarkenAssetSyncLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	// Imports or synchronizes UHarkenPack, UHarkenAction, UHarkenVariable, and UHarkenBus reference assets
	// from a published directory into TargetContentPath (e.g. "/Game/Harken/Assets").
	// Existing assets are matched strictly by stable Harken ID so display-name renames never break references.
	UFUNCTION(BlueprintCallable, Category = "Harken|Editor")
	static bool SyncPublishedDirectory(const FString& PublishedDirectory, const FString& Platform,
		const FString& Language, const FString& TargetContentPath, const FString& OptionalStudioProjectDir,
		bool bSavePackages, FHarkenSyncReport& OutReport);

	// Validates all Harken reference assets under TargetContentPath against ExpectedPublishedDirectory (if provided)
	// and the runtime's supported Pack format version range.
	UFUNCTION(BlueprintCallable, Category = "Harken|Editor")
	static bool ValidateHarkenAssets(const FString& TargetContentPath, const FString& ExpectedPublishedDirectory,
		FHarkenSyncReport& OutReport);
};
