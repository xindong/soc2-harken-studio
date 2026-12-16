#if WITH_DEV_AUTOMATION_TESTS

#include "HarkenAssets.h"
#include "HarkenFileSource.h"
#include "HarkenOutput.h"
#include "HarkenPackInspection.h"
#include "HarkenSpatial.h"
#include "HarkenSubsystem.h"
#include "HarkenTypes.h"

#include "Async/TaskGraphInterfaces.h"
#include "AudioDevice.h"
#include "AudioMixer.h"
#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Package.h"

#include <limits>

namespace
{
bool FindStagedSampleDirectory(FString& OutRelativeDir, FString& OutVirtualDir, FString& OutPlayRainGuid, FString& OutStopRainGuid)
{
	OutRelativeDir = FString::Printf(TEXT("Harken/Sample/%s"), *UHarkenSubsystem::GetDefaultPlatformDirectoryName());
	bool bRelative = false;
	FString Error;
	if (!HarkenFileSource::ResolveContentPath(OutRelativeDir, OutVirtualDir, bRelative, Error))
	{
		return false;
	}
	TArray<FString> Files;
	if (!HarkenFileSource::ListDirectoryFiles(OutVirtualDir, Files, Error) ||
		!Files.Contains(TEXT("Init.bytes")) ||
		!Files.Contains(TEXT("PlayRain.json")) ||
		!Files.Contains(TEXT("StopRain.json")))
	{
		return false;
	}

	auto ReadActionGuid = [&OutVirtualDir](const TCHAR* FileName, FString& OutGuid) -> bool
	{
		FString Text;
		FString ReadErr;
		TSharedPtr<FJsonObject> Json;
		return HarkenFileSource::ReadFileText(FPaths::Combine(OutVirtualDir, FileName), Text, ReadErr) &&
			FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Json) &&
			Json.IsValid() &&
			Json->TryGetStringField(TEXT("guid"), OutGuid);
	};

	return ReadActionGuid(TEXT("PlayRain.json"), OutPlayRainGuid) &&
		ReadActionGuid(TEXT("StopRain.json"), OutStopRainGuid);
}
}

BEGIN_DEFINE_SPEC(FHarkenContentSpec, "Harken.Runtime.Content",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProductFilter)
FString TempRoot;
END_DEFINE_SPEC(FHarkenContentSpec)

void FHarkenContentSpec::Define()
{
	BeforeEach([this]()
	{
		TempRoot = FPaths::ConvertRelativePathToFull(
			FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("HarkenContentSpec"), FGuid::NewGuid().ToString(EGuidFormats::Digits)));
		IFileManager::Get().MakeDirectory(*TempRoot, true);
	});

	AfterEach([this]()
	{
		if (!TempRoot.IsEmpty())
		{
			IFileManager::Get().DeleteDirectory(*TempRoot, false, true);
			TempRoot.Reset();
		}
	});

	Describe("Spatial coordinate conversion", [this]()
	{
		It("converts UE left-handed cm Z-up positions and directions to Harken right-handed m Y-up -Z forward", [this]()
		{
			// Position sample: UE (100, 200, 300) cm -> Harken (+2.0, +3.0, -1.0) m.
			FVector3f HkPos = FVector3f::ZeroVector;
			TestTrue(TEXT("position converts"), HarkenSpatial::UnrealPositionToHarken(FVector(100.0, 200.0, 300.0), HkPos));
			TestEqual(TEXT("Hx = +Uy * 0.01"), HkPos.X, 2.0f, 1e-5f);
			TestEqual(TEXT("Hy = +Uz * 0.01"), HkPos.Y, 3.0f, 1e-5f);
			TestEqual(TEXT("Hz = -Ux * 0.01"), HkPos.Z, -1.0f, 1e-5f);

			FVector RoundTripPos = FVector::ZeroVector;
			TestTrue(TEXT("position roundtrips"), HarkenSpatial::HarkenPositionToUnreal(HkPos, RoundTripPos));
			TestTrue(TEXT("roundtrip matches UE cm"), RoundTripPos.Equals(FVector(100.0, 200.0, 300.0), 1e-3));

			// Cardinal direction samples (must NOT be scaled by 0.01).
			FVector3f HkDir = FVector3f::ZeroVector;
			TestTrue(TEXT("UE Forward (+X) -> Harken -Z"),
				HarkenSpatial::UnrealDirectionToHarken(FVector(50.0, 0.0, 0.0), HkDir));
			TestTrue(TEXT("Forward matches (0, 0, -1)"), HkDir.Equals(FVector3f(0.0f, 0.0f, -1.0f), 1e-5f));

			TestTrue(TEXT("UE Right (+Y) -> Harken +X"),
				HarkenSpatial::UnrealDirectionToHarken(FVector(0.0, 25.0, 0.0), HkDir));
			TestTrue(TEXT("Right matches (1, 0, 0)"), HkDir.Equals(FVector3f(1.0f, 0.0f, 0.0f), 1e-5f));

			TestTrue(TEXT("UE Up (+Z) -> Harken +Y"),
				HarkenSpatial::UnrealDirectionToHarken(FVector(0.0, 0.0, 10.0), HkDir));
			TestTrue(TEXT("Up matches (0, 1, 0)"), HkDir.Equals(FVector3f(0.0f, 1.0f, 0.0f), 1e-5f));

			TestTrue(TEXT("UE Behind (-X) -> Harken +Z"),
				HarkenSpatial::UnrealDirectionToHarken(FVector(-3.0, 0.0, 0.0), HkDir));
			TestTrue(TEXT("Behind matches (0, 0, 1)"), HkDir.Equals(FVector3f(0.0f, 0.0f, 1.0f), 1e-5f));

			// Transform basis preserves right-handed Cross(Forward, Up) == Right across arbitrary rotations.
			const FTransform Rotated(FRotator(25.0, -60.0, 15.0), FVector(-250.0, 400.0, 150.0));
			FVector3f BasisPos, BasisForward, BasisUp;
			TestTrue(TEXT("transform converts"), HarkenSpatial::UnrealTransformToHarkenBasis(Rotated, BasisPos, BasisForward, BasisUp));
			TestEqual(TEXT("BasisPos.X"), BasisPos.X, 4.0f, 1e-4f);
			TestEqual(TEXT("BasisPos.Y"), BasisPos.Y, 1.5f, 1e-4f);
			TestEqual(TEXT("BasisPos.Z"), BasisPos.Z, 2.5f, 1e-4f);
			TestEqual(TEXT("Forward is unit"), BasisForward.Size(), 1.0f, 1e-4f);
			TestEqual(TEXT("Up is unit"), BasisUp.Size(), 1.0f, 1e-4f);
			TestEqual(TEXT("Forward and Up are orthogonal"), FVector3f::DotProduct(BasisForward, BasisUp), 0.0f, 1e-4f);

			// Verify Harken right = Forward x Up matches converted UE Right (+Y axis of transform).
			FVector3f ExpectedHkRight = FVector3f::ZeroVector;
			TestTrue(TEXT("UE transform right converts"),
				HarkenSpatial::UnrealDirectionToHarken(Rotated.GetRotation().GetAxisY(), ExpectedHkRight));
			// UE FVector3f::CrossProduct is left-handed (A x B = Ay*Bz - Az*By ... standard algebraic cross).
			const FVector3f ComputedHkRight = FVector3f::CrossProduct(BasisForward, BasisUp);
			TestTrue(TEXT("Cross(Forward, Up) equals converted UE Right"), ComputedHkRight.Equals(ExpectedHkRight, 1e-4f));

			// Reject zero direction and non-finite inputs.
			TestFalse(TEXT("zero direction rejected"), HarkenSpatial::UnrealDirectionToHarken(FVector::ZeroVector, HkDir));
			const double NaN = std::numeric_limits<double>::quiet_NaN();
			TestFalse(TEXT("NaN position rejected"), HarkenSpatial::UnrealPositionToHarken(FVector(NaN, 0.0, 0.0), HkPos));
		});

		It("formats and parses canonical object IDs field-wise without FGuid memcpy", [this]()
		{
			const FHarkenObjectId Master = FHarkenObjectId::MasterBusId();
			TestTrue(TEXT("master bus id is valid"), Master.IsValid());
			TestEqual(TEXT("master bus canonical text"), Master.ToCanonicalString(), FString(TEXT("00000000-0000-0000-0000-000000000001")));

			uint64 High = 0;
			uint64 Low = 0;
			TestTrue(TEXT("master bus parses back"), Master.TryToParts(High, Low));
			TestEqual(TEXT("master high"), High, 0ull);
			TestEqual(TEXT("master low"), Low, 1ull);

			const FHarkenObjectId Sample(TEXT("4998BCE4-BA2F-4743-A383-0980E7FB35EC"));
			TestEqual(TEXT("lowercase canonical formatting"), Sample.ToCanonicalString(), FString(TEXT("4998bce4-ba2f-4743-a383-0980e7fb35ec")));
			TestTrue(TEXT("case-insensitive equality"), Sample == FHarkenObjectId(TEXT("4998bce4-ba2f-4743-a383-0980e7fb35ec")));
		});
	});

	Describe("Publication resolution and reference validation", [this]()
	{
		It("composes explicit platform and language directories and rejects traversal", [this]()
		{
			FString Resolved;
			FString Error;
			TestTrue(TEXT("explicit platform and language compose"),
				UHarkenSubsystem::ResolvePublicationDirectory(TEXT("Harken/Published"), TEXT("Windows"), TEXT("zh-CN"), Resolved, Error));
			TestEqual(TEXT("resolved path"), Resolved, FString(TEXT("Harken/Published/Windows/zh-CN")));

			TestTrue(TEXT("default platform composes"),
				UHarkenSubsystem::ResolvePublicationDirectory(TEXT("Harken/Published"), TEXT(""), TEXT(""), Resolved, Error));
			TestEqual(TEXT("default platform path"), Resolved,
				FString::Printf(TEXT("Harken/Published/%s"), *UHarkenSubsystem::GetDefaultPlatformDirectoryName()));

			TestFalse(TEXT("rejects traversal in platform"),
				UHarkenSubsystem::ResolvePublicationDirectory(TEXT("Harken/Published"), TEXT("../Windows"), TEXT(""), Resolved, Error));
			TestFalse(TEXT("rejects traversal in language"),
				UHarkenSubsystem::ResolvePublicationDirectory(TEXT("Harken/Published"), TEXT("Windows"), TEXT("../en"), Resolved, Error));
		});

		It("rejects stale, wrong-project, incompatible-schema, and unloaded reference assets before playback", [this]()
		{
			const bool bProjectHasSamples = IFileManager::Get().DirectoryExists(
				*FPaths::Combine(FPaths::ProjectContentDir(), TEXT("Harken/Sample")));
			FString RelativeDir, VirtualDir, PlayRainGuid, StopRainGuid;
			if (!FindStagedSampleDirectory(RelativeDir, VirtualDir, PlayRainGuid, StopRainGuid))
			{
				if (bProjectHasSamples)
				{
					AddError(FString::Printf(TEXT("Expected staged Harken sample directory under %s."), *RelativeDir));
				}
				else
				{
					AddInfo(TEXT("No staged sample directory available; skipping reference validation test."));
				}
				return;
			}
			if (!UHarkenSubsystem::IsNullAudioCommandLineEnabled()
				&& (GEngine == nullptr || !GEngine->GetMainAudioDevice().IsValid()))
			{
				if (bProjectHasSamples)
				{
					AddError(TEXT("No Unreal audio device is active (cannot run Harken subsystem tests with -nosound)."));
				}
				else
				{
					AddWarning(TEXT("Skipping subsystem reference validation because no Unreal audio device is active."));
				}
				return;
			}

			UGameInstance* TestGameInstance = NewObject<UGameInstance>(GEngine);
			TestGameInstance->AddToRoot();
			UHarkenSubsystem* Subsystem = NewObject<UHarkenSubsystem>(TestGameInstance);
			Subsystem->AddToRoot();
			ON_SCOPE_EXIT
			{
				Subsystem->StopSession();
				Subsystem->RemoveFromRoot();
				TestGameInstance->RemoveFromRoot();
			};

			FString Error;
			if (!TestTrue(TEXT("StartSession succeeded"), Subsystem->StartSession(Error)))
			{
				AddError(Error);
				return;
			}

			FHarkenInspectedDirectory Inspected;
			if (!TestTrue(TEXT("InspectDirectory succeeded"), HarkenPackInspection::InspectDirectory(RelativeDir, Inspected, Error)))
			{
				AddError(Error);
				return;
			}

			if (!TestTrue(TEXT("ActivatePackDirectory succeeded"), Subsystem->ActivatePackDirectory(RelativeDir, Error)))
			{
				AddError(Error);
				return;
			}

			const FHarkenInspectedPack* PlayRainPackInfo = Inspected.Packs.FindByPredicate(
				[&PlayRainGuid](const FHarkenInspectedPack& Pack)
				{
					return !Pack.bInit && Pack.RootActionId == FHarkenObjectId(PlayRainGuid);
				});
			if (!TestNotNull(TEXT("found PlayRain pack info"), PlayRainPackInfo))
			{
				return;
			}

			UHarkenPack* PackAsset = NewObject<UHarkenPack>(GetTransientPackage());
			PackAsset->ProjectId = PlayRainPackInfo->ProjectId;
			PackAsset->PackStableIdHex = UHarkenPack::FormatHex64(PlayRainPackInfo->PackStableId);
			PackAsset->InitPackStableIdHex = UHarkenPack::FormatHex64(PlayRainPackInfo->InitPackStableId);
			PackAsset->Platform = UHarkenSubsystem::GetDefaultPlatformDirectoryName();
			PackAsset->PublicationDirectory = RelativeDir;
			PackAsset->ContentHashHex = UHarkenPack::FormatHex64(PlayRainPackInfo->ContentHash);
			PackAsset->PackMetadataVersion = PlayRainPackInfo->PackMetadataVersion;

			UHarkenAction* ActionAsset = NewObject<UHarkenAction>(GetTransientPackage());
			ActionAsset->ProjectId = PlayRainPackInfo->ProjectId;
			ActionAsset->ActionId = PlayRainPackInfo->RootActionId;
			ActionAsset->DisplayName = TEXT("ArbitraryRenamedDisplayName");
			ActionAsset->PublicationDirectory = RelativeDir;
			ActionAsset->OwningPack = PackAsset;
			ActionAsset->PackMetadataVersion = PlayRainPackInfo->PackMetadataVersion;

			TestTrue(TEXT("valid Action asset passes regardless of DisplayName"), Subsystem->ValidateActionAsset(ActionAsset, Error));

			// 1. Stale Action rejected.
			ActionAsset->bStale = true;
			TestFalse(TEXT("stale Action rejected"), Subsystem->ValidateActionAsset(ActionAsset, Error));
			TestTrue(TEXT("stale error is diagnostic"), Error.Contains(TEXT("stale")));
			ActionAsset->bStale = false;

			// 2. Wrong ProjectId rejected.
			const FHarkenObjectId OriginalProjectId = ActionAsset->ProjectId;
			ActionAsset->ProjectId = FHarkenObjectId(TEXT("11111111-2222-3333-4444-555555555555"));
			TestFalse(TEXT("wrong-project Action rejected"), Subsystem->ValidateActionAsset(ActionAsset, Error));
			TestTrue(TEXT("project mismatch error is diagnostic"), Error.Contains(TEXT("Project mismatch")));
			ActionAsset->ProjectId = OriginalProjectId;

			// 3. Incompatible packMetadataVersion rejected.
			ActionAsset->PackMetadataVersion = 999999;
			TestFalse(TEXT("incompatible schema Action rejected"), Subsystem->ValidateActionAsset(ActionAsset, Error));
			TestTrue(TEXT("schema error is diagnostic"), Error.Contains(TEXT("incompatible packMetadataVersion")));
			ActionAsset->PackMetadataVersion = PlayRainPackInfo->PackMetadataVersion;

			// 4. Same-platform content hash drift (e.g. mix/volume republish without re-sync) is allowed
			// at runtime when ProjectId, schema, PackStableId, and ActionId remain valid.
			{
				const FString OriginalHash = PackAsset->ContentHashHex;
				PackAsset->ContentHashHex = TEXT("deadbeefcafebabe");
				TestTrue(TEXT("same-platform hash drift still validates pack at runtime"),
					Subsystem->ValidatePackAsset(PackAsset, Error));
				TestTrue(TEXT("same-platform hash drift still validates Action at runtime"),
					Subsystem->ValidateActionAsset(ActionAsset, Error));

				FHarkenFiringHandle DriftFiring;
				TestTrue(TEXT("same-platform hash drift still posts Action playback"),
					Subsystem->PostActionWithHandle(ActionAsset, FHarkenEmitterHandle(), nullptr, DriftFiring, Error));
				if (DriftFiring.IsValid())
				{
					Subsystem->StopActionFiring(DriftFiring, 0, Error);
					Subsystem->ReleaseActionFiring(DriftFiring, Error);
				}

				// 4b. Stale owning pack is still rejected.
				PackAsset->bStale = true;
				TestFalse(TEXT("stale owning pack rejected"), Subsystem->ValidateActionAsset(ActionAsset, Error));
				TestTrue(TEXT("stale owning pack error is diagnostic"), Error.Contains(TEXT("stale")));
				PackAsset->bStale = false;

				// 4c. Missing / renamed same-platform PackStableId is still rejected.
				const FString OriginalStableId = PackAsset->PackStableIdHex;
				PackAsset->PackStableIdHex = TEXT("1122334455667788");
				TestFalse(TEXT("renamed/missing same-platform PackStableId rejected by ValidatePackAsset"),
					Subsystem->ValidatePackAsset(PackAsset, Error));
				TestTrue(TEXT("missing PackStableId error is diagnostic"), Error.Contains(TEXT("not loaded")));
				TestFalse(TEXT("renamed/missing same-platform PackStableId rejected by ValidateActionAsset"),
					Subsystem->ValidateActionAsset(ActionAsset, Error));
				PackAsset->PackStableIdHex = OriginalStableId;

				// 4d. Deleted / unknown ActionId and VariableId are still rejected.
				const FHarkenObjectId OriginalActionId = ActionAsset->ActionId;
				ActionAsset->ActionId = FHarkenObjectId(TEXT("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"));
				TestFalse(TEXT("deleted/unknown ActionId rejected"), Subsystem->ValidateActionAsset(ActionAsset, Error));
				TestTrue(TEXT("unknown ActionId error is diagnostic"), Error.Contains(TEXT("not present")));
				ActionAsset->ActionId = OriginalActionId;

				UHarkenVariable* MissingVar = NewObject<UHarkenVariable>(GetTransientPackage());
				MissingVar->ProjectId = PackAsset->ProjectId;
				MissingVar->VariableId = FHarkenObjectId(TEXT("cccccccc-dddd-eeee-ffff-111111111111"));
				MissingVar->OwningPack = PackAsset;
				MissingVar->PackMetadataVersion = PackAsset->PackMetadataVersion;
				TestFalse(TEXT("deleted/unknown VariableId rejected"), Subsystem->ValidateVariableAsset(MissingVar, Error));
				TestTrue(TEXT("unknown VariableId error is diagnostic"), Error.Contains(TEXT("not present")));

				// 4e. AcquirePackAssetLease also succeeds on same-platform hash drift.
				FHarkenPackLeaseHandle DriftLease;
				TestTrue(TEXT("AcquirePackAssetLease accepts same-platform hash drift"),
					Subsystem->AcquirePackAssetLease(nullptr, PackAsset, DriftLease, Error));
				if (DriftLease.IsValid())
				{
					TestTrue(TEXT("ReleasePackLease succeeds after hash-drift lease"),
						Subsystem->ReleasePackLease(DriftLease, Error));
				}

				PackAsset->ContentHashHex = OriginalHash;
			}

			// 5. Companion/binary mismatch in directory rejected during inspection.
			{
				const FString MismatchDir = FPaths::Combine(TempRoot, TEXT("companion_mismatch"));
				IFileManager::Get().MakeDirectory(*MismatchDir, true);
				TArray<uint8> Bytes;
				FString Text;
				if (HarkenFileSource::ReadFileBytes(FPaths::Combine(VirtualDir, TEXT("Init.bytes")), Bytes, Error))
				{
					FFileHelper::SaveArrayToFile(Bytes, *FPaths::Combine(MismatchDir, TEXT("Init.bytes")));
				}
				if (HarkenFileSource::ReadFileText(FPaths::Combine(VirtualDir, TEXT("Init.json")), Text, Error))
				{
					FFileHelper::SaveStringToFile(Text, *FPaths::Combine(MismatchDir, TEXT("Init.json")));
				}
				if (HarkenFileSource::ReadFileBytes(FPaths::Combine(VirtualDir, TEXT("PlayRain.bytes")), Bytes, Error))
				{
					FFileHelper::SaveArrayToFile(Bytes, *FPaths::Combine(MismatchDir, TEXT("PlayRain.bytes")));
				}
				const FString WrongGuidJson = FString::Printf(
					TEXT("{\"guid\": \"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\", \"name\": \"PlayRain\", \"packMetadataVersion\": %d}"),
					PlayRainPackInfo->PackMetadataVersion);
				FFileHelper::SaveStringToFile(WrongGuidJson, *FPaths::Combine(MismatchDir, TEXT("PlayRain.json")));

				FHarkenInspectedDirectory BadInspected;
				TestFalse(TEXT("mismatched companion guid fails inspect"),
					HarkenPackInspection::InspectDirectory(MismatchDir, BadInspected, Error));
				TestFalse(TEXT("mismatch error populated"), Error.IsEmpty());
			}
		});
	});

	Describe("Firing handles, leases, emitters, and listener lifecycle", [this]()
	{
		It("auto-reaps fire-and-forget handles, enforces lease protection against premature unload, and leaves zero leaks", [this]()
		{
			const bool bProjectHasSamples = IFileManager::Get().DirectoryExists(
				*FPaths::Combine(FPaths::ProjectContentDir(), TEXT("Harken/Sample")));
			FString RelativeDir, VirtualDir, PlayRainGuid, StopRainGuid;
			if (!FindStagedSampleDirectory(RelativeDir, VirtualDir, PlayRainGuid, StopRainGuid))
			{
				if (bProjectHasSamples)
				{
					AddError(FString::Printf(TEXT("Expected staged Harken sample directory under %s."), *RelativeDir));
				}
				else
				{
					AddInfo(TEXT("No staged sample directory available; skipping runtime lifecycle test."));
				}
				return;
			}
			if (!UHarkenSubsystem::IsNullAudioCommandLineEnabled()
				&& (GEngine == nullptr || !GEngine->GetMainAudioDevice().IsValid()))
			{
				if (bProjectHasSamples)
				{
					AddError(TEXT("No Unreal audio device is active (cannot run Harken subsystem tests with -nosound)."));
				}
				else
				{
					AddWarning(TEXT("Skipping subsystem lifecycle checks because no Unreal audio device is active."));
				}
				return;
			}

			UGameInstance* TestGameInstance = NewObject<UGameInstance>(GEngine);
			TestGameInstance->AddToRoot();
			UHarkenSubsystem* Subsystem = NewObject<UHarkenSubsystem>(TestGameInstance);
			Subsystem->AddToRoot();
			ON_SCOPE_EXIT
			{
				Subsystem->StopSession();
				Subsystem->RemoveFromRoot();
				TestGameInstance->RemoveFromRoot();
			};

			FString Error;
			if (!TestTrue(TEXT("StartSession succeeded"), Subsystem->StartSession(Error)))
			{
				AddError(Error);
				return;
			}

			// Helper to pump the audio device and subsystem maintenance in headless tests so Core drains audio blocks.
			auto PumpAudioUntil = [Subsystem](TFunctionRef<bool()> Predicate, double TimeoutSeconds = 1.0) -> bool
			{
				const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
				while (FPlatformTime::Seconds() < Deadline)
				{
					if (GEngine != nullptr)
					{
						FAudioDeviceHandle MainDevice = GEngine->GetMainAudioDevice();
						if (MainDevice.IsValid())
						{
							MainDevice->Update(true);
						}
					}
					Subsystem->RunMaintenancePass();
					if (Predicate())
					{
						return true;
					}
					FPlatformProcess::Sleep(0.01f);
				}
				Subsystem->RunMaintenancePass();
				return Predicate();
			};

			// Master Bus control succeeds before canonical pack set claims Master Bus.
			TestTrue(TEXT("Master Bus volume set before pack claim"),
				Subsystem->SetBusVolumeById(FHarkenObjectId::MasterBusId().ToCanonicalString(), 0.0f, 0, Error));
			TestTrue(TEXT("Master Bus mute toggle off before pack claim"),
				Subsystem->SetBusMuteById(FHarkenObjectId::MasterBusId().ToCanonicalString(), false, 0, Error));

			// Acquire a resource lease for the sample pack directory.
			FHarkenPackLeaseHandle Lease;
			if (!TestTrue(TEXT("AcquirePackDirectoryLease succeeded"),
				Subsystem->AcquirePackDirectoryLease(nullptr, RelativeDir, Lease, Error)))
			{
				AddError(Error);
				return;
			}
			TestEqual(TEXT("1 active lease"), Subsystem->GetOutputStats().ActivePackLeaseCount, 1);

			// Once canonical pack set claims Master Bus, direct VN_BUS_MASTER mutation is cleanly refused by Core.
			TestFalse(TEXT("Master Bus direct mutation refused while claimed by canonical pack set"),
				Subsystem->SetBusVolumeById(FHarkenObjectId::MasterBusId().ToCanonicalString(), -3.0f, 0, Error));

			// Premature unload MUST be refused while lease is held.
			TestFalse(TEXT("UnloadContentIfUnused refused while leased"), Subsystem->UnloadContentIfUnused(Error));
			TestTrue(TEXT("unload refusal mentions lease"), Error.Contains(TEXT("lease")));
			TestEqual(TEXT("content remains Ready"), Subsystem->GetContentState(), EHarkenContentState::Ready);

			// Create spatial emitter, move it, and sync listener + distance reference.
			FHarkenEmitterHandle Emitter;
			const FTransform EmitterXform(FRotator(0.0, 90.0, 0.0), FVector(200.0, 300.0, 100.0));
			if (!TestTrue(TEXT("CreateEmitter succeeded"), Subsystem->CreateEmitter(nullptr, EmitterXform, 1.0f, Emitter, Error)))
			{
				AddError(Error);
				return;
			}
			TestEqual(TEXT("1 active emitter"), Subsystem->GetOutputStats().ActiveEmitterCount, 1);
			TestTrue(TEXT("SetEmitterTransform succeeded"),
				Subsystem->SetEmitterTransform(Emitter, FTransform(FRotator(10.0, -45.0, 0.0), FVector(-100.0, 50.0, 20.0)), Error));
			TestTrue(TEXT("SetEmitterDistanceScale succeeded"), Subsystem->SetEmitterDistanceScale(Emitter, 2.0f, Error));
			TestTrue(TEXT("SyncListenerTransform with override succeeded"),
				Subsystem->SyncListenerTransform(FTransform::Identity, true, FVector(100.0, 0.0, 0.0), Error));
			TestTrue(TEXT("SyncListenerTransform clear override succeeded"),
				Subsystem->SyncListenerTransform(FTransform::Identity, false, FVector::ZeroVector, Error));

			// Explicit firing lifecycle on emitter.
			FHarkenFiringHandle PlayFiring;
			if (!TestTrue(TEXT("PostActionByIdWithHandle succeeded"),
				Subsystem->PostActionByIdWithHandle(PlayRainGuid, Emitter, nullptr, PlayFiring, Error)))
			{
				AddError(Error);
				return;
			}
			TestTrue(TEXT("firing handle valid"), PlayFiring.IsValid());
			TestEqual(TEXT("1 explicit firing"), Subsystem->GetOutputStats().ActiveFiringCount, 1);

			// Pump briefly so Core admits the firing, then query.
			PumpAudioUntil([Subsystem]() { return Subsystem->GetOutputStats().UpdateCalls >= 2; }, 0.2);
			FHarkenFiringInfo FiringInfo;
			TestTrue(TEXT("QueryActionFiring succeeded"), Subsystem->QueryActionFiring(PlayFiring, FiringInfo, Error));
			TestEqual(TEXT("queried ActionId matches"), FiringInfo.ActionId, FHarkenObjectId(PlayRainGuid));

			// Release the lease while PlayRain is still active: content MUST NOT unload prematurely!
			TestTrue(TEXT("ReleasePackLease succeeded"), Subsystem->ReleasePackLease(Lease, Error));
			TestEqual(TEXT("0 active leases"), Subsystem->GetOutputStats().ActivePackLeaseCount, 0);
			if (Subsystem->IsActionFiringActive(PlayFiring))
			{
				TestEqual(TEXT("content deferred unload while firing is live"), Subsystem->GetContentState(), EHarkenContentState::Ready);
			}

			// Stop and release the explicit firing; deferred release/unload completes once Core drains the audio block.
			TestTrue(TEXT("StopActionFiring succeeded"), Subsystem->StopActionFiring(PlayFiring, 0, Error));
			TestTrue(TEXT("ReleaseActionFiring succeeded"), Subsystem->ReleaseActionFiring(PlayFiring, Error));
			TestEqual(TEXT("0 explicit firings after release"), Subsystem->GetOutputStats().ActiveFiringCount, 0);
			TestTrue(TEXT("content unloaded cleanly after lease and firing drained"),
				PumpAudioUntil([Subsystem]() { return Subsystem->GetContentState() == EHarkenContentState::None; }, 1.5));

			// Re-activate after unload (verifies revision reset to 1) and test fire-and-forget auto-reap.
			if (!TestTrue(TEXT("re-ActivatePackDirectory after unload succeeded"),
				Subsystem->ActivatePackDirectory(RelativeDir, Error)))
			{
				AddError(Error);
				return;
			}
			TestTrue(TEXT("fire-and-forget PlayRain succeeded"), Subsystem->PostAction(PlayRainGuid, Error));
			PumpAudioUntil([Subsystem]() { return Subsystem->GetOutputStats().RenderCalls > 0; }, 0.5);
			TestTrue(TEXT("fire-and-forget StopRain succeeded"), Subsystem->PostAction(StopRainGuid, Error));
			TestTrue(TEXT("auto-reap cleared terminal fire-and-forget handles"),
				PumpAudioUntil([Subsystem]() { return Subsystem->GetOutputStats().AutoReapFiringCount == 0; }, 1.5));

			// Destroy emitter and verify owner GC auto-cleanup + stale-session handle rejection.
			TestTrue(TEXT("DestroyEmitter succeeded"), Subsystem->DestroyEmitter(Emitter, Error));
			TestEqual(TEXT("0 emitters after destroy"), Subsystem->GetOutputStats().ActiveEmitterCount, 0);

			{
				UHarkenPack* TransientOwner = NewObject<UHarkenPack>(GetTransientPackage());
				FHarkenEmitterHandle OwnedEmitter;
				TestTrue(TEXT("create owner-bound emitter"),
					Subsystem->CreateEmitter(TransientOwner, FTransform::Identity, 1.0f, OwnedEmitter, Error));
				TestEqual(TEXT("1 owner-bound emitter"), Subsystem->GetOutputStats().ActiveEmitterCount, 1);
				TransientOwner->MarkAsGarbage();
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
				Subsystem->RunMaintenancePass();
				TestEqual(TEXT("owner-bound emitter cleaned up after owner GC"),
					Subsystem->GetOutputStats().ActiveEmitterCount, 0);
			}

			FHarkenEmitterHandle Session1Emitter;
			TestTrue(TEXT("create emitter for session-generation test"),
				Subsystem->CreateEmitter(nullptr, FTransform::Identity, 1.0f, Session1Emitter, Error));
			Subsystem->StopSession();
			const FHarkenOutputStats StoppedStats = Subsystem->GetOutputStats();
			TestEqual(TEXT("0 emitters after StopSession"), StoppedStats.ActiveEmitterCount, 0);
			TestEqual(TEXT("0 firings after StopSession"), StoppedStats.ActiveFiringCount, 0);
			TestEqual(TEXT("0 auto-reap firings after StopSession"), StoppedStats.AutoReapFiringCount, 0);
			TestEqual(TEXT("0 seek tickets after StopSession"), StoppedStats.ActiveSeekTicketCount, 0);
			TestEqual(TEXT("0 leases after StopSession"), StoppedStats.ActivePackLeaseCount, 0);

			TestTrue(TEXT("restart session"), Subsystem->StartSession(Error));
			TestFalse(TEXT("stale emitter from prior session rejected"),
				Subsystem->SetEmitterTransform(Session1Emitter, FTransform::Identity, Error));
			TestTrue(TEXT("error mentions earlier session"), Error.Contains(TEXT("earlier session")));

			// Async activation completing while session is Suspended must transition to Ready (not stay stuck in Loading).
			TestTrue(TEXT("start async activation"), Subsystem->ActivatePackDirectoryAsync(RelativeDir, Error));
			Subsystem->SuspendSession();
			TestEqual(TEXT("session is Suspended"), Subsystem->GetSessionState(), EHarkenSessionState::Suspended);
			const double AsyncDeadline = FPlatformTime::Seconds() + 3.0;
			while (Subsystem->GetContentState() == EHarkenContentState::Loading && FPlatformTime::Seconds() < AsyncDeadline)
			{
				FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
				FPlatformProcess::Sleep(0.005f);
			}
			TestEqual(TEXT("async activation completed to Ready while Suspended"),
				Subsystem->GetContentState(), EHarkenContentState::Ready);
			Subsystem->ResumeSession();
			TestEqual(TEXT("session resumed cleanly"), Subsystem->GetSessionState(), EHarkenSessionState::Running);

			// Cross-platform shared reference asset validation: OwningPack synced on another platform has a different
			// PackStableId and ContentHash, so Action validation must still accept valid ProjectId + active ActionId
			// while continuing to reject stale assets, wrong ProjectId, or unknown ActionId.
			{
				FHarkenInspectedDirectory ActiveInspected;
				TestTrue(TEXT("inspect active sample dir for cross-platform asset test"),
					HarkenPackInspection::InspectDirectory(RelativeDir, ActiveInspected, Error));

				UHarkenPack* ForeignPack = NewObject<UHarkenPack>(GetTransientPackage());
				ForeignPack->ProjectId = ActiveInspected.ProjectId;
				ForeignPack->PackStableIdHex = TEXT("1111222233334444");
				ForeignPack->ContentHashHex = TEXT("5555666677778888");
				ForeignPack->Platform = TEXT("OtherPlatform");
				ForeignPack->PublicationDirectory = TEXT("Harken/Sample/OtherPlatform");
				ForeignPack->PackMetadataVersion = ActiveInspected.Packs.Num() > 0 ? ActiveInspected.Packs[0].PackMetadataVersion : 5;

				UHarkenAction* SharedAction = NewObject<UHarkenAction>(GetTransientPackage());
				SharedAction->ProjectId = ActiveInspected.ProjectId;
				SharedAction->ActionId = FHarkenObjectId(PlayRainGuid);
				SharedAction->OwningPack = ForeignPack;
				SharedAction->PackMetadataVersion = ForeignPack->PackMetadataVersion;

				TestTrue(TEXT("cross-platform Pack asset validates against active project"),
					Subsystem->ValidatePackAsset(ForeignPack, Error));
				TestTrue(TEXT("cross-platform Action asset validates against active project and ActionId"),
					Subsystem->ValidateActionAsset(SharedAction, Error));

				ForeignPack->bStale = true;
				TestFalse(TEXT("cross-platform Action with stale OwningPack is rejected"),
					Subsystem->ValidateActionAsset(SharedAction, Error));
				ForeignPack->bStale = false;

				ForeignPack->ProjectId = FHarkenObjectId(TEXT("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"));
				TestFalse(TEXT("cross-platform Action with mismatched OwningPack ProjectId is rejected"),
					Subsystem->ValidateActionAsset(SharedAction, Error));
				ForeignPack->ProjectId = ActiveInspected.ProjectId;

				SharedAction->ActionId = FHarkenObjectId(TEXT("bbbbbbbb-cccc-dddd-eeee-ffffffffffff"));
				TestFalse(TEXT("cross-platform Action with unknown ActionId is rejected"),
					Subsystem->ValidateActionAsset(SharedAction, Error));
			}

			// GameInstance and GameInstanceSubsystem leases must survive transient/map UWorld teardown,
			// while world-scoped leases and emitters bound to that UWorld are still cleaned up.
			{
				UWorld* TransientWorld = UWorld::CreateWorld(
					EWorldType::Game, false, TEXT("HarkenLeaseTeardownTestWorld"));
				TestNotNull(TEXT("created transient world for lease teardown test"), TransientWorld);
				ON_SCOPE_EXIT
				{
					if (TransientWorld != nullptr)
					{
						TransientWorld->DestroyWorld(false);
					}
				};

				FHarkenPackLeaseHandle SubsystemLease;
				FHarkenPackLeaseHandle GameInstanceLease;
				FHarkenPackLeaseHandle WorldLease;
				FHarkenEmitterHandle WorldEmitter;
				TestTrue(TEXT("GameInstanceSubsystem lease acquired"),
					Subsystem->AcquirePackDirectoryLease(Subsystem, RelativeDir, SubsystemLease, Error));
				TestTrue(TEXT("GameInstance lease acquired"),
					Subsystem->AcquirePackDirectoryLease(TestGameInstance, RelativeDir, GameInstanceLease, Error));
				TestTrue(TEXT("World-scoped lease acquired"),
					Subsystem->AcquirePackDirectoryLease(TransientWorld, RelativeDir, WorldLease, Error));
				TestTrue(TEXT("World-scoped emitter created"),
					Subsystem->CreateEmitter(TransientWorld, FTransform::Identity, 1.0f, WorldEmitter, Error));
				TestEqual(TEXT("3 leases active before world teardown"),
					Subsystem->GetOutputStats().ActivePackLeaseCount, 3);
				TestEqual(TEXT("1 world emitter active before world teardown"),
					Subsystem->GetOutputStats().ActiveEmitterCount, 1);

				FWorldDelegates::OnWorldBeginTearDown.Broadcast(TransientWorld);
				Subsystem->RunMaintenancePass();

				TestEqual(TEXT("world-scoped emitter removed on world teardown"),
					Subsystem->GetOutputStats().ActiveEmitterCount, 0);
				TestEqual(TEXT("GameInstance and Subsystem leases survived world teardown"),
					Subsystem->GetOutputStats().ActivePackLeaseCount, 2);
				TestEqual(TEXT("content remains Ready after transient world teardown"),
					Subsystem->GetContentState(), EHarkenContentState::Ready);

				TestTrue(TEXT("release surviving GameInstanceSubsystem lease"),
					Subsystem->ReleasePackLease(SubsystemLease, Error));
				TestTrue(TEXT("release surviving GameInstance lease"),
					Subsystem->ReleasePackLease(GameInstanceLease, Error));
				TestEqual(TEXT("0 leases after releasing surviving leases"),
					Subsystem->GetOutputStats().ActivePackLeaseCount, 0);
				TestTrue(TEXT("content unloads once surviving leases are released"),
					PumpAudioUntil([Subsystem]() { return Subsystem->GetContentState() == EHarkenContentState::None; }, 1.5));
			}

			// PIE EndPlayMap safety: no object inside TestGameInstance's outer hierarchy may be rooted
			// (mirrors UEditorEngine::EndPlayMap's ForEachObjectWithOuter -> MarkAsGarbage check), and
			// repeated StartSession/StopSession cycles must unregister and unroot transient submixes cleanly.
			{
				int32 RootedUnderGameInstance = 0;
				ForEachObjectWithOuter(TestGameInstance,
					[&RootedUnderGameInstance, Subsystem](UObject* Obj)
					{
						if (Obj != nullptr && Obj != Subsystem && Obj->IsRooted())
						{
							++RootedUnderGameInstance;
						}
					},
					EGetObjectsFlags::IncludeNestedObjects);
				TestEqual(TEXT("no rooted objects under GameInstance while Harken session is running"),
					RootedUnderGameInstance, 0);

				Subsystem->StopSession();
				Subsystem->StopSession(); // Idempotent second stop must not double-release.
				FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);

				TestTrue(TEXT("restart session cleanly after idempotent double StopSession"),
					Subsystem->StartSession(Error));
				RootedUnderGameInstance = 0;
				ForEachObjectWithOuter(TestGameInstance,
					[&RootedUnderGameInstance, Subsystem](UObject* Obj)
					{
						if (Obj != nullptr && Obj != Subsystem && Obj->IsRooted())
						{
							++RootedUnderGameInstance;
						}
					},
					EGetObjectsFlags::IncludeNestedObjects);
				TestEqual(TEXT("still no rooted objects under GameInstance after session restart"),
					RootedUnderGameInstance, 0);
			}
		});
	});

	Describe("Null audio output mode and passive UE NullDevice diagnostics", [this]()
	{
		It("runs full scheduling, rendering, and firing completion callbacks in Null audio mode without a physical device", [this]()
		{
			const bool bProjectHasSamples = IFileManager::Get().DirectoryExists(
				*FPaths::Combine(FPaths::ProjectContentDir(), TEXT("Harken/Sample")));
			FString RelativeDir;
			FString VirtualDir;
			FString PlayRainGuid;
			FString StopRainGuid;
			if (!FindStagedSampleDirectory(RelativeDir, VirtualDir, PlayRainGuid, StopRainGuid))
			{
				if (bProjectHasSamples)
				{
					AddError(FString::Printf(TEXT("Expected staged sample directory %s is missing or incomplete."), *RelativeDir));
				}
				else
				{
					AddInfo(TEXT("No staged sample directory available; skipping Null audio mode test."));
				}
				return;
			}

			UGameInstance* TestGameInstance = NewObject<UGameInstance>(GEngine);
			TestGameInstance->AddToRoot();
			UHarkenSubsystem* Subsystem = NewObject<UHarkenSubsystem>(TestGameInstance);
			Subsystem->AddToRoot();
			Subsystem->SetNullAudioModeOverride(true);
			ON_SCOPE_EXIT
			{
				Subsystem->StopSession();
				Subsystem->SetNullAudioModeOverride(TOptional<bool>());
				Subsystem->RemoveFromRoot();
				TestGameInstance->RemoveFromRoot();
			};

			FString Error;
			if (!TestTrue(TEXT("StartSession succeeded in Null audio mode"), Subsystem->StartSession(Error)))
			{
				AddError(Error);
				return;
			}

			const FHarkenOutputStats InitStats = Subsystem->GetOutputStats();
			TestEqual(TEXT("Null mode session is Running"), InitStats.SessionState, EHarkenSessionState::Running);
			TestEqual(TEXT("Null mode OutputMode is CommandLineNull"), InitStats.OutputMode, EHarkenOutputMode::CommandLineNull);
			TestTrue(TEXT("bNullAudioCommandLineActive is true"), InitStats.bNullAudioCommandLineActive);
			TestFalse(TEXT("bUeUsingNullDevice is false in explicit Null mode"), InitStats.bUeUsingNullDevice);
			TestEqual(TEXT("Null mode does not bind an Unreal AudioDeviceId"), InitStats.AudioDeviceId, 0);
			TestEqual(TEXT("Null mode uses 48000 Hz host rate"), InitStats.SessionSampleRate, 48000);
			TestEqual(TEXT("Null mode uses stereo channels"), InitStats.SessionChannels, 2);
			TestEqual(TEXT("Null pull thread populates GeneratorSampleRate"), InitStats.GeneratorSampleRate, 48000);
			TestEqual(TEXT("Null pull thread populates GeneratorFramesPerCallback"), InitStats.GeneratorFramesPerCallback, 512);

			if (!TestTrue(TEXT("ActivatePackDirectory succeeded in Null audio mode"),
				Subsystem->ActivatePackDirectory(RelativeDir, Error)))
			{
				AddError(Error);
				return;
			}

			auto WaitUntil = [Subsystem](TFunctionRef<bool()> Predicate, double TimeoutSeconds = 1.5) -> bool
			{
				const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
				while (FPlatformTime::Seconds() < Deadline)
				{
					FTSTicker::GetCoreTicker().Tick(0.01f);
					Subsystem->RunMaintenancePass();
					if (Predicate())
					{
						return true;
					}
					FPlatformProcess::Sleep(0.01f);
				}
				FTSTicker::GetCoreTicker().Tick(0.01f);
				Subsystem->RunMaintenancePass();
				return Predicate();
			};

			// Submit explicit firing and confirm self-paced pull thread advances Core rendering and updates.
			FHarkenFiringHandle ExplicitFiring;
			if (!TestTrue(TEXT("PostActionByIdWithHandle succeeded in Null mode"),
				Subsystem->PostActionByIdWithHandle(PlayRainGuid, FHarkenEmitterHandle(), nullptr, ExplicitFiring, Error)))
			{
				AddError(Error);
				return;
			}
			TestTrue(TEXT("Null pull thread rendered audio blocks and ran updates without physical device"),
				WaitUntil([Subsystem]()
				{
					const FHarkenOutputStats S = Subsystem->GetOutputStats();
					return S.RenderCalls >= 5 && S.RenderedFrames >= 5 * 512 && S.UpdateCalls >= 5;
				}, 1.5));

			const FHarkenOutputStats RenderStats = Subsystem->GetOutputStats();
			TestEqual(TEXT("0 failed render calls in Null mode"), RenderStats.FailedRenderCalls, static_cast<int64>(0));
			TestEqual(TEXT("0 deadline misses in Null mode"), RenderStats.DeadlineMissQuanta, static_cast<int64>(0));
			TestEqual(TEXT("0 late events in Null mode"), RenderStats.LateConsumedEvents, static_cast<int64>(0));
			TestEqual(TEXT("0 notification drops in Null mode"), RenderStats.NotificationDrops, static_cast<int64>(0));
			TestTrue(TEXT("no error in Null mode"), RenderStats.LastError.IsEmpty());
			TestTrue(TEXT("AvgRenderMicros populated in Null mode"), RenderStats.AvgRenderMicros >= 0.0f);
			TestTrue(TEXT("P99RenderMicros bounded by MaxRenderMicros"),
				RenderStats.P99RenderMicros >= 0 && RenderStats.P99RenderMicros <= RenderStats.MaxRenderMicros);
			TestTrue(TEXT("AvgUpdateIntervalMs populated and bounded by MaxUpdateIntervalMs"),
				RenderStats.AvgUpdateIntervalMs > 0.0f
					&& RenderStats.AvgUpdateIntervalMs <= RenderStats.MaxUpdateIntervalMs + 0.01f);

			FHarkenFiringInfo FiringInfo;
			TestTrue(TEXT("QueryActionFiring succeeds in Null mode"), Subsystem->QueryActionFiring(ExplicitFiring, FiringInfo, Error));
			TestEqual(TEXT("queried ActionId matches PlayRain"), FiringInfo.ActionId, FHarkenObjectId(PlayRainGuid));

			// Suspend closes the output gate so the Null pull thread stops advancing RenderCalls until Resume.
			Subsystem->SuspendSession();
			TestEqual(TEXT("Null session suspended"), Subsystem->GetSessionState(), EHarkenSessionState::Suspended);
			const int64 CallsAtSuspend = Subsystem->GetOutputStats().RenderCalls;
			FPlatformProcess::Sleep(0.06f);
			TestEqual(TEXT("Null pull thread does not render while suspended"),
				Subsystem->GetOutputStats().RenderCalls, CallsAtSuspend);
			Subsystem->ResumeSession();
			TestEqual(TEXT("Null session resumed"), Subsystem->GetSessionState(), EHarkenSessionState::Running);
			TestTrue(TEXT("Null pull thread resumes rendering after ResumeSession"),
				WaitUntil([Subsystem, CallsAtSuspend]()
				{
					return Subsystem->GetOutputStats().RenderCalls > CallsAtSuspend + 2;
				}, 1.0));

			// Stop explicit firing and verify fire-and-forget completion auto-reap callback pipeline in Null mode.
			TestTrue(TEXT("StopActionFiring succeeded in Null mode"), Subsystem->StopActionFiring(ExplicitFiring, 0, Error));
			TestTrue(TEXT("ReleaseActionFiring succeeded in Null mode"), Subsystem->ReleaseActionFiring(ExplicitFiring, Error));
			TestTrue(TEXT("fire-and-forget PlayRain succeeded in Null mode"), Subsystem->PostAction(PlayRainGuid, Error));
			TestTrue(TEXT("fire-and-forget StopRain succeeded in Null mode"), Subsystem->PostAction(StopRainGuid, Error));
			TestTrue(TEXT("auto-reap completed terminal fire-and-forget handles in Null mode"),
				WaitUntil([Subsystem]()
				{
					return Subsystem->GetOutputStats().AutoReapFiringCount == 0;
				}, 1.5));

			Subsystem->StopSession();
			const FHarkenOutputStats StoppedStats = Subsystem->GetOutputStats();
			TestEqual(TEXT("stopped Null session reports OutputMode None"), StoppedStats.OutputMode, EHarkenOutputMode::None);
			TestFalse(TEXT("stopped Null session clears bNullAudioCommandLineActive"), StoppedStats.bNullAudioCommandLineActive);
			TestEqual(TEXT("0 active firings after StopSession"), StoppedStats.ActiveFiringCount, 0);
			TestEqual(TEXT("0 auto-reap firings after StopSession"), StoppedStats.AutoReapFiringCount, 0);
			TestEqual(TEXT("0 leases after StopSession"), StoppedStats.ActivePackLeaseCount, 0);
		});

		It("detects UE passive StartRunningNullDevice fallback and recovery in diagnostics", [this]()
		{
			// Part A: Verify the member-pointer probe directly against UE's real IAudioMixerPlatformInterface layout.
			struct FFakeMixerPlatform final : Audio::IAudioMixerPlatformInterface
			{
				void SetNullDeviceFlag(bool bEnabled) { bIsUsingNullDevice = bEnabled; }
				virtual FString GetPlatformApi() const override { return TEXT("Fake"); }
				virtual bool InitializeHardware() override { return true; }
				virtual bool TeardownHardware() override { return true; }
				virtual bool IsInitialized() const override { return true; }
				virtual bool GetOutputDeviceInfo(const uint32, Audio::FAudioPlatformDeviceInfo&) override { return false; }
				virtual FAudioPlatformSettings GetPlatformSettings() const override { return FAudioPlatformSettings(); }
				virtual bool OpenAudioStream(const Audio::FAudioMixerOpenStreamParams&) override { return false; }
				virtual bool CloseAudioStream() override { return true; }
				virtual bool StartAudioStream() override { return false; }
				virtual bool StopAudioStream() override { return true; }
				virtual Audio::FAudioPlatformDeviceInfo GetPlatformDeviceInfo() const override { return Audio::FAudioPlatformDeviceInfo(); }
				virtual FString GetDefaultDeviceName() override { return FString(); }
			};

			FFakeMixerPlatform FakePlatform;
			TestFalse(TEXT("null platform pointer reports false"), HarkenIsMixerPlatformUsingNullDevice(nullptr));
			TestFalse(TEXT("fresh IAudioMixerPlatformInterface reports bIsUsingNullDevice=false"),
				HarkenIsMixerPlatformUsingNullDevice(&FakePlatform));
			FakePlatform.SetNullDeviceFlag(true);
			TestTrue(TEXT("probe detects IAudioMixerPlatformInterface::bIsUsingNullDevice=true"),
				HarkenIsMixerPlatformUsingNullDevice(&FakePlatform));
			FakePlatform.SetNullDeviceFlag(false);
			TestFalse(TEXT("probe detects recovery to bIsUsingNullDevice=false"),
				HarkenIsMixerPlatformUsingNullDevice(&FakePlatform));

			// Part B: Verify subsystem Tick transitions OutputMode between AudioMixer and UeNullFallback without failing the session.
			if (GEngine == nullptr || !GEngine->GetMainAudioDevice().IsValid())
			{
				AddInfo(TEXT("No active Unreal audio device (-nosound); skipping live AudioMixer passive fallback transition check."));
				return;
			}

			UGameInstance* TestGameInstance = NewObject<UGameInstance>(GEngine);
			TestGameInstance->AddToRoot();
			UHarkenSubsystem* Subsystem = NewObject<UHarkenSubsystem>(TestGameInstance);
			Subsystem->AddToRoot();
			bool bSimulatedUeNull = false;
			Subsystem->SetNullAudioModeOverride(false);
			Subsystem->SetUeNullDeviceProbeOverride([&bSimulatedUeNull](FAudioDevice*) { return bSimulatedUeNull; });
			ON_SCOPE_EXIT
			{
				Subsystem->StopSession();
				Subsystem->SetUeNullDeviceProbeOverride(nullptr);
				Subsystem->SetNullAudioModeOverride(TOptional<bool>());
				Subsystem->RemoveFromRoot();
				TestGameInstance->RemoveFromRoot();
			};

			FString Error;
			if (!TestTrue(TEXT("StartSession succeeded for passive NullDevice test"), Subsystem->StartSession(Error)))
			{
				AddError(Error);
				return;
			}

			FHarkenOutputStats Stats = Subsystem->GetOutputStats();
			TestEqual(TEXT("normal session starts in AudioMixer mode"), Stats.OutputMode, EHarkenOutputMode::AudioMixer);
			TestFalse(TEXT("normal session starts with bUeUsingNullDevice=false"), Stats.bUeUsingNullDevice);
			TestFalse(TEXT("normal session starts with bNullAudioCommandLineActive=false"), Stats.bNullAudioCommandLineActive);

			bSimulatedUeNull = true;
			FTSTicker::GetCoreTicker().Tick(0.016f);
			Stats = Subsystem->GetOutputStats();
			TestEqual(TEXT("session stays Running on passive UE NullDevice fallback"),
				Stats.SessionState, EHarkenSessionState::Running);
			TestEqual(TEXT("OutputMode transitions to UeNullFallback"),
				Stats.OutputMode, EHarkenOutputMode::UeNullFallback);
			TestTrue(TEXT("bUeUsingNullDevice reports true"), Stats.bUeUsingNullDevice);
			TestFalse(TEXT("passive fallback is distinct from command-line Null mode"), Stats.bNullAudioCommandLineActive);

			bSimulatedUeNull = false;
			FTSTicker::GetCoreTicker().Tick(0.016f);
			Stats = Subsystem->GetOutputStats();
			TestEqual(TEXT("OutputMode recovers to AudioMixer"), Stats.OutputMode, EHarkenOutputMode::AudioMixer);
			TestFalse(TEXT("bUeUsingNullDevice clears on recovery"), Stats.bUeUsingNullDevice);
		});

		It("inspects packs sequentially with bounded peak buffer and reuses cached digests via chunked streaming", [this]()
		{
			const FString RelativeDir = FString::Printf(TEXT("Harken/Sample/%s"), *UHarkenSubsystem::GetDefaultPlatformDirectoryName());
			const FString SourceFullDir = FPaths::Combine(FPaths::ProjectContentDir(), RelativeDir);
			if (!IFileManager::Get().DirectoryExists(*SourceFullDir))
			{
				AddError(FString::Printf(TEXT("Required sample directory not found: %s"), *SourceFullDir));
				return;
			}

			FHarkenInspectedDirectory Inspected;
			FString Error;
			if (!TestTrue(TEXT("InspectDirectory succeeded"), HarkenPackInspection::InspectDirectory(RelativeDir, Inspected, Error)))
			{
				AddError(Error);
				return;
			}

			uint64 InitSize = 0;
			uint64 MaxContentPackSize = 0;
			uint64 TotalPackBytes = 0;
			int32 ContentPackCount = 0;
			for (const FHarkenInspectedPack& Pack : Inspected.Packs)
			{
				TotalPackBytes += Pack.InspectedByteCount;
				if (Pack.bInit)
				{
					InitSize = Pack.InspectedByteCount;
				}
				else
				{
					++ContentPackCount;
					MaxContentPackSize = FMath::Max(MaxContentPackSize, Pack.InspectedByteCount);
				}
			}

			TestTrue(TEXT("sample directory has at least two content packs"), ContentPackCount >= 2);
			TestEqual(TEXT("sequential inspection peak buffer equals Init + largest single content pack"),
				Inspected.PeakInspectBufferBytes, InitSize + MaxContentPackSize);
			TestTrue(TEXT("peak buffer stays strictly below total directory pack bytes"),
				Inspected.PeakInspectBufferBytes < TotalPackBytes);

			FHarkenPackReuseCache Cache;
			Cache.ProjectId = Inspected.ProjectId;
			Cache.InitPackStableId = Inspected.InitPackStableId;
			Cache.InitContentHash = Inspected.InitContentHash;
			Cache.Variables = Inspected.Variables;
			for (const FHarkenInspectedPack& Pack : Inspected.Packs)
			{
				Cache.PacksByLowerFileName.Add(Pack.PackFileName.ToLower(), Pack);
			}

			FHarkenInspectedDirectory CachedInspected;
			if (!TestTrue(TEXT("cached InspectDirectory succeeded"),
				HarkenPackInspection::InspectDirectory(RelativeDir, CachedInspected, Error, nullptr, &Cache)))
			{
				AddError(Error);
				return;
			}
			TestEqual(TEXT("unchanged cached inspection allocates zero full-file buffers"),
				CachedInspected.PeakInspectBufferBytes, static_cast<uint64>(0));
			TestEqual(TEXT("cached inspection preserves pack count"), CachedInspected.Packs.Num(), Inspected.Packs.Num());
			for (const FHarkenInspectedPack& Pack : CachedInspected.Packs)
			{
				TestTrue(FString::Printf(TEXT("pack %s reused via chunked MD5 cache"), *Pack.PackFileName), Pack.bUnchangedFromCache);
			}

			std::atomic<bool> Abandoned(true);
			FHarkenInspectedDirectory CancelledInspected;
			TestFalse(TEXT("cancelled InspectDirectory aborts cleanly"),
				HarkenPackInspection::InspectDirectory(RelativeDir, CancelledInspected, Error, &Abandoned));
		});

#if WITH_EDITOR
		It("hot-reloads packs in-place, defers removal under live lease/firing, and rolls back on corrupt files", [this]()
		{
			FString RelativeDir;
			FString VirtualDir;
			FString SamplePlayRainGuid;
			FString SampleStopRainGuid;
			if (!FindStagedSampleDirectory(RelativeDir, VirtualDir, SamplePlayRainGuid, SampleStopRainGuid))
			{
				AddError(TEXT("Required Harken/Sample directory was not found."));
				return;
			}
			const FString SourceFullDir = FPaths::ConvertRelativePathToFull(VirtualDir);

			const FString HotReloadTempDir = FPaths::ConvertRelativePathToFull(FPaths::Combine(
				FPaths::ProjectSavedDir(),
				FString::Printf(TEXT("HarkenTestHotReload_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits))));
			IFileManager::Get().MakeDirectory(*HotReloadTempDir, true);
			ON_SCOPE_EXIT
			{
				IFileManager::Get().DeleteDirectory(*HotReloadTempDir, false, true);
			};

			TArray<FString> SourceFiles;
			IFileManager::Get().FindFiles(SourceFiles, *FPaths::Combine(SourceFullDir, TEXT("*")), true, false);
			for (const FString& FileName : SourceFiles)
			{
				TestTrue(FString::Printf(TEXT("copied sample file %s"), *FileName),
					IFileManager::Get().Copy(*FPaths::Combine(HotReloadTempDir, FileName), *FPaths::Combine(SourceFullDir, FileName)) == COPY_OK);
			}

			UGameInstance* TestGameInstance = NewObject<UGameInstance>(GetTransientPackage());
			TestGameInstance->AddToRoot();
			UHarkenSubsystem* Subsystem = NewObject<UHarkenSubsystem>(TestGameInstance);
			Subsystem->AddToRoot();
			Subsystem->SetNullAudioModeOverride(true);
			ON_SCOPE_EXIT
			{
				Subsystem->StopSession();
				Subsystem->SetNullAudioModeOverride(TOptional<bool>());
				Subsystem->RemoveFromRoot();
				TestGameInstance->RemoveFromRoot();
			};

			FString Error;
			if (!TestTrue(TEXT("StartSession succeeded in Null audio mode for hot-reload"), Subsystem->StartSession(Error)))
			{
				AddError(Error);
				return;
			}

			FHarkenPackLeaseHandle Lease;
			if (!TestTrue(TEXT("AcquirePackDirectoryLease succeeded"),
				Subsystem->AcquirePackDirectoryLease(TestGameInstance, HotReloadTempDir, Lease, Error)))
			{
				AddError(Error);
				return;
			}

			const FHarkenOutputStats BaselineStats = Subsystem->GetOutputStats();
			const int64 InitialRev = BaselineStats.ActiveSetRevision;
			const FString InitialIdentity = BaselineStats.ContentIdentity;
			TestEqual(TEXT("active content ready"), BaselineStats.ContentState, EHarkenContentState::Ready);

			// Start an explicit firing so live-firing protection is exercised.
			FHarkenFiringHandle Firing;
			if (!TestTrue(TEXT("PostActionByIdWithHandle succeeded"),
				Subsystem->PostActionByIdWithHandle(SamplePlayRainGuid, FHarkenEmitterHandle(), TestGameInstance, Firing, Error)))
			{
				AddError(Error);
				return;
			}

			auto WaitUntilDrained = [Subsystem](TFunctionRef<bool()> Predicate, double TimeoutSeconds = 1.5) -> bool
			{
				const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
				while (FPlatformTime::Seconds() < Deadline)
				{
					FTSTicker::GetCoreTicker().Tick(0.01f);
					Subsystem->RunMaintenancePass();
					if (Predicate())
					{
						return true;
					}
					FPlatformProcess::Sleep(0.01f);
				}
				FTSTicker::GetCoreTicker().Tick(0.01f);
				Subsystem->RunMaintenancePass();
				return Predicate();
			};

			// 1. No-op hot-reload leaves revision untouched.
			bool bDeferred = false;
			TestTrue(TEXT("no-op hot-reload succeeds"), Subsystem->HotReloadActivePackDirectory(Error, &bDeferred));
			TestFalse(TEXT("no-op hot-reload is not deferred"), bDeferred);
			TestEqual(TEXT("no-op hot-reload keeps revision"), Subsystem->GetOutputStats().ActiveSetRevision, InitialRev);

			// 2. Corrupt pack hot-reload fails and retains previous active content intact.
			const FString PlayRainBytesPath = FPaths::Combine(HotReloadTempDir, TEXT("PlayRain.bytes"));
			TArray<uint8> Junk;
			Junk.Init(0xAB, 64);
			TestTrue(TEXT("wrote corrupt PlayRain.bytes"), FFileHelper::SaveArrayToFile(Junk, *PlayRainBytesPath));
			AddExpectedError(TEXT("Harken hot-reload inspection failed"), EAutomationExpectedErrorFlags::Contains, 1);
			TestFalse(TEXT("corrupt pack hot-reload fails"), Subsystem->HotReloadActivePackDirectory(Error, &bDeferred));
			TestFalse(TEXT("corrupt pack hot-reload records error"), Subsystem->GetLastHotReloadError().IsEmpty());
			TestEqual(TEXT("previous content remains Ready after failed hot-reload"),
				Subsystem->GetContentState(), EHarkenContentState::Ready);
			TestEqual(TEXT("previous revision retained after failed hot-reload"),
				Subsystem->GetOutputStats().ActiveSetRevision, InitialRev);
			TestEqual(TEXT("previous identity retained after failed hot-reload"),
				Subsystem->GetOutputStats().ContentIdentity, InitialIdentity);
			TestTrue(TEXT("previous firing remains queryable after failed hot-reload"),
				Subsystem->IsActionFiringActive(Firing));

			// Restore PlayRain.bytes and verify no-op recovery clears the stale hot-reload error from LastError too.
			TestTrue(TEXT("restored PlayRain.bytes"),
				IFileManager::Get().Copy(*PlayRainBytesPath, *FPaths::Combine(SourceFullDir, TEXT("PlayRain.bytes"))) == COPY_OK);
			bDeferred = false;
			TestTrue(TEXT("no-op hot-reload after restoring corrupt pack succeeds"),
				Subsystem->HotReloadActivePackDirectory(Error, &bDeferred));
			TestFalse(TEXT("no-op recovery hot-reload is not deferred"), bDeferred);
			TestTrue(TEXT("no-op recovery clears LastHotReloadError"), Subsystem->GetLastHotReloadError().IsEmpty());
			TestTrue(TEXT("no-op recovery clears stale hot-reload LastError"), Subsystem->GetLastError().IsEmpty());

			// 3. Removing an active pack while lease + live firing are active defers hot-reload until idle.
			const FString StopRainBytesPath = FPaths::Combine(HotReloadTempDir, TEXT("StopRain.bytes"));
			const FString StopRainJsonPath = FPaths::Combine(HotReloadTempDir, TEXT("StopRain.json"));
			TestTrue(TEXT("deleted StopRain.bytes"), IFileManager::Get().Delete(*StopRainBytesPath));
			TestTrue(TEXT("deleted StopRain.json"), IFileManager::Get().Delete(*StopRainJsonPath));

			bDeferred = false;
			TestTrue(TEXT("pack removal under active lease defers cleanly"),
				Subsystem->HotReloadActivePackDirectory(Error, &bDeferred));
			TestTrue(TEXT("hot-reload flagged as deferred"), bDeferred);
			TestTrue(TEXT("subsystem tracks pending deferred hot-reload"), Subsystem->HasPendingDeferredHotReload());
			TestEqual(TEXT("revision unchanged while deferred"), Subsystem->GetOutputStats().ActiveSetRevision, InitialRev);

			// Release live firing and lease; wait for Core firing to reach terminal state and drain.
			TestTrue(TEXT("StopActionFiring succeeded"), Subsystem->StopActionFiring(Firing, 0, Error));
			TestTrue(TEXT("ReleaseActionFiring succeeded"), Subsystem->ReleaseActionFiring(Firing, Error));
			TestTrue(TEXT("ReleasePackLease succeeded"), Subsystem->ReleasePackLease(Lease, Error));
			TestTrue(TEXT("firings and leases drained cleanly"),
				WaitUntilDrained([Subsystem]()
				{
					const FHarkenOutputStats S = Subsystem->GetOutputStats();
					return S.ActivePackLeaseCount == 0 && S.ActiveFiringCount == 0 && S.AutoReapFiringCount == 0;
				}, 1.5));

			// 3b. Deferred hot-reload auto-applies once a live firing drains on a non-unloading pack set.
			TestTrue(TEXT("restored StopRain.bytes for deferred apply check"),
				IFileManager::Get().Copy(*StopRainBytesPath, *FPaths::Combine(SourceFullDir, TEXT("StopRain.bytes"))) == COPY_OK);
			TestTrue(TEXT("restored StopRain.json for deferred apply check"),
				IFileManager::Get().Copy(*StopRainJsonPath, *FPaths::Combine(SourceFullDir, TEXT("StopRain.json"))) == COPY_OK);
			if (!TestTrue(TEXT("ActivatePackDirectory succeeded for deferred apply check"),
				Subsystem->ActivatePackDirectory(HotReloadTempDir, Error)))
			{
				AddError(Error);
				return;
			}
			const int64 RevBeforeDeferredApply = Subsystem->GetOutputStats().ActiveSetRevision;
			const int32 ReloadsBeforeDeferredApply = Subsystem->GetHotReloadCount();
			FHarkenFiringHandle DeferredFiring;
			if (!TestTrue(TEXT("PostActionByIdWithHandle succeeded for deferred apply check"),
				Subsystem->PostActionByIdWithHandle(SamplePlayRainGuid, FHarkenEmitterHandle(), TestGameInstance, DeferredFiring, Error)))
			{
				AddError(Error);
				return;
			}
			TestTrue(TEXT("deleted StopRain.bytes for deferred apply check"), IFileManager::Get().Delete(*StopRainBytesPath));
			TestTrue(TEXT("deleted StopRain.json for deferred apply check"), IFileManager::Get().Delete(*StopRainJsonPath));
			bDeferred = false;
			TestTrue(TEXT("pack removal under live firing defers"), Subsystem->HotReloadActivePackDirectory(Error, &bDeferred));
			TestTrue(TEXT("deferred flag set under live firing"), bDeferred);
			TestTrue(TEXT("HasPendingDeferredHotReload is true"), Subsystem->HasPendingDeferredHotReload());
			TestEqual(TEXT("revision held while live firing active"),
				Subsystem->GetOutputStats().ActiveSetRevision, RevBeforeDeferredApply);

			TestTrue(TEXT("StopActionFiring for deferred apply check"), Subsystem->StopActionFiring(DeferredFiring, 0, Error));
			TestTrue(TEXT("ReleaseActionFiring for deferred apply check"), Subsystem->ReleaseActionFiring(DeferredFiring, Error));
			TestTrue(TEXT("deferred hot-reload auto-applied once firing drained"),
				WaitUntilDrained([Subsystem, RevBeforeDeferredApply]()
				{
					return !Subsystem->HasPendingDeferredHotReload() &&
						Subsystem->GetOutputStats().ActiveSetRevision > RevBeforeDeferredApply;
				}, 1.5));
			TestEqual(TEXT("deferred hot-reload incremented HotReloadCount"),
				Subsystem->GetHotReloadCount(), ReloadsBeforeDeferredApply + 1);

			// 4. Acquire lease on reduced pack set, add StopRain back, and verify async in-place hot-reload.
			if (!TestTrue(TEXT("acquired lease on reduced pack set"),
				Subsystem->AcquirePackDirectoryLease(TestGameInstance, HotReloadTempDir, Lease, Error)))
			{
				AddError(Error);
				return;
			}

			const int64 RevBeforeAdd = Subsystem->GetOutputStats().ActiveSetRevision;
			const int32 ReloadCountBeforeAdd = Subsystem->GetHotReloadCount();

			TestTrue(TEXT("restored StopRain.bytes"),
				IFileManager::Get().Copy(*StopRainBytesPath, *FPaths::Combine(SourceFullDir, TEXT("StopRain.bytes"))) == COPY_OK);
			TestTrue(TEXT("restored StopRain.json"),
				IFileManager::Get().Copy(*StopRainJsonPath, *FPaths::Combine(SourceFullDir, TEXT("StopRain.json"))) == COPY_OK);

			bool bAsyncCallbackFired = false;
			bool bAsyncSucceeded = false;
			bool bAsyncDeferred = false;
			const FDelegateHandle ReloadHandle = Subsystem->OnContentHotReloaded().AddLambda(
				[&](bool bOk, bool bDef, const FString&)
				{
					bAsyncCallbackFired = true;
					bAsyncSucceeded = bOk;
					bAsyncDeferred = bDef;
				});
			ON_SCOPE_EXIT
			{
				Subsystem->OnContentHotReloaded().Remove(ReloadHandle);
			};

			TestTrue(TEXT("HotReloadActivePackDirectoryAsync started"), Subsystem->HotReloadActivePackDirectoryAsync(Error));
			const double Deadline = FPlatformTime::Seconds() + 3.0;
			while (!bAsyncCallbackFired && FPlatformTime::Seconds() < Deadline)
			{
				FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
				FTSTicker::GetCoreTicker().Tick(0.01f);
				FPlatformProcess::Sleep(0.01f);
			}
			FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);

			TestTrue(TEXT("async hot-reload callback fired"), bAsyncCallbackFired);
			TestTrue(TEXT("async hot-reload succeeded"), bAsyncSucceeded);
			TestFalse(TEXT("in-place addition hot-reload was not deferred"), bAsyncDeferred);
			TestTrue(TEXT("ActiveSetRevision incremented on hot-reload"),
				Subsystem->GetOutputStats().ActiveSetRevision > RevBeforeAdd);
			TestEqual(TEXT("HotReloadCount incremented"), Subsystem->GetHotReloadCount(), ReloadCountBeforeAdd + 1);
			TestEqual(TEXT("existing lease remained intact across in-place hot-reload"),
				Subsystem->GetOutputStats().ActivePackLeaseCount, 1);
			TestEqual(TEXT("0 failed render calls across hot-reload"),
				Subsystem->GetOutputStats().FailedRenderCalls, static_cast<int64>(0));
			TestEqual(TEXT("0 deadline misses across hot-reload"),
				Subsystem->GetOutputStats().DeadlineMissQuanta, static_cast<int64>(0));

			// 5. Verify content-relative UFS directories (not only absolute paths) hot-reload cleanly.
			TestTrue(TEXT("ReleasePackLease before content-relative hot-reload check"),
				Subsystem->ReleasePackLease(Lease, Error));
			TestTrue(TEXT("ActivatePackDirectory on content-relative path"),
				Subsystem->ActivatePackDirectory(RelativeDir, Error));
			bool bRelDeferred = false;
			TestTrue(TEXT("HotReloadActivePackDirectory succeeds on content-relative path"),
				Subsystem->HotReloadActivePackDirectory(Error, &bRelDeferred));
			TestFalse(TEXT("content-relative no-op hot-reload is not deferred"), bRelDeferred);
		});
#endif // WITH_EDITOR
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
