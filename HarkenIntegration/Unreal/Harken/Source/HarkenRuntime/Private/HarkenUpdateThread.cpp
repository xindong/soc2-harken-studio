#include "HarkenUpdateThread.h"

#include "HAL/Event.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/RunnableThread.h"
#include "HarkenNative.h"
#include "Misc/ScopeLock.h"

FHarkenUpdateThread::FHarkenUpdateThread(const FHarkenNative* InNative, float InIntervalSeconds)
	: Native(InNative)
	, IntervalSeconds(InIntervalSeconds)
	, Wake(FPlatformProcess::GetSynchEventFromPool(false))
{
	Thread = FRunnableThread::Create(this, TEXT("HarkenUpdate"), 0, TPri_AboveNormal);
}

FHarkenUpdateThread::~FHarkenUpdateThread()
{
	Stop();
	if (Thread != nullptr)
	{
		Thread->WaitForCompletion();
		delete Thread;
	}
	FPlatformProcess::ReturnSynchEventToPool(Wake);
}

void FHarkenUpdateThread::Stop()
{
	bStopRequested.store(true, std::memory_order_seq_cst);
	Wake->Trigger();
}

uint32 FHarkenUpdateThread::Run()
{
	double Last = FPlatformTime::Seconds();
	while (!bStopRequested.load(std::memory_order_seq_cst))
	{
		{
			FScopeLock Lock(&HarkenCoreLock());
			const double Now = FPlatformTime::Seconds();
			if (Calls.load(std::memory_order_relaxed) > 0)
			{
				const double IntervalSecondsMeasured = FMath::Max(Now - Last, 0.0);
				const float Interval = static_cast<float>(IntervalSecondsMeasured * 1000.0);
				TotalIntervalMicros.fetch_add(static_cast<int64>(IntervalSecondsMeasured * 1000000.0), std::memory_order_relaxed);
				IntervalSamples.fetch_add(1, std::memory_order_relaxed);
				if (Interval > MaxInterval.load(std::memory_order_relaxed))
				{
					MaxInterval.store(Interval, std::memory_order_relaxed);
				}
			}
			Last = Now;
			Native->Update();
			Calls.fetch_add(1, std::memory_order_relaxed);
		}
		Wake->Wait(FTimespan::FromSeconds(IntervalSeconds));
	}
	return 0;
}
