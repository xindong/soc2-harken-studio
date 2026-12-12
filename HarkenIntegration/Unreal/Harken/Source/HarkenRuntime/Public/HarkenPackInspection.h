#pragma once

#include "CoreMinimal.h"
#include "HarkenTypes.h"

#include <atomic>

struct HARKENRUNTIME_API FHarkenInspectedVariable
{
	FHarkenObjectId VariableId;
	FString DisplayName;
	float RangeMin = 0.0f;
	float RangeMax = 1.0f;
	float DefaultValue = 0.0f;
	TArray<FHarkenVariableLabelInfo> Labels;
};

struct HARKENRUNTIME_API FHarkenInspectedPack
{
	FString VirtualPath;
	FString PackFileName;
	FString CompanionFileName;
	FString DisplayName;
	uint64 InspectedByteCount = 0;
	FHarkenObjectId ProjectId;
	FHarkenObjectId RootActionId;
	uint64 PackStableId = 0;
	uint64 InitPackStableId = 0;
	uint64 ContentRevision = 0;
	uint64 ContentHash = 0;
	uint64 InitContentHash = 0;
	int32 PackMetadataVersion = 0;
	FString Digest;
	bool bInit = false;
};

struct HARKENRUNTIME_API FHarkenInspectedDirectory
{
	FString RequestedDirectory;
	FString VirtualDirectory;
	bool bIsContentRelative = false;
	FHarkenObjectId ProjectId;
	uint64 InitPackStableId = 0;
	uint64 InitContentHash = 0;
	TArray<FHarkenInspectedPack> Packs;
	TArray<FHarkenInspectedVariable> Variables;
};

namespace HarkenPackInspection
{
	HARKENRUNTIME_API bool QuerySupportedPackFormatRange(int32& OutOldest, int32& OutNewest, FString& OutError);

	// Explicitly composes <RootDirectory>/<Platform>[/<Language>] without guessing across platforms or languages.
	HARKENRUNTIME_API bool ResolvePublicationDirectory(const FString& RootDirectory,
		const FString& PlatformOverride, const FString& Language,
		FString& OutDirectory, FString& OutError);

	// Reads and inspects a published pack directory through UFS and Vn_InspectCanonicalPackV1 (legal before Vn_Init).
	// Validates companion presence, packMetadataVersion compatibility, project consistency, and Init/Content lineage.
	HARKENRUNTIME_API bool InspectDirectory(const FString& Directory,
		FHarkenInspectedDirectory& OutResult, FString& OutError,
		const std::atomic<bool>* Abandoned = nullptr);
}
