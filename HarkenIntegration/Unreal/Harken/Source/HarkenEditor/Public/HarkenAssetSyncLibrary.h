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

UENUM(BlueprintType)
enum class EHarkenCookClosureFileKind : uint8
{
	PackBinary,
	PackCompanion,
	ExternalMedia,
};

USTRUCT(BlueprintType)
struct HARKENEDITOR_API FHarkenCookClosureEntry
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	FString UfsRelativePath;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	FString SourcePackAssetPath;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	EHarkenCookClosureFileKind Kind = EHarkenCookClosureFileKind::PackBinary;
};

USTRUCT(BlueprintType)
struct HARKENEDITOR_API FHarkenCookClosureReport
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	bool bSucceeded = false;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	FString TargetPlatform;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	TArray<FString> PublicationDirectories;

	UPROPERTY(BlueprintReadOnly, Category = "Harken|Editor")
	TArray<FHarkenCookClosureEntry> StagedUfsFiles;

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

	// Collects and validates the target-platform published dependency closure (Init, referenced Packs,
	// paired Companion JSONs, and declared ExternalMediaFiles) from formal reference assets under TargetContentPath.
	UFUNCTION(BlueprintCallable, Category = "Harken|Editor")
	static bool CollectPublishedDependencyClosure(const FString& TargetContentPath, const FString& TargetPlatform,
		bool bCheckUfsStagingConfig, FHarkenCookClosureReport& OutReport);

	// Collects and validates the target-platform published dependency closure starting from an explicit set
	// of root reference assets (UHarkenAction, UHarkenVariable, UHarkenBus, or UHarkenPack).
	static bool CollectPublishedDependencyClosureFromAssets(TConstArrayView<const UObject*> RootReferenceAssets,
		const FString& TargetPlatform, bool bCheckUfsStagingConfig, FHarkenCookClosureReport& OutReport);
};
