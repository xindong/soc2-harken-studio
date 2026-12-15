#include "HarkenFileSource.h"

#include "HAL/PlatformFileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Misc/SecureHash.h"

#if WITH_EDITOR
#include "HAL/PlatformProcess.h"
#include "Misc/Guid.h"
#endif

namespace
{
constexpr uint32 kUfsReadChunkBytes = 64u * 1024u;

#if WITH_EDITOR
FString GetShadowRootDirectory()
{
	return FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("HarkenHotReloadShadow")));
}

FString GetCurrentProcessShadowDirectory()
{
	return FPaths::Combine(GetShadowRootDirectory(),
		FString::Printf(TEXT("pid_%u"), FPlatformProcess::GetCurrentProcessId()));
}
#endif

bool IsCancelled(const VnReadCancellationViewV1* Cancellation)
{
	return Cancellation != nullptr &&
		Cancellation->structSize == sizeof(VnReadCancellationViewV1) &&
		Cancellation->reserved0 == 0 &&
		Cancellation->isCancelled != nullptr &&
		Cancellation->isCancelled(Cancellation->context) != 0;
}

bool ContainsParentTraversal(const FString& NormalizedRelativePath)
{
	TArray<FString> Segments;
	NormalizedRelativePath.ParseIntoArray(Segments, TEXT("/"), true);
	for (const FString& Segment : Segments)
	{
		if (Segment == TEXT(".."))
		{
			return true;
		}
	}
	return false;
}
}

FHarkenUfsByteSource::FHarkenUfsByteSource(TUniquePtr<IFileHandle> InHandle, uint64 InFileSize
#if WITH_EDITOR
	, FString InOwnedShadowFilePath
#endif
)
	: FileHandle(MoveTemp(InHandle))
	, FileSize(InFileSize)
#if WITH_EDITOR
	, OwnedShadowFilePath(MoveTemp(InOwnedShadowFilePath))
#endif
{
}

FHarkenUfsByteSource::~FHarkenUfsByteSource()
{
	// Close the OS file handle before unlinking any editor shadow copy (required on Windows).
	FileHandle.Reset();
#if WITH_EDITOR
	if (!OwnedShadowFilePath.IsEmpty())
	{
		IPlatformFile::GetPlatformPhysical().DeleteFile(*OwnedShadowFilePath);
		OwnedShadowFilePath.Reset();
	}
#endif
}

#if WITH_EDITOR
void FHarkenUfsByteSource::CleanupStaleShadowFiles(bool bRemoveCurrentProcessDir)
{
	IPlatformFile& PhysicalFile = IPlatformFile::GetPlatformPhysical();
	const FString ShadowRoot = GetShadowRootDirectory();
	if (!PhysicalFile.DirectoryExists(*ShadowRoot))
	{
		return;
	}

	const uint32 CurrentPid = FPlatformProcess::GetCurrentProcessId();
	TArray<FString> DirsToDelete;
	PhysicalFile.IterateDirectory(*ShadowRoot, [&](const TCHAR* FilenameOrDirectory, bool bIsDirectory)
	{
		if (!bIsDirectory)
		{
			return true;
		}
		const FString DirPath(FilenameOrDirectory);
		const FString DirName = FPaths::GetCleanFilename(DirPath);
		if (!DirName.StartsWith(TEXT("pid_")))
		{
			return true;
		}
		const FString PidText = DirName.RightChop(4);
		if (!PidText.IsNumeric())
		{
			return true;
		}
		const uint32 Pid = static_cast<uint32>(FCString::Strtoui64(*PidText, nullptr, 10));
		if (Pid == CurrentPid)
		{
			if (bRemoveCurrentProcessDir)
			{
				DirsToDelete.Add(DirPath);
			}
		}
		else if (Pid != 0 && !FPlatformProcess::IsApplicationRunning(Pid))
		{
			DirsToDelete.Add(DirPath);
		}
		return true;
	});

	for (const FString& DirPath : DirsToDelete)
	{
		PhysicalFile.DeleteDirectoryRecursively(*DirPath);
	}
}
#endif

TUniquePtr<FHarkenUfsByteSource> FHarkenUfsByteSource::Open(const FString& VirtualPath, FString& OutError)
{
	OutError.Reset();
	if (VirtualPath.IsEmpty())
	{
		OutError = TEXT("Cannot open an empty UFS file path.");
		return nullptr;
	}
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	TUniquePtr<IFileHandle> Handle(PlatformFile.OpenRead(*VirtualPath));
	if (!Handle.IsValid())
	{
		OutError = FString::Printf(TEXT("Cannot open UFS file %s."), *VirtualPath);
		return nullptr;
	}
	const int64 Size = Handle->Size();
	if (Size <= 0)
	{
		OutError = FString::Printf(TEXT("UFS file %s is empty or has an invalid size."), *VirtualPath);
		return nullptr;
	}

#if WITH_EDITOR
	// In Editor builds, loose on-disk files are shadow-copied into a per-source immutable file under
	// Saved/HarkenHotReloadShadow/pid_<PID>/ so:
	//   1. Published/ files are never held open (preventing Windows FILE_SHARE_READ write/delete locks
	//      when Studio republishes during PIE hot-reload).
	//   2. Live voices draining from a retired byte source always read immutable bytes without tearing.
	// Packaged builds (WITH_EDITOR == 0) read directly from Pak/UFS with zero shadow I/O.
	IPlatformFile& PhysicalFile = IPlatformFile::GetPlatformPhysical();
	const FString FullPhysicalPath = FPaths::ConvertRelativePathToFull(VirtualPath);
	if (PhysicalFile.FileExists(*FullPhysicalPath))
	{
		const FString ShadowDir = GetCurrentProcessShadowDirectory();
		if (!PhysicalFile.CreateDirectoryTree(*ShadowDir))
		{
			OutError = FString::Printf(TEXT("Cannot create Harken editor shadow directory %s."), *ShadowDir);
			return nullptr;
		}

		const FString CleanName = FPaths::GetCleanFilename(FullPhysicalPath);
		const FString ShadowPath = FPaths::Combine(
			ShadowDir,
			FString::Printf(TEXT("%s_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits), *CleanName));

		TUniquePtr<IFileHandle> WriteHandle(PhysicalFile.OpenWrite(*ShadowPath));
		if (!WriteHandle.IsValid())
		{
			OutError = FString::Printf(TEXT("Cannot create Harken editor shadow copy %s."), *ShadowPath);
			return nullptr;
		}

		TArray<uint8> CopyBuffer;
		CopyBuffer.SetNumUninitialized(static_cast<int32>(FMath::Min<int64>(Size, static_cast<int64>(kUfsReadChunkBytes))));
		int64 Offset = 0;
		while (Offset < Size)
		{
			const int64 Chunk = FMath::Min<int64>(Size - Offset, static_cast<int64>(kUfsReadChunkBytes));
			if (!Handle->ReadAt(CopyBuffer.GetData(), Chunk, Offset) ||
				!WriteHandle->Write(CopyBuffer.GetData(), Chunk))
			{
				WriteHandle.Reset();
				PhysicalFile.DeleteFile(*ShadowPath);
				OutError = FString::Printf(TEXT("Failed to copy %s into editor shadow file %s."), *VirtualPath, *ShadowPath);
				return nullptr;
			}
			Offset += Chunk;
		}
		WriteHandle.Reset();
		// Release the source file handle immediately so Studio/Windows can overwrite or delete VirtualPath freely.
		Handle.Reset();

		TUniquePtr<IFileHandle> ShadowReadHandle(PhysicalFile.OpenRead(*ShadowPath));
		if (!ShadowReadHandle.IsValid() || ShadowReadHandle->Size() != Size)
		{
			ShadowReadHandle.Reset();
			PhysicalFile.DeleteFile(*ShadowPath);
			OutError = FString::Printf(TEXT("Failed to open editor shadow copy %s."), *ShadowPath);
			return nullptr;
		}
		return TUniquePtr<FHarkenUfsByteSource>(
			new FHarkenUfsByteSource(MoveTemp(ShadowReadHandle), static_cast<uint64>(Size), ShadowPath));
	}
#endif

	return TUniquePtr<FHarkenUfsByteSource>(new FHarkenUfsByteSource(MoveTemp(Handle), static_cast<uint64>(Size)));
}

VnByteSourceDescV1 FHarkenUfsByteSource::MakeDesc()
{
	VnByteSourceDescV1 Desc{};
	Desc.structSize = sizeof(Desc);
	Desc.flags = 0;
	Desc.byteLength = FileSize;
	Desc.userData = this;
	Desc.readAt = &FHarkenUfsByteSource::ReadAtCallback;
	Desc.release = &FHarkenUfsByteSource::ReleaseCallback;
	return Desc;
}

int32 FHarkenUfsByteSource::ReadAtCallback(void* UserData, uint64_t Offset, void* Destination, uint32_t Count,
	uint32_t* OutRead, const VnReadCancellationViewV1* Cancellation)
{
	if (OutRead == nullptr)
	{
		return VN_BYTE_READ_IO_ERROR;
	}
	*OutRead = 0;

	if (IsCancelled(Cancellation))
	{
		return VN_BYTE_READ_CANCELLED;
	}

	FHarkenUfsByteSource* Source = static_cast<FHarkenUfsByteSource*>(UserData);
	if (Source == nullptr || !Source->FileHandle.IsValid() || Destination == nullptr || Count == 0)
	{
		return VN_BYTE_READ_IO_ERROR;
	}
	if (Offset >= Source->FileSize)
	{
		return VN_BYTE_READ_IO_ERROR;
	}

	const uint64 Remaining = Source->FileSize - Offset;
	const uint32 TargetBytes = static_cast<uint32>(FMath::Min<uint64>(Count, Remaining));
	uint8* Dest = static_cast<uint8*>(Destination);
	uint32 TotalRead = 0;

	while (TotalRead < TargetBytes)
	{
		if (IsCancelled(Cancellation))
		{
			*OutRead = 0;
			return VN_BYTE_READ_CANCELLED;
		}
		const uint32 Chunk = FMath::Min<uint32>(TargetBytes - TotalRead, kUfsReadChunkBytes);
		const uint64 ChunkOffset = Offset + static_cast<uint64>(TotalRead);
		if (ChunkOffset > static_cast<uint64>(MAX_int64))
		{
			*OutRead = 0;
			return VN_BYTE_READ_IO_ERROR;
		}
		bool bReadOk = false;
		{
			FScopeLock Lock(&Source->ReadLock);
			bReadOk = Source->FileHandle->ReadAt(Dest + TotalRead, static_cast<int64>(Chunk), static_cast<int64>(ChunkOffset));
		}
		if (!bReadOk)
		{
			*OutRead = 0;
			return VN_BYTE_READ_IO_ERROR;
		}
		TotalRead += Chunk;
		if (IsCancelled(Cancellation))
		{
			*OutRead = 0;
			return VN_BYTE_READ_CANCELLED;
		}
	}

	if (TotalRead == 0)
	{
		return VN_BYTE_READ_IO_ERROR;
	}
	*OutRead = TotalRead;
	return VN_BYTE_READ_OK;
}

void FHarkenUfsByteSource::ReleaseCallback(void* UserData)
{
	delete static_cast<FHarkenUfsByteSource*>(UserData);
}

namespace HarkenFileSource
{
bool ResolveContentPath(const FString& PathOrContentRelative, FString& OutVirtualPath,
	bool& OutIsContentRelative, FString& OutError)
{
	OutVirtualPath.Reset();
	OutIsContentRelative = false;
	OutError.Reset();

	FString Candidate = PathOrContentRelative.TrimStartAndEnd();
	if (Candidate.IsEmpty())
	{
		OutError = TEXT("Content path must not be empty.");
		return false;
	}

	FPaths::NormalizeFilename(Candidate);

	bool bExplicitContentPrefix = false;
	if (Candidate.StartsWith(TEXT("/Game/"), ESearchCase::IgnoreCase))
	{
		Candidate.RightChopInline(6);
		bExplicitContentPrefix = true;
	}
	else if (Candidate.Equals(TEXT("/Game"), ESearchCase::IgnoreCase))
	{
		Candidate.Reset();
		bExplicitContentPrefix = true;
	}

	if (bExplicitContentPrefix || FPaths::IsRelative(Candidate))
	{
		if (Candidate.StartsWith(TEXT("/")) || ContainsParentTraversal(Candidate))
		{
			OutError = FString::Printf(TEXT("Content-relative path '%s' must not escape Project Content."), *PathOrContentRelative);
			return false;
		}
		OutVirtualPath = Candidate.IsEmpty()
			? FPaths::ProjectContentDir()
			: FPaths::Combine(FPaths::ProjectContentDir(), Candidate);
		FPaths::NormalizeFilename(OutVirtualPath);
		OutIsContentRelative = true;
		return true;
	}

	OutVirtualPath = Candidate;
	OutIsContentRelative = false;
	return true;
}

bool ListDirectoryFiles(const FString& VirtualDirectory, TArray<FString>& OutFileNames, FString& OutError)
{
	OutFileNames.Reset();
	OutError.Reset();

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	TSet<FString> Seen;
	const bool bIterated = PlatformFile.IterateDirectory(*VirtualDirectory, [&OutFileNames, &Seen](const TCHAR* FilenameOrDirectory, bool bIsDirectory)
	{
		if (!bIsDirectory)
		{
			const FString CleanName = FPaths::GetCleanFilename(FilenameOrDirectory);
			if (!CleanName.IsEmpty() && !Seen.Contains(CleanName))
			{
				Seen.Add(CleanName);
				OutFileNames.Add(CleanName);
			}
		}
		return true;
	});
	if (!bIterated && OutFileNames.IsEmpty())
	{
		OutError = FString::Printf(TEXT("Cannot enumerate UFS directory %s."), *VirtualDirectory);
		return false;
	}
	OutFileNames.Sort();
	return true;
}

bool ComputeFileDigest(const FString& VirtualPath, uint64& OutByteCount, FString& OutMd5Digest,
	FString& OutError, const std::atomic<bool>* Abandoned)
{
	OutByteCount = 0;
	OutMd5Digest.Reset();
	OutError.Reset();

	if (Abandoned != nullptr && Abandoned->load())
	{
		OutError = TEXT("Content activation was cancelled.");
		return false;
	}

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	TUniquePtr<IFileHandle> Handle(PlatformFile.OpenRead(*VirtualPath));
	if (!Handle.IsValid())
	{
		OutError = FString::Printf(TEXT("Cannot open UFS file %s."), *VirtualPath);
		return false;
	}

	const int64 Size = Handle->Size();
	if (Size < 0)
	{
		OutError = FString::Printf(TEXT("UFS file %s has an unsupported size %lld."), *VirtualPath, static_cast<long long>(Size));
		return false;
	}

	TArray<uint8> ChunkBuffer;
	ChunkBuffer.SetNumUninitialized(static_cast<int32>(FMath::Min<int64>(Size, static_cast<int64>(kUfsReadChunkBytes))));
	FMD5 Md5;
	int64 Offset = 0;
	while (Offset < Size)
	{
		if (Abandoned != nullptr && Abandoned->load())
		{
			OutError = TEXT("Content activation was cancelled.");
			return false;
		}
		const int64 Chunk = FMath::Min<int64>(Size - Offset, static_cast<int64>(kUfsReadChunkBytes));
		if (!Handle->ReadAt(ChunkBuffer.GetData(), Chunk, Offset))
		{
			OutError = FString::Printf(TEXT("Failed to read UFS file %s at offset %lld."), *VirtualPath, static_cast<long long>(Offset));
			return false;
		}
		Md5.Update(ChunkBuffer.GetData(), static_cast<uint32>(Chunk));
		Offset += Chunk;
	}

	FMD5Hash Hash;
	Hash.Set(Md5);
	OutByteCount = static_cast<uint64>(Size);
	OutMd5Digest = LexToString(Hash);
	return true;
}

bool ReadFileBytesAndDigest(const FString& VirtualPath, TArray<uint8>& OutBytes, FString& OutMd5Digest,
	FString& OutError, const std::atomic<bool>* Abandoned)
{
	OutBytes.Reset();
	OutMd5Digest.Reset();
	OutError.Reset();

	if (Abandoned != nullptr && Abandoned->load())
	{
		OutError = TEXT("Content activation was cancelled.");
		return false;
	}

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	TUniquePtr<IFileHandle> Handle(PlatformFile.OpenRead(*VirtualPath));
	if (!Handle.IsValid())
	{
		OutError = FString::Printf(TEXT("Cannot open UFS file %s."), *VirtualPath);
		return false;
	}

	const int64 Size = Handle->Size();
	if (Size < 0 || Size > static_cast<int64>(MAX_int32))
	{
		OutError = FString::Printf(TEXT("UFS file %s has an unsupported size %lld."), *VirtualPath, static_cast<long long>(Size));
		return false;
	}

	OutBytes.SetNumUninitialized(static_cast<int32>(Size));
	FMD5 Md5;
	int64 Offset = 0;
	while (Offset < Size)
	{
		if (Abandoned != nullptr && Abandoned->load())
		{
			OutBytes.Reset();
			OutError = TEXT("Content activation was cancelled.");
			return false;
		}
		const int64 Chunk = FMath::Min<int64>(Size - Offset, static_cast<int64>(kUfsReadChunkBytes));
		if (!Handle->ReadAt(OutBytes.GetData() + Offset, Chunk, Offset))
		{
			OutBytes.Reset();
			OutError = FString::Printf(TEXT("Failed to read UFS file %s at offset %lld."), *VirtualPath, static_cast<long long>(Offset));
			return false;
		}
		Md5.Update(OutBytes.GetData() + Offset, static_cast<uint32>(Chunk));
		Offset += Chunk;
	}

	FMD5Hash Hash;
	Hash.Set(Md5);
	OutMd5Digest = LexToString(Hash);
	return true;
}

bool ReadFileBytes(const FString& VirtualPath, TArray<uint8>& OutBytes, FString& OutError,
	const std::atomic<bool>* Abandoned)
{
	FString UnusedDigest;
	return ReadFileBytesAndDigest(VirtualPath, OutBytes, UnusedDigest, OutError, Abandoned);
}

bool ReadFileText(const FString& VirtualPath, FString& OutText, FString& OutError,
	const std::atomic<bool>* Abandoned)
{
	OutText.Reset();
	TArray<uint8> Bytes;
	if (!ReadFileBytes(VirtualPath, Bytes, OutError, Abandoned))
	{
		return false;
	}
	FFileHelper::BufferToString(OutText, Bytes.GetData(), Bytes.Num());
	return true;
}
}
