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
	FHarkenUpdateThread(const FHarkenNative* InNative, float InIntervalSeconds);
	virtual ~FHarkenUpdateThread() override;

	virtual uint32 Run() override;
	virtual void Stop() override;

	// False when the thread could not be created; nothing would then advance the schedule.
	bool IsRunning() const { return Thread != nullptr; }
	int64 UpdateCalls() const { return Calls.load(std::memory_order_relaxed); }
	float MaxIntervalMs() const { return MaxInterval.load(std::memory_order_relaxed); }
	float AvgIntervalMs() const
	{
		const int64 Samples = IntervalSamples.load(std::memory_order_relaxed);
		if (Samples <= 0)
		{
			return 0.0f;
		}
		return static_cast<float>(static_cast<double>(TotalIntervalMicros.load(std::memory_order_relaxed)) / (static_cast<double>(Samples) * 1000.0));
	}

private:
	const FHarkenNative* Native;
	float IntervalSeconds;
	FEvent* Wake;
	FRunnableThread* Thread = nullptr;
	std::atomic<bool> bStopRequested{false};
	std::atomic<int64> Calls{0};
	std::atomic<float> MaxInterval{0.0f};
	std::atomic<int64> IntervalSamples{0};
	std::atomic<int64> TotalIntervalMicros{0};
};
