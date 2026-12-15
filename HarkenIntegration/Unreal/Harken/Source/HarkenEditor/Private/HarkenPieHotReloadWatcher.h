#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "Delegates/IDelegateInstance.h"
#include "UObject/WeakObjectPtr.h"

class UHarkenSubsystem;
struct FFileChangeData;

// Editor-only watcher that monitors the active PIE Harken published directory for
// .bytes / .json changes, debounces writes, checks paired file completeness, and
// invokes control-thread Pack hot-reload on UHarkenSubsystem. Never compiled into
// packaged game builds (HarkenEditor is an Editor-only module).
class FHarkenPieHotReloadWatcher
{
public:
	FHarkenPieHotReloadWatcher() = default;
	~FHarkenPieHotReloadWatcher();

	void Startup();
	void Shutdown();

	// Evaluates whether a published directory has paired, readable, non-empty .bytes/.json
	// files and produces a deterministic size+mtime fingerprint for write-stability checks.
	static bool CheckPairedDirectoryReady(const FString& DirectoryPath, FString& OutStabilitySignature, FString& OutIncompleteReason);

	// Returns true if the changed file path is a Harken published pack or companion file (.bytes / .json).
	static bool IsRelevantPublishedFile(const FString& FilePath);

private:
	void HandlePostPIEStarted(bool bIsSimulating);
	void HandleEndPIE(bool bIsSimulating);
	bool HandleTick(float DeltaSeconds);
	void HandleDirectoryChanged(const TArray<FFileChangeData>& FileChanges);

	void RefreshWatchedTarget();
	void StopWatchingDirectory();

	FDelegateHandle PostPieStartedHandle;
	FDelegateHandle EndPieHandle;
	FTSTicker::FDelegateHandle TickerHandle;

	bool bPieActive = false;
	TWeakObjectPtr<UHarkenSubsystem> WatchedSubsystem;
	FString WatchedDirectory;
	FDelegateHandle DirectoryWatcherHandle;

	bool bPendingReload = false;
	double LastChangeTimeSeconds = 0.0;
	double FirstUnreadyTimeSeconds = 0.0;
	FString LastObservedStabilitySignature;
	int32 StableObservationCount = 0;

	static constexpr double kDebounceSeconds = 0.35;
	static constexpr double kSettleTimeoutSeconds = 1.50;
};
