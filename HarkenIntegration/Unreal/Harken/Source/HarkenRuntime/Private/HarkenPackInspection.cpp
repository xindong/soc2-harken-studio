#include "HarkenPackInspection.h"

#include "Algo/Sort.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HarkenFileSource.h"
#include "HarkenNative.h"
#include "HarkenSubsystem.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
VnObjectId ToNativeId(const FHarkenObjectId& Id)
{
	VnObjectId Native{};
	uint64 High = 0;
	uint64 Low = 0;
	if (Id.TryToParts(High, Low))
	{
		Native.high = High;
		Native.low = Low;
	}
	return Native;
}

FHarkenObjectId FromNativeId(const VnObjectId& Id)
{
	return FHarkenObjectId::FromParts(Id.high, Id.low);
}

VnPackByteSpan MakeSpan(const TArray<uint8>& Bytes)
{
	VnPackByteSpan Span{};
	Span.structSize = sizeof(Span);
	Span.bytes = Bytes.GetData();
	Span.byteCount = static_cast<uint64>(Bytes.Num());
	return Span;
}

FString DescribeInspectPackError(const FHarkenNative* Native, VnResult Code)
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

bool ValidatePathSegment(const FString& Segment, const TCHAR* Label, FString& OutError)
{
	if (Segment.Contains(TEXT("..")) || Segment.Contains(TEXT("/")) || Segment.Contains(TEXT("\\")))
	{
		OutError = FString::Printf(TEXT("Invalid %s segment '%s'."), Label, *Segment);
		return false;
	}
	return true;
}

struct FCompanionVariableMeta
{
	FString DisplayName;
	TMap<FHarkenObjectId, FString> LabelNames;
};

bool ParseCompanion(const FHarkenNative* Native, const FString& CompanionPath, bool bInit,
	int32& OutMetadataVersion, FHarkenObjectId& OutRootAction, FString& OutDisplayName,
	TMap<FHarkenObjectId, FCompanionVariableMeta>& OutVariables,
	FString& OutError, const std::atomic<bool>* Abandoned)
{
	FString CompanionText;
	if (!HarkenFileSource::ReadFileText(CompanionPath, CompanionText, OutError, Abandoned))
	{
		if (Abandoned == nullptr || !Abandoned->load())
		{
			OutError = FString::Printf(TEXT("Missing or unreadable companion JSON %s."), *CompanionPath);
		}
		return false;
	}

	TSharedPtr<FJsonObject> Companion;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(CompanionText), Companion) || !Companion.IsValid())
	{
		OutError = FString::Printf(TEXT("Malformed companion JSON %s."), *CompanionPath);
		return false;
	}

	double RawVersion = 0.0;
	if (!Companion->TryGetNumberField(TEXT("packMetadataVersion"), RawVersion) ||
		RawVersion < 0.0 || FMath::FloorToDouble(RawVersion) != RawVersion || RawVersion > static_cast<double>(MAX_uint32))
	{
		OutError = FString::Printf(TEXT("Companion %s is missing a valid integer packMetadataVersion."), *CompanionPath);
		return false;
	}

	const uint32 MetadataVersion = static_cast<uint32>(RawVersion);
	if (MetadataVersion < Native->PackFormatOldest || MetadataVersion > Native->PackFormatNewest)
	{
		OutError = FString::Printf(
			TEXT("Incompatible packMetadataVersion %u in %s; runtime supports %u..%u."),
			MetadataVersion, *CompanionPath, Native->PackFormatOldest, Native->PackFormatNewest);
		return false;
	}
	OutMetadataVersion = static_cast<int32>(MetadataVersion);

	if (bInit)
	{
		OutDisplayName = TEXT("Init");
		const TArray<TSharedPtr<FJsonValue>>* VariablesArray = nullptr;
		if (Companion->TryGetArrayField(TEXT("variables"), VariablesArray) && VariablesArray != nullptr)
		{
			for (const TSharedPtr<FJsonValue>& EntryValue : *VariablesArray)
			{
				const TSharedPtr<FJsonObject> Entry = EntryValue.IsValid() ? EntryValue->AsObject() : nullptr;
				if (!Entry.IsValid())
				{
					continue;
				}
				FString GuidText;
				if (!Entry->TryGetStringField(TEXT("guid"), GuidText))
				{
					continue;
				}
				FHarkenObjectId VariableId(GuidText);
				if (!VariableId.IsValid())
				{
					continue;
				}
				FCompanionVariableMeta Meta;
				Entry->TryGetStringField(TEXT("name"), Meta.DisplayName);
				const TArray<TSharedPtr<FJsonValue>>* LabelsArray = nullptr;
				if (Entry->TryGetArrayField(TEXT("labels"), LabelsArray) && LabelsArray != nullptr)
				{
					for (const TSharedPtr<FJsonValue>& LabelValue : *LabelsArray)
					{
						const TSharedPtr<FJsonObject> LabelObj = LabelValue.IsValid() ? LabelValue->AsObject() : nullptr;
						if (!LabelObj.IsValid())
						{
							continue;
						}
						FString LabelGuidText;
						FString LabelName;
						if (LabelObj->TryGetStringField(TEXT("guid"), LabelGuidText))
						{
							FHarkenObjectId LabelId(LabelGuidText);
							if (LabelId.IsValid())
							{
								LabelObj->TryGetStringField(TEXT("name"), LabelName);
								Meta.LabelNames.Add(LabelId, LabelName);
							}
						}
					}
				}
				OutVariables.Add(VariableId, MoveTemp(Meta));
			}
		}
	}
	else
	{
		FString ActionGuidText;
		if (!Companion->TryGetStringField(TEXT("guid"), ActionGuidText))
		{
			OutError = FString::Printf(TEXT("Cannot read the Action identity from %s."), *CompanionPath);
			return false;
		}
		OutRootAction = FHarkenObjectId(ActionGuidText);
		if (!OutRootAction.IsValid())
		{
			OutError = FString::Printf(TEXT("Cannot read the Action identity from %s."), *CompanionPath);
			return false;
		}
		if (!Companion->TryGetStringField(TEXT("name"), OutDisplayName) || OutDisplayName.TrimStartAndEnd().IsEmpty())
		{
			OutDisplayName = FPaths::GetBaseFilename(CompanionPath);
		}
	}
	return true;
}
}

namespace HarkenPackInspection
{
bool QuerySupportedPackFormatRange(int32& OutOldest, int32& OutNewest, FString& OutError)
{
	OutError.Reset();
	const FHarkenNative* Native = FHarkenNative::Load(OutError);
	if (Native == nullptr)
	{
		OutOldest = 0;
		OutNewest = 0;
		return false;
	}
	OutOldest = static_cast<int32>(Native->PackFormatOldest);
	OutNewest = static_cast<int32>(Native->PackFormatNewest);
	return true;
}

bool ResolvePublicationDirectory(const FString& RootDirectory,
	const FString& PlatformOverride, const FString& Language,
	FString& OutDirectory, FString& OutError)
{
	OutError.Reset();
	OutDirectory.Reset();

	const FString TrimmedRoot = RootDirectory.TrimStartAndEnd();
	if (TrimmedRoot.IsEmpty())
	{
		OutError = TEXT("Publication root directory must not be empty.");
		return false;
	}

	const FString Platform = PlatformOverride.TrimStartAndEnd().IsEmpty()
		? UHarkenSubsystem::GetDefaultPlatformDirectoryName()
		: PlatformOverride.TrimStartAndEnd();
	if (!ValidatePathSegment(Platform, TEXT("platform"), OutError))
	{
		return false;
	}

	FString Combined = FPaths::Combine(TrimmedRoot, Platform);
	const FString TrimmedLanguage = Language.TrimStartAndEnd();
	if (!TrimmedLanguage.IsEmpty())
	{
		if (!ValidatePathSegment(TrimmedLanguage, TEXT("language"), OutError))
		{
			return false;
		}
		Combined = FPaths::Combine(Combined, TrimmedLanguage);
	}
	FPaths::NormalizeDirectoryName(Combined);

	FString ResolvedVirtual;
	bool bIsContentRelative = false;
	if (!HarkenFileSource::ResolveContentPath(Combined, ResolvedVirtual, bIsContentRelative, OutError))
	{
		return false;
	}

	OutDirectory = Combined;
	return true;
}

FString MapUnrealPlatformToHarkenPlatform(const FString& PlatformName)
{
	const FString Trimmed = PlatformName.TrimStartAndEnd();
	if (Trimmed.IsEmpty())
	{
		return UHarkenSubsystem::GetDefaultPlatformDirectoryName();
	}
	if (Trimmed.Equals(TEXT("Win64"), ESearchCase::IgnoreCase) ||
		Trimmed.Equals(TEXT("Windows"), ESearchCase::IgnoreCase) ||
		Trimmed.StartsWith(TEXT("Windows"), ESearchCase::IgnoreCase))
	{
		return TEXT("Windows");
	}
	if (Trimmed.Equals(TEXT("Mac"), ESearchCase::IgnoreCase) ||
		Trimmed.Equals(TEXT("macOS"), ESearchCase::IgnoreCase) ||
		Trimmed.StartsWith(TEXT("Mac"), ESearchCase::IgnoreCase))
	{
		return TEXT("macOS");
	}
	if (Trimmed.Equals(TEXT("Linux"), ESearchCase::IgnoreCase) ||
		Trimmed.StartsWith(TEXT("Linux"), ESearchCase::IgnoreCase))
	{
		return TEXT("Linux");
	}
	return Trimmed;
}

FString MapHarkenPlatformToUnrealIniPlatform(const FString& PlatformName)
{
	const FString Canonical = MapUnrealPlatformToHarkenPlatform(PlatformName);
	if (Canonical.Equals(TEXT("Windows"), ESearchCase::IgnoreCase))
	{
		return TEXT("Windows");
	}
	if (Canonical.Equals(TEXT("macOS"), ESearchCase::IgnoreCase))
	{
		return TEXT("Mac");
	}
	if (Canonical.Equals(TEXT("Linux"), ESearchCase::IgnoreCase))
	{
		return TEXT("Linux");
	}
	return Canonical;
}

bool RemapPublicationDirectoryForPlatform(const FString& StoredPublicationDirectory,
	const FString& AssetPlatform, const FString& Language, const FString& TargetPlatform,
	FString& OutDirectory, FString& OutError)
{
	OutError.Reset();
	OutDirectory = StoredPublicationDirectory.TrimStartAndEnd();
	if (OutDirectory.IsEmpty())
	{
		OutError = TEXT("PublicationDirectory must not be empty.");
		return false;
	}

	const FString CanonicalTarget = MapUnrealPlatformToHarkenPlatform(TargetPlatform);
	const FString CanonicalAsset = AssetPlatform.TrimStartAndEnd().IsEmpty()
		? FString()
		: MapUnrealPlatformToHarkenPlatform(AssetPlatform);
	if (CanonicalAsset.IsEmpty() || CanonicalAsset.Equals(CanonicalTarget, ESearchCase::IgnoreCase))
	{
		OutDirectory.ReplaceInline(TEXT("\\"), TEXT("/"));
		while (OutDirectory.EndsWith(TEXT("/")))
		{
			OutDirectory.LeftChopInline(1);
		}
		return true;
	}

	FString Normalized = OutDirectory;
	Normalized.ReplaceInline(TEXT("\\"), TEXT("/"));
	while (Normalized.EndsWith(TEXT("/")))
	{
		Normalized.LeftChopInline(1);
	}

	const FString TrimmedAssetPlatform = AssetPlatform.TrimStartAndEnd();
	const FString TrimmedLanguage = Language.TrimStartAndEnd();
	const FString Suffix = TrimmedLanguage.IsEmpty()
		? (TEXT("/") + TrimmedAssetPlatform)
		: (TEXT("/") + TrimmedAssetPlatform + TEXT("/") + TrimmedLanguage);
	if (!Normalized.EndsWith(Suffix, ESearchCase::IgnoreCase))
	{
		OutError = FString::Printf(
			TEXT("Cannot remap publication directory '%s' from platform '%s' to '%s' (expected trailing '%s')."),
			*StoredPublicationDirectory, *TrimmedAssetPlatform, *CanonicalTarget, *Suffix);
		return false;
	}

	const FString Root = Normalized.Left(Normalized.Len() - Suffix.Len());
	if (Root.IsEmpty())
	{
		OutError = FString::Printf(
			TEXT("Cannot remap publication directory '%s': missing root directory before '%s'."),
			*StoredPublicationDirectory, *Suffix);
		return false;
	}

	return ResolvePublicationDirectory(Root, CanonicalTarget, TrimmedLanguage, OutDirectory, OutError);
}

#if WITH_EDITOR
bool IsDirectoryCoveredByUfsStagingConfig(const FString& ContentRelativeDirectory,
	const FString& UnrealIniPlatformName, FString& OutError)
{
	OutError.Reset();
	FString TargetRel = ContentRelativeDirectory.TrimStartAndEnd();
	TargetRel.ReplaceInline(TEXT("\\"), TEXT("/"));
	if (TargetRel.StartsWith(TEXT("/Game/"), ESearchCase::IgnoreCase))
	{
		TargetRel.RightChopInline(6);
	}
	while (TargetRel.StartsWith(TEXT("/")))
	{
		TargetRel.RightChopInline(1);
	}
	while (TargetRel.EndsWith(TEXT("/")))
	{
		TargetRel.LeftChopInline(1);
	}
	if (TargetRel.IsEmpty())
	{
		OutError = TEXT("Cannot verify UFS staging coverage for an empty directory.");
		return false;
	}

	const FString IniPlatform = MapHarkenPlatformToUnrealIniPlatform(UnrealIniPlatformName);
	FConfigCacheIni* PlatformConfig = FConfigCacheIni::ForPlatform(FName(*IniPlatform));
	if (PlatformConfig == nullptr)
	{
		PlatformConfig = GConfig;
	}
	if (PlatformConfig == nullptr)
	{
		OutError = FString::Printf(TEXT("Unable to load Game.ini config for platform '%s'."), *IniPlatform);
		return false;
	}

	TArray<FString> ConfiguredEntries;
	PlatformConfig->GetArray(
		TEXT("/Script/UnrealEd.ProjectPackagingSettings"),
		TEXT("DirectoriesToAlwaysStageAsUFS"),
		ConfiguredEntries,
		GGameIni);

	for (const FString& Entry : ConfiguredEntries)
	{
		FString StagedPath;
		TArray<FString> Parts;
		Entry.ParseIntoArray(Parts, TEXT("\""), false);
		if (Parts.Num() == 3)
		{
			StagedPath = Parts[1];
		}
		else if (Parts.Num() == 1)
		{
			StagedPath = Parts[0];
		}
		StagedPath.ReplaceInline(TEXT("\\"), TEXT("/"));
		while (StagedPath.StartsWith(TEXT("/")))
		{
			StagedPath.RightChopInline(1);
		}
		while (StagedPath.EndsWith(TEXT("/")))
		{
			StagedPath.LeftChopInline(1);
		}
		if (StagedPath.IsEmpty())
		{
			continue;
		}
		if (TargetRel.Equals(StagedPath, ESearchCase::IgnoreCase) ||
			TargetRel.StartsWith(StagedPath + TEXT("/"), ESearchCase::IgnoreCase))
		{
			return true;
		}
	}

	OutError = FString::Printf(
		TEXT("Publication directory '%s' is not covered by [/Script/UnrealEd.ProjectPackagingSettings] DirectoriesToAlwaysStageAsUFS for platform '%s'."),
		*TargetRel, *IniPlatform);
	return false;
}
#endif

bool InspectDirectory(const FString& Directory,
	FHarkenInspectedDirectory& OutResult, FString& OutError,
	const std::atomic<bool>* Abandoned,
	const FHarkenPackReuseCache* ReuseCache)
{
	OutError.Reset();
	OutResult = FHarkenInspectedDirectory();
	OutResult.RequestedDirectory = Directory;

	const FHarkenNative* Native = FHarkenNative::Load(OutError);
	if (Native == nullptr)
	{
		return false;
	}

	if (!HarkenFileSource::ResolveContentPath(Directory, OutResult.VirtualDirectory, OutResult.bIsContentRelative, OutError))
	{
		return false;
	}

	TArray<FString> FileNames;
	if (!HarkenFileSource::ListDirectoryFiles(OutResult.VirtualDirectory, FileNames, OutError))
	{
		return false;
	}

	TMap<FString, FString> PackFiles;
	TMap<FString, FString> CompanionFiles;
	TArray<FString> PackKeys;
	TArray<FString> CompanionKeys;

	for (const FString& FileName : FileNames)
	{
		const FString Extension = FPaths::GetExtension(FileName, false);
		const FString BaseName = FPaths::GetBaseFilename(FileName);
		const FString Key = BaseName.ToLower();
		if (Extension.Equals(TEXT("bytes"), ESearchCase::IgnoreCase))
		{
			PackFiles.Add(Key, FileName);
			PackKeys.Add(Key);
		}
		else if (Extension.Equals(TEXT("json"), ESearchCase::IgnoreCase))
		{
			CompanionFiles.Add(Key, FileName);
			CompanionKeys.Add(Key);
		}
	}

	PackKeys.Sort();
	CompanionKeys.Sort();

	// Reject orphan companion files whose corresponding .bytes pack is missing.
	for (const FString& CompanionKey : CompanionKeys)
	{
		if (!PackFiles.Contains(CompanionKey))
		{
			const FString CompanionPath = FPaths::Combine(OutResult.VirtualDirectory, CompanionFiles[CompanionKey]);
			FString CompanionText;
			TSharedPtr<FJsonObject> Json;
			if (HarkenFileSource::ReadFileText(CompanionPath, CompanionText, OutError, Abandoned) &&
				FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(CompanionText), Json) &&
				Json.IsValid() && Json->HasField(TEXT("packMetadataVersion")))
			{
				const FString ExpectedPackPath = FPaths::ChangeExtension(CompanionPath, TEXT("bytes"));
				OutError = FString::Printf(TEXT("Missing pack file %s for companion %s."), *ExpectedPackPath, *CompanionPath);
				return false;
			}
			if (Abandoned != nullptr && Abandoned->load())
			{
				OutError = TEXT("Content activation was cancelled.");
				return false;
			}
		}
	}

	// Phase 1: Validate all companion files and pairing before allocating any .bytes inspection buffer.
	TMap<FHarkenObjectId, FCompanionVariableMeta> CompanionVariables;
	for (const FString& PackKey : PackKeys)
	{
		if (Abandoned != nullptr && Abandoned->load())
		{
			OutError = TEXT("Content activation was cancelled.");
			return false;
		}

		const FString& PackFileName = PackFiles[PackKey];
		FHarkenInspectedPack Pack;
		Pack.PackFileName = PackFileName;
		Pack.VirtualPath = FPaths::Combine(OutResult.VirtualDirectory, PackFileName);
		Pack.bInit = (PackKey == TEXT("init"));

		const FString* CompanionFileName = CompanionFiles.Find(PackKey);
		if (CompanionFileName == nullptr)
		{
			const FString ExpectedCompanionPath = FPaths::ChangeExtension(Pack.VirtualPath, TEXT("json"));
			OutError = FString::Printf(TEXT("Missing companion JSON %s for pack %s."), *ExpectedCompanionPath, *Pack.VirtualPath);
			return false;
		}
		Pack.CompanionFileName = *CompanionFileName;

		const FString CompanionPath = FPaths::Combine(OutResult.VirtualDirectory, *CompanionFileName);
		if (!ParseCompanion(Native, CompanionPath, Pack.bInit, Pack.PackMetadataVersion, Pack.RootActionId,
				Pack.DisplayName, CompanionVariables, OutError, Abandoned))
		{
			return false;
		}
		OutResult.Packs.Add(MoveTemp(Pack));
	}

	const int32 InitIndex = OutResult.Packs.IndexOfByPredicate([](const FHarkenInspectedPack& Pack) { return Pack.bInit; });
	if (InitIndex == INDEX_NONE)
	{
		OutError = FString::Printf(TEXT("No Init.bytes in %s."), *OutResult.VirtualDirectory);
		return false;
	}
	if (InitIndex != 0)
	{
		OutResult.Packs.Swap(0, InitIndex);
	}

	auto MatchesCachedPack = [](const FHarkenInspectedPack& Candidate, const FHarkenInspectedPack& Cached) -> bool
	{
		return Candidate.bInit == Cached.bInit &&
			Candidate.InspectedByteCount == Cached.InspectedByteCount &&
			Candidate.Digest.Equals(Cached.Digest, ESearchCase::IgnoreCase) &&
			Candidate.PackMetadataVersion == Cached.PackMetadataVersion &&
			Candidate.RootActionId == Cached.RootActionId &&
			Candidate.CompanionFileName.Equals(Cached.CompanionFileName, ESearchCase::IgnoreCase) &&
			Candidate.DisplayName == Cached.DisplayName;
	};

	// Phase 2: Inspect Init.bytes (or reuse cached Init inspection via bounded 64 KiB streaming MD5).
	TArray<uint8> InitBytes;
	bool bInitReused = false;
	TArray<VnPackVariableFactV1> VariableFacts;
	TArray<VnPackLabelFactV1> LabelFacts;

	FHarkenInspectedPack& InitPack = OutResult.Packs[0];
	if (ReuseCache != nullptr && ReuseCache->InitPackStableId != 0)
	{
		const FString LowerInitName = InitPack.PackFileName.ToLower();
		if (const FHarkenInspectedPack* CachedInit = ReuseCache->PacksByLowerFileName.Find(LowerInitName))
		{
			uint64 StreamedByteCount = 0;
			FString StreamedDigest;
			if (!HarkenFileSource::ComputeFileDigest(InitPack.VirtualPath, StreamedByteCount, StreamedDigest, OutError, Abandoned))
			{
				return false;
			}
			if (StreamedByteCount == 0)
			{
				OutError = FString::Printf(TEXT("Pack file %s is empty."), *InitPack.VirtualPath);
				return false;
			}
			InitPack.InspectedByteCount = StreamedByteCount;
			InitPack.Digest = MoveTemp(StreamedDigest);
			if (MatchesCachedPack(InitPack, *CachedInit) &&
				CachedInit->PackStableId == ReuseCache->InitPackStableId &&
				CachedInit->ContentHash == ReuseCache->InitContentHash)
			{
				InitPack.ProjectId = CachedInit->ProjectId;
				InitPack.PackStableId = CachedInit->PackStableId;
				InitPack.InitPackStableId = CachedInit->InitPackStableId;
				InitPack.ContentRevision = CachedInit->ContentRevision;
				InitPack.ContentHash = CachedInit->ContentHash;
				InitPack.InitContentHash = CachedInit->InitContentHash;
				InitPack.bUnchangedFromCache = true;
				OutResult.ProjectId = InitPack.ProjectId;
				OutResult.InitPackStableId = InitPack.PackStableId;
				OutResult.InitContentHash = InitPack.ContentHash;
				bInitReused = true;
			}
		}
	}

	auto LoadInitBytesIfNeeded = [&]() -> bool
	{
		if (!InitBytes.IsEmpty())
		{
			return true;
		}
		FString ReadDigest;
		if (!HarkenFileSource::ReadFileBytesAndDigest(InitPack.VirtualPath, InitBytes, ReadDigest, OutError, Abandoned))
		{
			return false;
		}
		if (InitBytes.IsEmpty())
		{
			OutError = FString::Printf(TEXT("Pack file %s is empty."), *InitPack.VirtualPath);
			return false;
		}
		if (InitPack.InspectedByteCount != 0 &&
			(static_cast<uint64>(InitBytes.Num()) != InitPack.InspectedByteCount ||
			 !ReadDigest.Equals(InitPack.Digest, ESearchCase::IgnoreCase)))
		{
			OutError = FString::Printf(TEXT("Pack file %s changed during inspection."), *InitPack.VirtualPath);
			return false;
		}
		InitPack.InspectedByteCount = static_cast<uint64>(InitBytes.Num());
		InitPack.Digest = MoveTemp(ReadDigest);
		OutResult.PeakInspectBufferBytes = FMath::Max(OutResult.PeakInspectBufferBytes, static_cast<uint64>(InitBytes.Num()));
		return true;
	};

	if (!bInitReused)
	{
		if (!LoadInitBytesIfNeeded())
		{
			return false;
		}

		VnPackInspectDescV1 Inspect{};
		Inspect.structSize = sizeof(Inspect);
		Inspect.pack = MakeSpan(InitBytes);
		Inspect.maxInputBytes = static_cast<uint64>(InitBytes.Num()) + 4096;

		VnPackInspectReportV1 Report{};
		Report.structSize = sizeof(Report);

		VnResult Inspected = VN_OK;
		{
			HarkenInspectionsInProgress().fetch_add(1);
			ON_SCOPE_EXIT { HarkenInspectionsInProgress().fetch_sub(1); };
			{
				FScopeLock Lock(&HarkenCoreLock());
				if (Abandoned != nullptr && Abandoned->load())
				{
					OutError = TEXT("Content activation was cancelled.");
					return false;
				}
				Inspected = Native->InspectCanonicalPack(&Inspect, &Report);
				if (Inspected == VN_OK && (Report.variableCount > 0 || Report.labelCount > 0))
				{
					VariableFacts.SetNumZeroed(static_cast<int32>(Report.variableCount));
					LabelFacts.SetNumZeroed(static_cast<int32>(Report.labelCount));
					Inspect.variableCapacity = Report.variableCount;
					Inspect.labelCapacity = Report.labelCount;
					Inspect.variables = VariableFacts.GetData();
					Inspect.labels = LabelFacts.GetData();
					VnPackInspectReportV1 FullReport{};
					FullReport.structSize = sizeof(FullReport);
					Inspected = Native->InspectCanonicalPack(&Inspect, &FullReport);
					if (Inspected == VN_OK)
					{
						Report = FullReport;
					}
				}
			}
		}

		if (Inspected != VN_OK)
		{
			OutError = FString::Printf(TEXT("Inspecting %s failed: %s."),
				*InitPack.VirtualPath, *DescribeInspectPackError(Native, Inspected));
			return false;
		}

		InitPack.ProjectId = FromNativeId(Report.projectId);
		InitPack.PackStableId = Report.packStableId;
		InitPack.InitPackStableId = Report.packStableId;
		InitPack.ContentRevision = Report.contentRevision;
		InitPack.ContentHash = Report.contentHash;
		InitPack.InitContentHash = Report.contentHash;
		OutResult.ProjectId = InitPack.ProjectId;
		OutResult.InitPackStableId = InitPack.PackStableId;
		OutResult.InitContentHash = InitPack.ContentHash;
	}

	// Phase 3: Inspect each Content pack sequentially one at a time, releasing each pack buffer
	// immediately after Vn_InspectCanonicalPackV1 so peak memory stays bounded to Init + one pack
	// (or 64 KiB streaming MD5 only for unchanged cached packs).
	for (int32 Index = 1; Index < OutResult.Packs.Num(); ++Index)
	{
		if (Abandoned != nullptr && Abandoned->load())
		{
			OutError = TEXT("Content activation was cancelled.");
			return false;
		}

		FHarkenInspectedPack& Pack = OutResult.Packs[Index];
		if (bInitReused && ReuseCache != nullptr)
		{
			const FString LowerName = Pack.PackFileName.ToLower();
			if (const FHarkenInspectedPack* CachedPack = ReuseCache->PacksByLowerFileName.Find(LowerName))
			{
				uint64 StreamedByteCount = 0;
				FString StreamedDigest;
				if (!HarkenFileSource::ComputeFileDigest(Pack.VirtualPath, StreamedByteCount, StreamedDigest, OutError, Abandoned))
				{
					return false;
				}
				if (StreamedByteCount == 0)
				{
					OutError = FString::Printf(TEXT("Pack file %s is empty."), *Pack.VirtualPath);
					return false;
				}
				Pack.InspectedByteCount = StreamedByteCount;
				Pack.Digest = MoveTemp(StreamedDigest);
				if (MatchesCachedPack(Pack, *CachedPack) &&
					CachedPack->ProjectId == OutResult.ProjectId &&
					CachedPack->InitPackStableId == OutResult.InitPackStableId &&
					CachedPack->InitContentHash == OutResult.InitContentHash)
				{
					Pack.ProjectId = CachedPack->ProjectId;
					Pack.PackStableId = CachedPack->PackStableId;
					Pack.InitPackStableId = CachedPack->InitPackStableId;
					Pack.ContentRevision = CachedPack->ContentRevision;
					Pack.ContentHash = CachedPack->ContentHash;
					Pack.InitContentHash = CachedPack->InitContentHash;
					Pack.bUnchangedFromCache = true;
					continue;
				}
			}
		}

		if (!LoadInitBytesIfNeeded())
		{
			return false;
		}

		TArray<uint8> PackBytes;
		FString ReadDigest;
		if (!HarkenFileSource::ReadFileBytesAndDigest(Pack.VirtualPath, PackBytes, ReadDigest, OutError, Abandoned))
		{
			return false;
		}
		if (PackBytes.IsEmpty())
		{
			OutError = FString::Printf(TEXT("Pack file %s is empty."), *Pack.VirtualPath);
			return false;
		}
		Pack.InspectedByteCount = static_cast<uint64>(PackBytes.Num());
		Pack.Digest = MoveTemp(ReadDigest);

		const uint64 ActiveBufferBytes = static_cast<uint64>(InitBytes.Num()) + static_cast<uint64>(PackBytes.Num());
		OutResult.PeakInspectBufferBytes = FMath::Max(OutResult.PeakInspectBufferBytes, ActiveBufferBytes);

		VnPackInspectDescV1 Inspect{};
		Inspect.structSize = sizeof(Inspect);
		Inspect.pack = MakeSpan(PackBytes);
		Inspect.init = MakeSpan(InitBytes);
		Inspect.rootActionId = ToNativeId(Pack.RootActionId);
		Inspect.maxInputBytes = ActiveBufferBytes + 4096;

		VnPackInspectReportV1 Report{};
		Report.structSize = sizeof(Report);

		VnResult Inspected = VN_OK;
		{
			HarkenInspectionsInProgress().fetch_add(1);
			ON_SCOPE_EXIT { HarkenInspectionsInProgress().fetch_sub(1); };
			{
				// Held per pack so the update thread can run between packs.
				FScopeLock Lock(&HarkenCoreLock());
				if (Abandoned != nullptr && Abandoned->load())
				{
					OutError = TEXT("Content activation was cancelled.");
					return false;
				}
				Inspected = Native->InspectCanonicalPack(&Inspect, &Report);
			}
		}

		// Release this content pack's buffer immediately before validating or reading the next pack.
		PackBytes.Empty();

		if (Inspected != VN_OK)
		{
			OutError = FString::Printf(TEXT("Inspecting %s failed: %s."),
				*Pack.VirtualPath, *DescribeInspectPackError(Native, Inspected));
			return false;
		}

		Pack.ProjectId = FromNativeId(Report.projectId);
		Pack.PackStableId = Report.packStableId;
		Pack.InitPackStableId = Report.initPackStableId;
		Pack.ContentRevision = Report.contentRevision;
		Pack.ContentHash = Report.contentHash;
		Pack.InitContentHash = Report.initContentHash;

		const FHarkenObjectId InspectedRootAction = FromNativeId(Report.rootActionId);
		if (InspectedRootAction != Pack.RootActionId)
		{
			OutError = FString::Printf(
				TEXT("Companion/binary mismatch for %s: companion guid %s does not match pack rootActionId %s."),
				*Pack.VirtualPath, *Pack.RootActionId.ToCanonicalString(), *InspectedRootAction.ToCanonicalString());
			return false;
		}
		if (Pack.ProjectId != OutResult.ProjectId)
		{
			OutError = FString::Printf(
				TEXT("Project mismatch for %s: pack project %s does not match Init project %s."),
				*Pack.VirtualPath, *Pack.ProjectId.ToCanonicalString(), *OutResult.ProjectId.ToCanonicalString());
			return false;
		}
		if (Pack.InitPackStableId != OutResult.InitPackStableId || Pack.InitContentHash != OutResult.InitContentHash)
		{
			OutError = FString::Printf(
				TEXT("Pack generation mismatch for %s: binary does not match Init.bytes in %s."),
				*Pack.VirtualPath, *OutResult.VirtualDirectory);
			return false;
		}
	}

	InitBytes.Empty();

	if (bInitReused && ReuseCache != nullptr)
	{
		OutResult.Variables = ReuseCache->Variables;
		// Refresh companion-derived display/label names in case Init.json labels changed.
		for (FHarkenInspectedVariable& Var : OutResult.Variables)
		{
			if (const FCompanionVariableMeta* Meta = CompanionVariables.Find(Var.VariableId))
			{
				if (!Meta->DisplayName.IsEmpty())
				{
					Var.DisplayName = Meta->DisplayName;
				}
				for (FHarkenVariableLabelInfo& LabelInfo : Var.Labels)
				{
					if (const FString* FoundName = Meta->LabelNames.Find(LabelInfo.LabelId))
					{
						if (!FoundName->IsEmpty())
						{
							LabelInfo.DisplayName = *FoundName;
						}
					}
				}
			}
		}
	}
	else
	{
		// Merge inspected Variable facts with Init.json companion display names and label names.
		for (const VnPackVariableFactV1& Fact : VariableFacts)
		{
			FHarkenInspectedVariable Var;
			Var.VariableId = FromNativeId(Fact.variableId);
			Var.RangeMin = Fact.rangeMin;
			Var.RangeMax = Fact.rangeMax;
			Var.DefaultValue = Fact.defaultValue;

			const FCompanionVariableMeta* Meta = CompanionVariables.Find(Var.VariableId);
			Var.DisplayName = (Meta != nullptr && !Meta->DisplayName.IsEmpty())
				? Meta->DisplayName
				: Var.VariableId.ToCanonicalString();

			for (const VnPackLabelFactV1& LabelFact : LabelFacts)
			{
				if (FromNativeId(LabelFact.variableId) != Var.VariableId)
				{
					continue;
				}
				FHarkenVariableLabelInfo LabelInfo;
				LabelInfo.LabelId = FromNativeId(LabelFact.labelId);
				LabelInfo.Anchor = LabelFact.anchor;
				if (Meta != nullptr)
				{
					if (const FString* FoundName = Meta->LabelNames.Find(LabelInfo.LabelId))
					{
						LabelInfo.DisplayName = *FoundName;
					}
				}
				if (LabelInfo.DisplayName.IsEmpty())
				{
					LabelInfo.DisplayName = LabelInfo.LabelId.ToCanonicalString();
				}
				Var.Labels.Add(MoveTemp(LabelInfo));
			}

			OutResult.Variables.Add(MoveTemp(Var));
		}
	}

	// Include companion-only variables if Init.json declares any not yet reflected in VariableFacts.
	for (const TPair<FHarkenObjectId, FCompanionVariableMeta>& Pair : CompanionVariables)
	{
		const bool bAlreadyPresent = OutResult.Variables.ContainsByPredicate(
			[&Pair](const FHarkenInspectedVariable& Existing) { return Existing.VariableId == Pair.Key; });
		if (!bAlreadyPresent)
		{
			FHarkenInspectedVariable Var;
			Var.VariableId = Pair.Key;
			Var.DisplayName = Pair.Value.DisplayName.IsEmpty() ? Pair.Key.ToCanonicalString() : Pair.Value.DisplayName;
			for (const TPair<FHarkenObjectId, FString>& LabelPair : Pair.Value.LabelNames)
			{
				FHarkenVariableLabelInfo LabelInfo;
				LabelInfo.LabelId = LabelPair.Key;
				LabelInfo.DisplayName = LabelPair.Value.IsEmpty() ? LabelPair.Key.ToCanonicalString() : LabelPair.Value;
				Var.Labels.Add(MoveTemp(LabelInfo));
			}
			OutResult.Variables.Add(MoveTemp(Var));
		}
	}

	if (OutResult.Packs.Num() > 1)
	{
		Algo::Sort(MakeArrayView(OutResult.Packs.GetData() + 1, OutResult.Packs.Num() - 1),
			[](const FHarkenInspectedPack& Left, const FHarkenInspectedPack& Right) { return Left.PackStableId < Right.PackStableId; });
	}
	return true;
}
}
