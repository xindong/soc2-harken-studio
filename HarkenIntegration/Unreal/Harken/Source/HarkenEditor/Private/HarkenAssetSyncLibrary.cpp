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

bool FHarkenCookClosureReport::HasErrors() const
{
	return Issues.ContainsByPredicate([](const FHarkenSyncIssue& Issue) { return Issue.Severity == EHarkenSyncSeverity::Error; });
}

FString FHarkenCookClosureReport::FormatSummary() const
{
	int32 ErrorCount = 0;
	int32 WarningCount = 0;
	for (const FHarkenSyncIssue& Issue : Issues)
	{
		if (Issue.Severity == EHarkenSyncSeverity::Error)
		{
			++ErrorCount;
		}
		else if (Issue.Severity == EHarkenSyncSeverity::Warning)
		{
			++WarningCount;
		}
	}
	return FString::Printf(
		TEXT("Succeeded=%s Platform=%s Dirs=%d Files=%d Errors=%d Warnings=%d"),
		bSucceeded ? TEXT("true") : TEXT("false"),
		*TargetPlatform,
		PublicationDirectories.Num(),
		StagedUfsFiles.Num(),
		ErrorCount,
		WarningCount);
}

namespace
{
void AddClosureIssue(FHarkenCookClosureReport& Report, EHarkenSyncSeverity Severity,
	const FString& ObjectPath, const FString& Message)
{
	FHarkenSyncIssue Issue;
	Issue.Severity = Severity;
	Issue.ObjectPath = ObjectPath;
	Issue.Message = Message;
	Report.Issues.Add(MoveTemp(Issue));
}

bool ContainsParentTraversalSegment(const FString& RelativePath)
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

FString NormalizeUfsRelativePath(const FString& BaseDir, const FString& FileName)
{
	FString Combined = FPaths::Combine(BaseDir, FileName);
	Combined.ReplaceInline(TEXT("\\"), TEXT("/"));
	if (Combined.StartsWith(TEXT("/Game/"), ESearchCase::IgnoreCase))
	{
		Combined.RightChopInline(6);
	}
	while (Combined.StartsWith(TEXT("/")))
	{
		Combined.RightChopInline(1);
	}
	return Combined;
}
}

bool UHarkenAssetSyncLibrary::CollectPublishedDependencyClosure(const FString& TargetContentPath,
	const FString& TargetPlatform, bool bCheckUfsStagingConfig, FHarkenCookClosureReport& OutReport)
{
	OutReport = FHarkenCookClosureReport();
	const FString NormalizedTarget = NormalizeContentPackagePath(TargetContentPath);
	if (NormalizedTarget.IsEmpty())
	{
		AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, TargetContentPath,
			TEXT("TargetContentPath must not be empty."));
		return false;
	}

	TArray<UHarkenPack*> Packs;
	TArray<UHarkenAction*> Actions;
	TArray<UHarkenVariable*> Variables;
	TArray<UHarkenBus*> Busses;
	GatherExistingAssets(NormalizedTarget, Packs, Actions, Variables, Busses);

	TArray<const UObject*> Roots;
	Roots.Reserve(Packs.Num() + Actions.Num() + Variables.Num() + Busses.Num());
	for (const UHarkenAction* Action : Actions)
	{
		Roots.Add(Action);
	}
	for (const UHarkenVariable* Variable : Variables)
	{
		Roots.Add(Variable);
	}
	for (const UHarkenBus* Bus : Busses)
	{
		Roots.Add(Bus);
	}
	for (const UHarkenPack* Pack : Packs)
	{
		Roots.Add(Pack);
	}

	return CollectPublishedDependencyClosureFromAssets(Roots, TargetPlatform, bCheckUfsStagingConfig, OutReport);
}

bool UHarkenAssetSyncLibrary::CollectPublishedDependencyClosureFromAssets(
	TConstArrayView<const UObject*> RootReferenceAssets, const FString& TargetPlatform,
	bool bCheckUfsStagingConfig, FHarkenCookClosureReport& OutReport)
{
	OutReport = FHarkenCookClosureReport();
	OutReport.TargetPlatform = HarkenPackInspection::MapUnrealPlatformToHarkenPlatform(TargetPlatform);

	int32 FormatOldest = 0;
	int32 FormatNewest = 0;
	FString FormatError;
	if (!HarkenPackInspection::QuerySupportedPackFormatRange(FormatOldest, FormatNewest, FormatError))
	{
		AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, TEXT("HarkenRuntime"), FormatError);
		return false;
	}

	auto CheckSchema = [&](const FString& ObjectPath, int32 Version)
	{
		if (Version > 0 && (Version < FormatOldest || Version > FormatNewest))
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, ObjectPath,
				FString::Printf(TEXT("Incompatible packMetadataVersion %d; runtime supports %d..%d."),
					Version, FormatOldest, FormatNewest));
		}
	};

	TArray<const UHarkenPack*> PackQueue;
	TSet<const UHarkenPack*> VisitedPacks;

	auto EnqueuePack = [&](const UHarkenPack* Pack, const FString& ReferrerPath)
	{
		if (Pack == nullptr)
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, ReferrerPath,
				TEXT("Missing OwningPack or Pack dependency reference."));
			return;
		}
		if (!VisitedPacks.Contains(Pack))
		{
			VisitedPacks.Add(Pack);
			PackQueue.Add(Pack);
		}
	};

	for (const UObject* Root : RootReferenceAssets)
	{
		if (Root == nullptr)
		{
			continue;
		}
		const FString Path = Root->GetPathName();
		if (const UHarkenAction* Action = Cast<UHarkenAction>(Root))
		{
			if (Action->bStale)
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Stale UHarkenAction reference."));
				continue;
			}
			if (!Action->ActionId.IsValid())
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Invalid ActionId."));
			}
			if (!Action->ProjectId.IsValid())
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Invalid ProjectId."));
			}
			CheckSchema(Path, Action->PackMetadataVersion);
			const UHarkenPack* OwningPack = Action->OwningPack.IsNull() ? nullptr : Action->OwningPack.LoadSynchronous();
			EnqueuePack(OwningPack, Path);
		}
		else if (const UHarkenVariable* Variable = Cast<UHarkenVariable>(Root))
		{
			if (Variable->bStale)
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Stale UHarkenVariable reference."));
				continue;
			}
			if (!Variable->VariableId.IsValid())
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Invalid VariableId."));
			}
			if (!Variable->ProjectId.IsValid())
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Invalid ProjectId."));
			}
			CheckSchema(Path, Variable->PackMetadataVersion);
			const UHarkenPack* OwningPack = Variable->OwningPack.IsNull() ? nullptr : Variable->OwningPack.LoadSynchronous();
			EnqueuePack(OwningPack, Path);
		}
		else if (const UHarkenBus* Bus = Cast<UHarkenBus>(Root))
		{
			if (Bus->bStale)
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Stale UHarkenBus reference."));
				continue;
			}
			if (!Bus->BusId.IsValid())
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, Path, TEXT("Invalid BusId."));
			}
			if (!Bus->OwningPack.IsNull())
			{
				const UHarkenPack* OwningPack = Bus->OwningPack.LoadSynchronous();
				EnqueuePack(OwningPack, Path);
			}
		}
		else if (const UHarkenPack* Pack = Cast<UHarkenPack>(Root))
		{
			EnqueuePack(Pack, Path);
		}
	}

	// Expand transitive pack dependencies (e.g., Content Pack -> Init Pack).
	for (int32 QueueIndex = 0; QueueIndex < PackQueue.Num(); ++QueueIndex)
	{
		const UHarkenPack* Pack = PackQueue[QueueIndex];
		const FString PackPath = Pack->GetPathName();
		for (const TSoftObjectPtr<UHarkenPack>& DepPtr : Pack->Dependencies)
		{
			if (DepPtr.IsNull())
			{
				continue;
			}
			const UHarkenPack* Dep = DepPtr.LoadSynchronous();
			EnqueuePack(Dep, PackPath);
		}
	}

	if (PackQueue.IsEmpty())
	{
		AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, TEXT("Harken"),
			TEXT("No Harken packs were resolved from the provided reference assets."));
		return false;
	}

	// Inspect each resolved target-platform publication directory once to verify paired files,
	// companion schema compatibility, and Init/Content lineage.
	TMap<FString, FHarkenInspectedDirectory> InspectedByDir;
	TSet<FString> FailedDirs;
	TSet<FString> AddedUfsPaths;
	TSet<FString> AddedPubDirs;

	auto AddUfsEntry = [&](const FString& UfsRelPath, const FString& PackAssetPath, EHarkenCookClosureFileKind Kind)
	{
		const FString Key = UfsRelPath.ToLower();
		if (AddedUfsPaths.Contains(Key))
		{
			return;
		}
		AddedUfsPaths.Add(Key);
		FHarkenCookClosureEntry Entry;
		Entry.UfsRelativePath = UfsRelPath;
		Entry.SourcePackAssetPath = PackAssetPath;
		Entry.Kind = Kind;
		OutReport.StagedUfsFiles.Add(MoveTemp(Entry));
	};

	for (const UHarkenPack* Pack : PackQueue)
	{
		const FString PackPath = Pack->GetPathName();
		if (Pack->bStale)
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath, TEXT("Stale UHarkenPack reference."));
			continue;
		}
		if (!Pack->ProjectId.IsValid())
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath, TEXT("Invalid ProjectId."));
			continue;
		}
		uint64 PackStableId = 0;
		if (!Pack->TryGetPackStableId(PackStableId))
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath, TEXT("Invalid PackStableIdHex."));
			continue;
		}
		CheckSchema(PackPath, Pack->PackMetadataVersion);

		FString TargetPubDir;
		FString RemapError;
		if (!HarkenPackInspection::RemapPublicationDirectoryForPlatform(
				Pack->PublicationDirectory, Pack->Platform, Pack->Language, OutReport.TargetPlatform,
				TargetPubDir, RemapError))
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath, RemapError);
			continue;
		}

		const FString DirKey = TargetPubDir.ToLower();
		if (!AddedPubDirs.Contains(DirKey))
		{
			AddedPubDirs.Add(DirKey);
			OutReport.PublicationDirectories.Add(TargetPubDir);

			if (bCheckUfsStagingConfig)
			{
				FString StageError;
				if (!HarkenPackInspection::IsDirectoryCoveredByUfsStagingConfig(
						TargetPubDir, OutReport.TargetPlatform, StageError))
				{
					AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath, StageError);
				}
			}
		}

		if (FailedDirs.Contains(DirKey))
		{
			continue;
		}

		FHarkenInspectedDirectory* InspectedDir = InspectedByDir.Find(DirKey);
		if (InspectedDir == nullptr)
		{
			FHarkenInspectedDirectory FreshInspected;
			FString InspectError;
			if (!HarkenPackInspection::InspectDirectory(TargetPubDir, FreshInspected, InspectError))
			{
				FailedDirs.Add(DirKey);
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, TargetPubDir, InspectError);
				continue;
			}
			InspectedDir = &InspectedByDir.Add(DirKey, MoveTemp(FreshInspected));
		}

		if (InspectedDir->ProjectId != Pack->ProjectId)
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath,
				FString::Printf(TEXT("Project mismatch: pack references %s, directory %s contains %s."),
					*Pack->ProjectId.ToCanonicalString(), *TargetPubDir, *InspectedDir->ProjectId.ToCanonicalString()));
			continue;
		}

		// Always ensure paired Init binary + Init companion are included in the closure.
		const FHarkenInspectedPack* InitEntry = InspectedDir->Packs.FindByPredicate(
			[](const FHarkenInspectedPack& Candidate) { return Candidate.bInit; });
		if (InitEntry == nullptr)
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, TargetPubDir, TEXT("Missing Init pack in publication directory."));
			continue;
		}
		AddUfsEntry(NormalizeUfsRelativePath(TargetPubDir, InitEntry->PackFileName), PackPath, EHarkenCookClosureFileKind::PackBinary);
		AddUfsEntry(NormalizeUfsRelativePath(TargetPubDir, InitEntry->CompanionFileName), PackPath, EHarkenCookClosureFileKind::PackCompanion);

		// Locate and pair this Pack's binary + companion in the target-platform directory.
		const FHarkenInspectedPack* MatchedPack = InspectedDir->Packs.FindByPredicate(
			[Pack](const FHarkenInspectedPack& Candidate)
			{
				return Candidate.PackFileName.Equals(Pack->PackFileName, ESearchCase::IgnoreCase);
			});
		if (MatchedPack == nullptr)
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath,
				FString::Printf(TEXT("Pack file '%s' is missing from target-platform directory '%s'."),
					*Pack->PackFileName, *TargetPubDir));
			continue;
		}
		if (!MatchedPack->CompanionFileName.Equals(Pack->CompanionFileName, ESearchCase::IgnoreCase))
		{
			AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath,
				FString::Printf(TEXT("Companion mismatch for '%s': expected '%s', found '%s'."),
					*Pack->PackFileName, *Pack->CompanionFileName, *MatchedPack->CompanionFileName));
			continue;
		}

		AddUfsEntry(NormalizeUfsRelativePath(TargetPubDir, MatchedPack->PackFileName), PackPath, EHarkenCookClosureFileKind::PackBinary);
		AddUfsEntry(NormalizeUfsRelativePath(TargetPubDir, MatchedPack->CompanionFileName), PackPath, EHarkenCookClosureFileKind::PackCompanion);

		// Pair any declared external streaming media files for this Pack.
		const FString FullDir = FPaths::ConvertRelativePathToFull(InspectedDir->VirtualDirectory);
		for (const FString& MediaRelPath : Pack->ExternalMediaFiles)
		{
			if (ContainsParentTraversalSegment(MediaRelPath))
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath,
					FString::Printf(TEXT("Unsafe ExternalMediaFiles path '%s'."), *MediaRelPath));
				continue;
			}
			const FString MediaFullPath = FPaths::Combine(FullDir, MediaRelPath);
			if (IFileManager::Get().FileSize(*MediaFullPath) <= 0)
			{
				AddClosureIssue(OutReport, EHarkenSyncSeverity::Error, PackPath,
					FString::Printf(TEXT("Missing or empty external media file '%s' in '%s'."), *MediaRelPath, *TargetPubDir));
				continue;
			}
			AddUfsEntry(NormalizeUfsRelativePath(TargetPubDir, MediaRelPath), PackPath, EHarkenCookClosureFileKind::ExternalMedia);
		}
	}

	OutReport.PublicationDirectories.Sort();
	OutReport.StagedUfsFiles.Sort([](const FHarkenCookClosureEntry& A, const FHarkenCookClosureEntry& B)
	{
		return A.UfsRelativePath < B.UfsRelativePath;
	});

	OutReport.bSucceeded = !OutReport.HasErrors();
	return OutReport.bSucceeded;
}
