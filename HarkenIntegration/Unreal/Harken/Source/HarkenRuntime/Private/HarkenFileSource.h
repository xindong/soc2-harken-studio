#pragma once

#include "CoreMinimal.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/CriticalSection.h"

THIRD_PARTY_INCLUDES_START
#include <harken/Harken.h>
THIRD_PARTY_INCLUDES_END

#include <atomic>

// Positional UFS-backed byte source implementing Core's VnByteSourceDescV1 contract.
// Reads through FPlatformFileManager so packaged Pak / UFS mounts and loose editor files
// share the same read path, and polls the Core cancellation view around bounded chunks.
class FHarkenUfsByteSource
{
public:
	static TUniquePtr<FHarkenUfsByteSource> Open(const FString& VirtualPath, FString& OutError);
#if WITH_EDITOR
	// Removes shadow copies left behind by terminated editor processes (and cleans the current
	// process's shadow folder on module shutdown). Never compiled into packaged builds.
	static void CleanupStaleShadowFiles(bool bRemoveCurrentProcessDir = false);
#endif

	~FHarkenUfsByteSource();

	uint64 GetByteLength() const { return FileSize; }
#if WITH_EDITOR
	const FString& GetOwnedShadowFilePathForTests() const { return OwnedShadowFilePath; }
#endif

	VnByteSourceDescV1 MakeDesc();

	static int32 ReadAtCallback(void* UserData, uint64_t Offset, void* Destination, uint32_t Count,
		uint32_t* OutRead, const VnReadCancellationViewV1* Cancellation);
	static void ReleaseCallback(void* UserData);

private:
	FHarkenUfsByteSource(TUniquePtr<IFileHandle> InHandle, uint64 InFileSize
#if WITH_EDITOR
		, FString InOwnedShadowFilePath = FString()
#endif
	);

	TUniquePtr<IFileHandle> FileHandle;
	uint64 FileSize = 0;
#if WITH_EDITOR
	FString OwnedShadowFilePath;
#endif
	FCriticalSection ReadLock;
};

namespace HarkenFileSource
{
	// Resolves a content-relative path (e.g. "Harken/Sample/Mac" or "/Game/Harken/Sample/Mac")
	// under FPaths::ProjectContentDir() while rejecting ".." traversal. Absolute paths are
	// normalized and returned directly for editor / local verification workflows.
	bool ResolveContentPath(const FString& PathOrContentRelative, FString& OutVirtualPath,
		bool& OutIsContentRelative, FString& OutError);

	// Lists regular file names (not directories) in a UFS directory, sorted deterministically.
	bool ListDirectoryFiles(const FString& VirtualDirectory, TArray<FString>& OutFileNames, FString& OutError);

	// Streams a UFS file in bounded 64 KiB chunks to compute its byte length and MD5 digest
	// without allocating a full-file buffer. Polls Abandoned between chunks.
	bool ComputeFileDigest(const FString& VirtualPath, uint64& OutByteCount, FString& OutMd5Digest,
		FString& OutError, const std::atomic<bool>* Abandoned = nullptr);

	// Reads a UFS file in bounded chunks while computing its MD5 digest in the same pass,
	// polling Abandoned between chunks so cancelled async loads stop promptly.
	bool ReadFileBytesAndDigest(const FString& VirtualPath, TArray<uint8>& OutBytes, FString& OutMd5Digest,
		FString& OutError, const std::atomic<bool>* Abandoned = nullptr);

	// Reads a UFS file in bounded chunks, polling Abandoned between chunks so cancelled async loads stop promptly.
	bool ReadFileBytes(const FString& VirtualPath, TArray<uint8>& OutBytes, FString& OutError,
		const std::atomic<bool>* Abandoned = nullptr);

	bool ReadFileText(const FString& VirtualPath, FString& OutText, FString& OutError,
		const std::atomic<bool>* Abandoned = nullptr);
}
