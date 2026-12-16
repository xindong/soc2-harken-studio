#if WITH_DEV_AUTOMATION_TESTS

#include "HarkenFileSource.h"
#include "HarkenNative.h"
#include "HarkenSubsystem.h"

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
#include "UObject/WeakObjectPtr.h"

namespace
{
struct FHarkenScopedYieldExistingSession
{
	TWeakObjectPtr<UHarkenSubsystem> ExistingSubsystem;
	FString SavedContentDirectory;
	bool bWasSuspended = false;

	FHarkenScopedYieldExistingSession()
	{
		if (GEngine == nullptr)
		{
			return;
		}
		for (const FWorldContext& Context : GEngine->GetWorldContexts())
		{
			if (Context.WorldType != EWorldType::Game && Context.WorldType != EWorldType::PIE)
			{
				continue;
			}
			UHarkenSubsystem* Candidate = UHarkenSubsystem::Get(Context.World());
			if (Candidate == nullptr)
			{
				continue;
			}
			const EHarkenSessionState State = Candidate->GetSessionState();
			if (State == EHarkenSessionState::Running || State == EHarkenSessionState::Suspended)
			{
				ExistingSubsystem = Candidate;
				bWasSuspended = (State == EHarkenSessionState::Suspended);
				SavedContentDirectory = Candidate->GetOutputStats().ContentDirectory;
				Candidate->StopSession();
				break;
			}
		}
	}

	~FHarkenScopedYieldExistingSession()
	{
		UHarkenSubsystem* Candidate = ExistingSubsystem.Get();
		if (Candidate == nullptr)
		{
			return;
		}
		FString RestoreError;
		if (Candidate->StartSession(RestoreError))
		{
			if (!SavedContentDirectory.IsEmpty())
			{
				Candidate->ActivatePackDirectory(SavedContentDirectory, RestoreError);
			}
			if (bWasSuspended)
			{
				Candidate->SuspendSession();
			}
		}
	}
};

constexpr uint64 kFnv1a64OffsetBasis = 14695981039346656037ull;
constexpr uint64 kFnv1a64Prime = 1099511628211ull;

uint64 Fnv1a64(const uint8* Data, int32 Size, uint64 Seed = kFnv1a64OffsetBasis)
{
	uint64 Hash = Seed;
	for (int32 Index = 0; Index < Size; ++Index)
	{
		Hash ^= static_cast<uint64>(Data[Index]);
		Hash *= kFnv1a64Prime;
	}
	return Hash;
}

void WriteLE16(uint8* Dest, uint16 Value)
{
	Dest[0] = static_cast<uint8>(Value & 0xFFu);
	Dest[1] = static_cast<uint8>((Value >> 8) & 0xFFu);
}

void WriteLE32(uint8* Dest, uint32 Value)
{
	Dest[0] = static_cast<uint8>(Value & 0xFFu);
	Dest[1] = static_cast<uint8>((Value >> 8) & 0xFFu);
	Dest[2] = static_cast<uint8>((Value >> 16) & 0xFFu);
	Dest[3] = static_cast<uint8>((Value >> 24) & 0xFFu);
}

void WriteLE64(uint8* Dest, uint64 Value)
{
	for (int32 Byte = 0; Byte < 8; ++Byte)
	{
		Dest[Byte] = static_cast<uint8>((Value >> (Byte * 8)) & 0xFFu);
	}
}

void WriteBE64(uint8* Dest, uint64 Value)
{
	for (int32 Byte = 0; Byte < 8; ++Byte)
	{
		Dest[Byte] = static_cast<uint8>((Value >> ((7 - Byte) * 8)) & 0xFFu);
	}
}

bool BuildValidStreamFixture(const FString& SoundGuidText, TArray<uint8>& OutBytes)
{
	FGuid Guid;
	if (!FGuid::Parse(SoundGuidText, Guid) || !Guid.IsValid())
	{
		return false;
	}
	const uint64 High = (static_cast<uint64>(Guid.A) << 32) | Guid.B;
	const uint64 Low = (static_cast<uint64>(Guid.C) << 32) | Guid.D;

	constexpr uint32 HeaderBytes = 40;
	constexpr uint32 TocOffset = 40;
	constexpr uint32 TocBytes = 80;
	constexpr uint32 ChunkChecksumOffset = TocOffset + TocBytes;
	constexpr uint32 ChunkChecksumBytes = 8;
	constexpr uint32 PayloadOffset = 192; // 64-byte aligned and >= ChunkChecksumOffset + ChunkChecksumBytes
	constexpr uint32 ChunkFrames = 256;
	constexpr uint16 Channels = 2;
	constexpr uint32 PayloadBytes = ChunkFrames * Channels * sizeof(float);
	constexpr uint32 TotalBytes = PayloadOffset + PayloadBytes;

	OutBytes.SetNumZeroed(TotalBytes);
	uint8* Base = OutBytes.GetData();

	// Fill payload with deterministic non-zero float samples so checksum covers real PCM.
	float* Samples = reinterpret_cast<float*>(Base + PayloadOffset);
	for (uint32 SampleIndex = 0; SampleIndex < ChunkFrames * Channels; ++SampleIndex)
	{
		Samples[SampleIndex] = 0.01f * static_cast<float>(SampleIndex % 17);
	}

	const uint64 ChunkChecksum = Fnv1a64(Base + PayloadOffset, PayloadBytes);
	WriteLE64(Base + ChunkChecksumOffset, ChunkChecksum);

	// TOC entry (80 bytes at TocOffset).
	uint8* Toc = Base + TocOffset;
	WriteBE64(Toc + 0, High);
	WriteBE64(Toc + 8, Low);
	WriteLE32(Toc + 16, 48000u); // sampleRate
	WriteLE16(Toc + 20, Channels); // channelCount
	WriteLE16(Toc + 22, 0u); // HK_PACK_SAMPLE_FORMAT_F32_PLANAR
	WriteLE64(Toc + 24, ChunkFrames); // frameCount
	WriteLE64(Toc + 32, PayloadOffset);
	WriteLE64(Toc + 40, PayloadBytes);
	WriteLE64(Toc + 48, ChunkChecksumOffset);
	WriteLE32(Toc + 56, 1u); // chunkCount
	WriteLE32(Toc + 60, 0u); // flags
	WriteLE64(Toc + 64, 0u); // loopStartFrame
	WriteLE64(Toc + 72, 0u); // loopEndFrame

	uint64 TocChecksum = Fnv1a64(Toc, TocBytes);
	TocChecksum = Fnv1a64(Base + ChunkChecksumOffset, ChunkChecksumBytes, TocChecksum);

	// Header (40 bytes at offset 0).
	Base[0] = 'V';
	Base[1] = 'S';
	Base[2] = 'D';
	Base[3] = 'A';
	WriteLE32(Base + 4, 2u); // formatVersion
	WriteLE32(Base + 8, HeaderBytes);
	WriteLE64(Base + 12, TotalBytes);
	WriteLE32(Base + 20, 1u); // entryCount
	WriteLE32(Base + 24, TocOffset);
	WriteLE32(Base + 28, ChunkFrames);
	WriteLE64(Base + 32, TocChecksum);
	return true;
}

uint32 AlwaysCancelled(const void*)
{
	return 1u;
}

uint32 NeverCancelled(const void*)
{
	return 0u;
}
}

BEGIN_DEFINE_SPEC(FHarkenUfsSpec, "Harken.Runtime.UFS",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProductFilter)
FString TempRoot;
END_DEFINE_SPEC(FHarkenUfsSpec)

void FHarkenUfsSpec::Define()
{
	BeforeEach([this]()
	{
		TempRoot = FPaths::ConvertRelativePathToFull(
			FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("HarkenUfsSpec"), FGuid::NewGuid().ToString(EGuidFormats::Digits)));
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

	Describe("ResolveContentPath", [this]()
	{
		It("resolves content-relative and /Game paths under ProjectContentDir", [this]()
		{
			FString ResolvedRelative;
			bool bRelativeFlag = false;
			FString Error;
			TestTrue(TEXT("relative path resolves"),
				HarkenFileSource::ResolveContentPath(TEXT("Harken/Sample/macOS"), ResolvedRelative, bRelativeFlag, Error));
			TestTrue(TEXT("marked content-relative"), bRelativeFlag);

			FString ResolvedGame;
			bool bGameFlag = false;
			TestTrue(TEXT("/Game path resolves"),
				HarkenFileSource::ResolveContentPath(TEXT("/Game/Harken/Sample/macOS"), ResolvedGame, bGameFlag, Error));
			TestTrue(TEXT("/Game marked content-relative"), bGameFlag);
			TestEqual(TEXT("both resolve to the same virtual path"), ResolvedRelative, ResolvedGame);
			TestTrue(TEXT("starts with ProjectContentDir"), ResolvedRelative.StartsWith(FPaths::ProjectContentDir()));
		});

		It("rejects empty paths and parent directory traversal", [this]()
		{
			const TArray<FString> BadPaths = {
				TEXT(""),
				TEXT("   "),
				TEXT("../Outside"),
				TEXT("Harken/../../Outside"),
				TEXT("/Game/../Outside"),
			};
			for (const FString& BadPath : BadPaths)
			{
				FString Resolved;
				bool bRelativeFlag = false;
				FString Error;
				TestFalse(*FString::Printf(TEXT("rejects '%s'"), *BadPath),
					HarkenFileSource::ResolveContentPath(BadPath, Resolved, bRelativeFlag, Error));
				TestFalse(TEXT("returns an error message"), Error.IsEmpty());
			}
		});
	});

	Describe("FHarkenUfsByteSource", [this]()
	{
		It("reads arbitrary slices across chunk boundaries and honors cancellation", [this]()
		{
			const FString FilePath = FPaths::Combine(TempRoot, TEXT("chunked.bin"));
			constexpr int32 FileLength = 150 * 1024;
			TArray<uint8> Expected;
			Expected.SetNumUninitialized(FileLength);
			for (int32 Index = 0; Index < FileLength; ++Index)
			{
				Expected[Index] = static_cast<uint8>((Index * 31 + 7) & 0xFF);
			}
			TestTrue(TEXT("wrote fixture file"), FFileHelper::SaveArrayToFile(Expected, *FilePath));

			FString Error;
			TUniquePtr<FHarkenUfsByteSource> Source = FHarkenUfsByteSource::Open(FilePath, Error);
			TestTrue(TEXT("opened UFS byte source"), Source.IsValid());
			if (!Source.IsValid())
			{
				return;
			}
			TestEqual(TEXT("byte length matches"), Source->GetByteLength(), static_cast<uint64>(FileLength));

			const VnByteSourceDescV1 Desc = Source->MakeDesc();
			VnReadCancellationViewV1 ActiveView{};
			ActiveView.structSize = sizeof(ActiveView);
			ActiveView.isCancelled = &NeverCancelled;

			constexpr uint64 ReadOffset = 10000;
			constexpr uint32 ReadLength = 100 * 1024;
			TArray<uint8> Buffer;
			Buffer.SetNumZeroed(ReadLength);
			uint32 BytesRead = 0;
			const int32 ReadStatus = Desc.readAt(Desc.userData, ReadOffset, Buffer.GetData(), ReadLength, &BytesRead, &ActiveView);
			TestEqual(TEXT("read succeeded"), ReadStatus, VN_BYTE_READ_OK);
			TestEqual(TEXT("read exact requested byte count"), BytesRead, ReadLength);
			TestEqual(TEXT("read bytes match fixture"),
				FMemory::Memcmp(Buffer.GetData(), Expected.GetData() + ReadOffset, ReadLength), 0);

			// Short read clamped to EOF must succeed with positive byte count.
			uint32 TailRead = 0;
			const int32 TailStatus = Desc.readAt(Desc.userData, FileLength - 128, Buffer.GetData(), 4096, &TailRead, &ActiveView);
			TestEqual(TEXT("EOF-clamped read succeeded"), TailStatus, VN_BYTE_READ_OK);
			TestEqual(TEXT("EOF-clamped read count"), TailRead, 128u);

			// Out-of-range offset returns I/O error.
			uint32 OobRead = 999;
			const int32 OobStatus = Desc.readAt(Desc.userData, FileLength, Buffer.GetData(), 16, &OobRead, &ActiveView);
			TestEqual(TEXT("EOF offset returns IO error"), OobStatus, VN_BYTE_READ_IO_ERROR);
			TestEqual(TEXT("outRead zeroed on error"), OobRead, 0u);

			// Cancelled read returns VN_BYTE_READ_CANCELLED immediately.
			VnReadCancellationViewV1 CancelledView{};
			CancelledView.structSize = sizeof(CancelledView);
			CancelledView.isCancelled = &AlwaysCancelled;
			uint32 CancelRead = 999;
			const int32 CancelStatus = Desc.readAt(Desc.userData, 0, Buffer.GetData(), 4096, &CancelRead, &CancelledView);
			TestEqual(TEXT("cancelled read status"), CancelStatus, VN_BYTE_READ_CANCELLED);
			TestEqual(TEXT("outRead zeroed on cancel"), CancelRead, 0u);
		});

		It("rejects missing and empty UFS files", [this]()
		{
			FString Error;
			TestFalse(TEXT("missing file fails"),
				FHarkenUfsByteSource::Open(FPaths::Combine(TempRoot, TEXT("does_not_exist.bin")), Error).IsValid());
			TestFalse(TEXT("missing file error populated"), Error.IsEmpty());

			const FString EmptyFile = FPaths::Combine(TempRoot, TEXT("empty.bin"));
			TestTrue(TEXT("wrote empty file"), FFileHelper::SaveArrayToFile(TArray<uint8>{}, *EmptyFile));
			TestFalse(TEXT("empty file fails"), FHarkenUfsByteSource::Open(EmptyFile, Error).IsValid());
			TestFalse(TEXT("empty file error populated"), Error.IsEmpty());
		});

#if WITH_EDITOR
		It("shadows loose editor files so source can be overwritten or deleted while byte source stays immutable", [this]()
		{
			const FString SourcePath = FPaths::Combine(TempRoot, TEXT("shadow_source.bin"));
			constexpr int32 FileLength = 80 * 1024;
			TArray<uint8> OriginalBytes;
			OriginalBytes.SetNumUninitialized(FileLength);
			for (int32 Index = 0; Index < FileLength; ++Index)
			{
				OriginalBytes[Index] = static_cast<uint8>((Index * 13 + 5) & 0xFF);
			}
			TestTrue(TEXT("wrote original fixture"), FFileHelper::SaveArrayToFile(OriginalBytes, *SourcePath));

			FString Error;
			TUniquePtr<FHarkenUfsByteSource> Source = FHarkenUfsByteSource::Open(SourcePath, Error);
			if (!TestTrue(TEXT("opened editor shadowed UFS byte source"), Source.IsValid()))
			{
				AddError(Error);
				return;
			}
			const FString ShadowPath = Source->GetOwnedShadowFilePathForTests();
			TestFalse(TEXT("editor byte source owns a shadow file path"), ShadowPath.IsEmpty());
			TestTrue(TEXT("shadow file exists on disk while byte source is open"), IFileManager::Get().FileExists(*ShadowPath));

			// Overwrite the original loose file while Source is still open (must succeed on Windows too).
			TArray<uint8> MutatedBytes;
			MutatedBytes.Init(0xEE, FileLength);
			TestTrue(TEXT("overwrote original file while byte source is open"),
				FFileHelper::SaveArrayToFile(MutatedBytes, *SourcePath));

			const VnByteSourceDescV1 Desc = Source->MakeDesc();
			VnReadCancellationViewV1 ActiveView{};
			ActiveView.structSize = sizeof(ActiveView);
			ActiveView.isCancelled = &NeverCancelled;

			TArray<uint8> ReadBack;
			ReadBack.SetNumZeroed(FileLength);
			uint32 BytesRead = 0;
			TestEqual(TEXT("read after source overwrite succeeded"),
				Desc.readAt(Desc.userData, 0, ReadBack.GetData(), FileLength, &BytesRead, &ActiveView), VN_BYTE_READ_OK);
			TestEqual(TEXT("read exact byte length"), BytesRead, static_cast<uint32>(FileLength));
			TestEqual(TEXT("shadowed byte source remains immutable after source overwrite"),
				FMemory::Memcmp(ReadBack.GetData(), OriginalBytes.GetData(), FileLength), 0);

			// Delete the original loose file while Source is still open (must succeed on Windows too).
			TestTrue(TEXT("deleted original file while byte source is open"), IFileManager::Get().Delete(*SourcePath));

			FMemory::Memzero(ReadBack.GetData(), FileLength);
			BytesRead = 0;
			TestEqual(TEXT("read after source deletion succeeded"),
				Desc.readAt(Desc.userData, 0, ReadBack.GetData(), FileLength, &BytesRead, &ActiveView), VN_BYTE_READ_OK);
			TestEqual(TEXT("shadowed byte source remains readable and immutable after source deletion"),
				FMemory::Memcmp(ReadBack.GetData(), OriginalBytes.GetData(), FileLength), 0);

			// Destroying the byte source immediately closes its handle and deletes the shadow copy.
			Source.Reset();
			TestFalse(TEXT("shadow file deleted on byte source destruction"), IFileManager::Get().FileExists(*ShadowPath));
		});
#endif // WITH_EDITOR
	});

	Describe("UHarkenSubsystem pre-playback validation and stream sources", [this]()
	{
		It("reports missing companion, orphan companion, incompatible version, corrupt pack, and UFS stream media errors", [this]()
		{
			if (!UHarkenSubsystem::IsNullAudioCommandLineEnabled()
				&& (GEngine == nullptr || !GEngine->GetMainAudioDevice().IsValid()))
			{
				AddWarning(TEXT("Skipping subsystem runtime checks because no Unreal audio device is active."));
				return;
			}

			AddExpectedError(TEXT("ActivatePackDirectory failed:"), EAutomationExpectedErrorFlags::Contains, 4);
			AddExpectedError(TEXT("RegisterStreamMedia failed:"), EAutomationExpectedErrorFlags::Contains, 3);

			FHarkenScopedYieldExistingSession YieldExistingSession;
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

			const FHarkenOutputStats InitialStats = Subsystem->GetOutputStats();
			TestTrue(TEXT("runtime reports valid Pack format version range"),
				InitialStats.SupportedPackFormatMin > 0 && InitialStats.SupportedPackFormatMax >= InitialStats.SupportedPackFormatMin);

			// 1. Missing Init.json companion.
			{
				const FString Dir = FPaths::Combine(TempRoot, TEXT("missing_init_companion"));
				IFileManager::Get().MakeDirectory(*Dir, true);
				FFileHelper::SaveArrayToFile(TArray<uint8>{1, 2, 3, 4}, *FPaths::Combine(Dir, TEXT("Init.bytes")));
				TestFalse(TEXT("missing Init.json fails"), Subsystem->ActivatePackDirectory(Dir, Error));
				TestTrue(TEXT("error mentions companion"), Error.Contains(TEXT("companion")));
				TestEqual(TEXT("content state is Failed"), Subsystem->GetContentState(), EHarkenContentState::Failed);
			}

			// 2. Orphan companion JSON whose .bytes pack is missing.
			{
				const FString Dir = FPaths::Combine(TempRoot, TEXT("orphan_companion"));
				IFileManager::Get().MakeDirectory(*Dir, true);
				FFileHelper::SaveArrayToFile(TArray<uint8>{1, 2, 3, 4}, *FPaths::Combine(Dir, TEXT("Init.bytes")));
				const FString ValidInitJson = FString::Printf(TEXT("{\"packMetadataVersion\": %d, \"variables\": []}"),
					InitialStats.SupportedPackFormatMax);
				const FString OrphanActionJson = FString::Printf(
					TEXT("{\"guid\": \"4998bce4-ba2f-4743-a383-0980e7fb35ec\", \"name\": \"PlayRain\", \"packMetadataVersion\": %d}"),
					InitialStats.SupportedPackFormatMax);
				FFileHelper::SaveStringToFile(ValidInitJson, *FPaths::Combine(Dir, TEXT("Init.json")));
				FFileHelper::SaveStringToFile(OrphanActionJson, *FPaths::Combine(Dir, TEXT("PlayRain.json")));
				TestFalse(TEXT("orphan companion fails"), Subsystem->ActivatePackDirectory(Dir, Error));
				TestTrue(TEXT("error mentions missing pack file"), Error.Contains(TEXT("Missing pack file")));
			}

			// 3. Incompatible packMetadataVersion in companion JSON.
			{
				const FString Dir = FPaths::Combine(TempRoot, TEXT("incompatible_version"));
				IFileManager::Get().MakeDirectory(*Dir, true);
				FFileHelper::SaveArrayToFile(TArray<uint8>{1, 2, 3, 4}, *FPaths::Combine(Dir, TEXT("Init.bytes")));
				FFileHelper::SaveStringToFile(TEXT("{\"packMetadataVersion\": 999999, \"variables\": []}"),
					*FPaths::Combine(Dir, TEXT("Init.json")));
				TestFalse(TEXT("incompatible packMetadataVersion fails"), Subsystem->ActivatePackDirectory(Dir, Error));
				TestTrue(TEXT("error mentions Incompatible packMetadataVersion"), Error.Contains(TEXT("Incompatible packMetadataVersion")));
			}

			// 4. Corrupt / incompatible binary pack bytes caught before playback.
			{
				const FString Dir = FPaths::Combine(TempRoot, TEXT("corrupt_pack"));
				IFileManager::Get().MakeDirectory(*Dir, true);
				FFileHelper::SaveArrayToFile(TArray<uint8>{'B', 'A', 'D', '!', 0, 1, 2, 3}, *FPaths::Combine(Dir, TEXT("Init.bytes")));
				const FString ValidInitJson = FString::Printf(TEXT("{\"packMetadataVersion\": %d, \"variables\": []}"),
					InitialStats.SupportedPackFormatMax);
				FFileHelper::SaveStringToFile(ValidInitJson, *FPaths::Combine(Dir, TEXT("Init.json")));
				TestFalse(TEXT("corrupt pack fails"), Subsystem->ActivatePackDirectory(Dir, Error));
				TestTrue(TEXT("error reports malformed or incompatible pack"),
					Error.Contains(TEXT("malformed or incompatible pack")) || Error.Contains(TEXT("incompatible pack schema")));
			}

			// 5. Missing stream media file fails before playback.
			const FString SoundGuid = TEXT("11223344-5566-4777-8888-99aabbccddee");
			{
				TestFalse(TEXT("missing stream file fails"),
					Subsystem->RegisterStreamMedia(SoundGuid, FPaths::Combine(TempRoot, TEXT("missing.stream")), Error));
				TestTrue(TEXT("error mentions Cannot open UFS file"), Error.Contains(TEXT("Cannot open UFS file")));
			}

			// 6. Corrupt stream media file fails validation through Core callback stream source.
			{
				const FString BadStreamPath = FPaths::Combine(TempRoot, TEXT("corrupt.stream"));
				FFileHelper::SaveArrayToFile(TArray<uint8>{'N', 'O', 'P', 'E', 1, 2, 3, 4, 5, 6, 7, 8}, *BadStreamPath);
				TestFalse(TEXT("corrupt stream file fails"),
					Subsystem->RegisterStreamMedia(SoundGuid, BadStreamPath, Error));
				TestTrue(TEXT("error reports malformed stream media"), Error.Contains(TEXT("malformed stream media")));
			}

			// 7. Valid stream media registers, rejects duplicate registration, and unregisters cleanly through UFS.
			{
				const FString GoodStreamPath = FPaths::Combine(TempRoot, TEXT("valid.stream"));
				TArray<uint8> StreamBytes;
				TestTrue(TEXT("built valid .stream fixture"), BuildValidStreamFixture(SoundGuid, StreamBytes));
				TestTrue(TEXT("saved valid .stream fixture"), FFileHelper::SaveArrayToFile(StreamBytes, *GoodStreamPath));
				if (!TestTrue(TEXT("RegisterStreamMedia succeeded"), Subsystem->RegisterStreamMedia(SoundGuid, GoodStreamPath, Error)))
				{
					AddError(Error);
				}
				TestFalse(TEXT("duplicate RegisterStreamMedia is refused"),
					Subsystem->RegisterStreamMedia(SoundGuid, GoodStreamPath, Error));
				if (!TestTrue(TEXT("UnregisterStreamMedia succeeded"), Subsystem->UnregisterStreamMedia(SoundGuid, Error)))
				{
					AddError(Error);
				}
			}
		});

		It("activates staged UFS sample pack from Content/Harken when present", [this]()
		{
			const FString RelativeDir = FString::Printf(TEXT("Harken/Sample/%s"), *UHarkenSubsystem::GetDefaultPlatformDirectoryName());
			FString VirtualDir;
			bool bRelative = false;
			FString Error;
			if (!HarkenFileSource::ResolveContentPath(RelativeDir, VirtualDir, bRelative, Error))
			{
				AddError(Error);
				return;
			}
			TArray<FString> Files;
			if (!HarkenFileSource::ListDirectoryFiles(VirtualDir, Files, Error) || !Files.Contains(TEXT("Init.bytes")))
			{
				AddInfo(FString::Printf(TEXT("No staged sample pack in UFS directory %s; skipping."), *RelativeDir));
				return;
			}

			if (!UHarkenSubsystem::IsNullAudioCommandLineEnabled()
				&& (GEngine == nullptr || !GEngine->GetMainAudioDevice().IsValid()))
			{
				AddWarning(TEXT("Skipping staged UFS sample activation because no Unreal audio device is active."));
				return;
			}

			FHarkenScopedYieldExistingSession YieldExistingSession;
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

			if (!TestTrue(TEXT("StartSession succeeded"), Subsystem->StartSession(Error)))
			{
				AddError(Error);
				return;
			}
			if (!TestTrue(TEXT("ActivatePackDirectory via UFS relative path succeeded"),
				Subsystem->ActivatePackDirectory(RelativeDir, Error)))
			{
				AddError(Error);
				return;
			}
			TestEqual(TEXT("ContentState is Ready"), Subsystem->GetContentState(), EHarkenContentState::Ready);

			FString PlayRainJsonText;
			TSharedPtr<FJsonObject> PlayRainJson;
			FString PlayRainGuid;
			if (TestTrue(TEXT("read PlayRain.json via UFS"),
					HarkenFileSource::ReadFileText(FPaths::Combine(VirtualDir, TEXT("PlayRain.json")), PlayRainJsonText, Error)) &&
				TestTrue(TEXT("parsed PlayRain.json"),
					FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(PlayRainJsonText), PlayRainJson) &&
					PlayRainJson.IsValid() && PlayRainJson->TryGetStringField(TEXT("guid"), PlayRainGuid)))
			{
				if (!TestTrue(TEXT("PostAction PlayRain succeeded"), Subsystem->PostAction(PlayRainGuid, Error)))
				{
					AddError(Error);
				}
			}

			// Allow a short rendering window so the audio mixer pulls frames from the UFS-activated pack.
			FPlatformProcess::Sleep(0.15f);
			const FHarkenOutputStats Stats = Subsystem->GetOutputStats();
			TestFalse(TEXT("ContentIdentity populated"), Stats.ContentIdentity.IsEmpty());
			TestEqual(TEXT("FailedRenderCalls is zero"), Stats.FailedRenderCalls, static_cast<int64>(0));
			TestEqual(TEXT("DeadlineMissQuanta is zero"), Stats.DeadlineMissQuanta, static_cast<int64>(0));
			TestTrue(TEXT("UpdateCalls advanced"), Stats.UpdateCalls > 0);
			AddInfo(FString::Printf(
				TEXT("UFS sample verified: dir=%s identity=%s renderCalls=%lld renderedFrames=%lld updates=%lld miss=%lld"),
				*Stats.ContentDirectory, *Stats.ContentIdentity,
				static_cast<long long>(Stats.RenderCalls), static_cast<long long>(Stats.RenderedFrames),
				static_cast<long long>(Stats.UpdateCalls), static_cast<long long>(Stats.DeadlineMissQuanta)));
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
