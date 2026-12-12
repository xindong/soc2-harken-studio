#include "HarkenPackInspection.h"

#include "Algo/Sort.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HarkenFileSource.h"
#include "HarkenNative.h"
#include "HarkenSubsystem.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "Misc/SecureHash.h"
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

bool InspectDirectory(const FString& Directory,
	FHarkenInspectedDirectory& OutResult, FString& OutError,
	const std::atomic<bool>* Abandoned)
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

	TArray<TArray<uint8>> PackBuffers;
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

		TArray<uint8> Bytes;
		if (!HarkenFileSource::ReadFileBytes(Pack.VirtualPath, Bytes, OutError, Abandoned))
		{
			return false;
		}
		if (Bytes.IsEmpty())
		{
			OutError = FString::Printf(TEXT("Pack file %s is empty."), *Pack.VirtualPath);
			return false;
		}
		Pack.InspectedByteCount = static_cast<uint64>(Bytes.Num());
		OutResult.Packs.Add(MoveTemp(Pack));
		PackBuffers.Add(MoveTemp(Bytes));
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
		PackBuffers.Swap(0, InitIndex);
	}

	// Inspect Init first (and extract variable/label facts), then inspect each content pack against Init.
	TArray<VnPackVariableFactV1> VariableFacts;
	TArray<VnPackLabelFactV1> LabelFacts;

	for (int32 Index = 0; Index < OutResult.Packs.Num(); ++Index)
	{
		FHarkenInspectedPack& Pack = OutResult.Packs[Index];
		const TArray<uint8>& PackBytes = PackBuffers[Index];
		const TArray<uint8>& InitBytes = PackBuffers[0];

		VnPackInspectDescV1 Inspect{};
		Inspect.structSize = sizeof(Inspect);
		Inspect.pack = MakeSpan(PackBytes);
		if (!Pack.bInit)
		{
			Inspect.init = MakeSpan(InitBytes);
			Inspect.rootActionId = ToNativeId(Pack.RootActionId);
		}
		Inspect.maxInputBytes = static_cast<uint64>(PackBytes.Num()) + static_cast<uint64>(InitBytes.Num()) + 4096;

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
				if (Inspected == VN_OK && Pack.bInit && (Report.variableCount > 0 || Report.labelCount > 0))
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
				*Pack.VirtualPath, *DescribeInspectPackError(Native, Inspected));
			return false;
		}

		Pack.ProjectId = FromNativeId(Report.projectId);
		Pack.PackStableId = Report.packStableId;
		Pack.InitPackStableId = Pack.bInit ? Report.packStableId : Report.initPackStableId;
		Pack.ContentRevision = Report.contentRevision;
		Pack.ContentHash = Report.contentHash;
		Pack.InitContentHash = Pack.bInit ? Report.contentHash : Report.initContentHash;

		if (Pack.bInit)
		{
			OutResult.ProjectId = Pack.ProjectId;
			OutResult.InitPackStableId = Pack.PackStableId;
			OutResult.InitContentHash = Pack.ContentHash;
		}
		else
		{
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

		FMD5 Md5;
		Md5.Update(PackBytes.GetData(), PackBytes.Num());
		FMD5Hash Hash;
		Hash.Set(Md5);
		Pack.Digest = LexToString(Hash);
	}

	// Free inspection buffers before sorting or returning.
	PackBuffers.Empty();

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
