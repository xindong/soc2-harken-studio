#include "HarkenAssets.h"

#include "Misc/Parse.h"

#if WITH_EDITOR
#include "Cooker/CookDependency.h"
#include "Cooker/CookEvents.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HarkenFileSource.h"
#include "HarkenLog.h"
#include "HarkenPackInspection.h"
#include "Interfaces/ITargetPlatform.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#endif

FString UHarkenPack::FormatHex64(uint64 Value)
{
	return FString::Printf(TEXT("%016llx"), static_cast<unsigned long long>(Value));
}

bool UHarkenPack::ParseHex64(const FString& HexText, uint64& OutValue)
{
	const FString Trimmed = HexText.TrimStartAndEnd();
	if (Trimmed.IsEmpty() || Trimmed.Len() > 16)
	{
		OutValue = 0;
		return false;
	}
	for (const TCHAR Ch : Trimmed)
	{
		if (!FChar::IsHexDigit(Ch))
		{
			OutValue = 0;
			return false;
		}
	}
	OutValue = FParse::HexNumber64(*Trimmed);
	return true;
}

bool UHarkenPack::TryGetPackStableId(uint64& OutStableId) const
{
	return ParseHex64(PackStableIdHex, OutStableId) && OutStableId != 0;
}

bool UHarkenPack::TryGetInitPackStableId(uint64& OutStableId) const
{
	return ParseHex64(InitPackStableIdHex, OutStableId) && OutStableId != 0;
}

bool UHarkenPack::TryGetContentHash(uint64& OutHash) const
{
	return ParseHex64(ContentHashHex, OutHash);
}

bool UHarkenPack::TryGetInitContentHash(uint64& OutHash) const
{
	return ParseHex64(InitContentHashHex, OutHash);
}

bool UHarkenVariable::FindLabelIdByName(const FString& LabelName, FHarkenObjectId& OutLabelId) const
{
	const FString Trimmed = LabelName.TrimStartAndEnd();
	if (Trimmed.IsEmpty())
	{
		return false;
	}
	for (const FHarkenVariableLabelInfo& Label : Labels)
	{
		if (Label.DisplayName.Equals(Trimmed, ESearchCase::IgnoreCase) && Label.LabelId.IsValid())
		{
			OutLabelId = Label.LabelId;
			return true;
		}
	}
	return false;
}

#if WITH_EDITOR
namespace
{
bool ContainsUnsafeRelativeSegment(const FString& RelativePath)
{
	FString Normalized = RelativePath.TrimStartAndEnd();
	Normalized.ReplaceInline(TEXT("\\"), TEXT("/"));
	if (Normalized.IsEmpty() || Normalized.StartsWith(TEXT("/")) || !FPaths::IsRelative(Normalized))
	{
		return true;
	}
	TArray<FString> Segments;
	Normalized.ParseIntoArray(Segments, TEXT("/"), true);
	for (const FString& Segment : Segments)
	{
		if (Segment == TEXT(".."))
		{
			return true;
		}
	}
	return false;
}

bool ValidateCookCompanionFile(const FString& CompanionPath, int32 FormatOldest, int32 FormatNewest, FString& OutError)
{
	OutError.Reset();
	if (!IFileManager::Get().FileExists(*CompanionPath))
	{
		OutError = FString::Printf(TEXT("Missing companion JSON file %s."), *CompanionPath);
		return false;
	}
	FString JsonText;
	if (!FFileHelper::LoadFileToString(JsonText, *CompanionPath))
	{
		OutError = FString::Printf(TEXT("Unreadable companion JSON file %s."), *CompanionPath);
		return false;
	}
	TSharedPtr<FJsonObject> Json;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(JsonText), Json) || !Json.IsValid())
	{
		OutError = FString::Printf(TEXT("Malformed companion JSON file %s."), *CompanionPath);
		return false;
	}
	double RawVersion = 0.0;
	if (!Json->TryGetNumberField(TEXT("packMetadataVersion"), RawVersion) ||
		RawVersion < 0.0 || FMath::FloorToDouble(RawVersion) != RawVersion || RawVersion > static_cast<double>(MAX_uint32))
	{
		OutError = FString::Printf(TEXT("Companion %s is missing a valid integer packMetadataVersion."), *CompanionPath);
		return false;
	}
	const int32 Version = static_cast<int32>(RawVersion);
	if (FormatOldest > 0 && FormatNewest >= FormatOldest && (Version < FormatOldest || Version > FormatNewest))
	{
		OutError = FString::Printf(
			TEXT("Companion %s uses incompatible packMetadataVersion %d; runtime supports %d..%d."),
			*CompanionPath, Version, FormatOldest, FormatNewest);
		return false;
	}
	return true;
}

void ValidateReferenceMetadataForCook(const UObject* Asset, bool bStale, const FHarkenObjectId& ProjectId,
	bool bRequireProjectId, int32 PackMetadataVersion, const TSoftObjectPtr<UHarkenPack>& OwningPack,
	bool bRequireOwningPack, UE::Cook::FCookEventContext& Context)
{
	const FString AssetPath = Asset->GetPathName();
	if (bStale)
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: refusing stale reference asset '%s'."), *AssetPath);
	}
	if (bRequireProjectId && !ProjectId.IsValid())
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: reference asset '%s' has no valid ProjectId."), *AssetPath);
	}

	int32 FormatOldest = 0;
	int32 FormatNewest = 0;
	FString FormatError;
	if (PackMetadataVersion > 0 &&
		HarkenPackInspection::QuerySupportedPackFormatRange(FormatOldest, FormatNewest, FormatError) &&
		(PackMetadataVersion < FormatOldest || PackMetadataVersion > FormatNewest))
	{
		UE_LOG(LogHarken, Error,
			TEXT("Harken Cook: reference asset '%s' uses incompatible packMetadataVersion %d; runtime supports %d..%d."),
			*AssetPath, PackMetadataVersion, FormatOldest, FormatNewest);
	}

	if (!OwningPack.IsNull())
	{
		Context.AddRuntimeDependency(OwningPack.ToSoftObjectPath());
	}
	else if (bRequireOwningPack)
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: reference asset '%s' has no OwningPack reference."), *AssetPath);
	}
}
}

void UHarkenPack::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& Context)
{
	Super::OnCookEvent(CookEvent, Context);
	if (CookEvent != UE::Cook::ECookEvent::PlatformCookDependencies || !Context.IsCooking())
	{
		return;
	}

	const FString AssetPath = GetPathName();
	if (bStale)
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: refusing stale UHarkenPack '%s'."), *AssetPath);
		return;
	}
	if (!ProjectId.IsValid())
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' has no valid ProjectId."), *AssetPath);
	}
	uint64 StableId = 0;
	if (!TryGetPackStableId(StableId))
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' has no valid PackStableId."), *AssetPath);
	}

	for (const TSoftObjectPtr<UHarkenPack>& Dependency : Dependencies)
	{
		if (!Dependency.IsNull())
		{
			Context.AddRuntimeDependency(Dependency.ToSoftObjectPath());
		}
	}

	int32 FormatOldest = 0;
	int32 FormatNewest = 0;
	FString FormatError;
	const bool bHasFormatRange = HarkenPackInspection::QuerySupportedPackFormatRange(FormatOldest, FormatNewest, FormatError);
	if (bHasFormatRange && PackMetadataVersion > 0 &&
		(PackMetadataVersion < FormatOldest || PackMetadataVersion > FormatNewest))
	{
		UE_LOG(LogHarken, Error,
			TEXT("Harken Cook: UHarkenPack '%s' uses incompatible packMetadataVersion %d; runtime supports %d..%d."),
			*AssetPath, PackMetadataVersion, FormatOldest, FormatNewest);
	}

	const ITargetPlatform* TargetPlatform = Context.GetTargetPlatform();
	const FString UnrealIniPlatform = TargetPlatform != nullptr ? TargetPlatform->IniPlatformName() : FString();
	const FString TargetHarkenPlatform = HarkenPackInspection::MapUnrealPlatformToHarkenPlatform(UnrealIniPlatform);

	FString TargetPublicationDir;
	FString RemapError;
	if (!HarkenPackInspection::RemapPublicationDirectoryForPlatform(
			PublicationDirectory, Platform, Language, TargetHarkenPlatform, TargetPublicationDir, RemapError))
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' platform remap failed: %s"), *AssetPath, *RemapError);
		return;
	}

	FString VirtualDir;
	bool bIsContentRelative = false;
	FString ResolveError;
	if (!HarkenFileSource::ResolveContentPath(TargetPublicationDir, VirtualDir, bIsContentRelative, ResolveError))
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' invalid publication path '%s': %s"),
			*AssetPath, *TargetPublicationDir, *ResolveError);
		return;
	}
	if (!bIsContentRelative)
	{
		UE_LOG(LogHarken, Error,
			TEXT("Harken Cook: UHarkenPack '%s' publication directory '%s' must be relative to Project Content."),
			*AssetPath, *TargetPublicationDir);
		return;
	}

	const FString FullDir = FPaths::ConvertRelativePathToFull(VirtualDir);
	auto CheckPairedUnit = [&](const FString& BinaryName, const FString& CompanionName, const TCHAR* Label)
	{
		if (BinaryName.IsEmpty() || CompanionName.IsEmpty() ||
			ContainsUnsafeRelativeSegment(BinaryName) || ContainsUnsafeRelativeSegment(CompanionName))
		{
			UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' has invalid %s file names ('%s', '%s')."),
				*AssetPath, Label, *BinaryName, *CompanionName);
			return;
		}
		const FString BinaryPath = FPaths::Combine(FullDir, BinaryName);
		const FString CompanionPath = FPaths::Combine(FullDir, CompanionName);
		Context.AddSaveBuildDependency(UE::Cook::FCookDependency::File(BinaryPath));
		Context.AddSaveBuildDependency(UE::Cook::FCookDependency::File(CompanionPath));

		const int64 BinarySize = IFileManager::Get().FileSize(*BinaryPath);
		if (BinarySize <= 0)
		{
			UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' missing or empty %s binary '%s'."),
				*AssetPath, Label, *BinaryPath);
		}
		FString CompanionError;
		if (!ValidateCookCompanionFile(CompanionPath, bHasFormatRange ? FormatOldest : 0, bHasFormatRange ? FormatNewest : 0, CompanionError))
		{
			UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' %s companion invalid: %s"),
				*AssetPath, Label, *CompanionError);
		}
	};

	CheckPairedUnit(PackFileName, CompanionFileName, TEXT("pack"));
	if (!bIsInitPack)
	{
		CheckPairedUnit(TEXT("Init.bytes"), TEXT("Init.json"), TEXT("Init prerequisite"));
	}

	for (const FString& MediaRelPath : ExternalMediaFiles)
	{
		if (ContainsUnsafeRelativeSegment(MediaRelPath))
		{
			UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' has unsafe ExternalMediaFiles entry '%s'."),
				*AssetPath, *MediaRelPath);
			continue;
		}
		const FString MediaFullPath = FPaths::Combine(FullDir, MediaRelPath);
		Context.AddSaveBuildDependency(UE::Cook::FCookDependency::File(MediaFullPath));
		if (IFileManager::Get().FileSize(*MediaFullPath) <= 0)
		{
			UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' missing or empty external media '%s'."),
				*AssetPath, *MediaFullPath);
		}
	}

	FString StageConfigError;
	if (!HarkenPackInspection::IsDirectoryCoveredByUfsStagingConfig(TargetPublicationDir, TargetHarkenPlatform, StageConfigError))
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenPack '%s' staging gap: %s"), *AssetPath, *StageConfigError);
	}
}

void UHarkenAction::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& Context)
{
	Super::OnCookEvent(CookEvent, Context);
	if (CookEvent != UE::Cook::ECookEvent::PlatformCookDependencies || !Context.IsCooking())
	{
		return;
	}
	if (!ActionId.IsValid())
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenAction '%s' has no valid ActionId."), *GetPathName());
	}
	ValidateReferenceMetadataForCook(this, bStale, ProjectId, true, PackMetadataVersion, OwningPack, true, Context);
}

void UHarkenVariable::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& Context)
{
	Super::OnCookEvent(CookEvent, Context);
	if (CookEvent != UE::Cook::ECookEvent::PlatformCookDependencies || !Context.IsCooking())
	{
		return;
	}
	if (!VariableId.IsValid())
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenVariable '%s' has no valid VariableId."), *GetPathName());
	}
	ValidateReferenceMetadataForCook(this, bStale, ProjectId, true, PackMetadataVersion, OwningPack, true, Context);
}

void UHarkenBus::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& Context)
{
	Super::OnCookEvent(CookEvent, Context);
	if (CookEvent != UE::Cook::ECookEvent::PlatformCookDependencies || !Context.IsCooking())
	{
		return;
	}
	if (!BusId.IsValid())
	{
		UE_LOG(LogHarken, Error, TEXT("Harken Cook: UHarkenBus '%s' has no valid BusId."), *GetPathName());
	}
	ValidateReferenceMetadataForCook(this, bStale, ProjectId, !bIsMasterBus, 0, OwningPack, false, Context);
}
#endif // WITH_EDITOR
