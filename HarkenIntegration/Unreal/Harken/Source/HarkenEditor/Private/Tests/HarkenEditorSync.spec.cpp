#if WITH_DEV_AUTOMATION_TESTS

#include "HarkenAssetSyncLibrary.h"
#include "HarkenAssets.h"
#include "HarkenPackInspection.h"
#include "HarkenSubsystem.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "UObject/Package.h"

namespace
{
void CleanupTransientTestPackagePath(const FString& TargetContentPath)
{
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();

	TArray<FAssetData> Assets;
	AssetRegistry.GetAssetsByPath(FName(*TargetContentPath), Assets, true);
	for (const FAssetData& Data : Assets)
	{
		if (UObject* Asset = Data.GetAsset())
		{
			FAssetRegistryModule::AssetDeleted(Asset);
			Asset->ClearFlags(RF_Public | RF_Standalone);
			Asset->MarkAsGarbage();
		}
	}
}

bool CopySampleDirectoryToTemp(const FString& DestDir)
{
	const FString RelativeDir = FString::Printf(TEXT("Harken/Sample/%s"), *UHarkenSubsystem::GetDefaultPlatformDirectoryName());
	const FString SourceDir = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectContentDir(), RelativeDir));
	if (!IFileManager::Get().DirectoryExists(*SourceDir))
	{
		return false;
	}
	const TArray<FString> Files = {
		TEXT("Init.bytes"),
		TEXT("Init.json"),
		TEXT("PlayRain.bytes"),
		TEXT("PlayRain.json"),
		TEXT("StopRain.bytes"),
		TEXT("StopRain.json"),
	};
	for (const FString& FileName : Files)
	{
		const FString SrcPath = FPaths::Combine(SourceDir, FileName);
		const FString DstPath = FPaths::Combine(DestDir, FileName);
		if (!IFileManager::Get().FileExists(*SrcPath) || IFileManager::Get().Copy(*DstPath, *SrcPath) != COPY_OK)
		{
			return false;
		}
	}
	return true;
}
}

BEGIN_DEFINE_SPEC(FHarkenEditorSyncSpec, "Harken.Editor.Sync",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
FString TempRoot;
FString TargetContentPath;
END_DEFINE_SPEC(FHarkenEditorSyncSpec)

void FHarkenEditorSyncSpec::Define()
{
	BeforeEach([this]()
	{
		const FString Unique = FGuid::NewGuid().ToString(EGuidFormats::Digits);
		TempRoot = FPaths::ConvertRelativePathToFull(
			FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("HarkenEditorSyncSpec"), Unique));
		IFileManager::Get().MakeDirectory(*TempRoot, true);
		TargetContentPath = FString::Printf(TEXT("/Game/__HarkenEditorSyncSpec_%s"), *Unique);
	});

	AfterEach([this]()
	{
		if (!TargetContentPath.IsEmpty())
		{
			CleanupTransientTestPackagePath(TargetContentPath);
			TargetContentPath.Reset();
		}
		if (!TempRoot.IsEmpty())
		{
			IFileManager::Get().DeleteDirectory(*TempRoot, false, true);
			TempRoot.Reset();
		}
	});

	Describe("UHarkenAssetSyncLibrary", [this]()
	{
		It("imports published packs, preserves asset references across display-name renames, and detects stale or invalid assets", [this]()
		{
			const bool bProjectHasSamples = IFileManager::Get().DirectoryExists(
				*FPaths::Combine(FPaths::ProjectContentDir(), TEXT("Harken/Sample")));
			const FString PublishedDir = FPaths::Combine(TempRoot, TEXT("Published"));
			IFileManager::Get().MakeDirectory(*PublishedDir, true);
			if (!CopySampleDirectoryToTemp(PublishedDir))
			{
				if (bProjectHasSamples)
				{
					AddError(TEXT("Expected staged Harken sample directory for current platform in Content/Harken/Sample."));
				}
				else
				{
					AddInfo(TEXT("No staged sample directory available; skipping HarkenEditor sync test."));
				}
				return;
			}

			// Saving packages from an absolute path outside ProjectContentDir MUST be refused.
			FHarkenSyncReport OutsideSaveReport;
			TestFalse(TEXT("SyncPublishedDirectory refuses bSavePackages=true for path outside Content/"),
				UHarkenAssetSyncLibrary::SyncPublishedDirectory(
					PublishedDir, UHarkenSubsystem::GetDefaultPlatformDirectoryName(), TEXT(""),
					TargetContentPath, TEXT(""), true, OutsideSaveReport));
			TestTrue(TEXT("outside absolute path save refusal records error"), OutsideSaveReport.HasErrors());

			// Syncing from an absolute path INSIDE ProjectContentDir normalizes PublicationDirectory to Content-relative.
			const FString ExpectedRelativeSampleDir = FString::Printf(
				TEXT("Harken/Sample/%s"), *UHarkenSubsystem::GetDefaultPlatformDirectoryName());
			const FString AbsoluteSampleDir = FPaths::ConvertRelativePathToFull(
				FPaths::Combine(FPaths::ProjectContentDir(), ExpectedRelativeSampleDir));
			const FString RelativeNormTarget = TargetContentPath + TEXT("_RelNorm");
			ON_SCOPE_EXIT { CleanupTransientTestPackagePath(RelativeNormTarget); };
			FHarkenSyncReport RelNormReport;
			TestTrue(TEXT("SyncPublishedDirectory accepts absolute path under ProjectContentDir"),
				UHarkenAssetSyncLibrary::SyncPublishedDirectory(
					AbsoluteSampleDir, UHarkenSubsystem::GetDefaultPlatformDirectoryName(), TEXT(""),
					RelativeNormTarget, TEXT(""), false, RelNormReport));
			TestEqual(TEXT("absolute Content path normalized to Content-relative"),
				RelNormReport.PublicationDirectory, ExpectedRelativeSampleDir);

			// 1. Initial sync creates Init + PlayRain + StopRain packs, 2 Actions, and Master Bus.
			FHarkenSyncReport Report;
			TestTrue(TEXT("initial SyncPublishedDirectory succeeded"),
				UHarkenAssetSyncLibrary::SyncPublishedDirectory(
					PublishedDir, UHarkenSubsystem::GetDefaultPlatformDirectoryName(), TEXT(""),
					TargetContentPath, TEXT(""), false, Report));
			TestTrue(TEXT("report succeeded"), Report.bSucceeded);
			TestTrue(TEXT("project id populated"), Report.ProjectId.IsValid());
			TestEqual(TEXT("created 6 assets (3 packs + 2 actions + 1 master bus)"), Report.CreatedCount, 6);
			TestEqual(TEXT("no stale assets on initial sync"), Report.StaleMarkedCount, 0);

			// Locate the created PlayRain UHarkenAction and record its exact object pointer and path.
			FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
			IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();
			TArray<FAssetData> Assets;
			AssetRegistry.GetAssetsByPath(FName(*TargetContentPath), Assets, true);

			UHarkenAction* PlayRainAction = nullptr;
			UHarkenAction* StopRainAction = nullptr;
			for (const FAssetData& Data : Assets)
			{
				if (UHarkenAction* Action = Cast<UHarkenAction>(Data.GetAsset()))
				{
					if (Action->DisplayName == TEXT("PlayRain"))
					{
						PlayRainAction = Action;
					}
					else if (Action->DisplayName == TEXT("StopRain"))
					{
						StopRainAction = Action;
					}
				}
			}
			if (!TestNotNull(TEXT("found PlayRain Action asset"), PlayRainAction) ||
				!TestNotNull(TEXT("found StopRain Action asset"), StopRainAction))
			{
				return;
			}
			const FString OriginalPlayRainPath = PlayRainAction->GetPathName();
			const FHarkenObjectId OriginalPlayRainId = PlayRainAction->ActionId;
			TestNotNull(TEXT("PlayRain OwningPack linked"), PlayRainAction->OwningPack.LoadSynchronous());

			// Validation passes cleanly on fresh sync.
			FHarkenSyncReport ValidateReport;
			TestTrue(TEXT("ValidateHarkenAssets passes on synced directory"),
				UHarkenAssetSyncLibrary::ValidateHarkenAssets(TargetContentPath, PublishedDir, ValidateReport));

			// Editor audit still catches pack content hash drift even though runtime validation allows it.
			if (UHarkenPack* PlayRainPack = PlayRainAction->OwningPack.LoadSynchronous())
			{
				const FString OriginalPackHash = PlayRainPack->ContentHashHex;
				PlayRainPack->ContentHashHex = TEXT("deadbeefcafebabe");

				FHarkenSyncReport DriftValidateReport;
				TestFalse(TEXT("ValidateHarkenAssets reports error on pack content hash mismatch"),
					UHarkenAssetSyncLibrary::ValidateHarkenAssets(TargetContentPath, PublishedDir, DriftValidateReport));
				TestTrue(TEXT("hash drift audit report has errors"), DriftValidateReport.HasErrors());
				const bool bHasHashMismatchDiagnostic = DriftValidateReport.Issues.ContainsByPredicate(
					[](const FHarkenSyncIssue& Issue)
					{
						return Issue.Severity == EHarkenSyncSeverity::Error
							&& Issue.Message.Contains(TEXT("content hash mismatch"));
					});
				TestTrue(TEXT("hash drift diagnostic mentions content hash mismatch"), bHasHashMismatchDiagnostic);

				PlayRainPack->ContentHashHex = OriginalPackHash;
			}

			// 2. Rename display name in PlayRain.json and re-sync: must update SAME asset in place!
			const FString PlayRainJsonPath = FPaths::Combine(PublishedDir, TEXT("PlayRain.json"));
			FString PlayRainJsonText;
			TestTrue(TEXT("read PlayRain.json"), FFileHelper::LoadFileToString(PlayRainJsonText, *PlayRainJsonPath));
			PlayRainJsonText.ReplaceInline(TEXT("\"PlayRain\""), TEXT("\"PlayRainRenamed\""));
			TestTrue(TEXT("wrote renamed PlayRain.json"), FFileHelper::SaveStringToFile(PlayRainJsonText, *PlayRainJsonPath));

			FHarkenSyncReport RenameReport;
			TestTrue(TEXT("rename re-sync succeeded"),
				UHarkenAssetSyncLibrary::SyncPublishedDirectory(
					PublishedDir, UHarkenSubsystem::GetDefaultPlatformDirectoryName(), TEXT(""),
					TargetContentPath, TEXT(""), false, RenameReport));
			TestEqual(TEXT("no duplicate assets created on rename"), RenameReport.CreatedCount, 0);
			TestTrue(TEXT("rename counted"), RenameReport.RenamedCount >= 1);
			TestEqual(TEXT("same asset object path preserved"), PlayRainAction->GetPathName(), OriginalPlayRainPath);
			TestEqual(TEXT("stable ActionId unchanged"), PlayRainAction->ActionId, OriginalPlayRainId);
			TestEqual(TEXT("DisplayName updated in place"), PlayRainAction->DisplayName, FString(TEXT("PlayRainRenamed")));

			// 3. Remove StopRain from publication and re-sync: StopRain assets must be marked stale.
			IFileManager::Get().Delete(*FPaths::Combine(PublishedDir, TEXT("StopRain.bytes")));
			IFileManager::Get().Delete(*FPaths::Combine(PublishedDir, TEXT("StopRain.json")));

			FHarkenSyncReport StaleReport;
			TestTrue(TEXT("re-sync after removal succeeded with stale warnings"),
				UHarkenAssetSyncLibrary::SyncPublishedDirectory(
					PublishedDir, UHarkenSubsystem::GetDefaultPlatformDirectoryName(), TEXT(""),
					TargetContentPath, TEXT(""), false, StaleReport));
			TestTrue(TEXT("StopRain Action marked stale"), StopRainAction->bStale);
			TestTrue(TEXT("stale count recorded"), StaleReport.StaleMarkedCount >= 2);

			FHarkenSyncReport StaleValidate;
			TestFalse(TEXT("ValidateHarkenAssets rejects stale references"),
				UHarkenAssetSyncLibrary::ValidateHarkenAssets(TargetContentPath, PublishedDir, StaleValidate));
			TestTrue(TEXT("validation report has errors"), StaleValidate.HasErrors());

			// 4. Corrupt companion schema version and verify sync/validation rejects it.
			const FString InitJsonPath = FPaths::Combine(PublishedDir, TEXT("Init.json"));
			TestTrue(TEXT("wrote incompatible Init.json"),
				FFileHelper::SaveStringToFile(TEXT("{\"packMetadataVersion\": 999999, \"variables\": []}"), *InitJsonPath));

			FHarkenSyncReport BadSchemaReport;
			TestFalse(TEXT("SyncPublishedDirectory rejects incompatible packMetadataVersion"),
				UHarkenAssetSyncLibrary::SyncPublishedDirectory(
					PublishedDir, UHarkenSubsystem::GetDefaultPlatformDirectoryName(), TEXT(""),
					TargetContentPath, TEXT(""), false, BadSchemaReport));
			TestTrue(TEXT("bad schema report has errors"), BadSchemaReport.HasErrors());
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
