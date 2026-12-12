#include "HarkenAssetSyncLibrary.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HarkenAssets.h"
#include "HarkenPackInspection.h"
#include "HarkenSubsystem.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

namespace
{
void AddIssue(FHarkenSyncReport& Report, EHarkenSyncSeverity Severity, const FString& ObjectPath, const FString& Message)
{
	FHarkenSyncIssue Issue;
	Issue.Severity = Severity;
	Issue.ObjectPath = ObjectPath;
	Issue.Message = Message;
	Report.Issues.Add(MoveTemp(Issue));
}

FString NormalizeContentPackagePath(const FString& InPath)
{
	FString Path = InPath.TrimStartAndEnd();
	Path.ReplaceInline(TEXT("\\"), TEXT("/"));
	while (Path.EndsWith(TEXT("/")))
	{
		Path.LeftChopInline(1);
	}
	return Path;
}

FString SanitizeAssetObjectName(const FString& Prefix, const FString& RawName, const FString& StableSuffix)
{
	FString Clean;
	Clean.Reserve(RawName.Len());
	for (const TCHAR Ch : RawName)
	{
		if (FChar::IsAlnum(Ch) || Ch == TEXT('_'))
		{
			Clean.AppendChar(Ch);
		}
		else if (Ch == TEXT(' ') || Ch == TEXT('-') || Ch == TEXT('.'))
		{
			Clean.AppendChar(TEXT('_'));
		}
	}
	while (Clean.Contains(TEXT("__")))
	{
		Clean.ReplaceInline(TEXT("__"), TEXT("_"));
	}
	Clean.TrimCharInline(TEXT('_'), nullptr);
	if (Clean.IsEmpty())
	{
		Clean = StableSuffix;
	}
	return Prefix + Clean;
}

template <typename AssetType>
AssetType* CreateReferenceAsset(const FString& FolderPackagePath, const FString& DesiredName,
	const FString& FallbackSuffix, TArray<UPackage*>& DirtyPackages, FHarkenSyncReport& Report)
{
	FString AssetName = DesiredName;
	FString PackageName = FolderPackagePath + TEXT("/") + AssetName;
	if (FindPackage(nullptr, *PackageName) != nullptr || FPackageName::DoesPackageExist(PackageName))
	{
		AssetName = DesiredName + TEXT("_") + FallbackSuffix;
		PackageName = FolderPackagePath + TEXT("/") + AssetName;
	}

	UPackage* Package = CreatePackage(*PackageName);
	if (Package == nullptr)
	{
		AddIssue(Report, EHarkenSyncSeverity::Error, PackageName,
			FString::Printf(TEXT("Failed to create package %s."), *PackageName));
		return nullptr;
	}
	Package->FullyLoad();

	AssetType* Asset = NewObject<AssetType>(Package, AssetType::StaticClass(), FName(*AssetName), RF_Public | RF_Standalone);
	if (Asset == nullptr)
	{
		AddIssue(Report, EHarkenSyncSeverity::Error, PackageName,
			FString::Printf(TEXT("Failed to create asset %s."), *AssetName));
		return nullptr;
	}

	FAssetRegistryModule::AssetCreated(Asset);
	Package->MarkPackageDirty();
	DirtyPackages.AddUnique(Package);
	++Report.CreatedCount;
	return Asset;
}

struct FStudioBusDescriptor
{
	FHarkenObjectId BusId;
	FString DisplayName;
	bool bIsMasterBus = false;
};

void CollectStudioBusses(const FString& OptionalStudioProjectDir, TArray<FStudioBusDescriptor>& OutBusses, FHarkenSyncReport& Report)
{
	FStudioBusDescriptor Master;
	Master.BusId = FHarkenObjectId::MasterBusId();
	Master.DisplayName = TEXT("Master Bus");
	Master.bIsMasterBus = true;
	OutBusses.Add(MoveTemp(Master));

	const FString TrimmedDir = OptionalStudioProjectDir.TrimStartAndEnd();
	if (TrimmedDir.IsEmpty())
	{
		return;
	}
	const FString BussesDir = FPaths::Combine(TrimmedDir, TEXT("Busses"));
	if (!IFileManager::Get().DirectoryExists(*BussesDir))
	{
		return;
	}

	TArray<FString> FoundFiles;
	IFileManager::Get().FindFiles(FoundFiles, *FPaths::Combine(BussesDir, TEXT("*.vp")), true, false);
	FoundFiles.Sort();

	for (const FString& FileName : FoundFiles)
	{
		const FString FullPath = FPaths::Combine(BussesDir, FileName);
		FString JsonText;
		if (!FFileHelper::LoadFileToString(JsonText, *FullPath))
		{
			AddIssue(Report, EHarkenSyncSeverity::Warning, FullPath, TEXT("Could not read Studio bus file."));
			continue;
		}
		TSharedPtr<FJsonObject> Json;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(JsonText), Json) || !Json.IsValid())
		{
			AddIssue(Report, EHarkenSyncSeverity::Warning, FullPath, TEXT("Malformed JSON in Studio bus file."));
			continue;
		}
		const TSharedPtr<FJsonObject>* ContentObjPtr = nullptr;
		const TSharedPtr<FJsonObject> BusObj =
			(Json->TryGetObjectField(TEXT("content"), ContentObjPtr) && ContentObjPtr != nullptr && ContentObjPtr->IsValid())
			? *ContentObjPtr
			: Json;

		FString GuidText;
		if (!BusObj->TryGetStringField(TEXT("guid"), GuidText))
		{
			continue;
		}
		FHarkenObjectId BusId(GuidText);
		if (!BusId.IsValid() || BusId == FHarkenObjectId::MasterBusId())
		{
			continue;
		}
		FString Name;
		if (!BusObj->TryGetStringField(TEXT("name"), Name) || Name.TrimStartAndEnd().IsEmpty())
		{
			Name = FPaths::GetBaseFilename(FileName);
		}
		FStudioBusDescriptor Desc;
		Desc.BusId = BusId;
		Desc.DisplayName = Name;
		Desc.bIsMasterBus = false;
		OutBusses.Add(MoveTemp(Desc));
	}
}

bool SaveDirtyPackages(const TArray<UPackage*>& Packages, FHarkenSyncReport& Report)
{
	bool bAllSaved = true;
	for (UPackage* Package : Packages)
	{
		if (Package == nullptr)
		{
			continue;
		}
		const FString PackageFilename = FPackageName::LongPackageNameToFilename(
			Package->GetName(), FPackageName::GetAssetPackageExtension());
		FSavePackageArgs SaveArgs;
		SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
		SaveArgs.SaveFlags = SAVE_None;
		UObject* MainAsset = Package->FindAssetInPackage();
		if (!UPackage::SavePackage(Package, MainAsset, *PackageFilename, SaveArgs))
		{
			AddIssue(Report, EHarkenSyncSeverity::Error, Package->GetName(),
				FString::Printf(TEXT("Failed to save package %s to %s."), *Package->GetName(), *PackageFilename));
			bAllSaved = false;
		}
	}
	return bAllSaved;
}

void GatherExistingAssets(const FString& TargetContentPath,
	TArray<UHarkenPack*>& OutPacks,
	TArray<UHarkenAction*>& OutActions,
	TArray<UHarkenVariable*>& OutVariables,
	TArray<UHarkenBus*>& OutBusses)
{
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();

	TArray<FAssetData> AssetDataList;
	AssetRegistry.GetAssetsByPath(FName(*TargetContentPath), AssetDataList, true);

	for (const FAssetData& Data : AssetDataList)
	{
		if (Data.AssetClassPath == UHarkenPack::StaticClass()->GetClassPathName())
		{
			if (UHarkenPack* Pack = Cast<UHarkenPack>(Data.GetAsset()))
			{
				OutPacks.AddUnique(Pack);
			}
		}
		else if (Data.AssetClassPath == UHarkenAction::StaticClass()->GetClassPathName())
		{
			if (UHarkenAction* Action = Cast<UHarkenAction>(Data.GetAsset()))
			{
				OutActions.AddUnique(Action);
			}
		}
		else if (Data.AssetClassPath == UHarkenVariable::StaticClass()->GetClassPathName())
		{
			if (UHarkenVariable* Variable = Cast<UHarkenVariable>(Data.GetAsset()))
			{
				OutVariables.AddUnique(Variable);
			}
		}
		else if (Data.AssetClassPath == UHarkenBus::StaticClass()->GetClassPathName())
		{
			if (UHarkenBus* Bus = Cast<UHarkenBus>(Data.GetAsset()))
			{
				OutBusses.AddUnique(Bus);
			}
		}
	}
}
}

bool FHarkenSyncReport::HasErrors() const
{
	for (const FHarkenSyncIssue& Issue : Issues)
	{
		if (Issue.Severity == EHarkenSyncSeverity::Error)
		{
			return true;
		}
	}
	return false;
}

FString FHarkenSyncReport::FormatSummary() const
{
	int32 ErrorCount = 0;
	int32 WarningCount = 0;
	for (const FHarkenSyncIssue& Issue : Issues)
	{
		if (Issue.Severity == EHarkenSyncSeverity::Error) { ++ErrorCount; }
		else if (Issue.Severity == EHarkenSyncSeverity::Warning) { ++WarningCount; }
	}
	return FString::Printf(
		TEXT("succeeded=%d project=%s dir=%s created=%d updated=%d renamed=%d stale=%d warnings=%d errors=%d"),
		bSucceeded ? 1 : 0, *ProjectId.ToCanonicalString(), *PublicationDirectory,
		CreatedCount, UpdatedCount, RenamedCount, StaleMarkedCount, WarningCount, ErrorCount);
}

bool UHarkenAssetSyncLibrary::SyncPublishedDirectory(const FString& PublishedDirectory, const FString& Platform,
	const FString& Language, const FString& TargetContentPath, const FString& OptionalStudioProjectDir,
	bool bSavePackages, FHarkenSyncReport& OutReport)
{
	OutReport = FHarkenSyncReport();
	OutReport.PublicationDirectory = PublishedDirectory;
	OutReport.Platform = Platform.TrimStartAndEnd().IsEmpty()
		? UHarkenSubsystem::GetDefaultPlatformDirectoryName()
		: Platform.TrimStartAndEnd();
	OutReport.Language = Language.TrimStartAndEnd();

	const FString NormalizedTarget = NormalizeContentPackagePath(TargetContentPath);
	if (!FPackageName::IsValidLongPackageName(NormalizedTarget))
	{
		AddIssue(OutReport, EHarkenSyncSeverity::Error, TargetContentPath,
			FString::Printf(TEXT("Invalid Unreal content package path '%s'."), *TargetContentPath));
		return false;
	}

	// Normalize PublicationDirectory stored on assets so Content-relative UFS paths are always persisted
	// and unportable absolute filesystem paths outside Content/ or traversal segments are rejected.
	FString StoredPublicationDir = PublishedDirectory.TrimStartAndEnd();
	StoredPublicationDir.ReplaceInline(TEXT("\\"), TEXT("/"));
	while (StoredPublicationDir.EndsWith(TEXT("/")))
	{
		StoredPublicationDir.LeftChopInline(1);
	}
	if (StoredPublicationDir.Equals(TEXT("/Game"), ESearchCase::IgnoreCase))
	{
		AddIssue(OutReport, EHarkenSyncSeverity::Error, PublishedDirectory,
			TEXT("Published directory cannot be the Content root '/Game'; specify a publication subdirectory."));
		return false;
	}
	if (StoredPublicationDir.StartsWith(TEXT("/Game/"), ESearchCase::IgnoreCase))
	{
		StoredPublicationDir = StoredPublicationDir.Mid(6);
	}
	else if (!FPaths::IsRelative(StoredPublicationDir))
	{
		FString FullContentDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir());
		FPaths::NormalizeDirectoryName(FullContentDir);
		if (!FullContentDir.EndsWith(TEXT("/")))
		{
			FullContentDir += TEXT("/");
		}
		FString FullInput = FPaths::ConvertRelativePathToFull(StoredPublicationDir);
		FPaths::NormalizeDirectoryName(FullInput);
		if (FullInput.StartsWith(FullContentDir, ESearchCase::IgnoreCase))
		{
			StoredPublicationDir = FullInput.Mid(FullContentDir.Len());
		}
		else if (bSavePackages)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, PublishedDirectory,
				FString::Printf(
					TEXT("Cannot save Harken assets referencing absolute path '%s' outside ProjectContentDir. Place published packs under Content/."),
					*PublishedDirectory));
			return false;
		}
		else
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Warning, PublishedDirectory,
				TEXT("Published directory is outside ProjectContentDir; storing path for transient sync only."));
			StoredPublicationDir = FullInput;
		}
	}
	else
	{
		TArray<FString> Segments;
		StoredPublicationDir.ParseIntoArray(Segments, TEXT("/"), true);
		for (const FString& Segment : Segments)
		{
			if (Segment == TEXT(".."))
			{
				AddIssue(OutReport, EHarkenSyncSeverity::Error, PublishedDirectory,
					FString::Printf(TEXT("Published directory '%s' must not contain parent-directory traversal ('..')."),
						*PublishedDirectory));
				return false;
			}
		}
	}
	OutReport.PublicationDirectory = StoredPublicationDir;

	FHarkenInspectedDirectory Inspected;
	FString InspectError;
	if (!HarkenPackInspection::InspectDirectory(PublishedDirectory, Inspected, InspectError))
	{
		AddIssue(OutReport, EHarkenSyncSeverity::Error, PublishedDirectory, InspectError);
		return false;
	}
	OutReport.ProjectId = Inspected.ProjectId;

	TArray<UHarkenPack*> ExistingPacks;
	TArray<UHarkenAction*> ExistingActions;
	TArray<UHarkenVariable*> ExistingVariables;
	TArray<UHarkenBus*> ExistingBusses;
	GatherExistingAssets(NormalizedTarget, ExistingPacks, ExistingActions, ExistingVariables, ExistingBusses);

	// Reject cross-project sync into a target folder that already holds non-stale assets from another project.
	for (const UHarkenPack* Pack : ExistingPacks)
	{
		if (!Pack->bStale && Pack->ProjectId.IsValid() && Pack->ProjectId != Inspected.ProjectId)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Pack->GetPathName(),
				FString::Printf(TEXT("Project mismatch: existing pack belongs to project %s, published directory is project %s."),
					*Pack->ProjectId.ToCanonicalString(), *Inspected.ProjectId.ToCanonicalString()));
			return false;
		}
	}
	for (const UHarkenAction* Action : ExistingActions)
	{
		if (!Action->bStale && Action->ProjectId.IsValid() && Action->ProjectId != Inspected.ProjectId)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Action->GetPathName(),
				FString::Printf(TEXT("Project mismatch: existing Action belongs to project %s, published directory is project %s."),
					*Action->ProjectId.ToCanonicalString(), *Inspected.ProjectId.ToCanonicalString()));
			return false;
		}
	}

	TMap<uint64, UHarkenPack*> PacksByStableId;
	for (UHarkenPack* Pack : ExistingPacks)
	{
		uint64 StableId = 0;
		if (Pack->TryGetPackStableId(StableId))
		{
			PacksByStableId.Add(StableId, Pack);
		}
	}
	TMap<FHarkenObjectId, UHarkenAction*> ActionsById;
	for (UHarkenAction* Action : ExistingActions)
	{
		if (Action->ActionId.IsValid())
		{
			ActionsById.Add(Action->ActionId, Action);
		}
	}
	TMap<FHarkenObjectId, UHarkenVariable*> VariablesById;
	for (UHarkenVariable* Variable : ExistingVariables)
	{
		if (Variable->VariableId.IsValid())
		{
			VariablesById.Add(Variable->VariableId, Variable);
		}
	}
	TMap<FHarkenObjectId, UHarkenBus*> BussesById;
	for (UHarkenBus* Bus : ExistingBusses)
	{
		if (Bus->BusId.IsValid())
		{
			BussesById.Add(Bus->BusId, Bus);
		}
	}

	TArray<UPackage*> DirtyPackages;
	TSet<UHarkenPack*> TouchedPacks;
	TSet<UHarkenAction*> TouchedActions;
	TSet<UHarkenVariable*> TouchedVariables;
	TSet<UHarkenBus*> TouchedBusses;

	const FString PacksFolder = NormalizedTarget + TEXT("/Packs");
	const FString ActionsFolder = NormalizedTarget + TEXT("/Actions");
	const FString VariablesFolder = NormalizedTarget + TEXT("/Variables");
	const FString BussesFolder = NormalizedTarget + TEXT("/Busses");

	UHarkenPack* InitPackAsset = nullptr;
	TMap<uint64, UHarkenPack*> SyncedPacksByStableId;

	for (const FHarkenInspectedPack& PackInfo : Inspected.Packs)
	{
		const FString StableHex = UHarkenPack::FormatHex64(PackInfo.PackStableId);
		UHarkenPack* PackAsset = PacksByStableId.FindRef(PackInfo.PackStableId);
		const bool bCreated = (PackAsset == nullptr);
		if (bCreated)
		{
			const FString DesiredName = SanitizeAssetObjectName(TEXT("HP_"), PackInfo.DisplayName, StableHex.Right(8));
			PackAsset = CreateReferenceAsset<UHarkenPack>(PacksFolder, DesiredName, StableHex.Right(8), DirtyPackages, OutReport);
			if (PackAsset == nullptr)
			{
				continue;
			}
		}
		else
		{
			if (!PackAsset->DisplayName.IsEmpty() && PackAsset->DisplayName != PackInfo.DisplayName)
			{
				++OutReport.RenamedCount;
			}
			++OutReport.UpdatedCount;
		}

		PackAsset->ProjectId = PackInfo.ProjectId;
		PackAsset->PackStableIdHex = StableHex;
		PackAsset->InitPackStableIdHex = UHarkenPack::FormatHex64(PackInfo.InitPackStableId);
		PackAsset->DisplayName = PackInfo.DisplayName;
		PackAsset->Platform = OutReport.Platform;
		PackAsset->Language = OutReport.Language;
		PackAsset->PublicationDirectory = StoredPublicationDir;
		PackAsset->PackFileName = PackInfo.PackFileName;
		PackAsset->CompanionFileName = PackInfo.CompanionFileName;
		PackAsset->ContentRevision = static_cast<int64>(PackInfo.ContentRevision);
		PackAsset->ContentHashHex = UHarkenPack::FormatHex64(PackInfo.ContentHash);
		PackAsset->InitContentHashHex = UHarkenPack::FormatHex64(PackInfo.InitContentHash);
		PackAsset->PackMetadataVersion = PackInfo.PackMetadataVersion;
		PackAsset->bIsInitPack = PackInfo.bInit;
		PackAsset->bStale = false;
		PackAsset->Dependencies.Reset();
		if (!PackInfo.bInit && InitPackAsset != nullptr)
		{
			PackAsset->Dependencies.Add(InitPackAsset);
		}
		PackAsset->MarkPackageDirty();
		DirtyPackages.AddUnique(PackAsset->GetOutermost());

		if (PackInfo.bInit)
		{
			InitPackAsset = PackAsset;
		}
		SyncedPacksByStableId.Add(PackInfo.PackStableId, PackAsset);
		TouchedPacks.Add(PackAsset);
	}

	// Sync root Actions from each content pack, matching strictly by ActionId so renames preserve references.
	for (const FHarkenInspectedPack& PackInfo : Inspected.Packs)
	{
		if (PackInfo.bInit || !PackInfo.RootActionId.IsValid())
		{
			continue;
		}
		UHarkenPack* OwningPack = SyncedPacksByStableId.FindRef(PackInfo.PackStableId);
		UHarkenAction* ActionAsset = ActionsById.FindRef(PackInfo.RootActionId);
		const bool bCreated = (ActionAsset == nullptr);
		if (bCreated)
		{
			const FString Suffix = PackInfo.RootActionId.ToCanonicalString().Left(8);
			const FString DesiredName = SanitizeAssetObjectName(TEXT("HA_"), PackInfo.DisplayName, Suffix);
			ActionAsset = CreateReferenceAsset<UHarkenAction>(ActionsFolder, DesiredName, Suffix, DirtyPackages, OutReport);
			if (ActionAsset == nullptr)
			{
				continue;
			}
		}
		else
		{
			if (!ActionAsset->DisplayName.IsEmpty() && ActionAsset->DisplayName != PackInfo.DisplayName)
			{
				++OutReport.RenamedCount;
			}
			++OutReport.UpdatedCount;
		}

		ActionAsset->ProjectId = PackInfo.ProjectId;
		ActionAsset->ActionId = PackInfo.RootActionId;
		ActionAsset->DisplayName = PackInfo.DisplayName;
		ActionAsset->PublicationDirectory = StoredPublicationDir;
		ActionAsset->OwningPack = OwningPack;
		ActionAsset->PackMetadataVersion = PackInfo.PackMetadataVersion;
		ActionAsset->bStale = false;
		ActionAsset->MarkPackageDirty();
		DirtyPackages.AddUnique(ActionAsset->GetOutermost());
		TouchedActions.Add(ActionAsset);
	}

	// Sync Variables from Init inspection + companion metadata.
	const int32 InitMetadataVersion = Inspected.Packs.IsEmpty() ? 0 : Inspected.Packs[0].PackMetadataVersion;
	for (const FHarkenInspectedVariable& VarInfo : Inspected.Variables)
	{
		if (!VarInfo.VariableId.IsValid())
		{
			continue;
		}
		UHarkenVariable* VarAsset = VariablesById.FindRef(VarInfo.VariableId);
		const bool bCreated = (VarAsset == nullptr);
		if (bCreated)
		{
			const FString Suffix = VarInfo.VariableId.ToCanonicalString().Left(8);
			const FString DesiredName = SanitizeAssetObjectName(TEXT("HV_"), VarInfo.DisplayName, Suffix);
			VarAsset = CreateReferenceAsset<UHarkenVariable>(VariablesFolder, DesiredName, Suffix, DirtyPackages, OutReport);
			if (VarAsset == nullptr)
			{
				continue;
			}
		}
		else
		{
			if (!VarAsset->DisplayName.IsEmpty() && VarAsset->DisplayName != VarInfo.DisplayName)
			{
				++OutReport.RenamedCount;
			}
			++OutReport.UpdatedCount;
		}

		VarAsset->ProjectId = Inspected.ProjectId;
		VarAsset->VariableId = VarInfo.VariableId;
		VarAsset->DisplayName = VarInfo.DisplayName;
		VarAsset->PublicationDirectory = StoredPublicationDir;
		VarAsset->OwningPack = InitPackAsset;
		VarAsset->PackMetadataVersion = InitMetadataVersion;
		VarAsset->RangeMin = VarInfo.RangeMin;
		VarAsset->RangeMax = VarInfo.RangeMax;
		VarAsset->DefaultValue = VarInfo.DefaultValue;
		VarAsset->Labels = VarInfo.Labels;
		VarAsset->bStale = false;
		VarAsset->MarkPackageDirty();
		DirtyPackages.AddUnique(VarAsset->GetOutermost());
		TouchedVariables.Add(VarAsset);
	}

	// Sync Busses (Master Bus + optional Studio project Busses/*.vp).
	TArray<FStudioBusDescriptor> StudioBusses;
	CollectStudioBusses(OptionalStudioProjectDir, StudioBusses, OutReport);
	for (const FStudioBusDescriptor& BusDesc : StudioBusses)
	{
		UHarkenBus* BusAsset = BussesById.FindRef(BusDesc.BusId);
		const bool bCreated = (BusAsset == nullptr);
		if (bCreated)
		{
			const FString Suffix = BusDesc.BusId.ToCanonicalString().Left(8);
			const FString DesiredName = SanitizeAssetObjectName(TEXT("HB_"), BusDesc.DisplayName, Suffix);
			BusAsset = CreateReferenceAsset<UHarkenBus>(BussesFolder, DesiredName, Suffix, DirtyPackages, OutReport);
			if (BusAsset == nullptr)
			{
				continue;
			}
		}
		else
		{
			if (!BusAsset->DisplayName.IsEmpty() && BusAsset->DisplayName != BusDesc.DisplayName)
			{
				++OutReport.RenamedCount;
			}
			++OutReport.UpdatedCount;
		}

		BusAsset->ProjectId = Inspected.ProjectId;
		BusAsset->BusId = BusDesc.BusId;
		BusAsset->DisplayName = BusDesc.DisplayName;
		BusAsset->PublicationDirectory = StoredPublicationDir;
		BusAsset->OwningPack = InitPackAsset;
		BusAsset->bIsMasterBus = BusDesc.bIsMasterBus;
		BusAsset->bStale = false;
		BusAsset->MarkPackageDirty();
		DirtyPackages.AddUnique(BusAsset->GetOutermost());
		TouchedBusses.Add(BusAsset);
	}

	// Mark removed assets stale instead of deleting them so broken references surface explicitly.
	for (UHarkenPack* Pack : ExistingPacks)
	{
		if (!TouchedPacks.Contains(Pack))
		{
			Pack->bStale = true;
			Pack->MarkPackageDirty();
			DirtyPackages.AddUnique(Pack->GetOutermost());
			++OutReport.StaleMarkedCount;
			AddIssue(OutReport, EHarkenSyncSeverity::Warning, Pack->GetPathName(),
				TEXT("Pack is no longer present in the published directory and has been marked stale."));
		}
	}
	for (UHarkenAction* Action : ExistingActions)
	{
		if (!TouchedActions.Contains(Action))
		{
			Action->bStale = true;
			Action->MarkPackageDirty();
			DirtyPackages.AddUnique(Action->GetOutermost());
			++OutReport.StaleMarkedCount;
			AddIssue(OutReport, EHarkenSyncSeverity::Warning, Action->GetPathName(),
				TEXT("Action is no longer present in the published directory and has been marked stale."));
		}
	}
	for (UHarkenVariable* Variable : ExistingVariables)
	{
		if (!TouchedVariables.Contains(Variable))
		{
			Variable->bStale = true;
			Variable->MarkPackageDirty();
			DirtyPackages.AddUnique(Variable->GetOutermost());
			++OutReport.StaleMarkedCount;
			AddIssue(OutReport, EHarkenSyncSeverity::Warning, Variable->GetPathName(),
				TEXT("Variable is no longer present in the published directory and has been marked stale."));
		}
	}
	for (UHarkenBus* Bus : ExistingBusses)
	{
		if (!TouchedBusses.Contains(Bus))
		{
			Bus->bStale = true;
			Bus->MarkPackageDirty();
			DirtyPackages.AddUnique(Bus->GetOutermost());
			++OutReport.StaleMarkedCount;
			AddIssue(OutReport, EHarkenSyncSeverity::Warning, Bus->GetPathName(),
				TEXT("Bus is no longer present in the Studio project / publication and has been marked stale."));
		}
	}

	if (bSavePackages && !OutReport.HasErrors())
	{
		SaveDirtyPackages(DirtyPackages, OutReport);
	}

	OutReport.bSucceeded = !OutReport.HasErrors();
	return OutReport.bSucceeded;
}

bool UHarkenAssetSyncLibrary::ValidateHarkenAssets(const FString& TargetContentPath,
	const FString& ExpectedPublishedDirectory, FHarkenSyncReport& OutReport)
{
	OutReport = FHarkenSyncReport();
	OutReport.PublicationDirectory = ExpectedPublishedDirectory;

	const FString NormalizedTarget = NormalizeContentPackagePath(TargetContentPath);
	if (!FPackageName::IsValidLongPackageName(NormalizedTarget))
	{
		AddIssue(OutReport, EHarkenSyncSeverity::Error, TargetContentPath,
			FString::Printf(TEXT("Invalid Unreal content package path '%s'."), *TargetContentPath));
		return false;
	}

	int32 FormatOldest = 0;
	int32 FormatNewest = 0;
	FString FormatError;
	if (!HarkenPackInspection::QuerySupportedPackFormatRange(FormatOldest, FormatNewest, FormatError))
	{
		AddIssue(OutReport, EHarkenSyncSeverity::Error, TargetContentPath, FormatError);
		return false;
	}

	bool bHasInspectedDir = false;
	FHarkenInspectedDirectory Inspected;
	TMap<uint64, const FHarkenInspectedPack*> InspectedPacksByStableId;
	TMap<FString, const FHarkenInspectedPack*> InspectedPacksByFileName;
	TSet<FHarkenObjectId> InspectedActionIds;
	TSet<FHarkenObjectId> InspectedVariableIds;
	FString NormalizedExpectedDir = ExpectedPublishedDirectory.TrimStartAndEnd();
	NormalizedExpectedDir.ReplaceInline(TEXT("\\"), TEXT("/"));
	while (NormalizedExpectedDir.EndsWith(TEXT("/")))
	{
		NormalizedExpectedDir.LeftChopInline(1);
	}

	if (!ExpectedPublishedDirectory.TrimStartAndEnd().IsEmpty())
	{
		FString InspectError;
		if (!HarkenPackInspection::InspectDirectory(ExpectedPublishedDirectory, Inspected, InspectError))
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, ExpectedPublishedDirectory, InspectError);
			return false;
		}
		bHasInspectedDir = true;
		OutReport.ProjectId = Inspected.ProjectId;
		for (const FHarkenInspectedPack& Pack : Inspected.Packs)
		{
			InspectedPacksByStableId.Add(Pack.PackStableId, &Pack);
			InspectedPacksByFileName.Add(Pack.PackFileName.ToLower(), &Pack);
			if (!Pack.bInit && Pack.RootActionId.IsValid())
			{
				InspectedActionIds.Add(Pack.RootActionId);
			}
		}
		for (const FHarkenInspectedVariable& Var : Inspected.Variables)
		{
			if (Var.VariableId.IsValid())
			{
				InspectedVariableIds.Add(Var.VariableId);
			}
		}
	}

	TArray<UHarkenPack*> Packs;
	TArray<UHarkenAction*> Actions;
	TArray<UHarkenVariable*> Variables;
	TArray<UHarkenBus*> Busses;
	GatherExistingAssets(NormalizedTarget, Packs, Actions, Variables, Busses);

	FHarkenObjectId ReferenceProjectId = bHasInspectedDir ? Inspected.ProjectId : FHarkenObjectId();

	auto CheckProject = [&](const FString& Path, const FHarkenObjectId& ProjectId)
	{
		if (!ProjectId.IsValid())
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Missing valid ProjectId."));
			return;
		}
		if (!ReferenceProjectId.IsValid())
		{
			ReferenceProjectId = ProjectId;
			OutReport.ProjectId = ProjectId;
		}
		else if (ProjectId != ReferenceProjectId)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path,
				FString::Printf(TEXT("Project mismatch: asset project %s does not match expected project %s."),
					*ProjectId.ToCanonicalString(), *ReferenceProjectId.ToCanonicalString()));
		}
	};

	auto CheckSchema = [&](const FString& Path, int32 MetadataVersion)
	{
		if (MetadataVersion <= 0 || MetadataVersion < FormatOldest || MetadataVersion > FormatNewest)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path,
				FString::Printf(TEXT("Incompatible packMetadataVersion %d; runtime supports %d..%d."),
					MetadataVersion, FormatOldest, FormatNewest));
		}
	};

	for (const UHarkenPack* Pack : Packs)
	{
		const FString Path = Pack->GetPathName();
		if (Pack->bStale)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Stale UHarkenPack reference."));
			continue;
		}
		CheckProject(Path, Pack->ProjectId);
		CheckSchema(Path, Pack->PackMetadataVersion);

		uint64 StableId = 0;
		if (!Pack->TryGetPackStableId(StableId))
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Invalid PackStableIdHex."));
			continue;
		}
		if (bHasInspectedDir)
		{
			const FString AssetPlatform = Pack->Platform.TrimStartAndEnd();
			const FString AssetLang = Pack->Language.TrimStartAndEnd();
			const FString PlatformSuffix = AssetLang.IsEmpty()
				? (TEXT("/") + AssetPlatform)
				: (TEXT("/") + AssetPlatform + TEXT("/") + AssetLang);
			const bool bCrossPlatformDir = !AssetPlatform.IsEmpty()
				&& !NormalizedExpectedDir.EndsWith(PlatformSuffix, ESearchCase::IgnoreCase)
				&& !NormalizedExpectedDir.Equals(Pack->PublicationDirectory, ESearchCase::IgnoreCase);

			if (bCrossPlatformDir)
			{
				const FHarkenInspectedPack* const* ByName = InspectedPacksByFileName.Find(Pack->PackFileName.ToLower());
				if (ByName == nullptr || *ByName == nullptr || (*ByName)->bInit != Pack->bIsInitPack)
				{
					AddIssue(OutReport, EHarkenSyncSeverity::Error, Path,
						FString::Printf(TEXT("Pack file '%s' is missing from published directory %s."),
							*Pack->PackFileName, *ExpectedPublishedDirectory));
				}
			}
			else
			{
				const FHarkenInspectedPack* const* Found = InspectedPacksByStableId.Find(StableId);
				if (Found == nullptr || *Found == nullptr)
				{
					AddIssue(OutReport, EHarkenSyncSeverity::Error, Path,
						FString::Printf(TEXT("Pack %s is missing from published directory %s."), *Pack->PackStableIdHex, *ExpectedPublishedDirectory));
				}
				else if (!Pack->ContentHashHex.IsEmpty())
				{
					uint64 AssetHash = 0;
					if (!Pack->TryGetContentHash(AssetHash) || AssetHash != (*Found)->ContentHash)
					{
						AddIssue(OutReport, EHarkenSyncSeverity::Error, Path,
							FString::Printf(TEXT("Pack content hash mismatch: asset %s vs published %s."),
								*Pack->ContentHashHex, *UHarkenPack::FormatHex64((*Found)->ContentHash)));
					}
				}
			}
		}
	}

	for (const UHarkenAction* Action : Actions)
	{
		const FString Path = Action->GetPathName();
		if (Action->bStale)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Stale UHarkenAction reference."));
			continue;
		}
		if (!Action->ActionId.IsValid())
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Invalid ActionId."));
		}
		CheckProject(Path, Action->ProjectId);
		CheckSchema(Path, Action->PackMetadataVersion);

		const UHarkenPack* OwningPack = Action->OwningPack.IsNull() ? nullptr : Action->OwningPack.LoadSynchronous();
		if (OwningPack == nullptr)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Missing OwningPack reference."));
		}
		else if (OwningPack->bStale)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("OwningPack is marked stale."));
		}

		if (bHasInspectedDir && Action->ActionId.IsValid() && !InspectedActionIds.Contains(Action->ActionId))
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path,
				FString::Printf(TEXT("Action %s is not present in published directory %s."),
					*Action->ActionId.ToCanonicalString(), *ExpectedPublishedDirectory));
		}
	}

	for (const UHarkenVariable* Variable : Variables)
	{
		const FString Path = Variable->GetPathName();
		if (Variable->bStale)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Stale UHarkenVariable reference."));
			continue;
		}
		if (!Variable->VariableId.IsValid())
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Invalid VariableId."));
		}
		CheckProject(Path, Variable->ProjectId);
		CheckSchema(Path, Variable->PackMetadataVersion);

		if (bHasInspectedDir && Variable->VariableId.IsValid() && !InspectedVariableIds.Contains(Variable->VariableId))
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path,
				FString::Printf(TEXT("Variable %s is not present in published directory %s."),
					*Variable->VariableId.ToCanonicalString(), *ExpectedPublishedDirectory));
		}
	}

	for (const UHarkenBus* Bus : Busses)
	{
		const FString Path = Bus->GetPathName();
		if (Bus->bStale)
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Stale UHarkenBus reference."));
			continue;
		}
		if (!Bus->BusId.IsValid())
		{
			AddIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Invalid BusId."));
		}
		if (!Bus->bIsMasterBus)
		{
			CheckProject(Path, Bus->ProjectId);
		}
	}

	OutReport.bSucceeded = !OutReport.HasErrors();
	return OutReport.bSucceeded;
}
