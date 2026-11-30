#pragma once

#include "CoreMinimal.h"
#include "HAL/Runnable.h"

#include <atomic>

class FEvent;
class FRunnableThread;
struct FHarkenNative;

class FHarkenUpdateThread final : public FRunnable
{
public:
	FHarkenUpdateThread(const FHarkenNative* InNative, FCriticalSection* InControlLock, float InIntervalSeconds);
	virtual ~FHarkenUpdateThread() override;

	virtual uint32 Run() override;
	virtual void Stop() override;

	int64 UpdateCalls() const { return Calls.load(std::memory_order_relaxed); }
	float MaxIntervalMs() const { return MaxInterval.load(std::memory_order_relaxed); }

private:
	const FHarkenNative* Native;
	FCriticalSection* ControlLock;
	float IntervalSeconds;
	FEvent* Wake;
	FRunnableThread* Thread = nullptr;
	std::atomic<bool> bStopRequested{false};
	std::atomic<int64> Calls{0};
	std::atomic<float> MaxInterval{0.0f};
};
