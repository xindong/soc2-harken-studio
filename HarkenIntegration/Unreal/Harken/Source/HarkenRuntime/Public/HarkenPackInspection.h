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
	bool bUnchangedFromCache = false;
};

struct HARKENRUNTIME_API FHarkenInspectedDirectory
{
	FString RequestedDirectory;
	FString VirtualDirectory;
	bool bIsContentRelative = false;
	FHarkenObjectId ProjectId;
	uint64 InitPackStableId = 0;
	uint64 InitContentHash = 0;
	uint64 PeakInspectBufferBytes = 0;
	TArray<FHarkenInspectedPack> Packs;
	TArray<FHarkenInspectedVariable> Variables;
};

// Optional snapshot of an already-inspected active pack set. When passed to InspectDirectory,
// unchanged packs are verified via bounded 64 KiB streaming MD5 without allocating full-file
// buffers or calling Vn_InspectCanonicalPackV1 again.
struct HARKENRUNTIME_API FHarkenPackReuseCache
{
	FHarkenObjectId ProjectId;
	uint64 InitPackStableId = 0;
	uint64 InitContentHash = 0;
	TMap<FString, FHarkenInspectedPack> PacksByLowerFileName;
	TArray<FHarkenInspectedVariable> Variables;
};

namespace HarkenPackInspection
{
	HARKENRUNTIME_API bool QuerySupportedPackFormatRange(int32& OutOldest, int32& OutNewest, FString& OutError);

	// Explicitly composes <RootDirectory>/<Platform>[/<Language>] without guessing across platforms or languages.
	HARKENRUNTIME_API bool ResolvePublicationDirectory(const FString& RootDirectory,
		const FString& PlatformOverride, const FString& Language,
		FString& OutDirectory, FString& OutError);

	// Maps an Unreal platform or Ini platform name (e.g. "Win64", "Windows", "Mac", "Linux")
	// to the canonical Harken publication platform directory name ("Windows", "macOS", "Linux").
	HARKENRUNTIME_API FString MapUnrealPlatformToHarkenPlatform(const FString& PlatformName);

	// Maps a Harken platform name (e.g. "Windows", "macOS", "Linux") to the Unreal Ini platform name.
	HARKENRUNTIME_API FString MapHarkenPlatformToUnrealIniPlatform(const FString& PlatformName);

	// Explicitly remaps a stored publication directory "<Root>/<AssetPlatform>[/<Language>]" to TargetPlatform.
	// Returns false with OutError if TargetPlatform differs and StoredPublicationDirectory cannot be remapped cleanly.
	HARKENRUNTIME_API bool RemapPublicationDirectoryForPlatform(const FString& StoredPublicationDirectory,
		const FString& AssetPlatform, const FString& Language, const FString& TargetPlatform,
		FString& OutDirectory, FString& OutError);

#if WITH_EDITOR
	// Checks whether ContentRelativeDirectory is covered by [/Script/UnrealEd.ProjectPackagingSettings]
	// DirectoriesToAlwaysStageAsUFS for UnrealIniPlatformName.
	HARKENRUNTIME_API bool IsDirectoryCoveredByUfsStagingConfig(const FString& ContentRelativeDirectory,
		const FString& UnrealIniPlatformName, FString& OutError);
#endif

	// Reads and inspects a published pack directory through UFS and Vn_InspectCanonicalPackV1 (legal before Vn_Init).
	// Validates companion presence, packMetadataVersion compatibility, project consistency, and Init/Content lineage.
	// Inspects packs sequentially one at a time (releasing each content pack buffer immediately after Core inspection)
	// and computes MD5 digests incrementally during bounded 64 KiB chunk reads.
	HARKENRUNTIME_API bool InspectDirectory(const FString& Directory,
		FHarkenInspectedDirectory& OutResult, FString& OutError,
		const std::atomic<bool>* Abandoned = nullptr,
		const FHarkenPackReuseCache* ReuseCache = nullptr);
}
