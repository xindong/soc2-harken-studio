#include "HarkenOutput.h"

#include "Audio.h"
#include "HAL/Event.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/RunnableThread.h"
#include "HarkenNative.h"

namespace
{
void StoreMin(std::atomic<int32>& Target, int32 Value)
{
	int32 Current = Target.load(std::memory_order_relaxed);
	while (Value < Current && !Target.compare_exchange_weak(Current, Value, std::memory_order_relaxed)) {}
}

void StoreMax(std::atomic<int32>& Target, int32 Value)
{
	int32 Current = Target.load(std::memory_order_relaxed);
	while (Value > Current && !Target.compare_exchange_weak(Current, Value, std::memory_order_relaxed)) {}
}

int32 RenderMicrosToBucket(int32 Micros)
{
	if (Micros <= 0)
	{
		return 0;
	}
	if (Micros < 2000)
	{
		return Micros / 10; // 0..199: 10 us buckets covering [0, 2000) us
	}
	if (Micros < 10000)
	{
		return 200 + (Micros - 2000) / 200; // 200..239: 200 us buckets covering [2000, 10000) us
	}
	if (Micros < 40000)
	{
		return 240 + (Micros - 10000) / 2000; // 240..254: 2000 us buckets covering [10000, 40000) us
	}
	return FHarkenOutputGate::RenderHistogramBuckets - 1; // 255: >= 40000 us overflow
}

int32 BucketUpperBoundMicros(int32 Bucket)
{
	if (Bucket < 200)
	{
		return (Bucket + 1) * 10;
	}
	if (Bucket < 240)
	{
		return 2000 + (Bucket - 200 + 1) * 200;
	}
	if (Bucket < 255)
	{
		return 10000 + (Bucket - 240 + 1) * 2000;
	}
	return 40000;
}
}

FHarkenOutputGate::FHarkenOutputGate()
{
	for (int32 Index = 0; Index < RenderHistogramBuckets; ++Index)
	{
		RenderMicrosHistogram[Index].store(0, std::memory_order_relaxed);
	}
}

float FHarkenOutputGate::ComputeAvgRenderMicros() const
{
	const int64 Calls = RenderCalls.load(std::memory_order_relaxed);
	if (Calls <= 0)
	{
		return 0.0f;
	}
	return static_cast<float>(static_cast<double>(TotalRenderMicros.load(std::memory_order_relaxed)) / static_cast<double>(Calls));
}

int32 FHarkenOutputGate::ComputeP99RenderMicros() const
{
	uint64 Total = 0;
	uint64 Counts[RenderHistogramBuckets];
	for (int32 Index = 0; Index < RenderHistogramBuckets; ++Index)
	{
		Counts[Index] = RenderMicrosHistogram[Index].load(std::memory_order_relaxed);
		Total += Counts[Index];
	}
	if (Total == 0)
	{
		return 0;
	}
	const uint64 Target = (Total * 99u + 99u) / 100u;
	uint64 Cumulative = 0;
	const int32 ObservedMax = MaxRenderMicros.load(std::memory_order_relaxed);
	for (int32 Index = 0; Index < RenderHistogramBuckets; ++Index)
	{
		Cumulative += Counts[Index];
		if (Cumulative >= Target)
		{
			if (Index == RenderHistogramBuckets - 1)
			{
				return ObservedMax;
			}
			const int32 Upper = BucketUpperBoundMicros(Index);
			return ObservedMax > 0 ? FMath::Min(Upper, ObservedMax) : Upper;
		}
	}
	return ObservedMax;
}

void FHarkenOutputGate::Close()
{
	bOpen.store(false, std::memory_order_seq_cst);
	while (InFlight.load(std::memory_order_seq_cst) != 0)
	{
		FPlatformProcess::YieldThread();
	}
}

int32 FHarkenOutputGate::RenderBlock(float* OutAudio, int32 NumSamples, int32 NumChannels)
{
	const int32 Frames = NumChannels > 0 ? NumSamples / NumChannels : 0;
	int32 RenderedSamples = 0;

	InFlight.fetch_add(1, std::memory_order_seq_cst);
	if (Frames > 0 && bOpen.load(std::memory_order_seq_cst))
	{
		const uint64 Start = FPlatformTime::Cycles64();
		const VnResult Result = Native->RenderHostOutput(
			OutAudio, static_cast<uint32>(Frames), static_cast<uint32>(NumChannels));
		const int32 Micros = static_cast<int32>(
			FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - Start) * 1000.0);

		RenderCalls.fetch_add(1, std::memory_order_relaxed);
		LastRequestFrames.store(Frames, std::memory_order_relaxed);
		StoreMin(MinRequestFrames, Frames);
		StoreMax(MaxRequestFrames, Frames);
		LastRenderMicros.store(Micros, std::memory_order_relaxed);
		StoreMax(MaxRenderMicros, Micros);
		TotalRenderMicros.fetch_add(FMath::Max(Micros, 0), std::memory_order_relaxed);
		RenderMicrosHistogram[RenderMicrosToBucket(Micros)].fetch_add(1, std::memory_order_relaxed);
		if (Result == VN_OK)
		{
			RenderedSamples = Frames * NumChannels;
			RenderedFrames.fetch_add(Frames, std::memory_order_relaxed);
		}
		else
		{
			FailedRenderCalls.fetch_add(1, std::memory_order_relaxed);
			FaultResult.store(static_cast<int32>(Result), std::memory_order_relaxed);
			FaultKind.store(FaultRender, std::memory_order_relaxed);
			bFaulted.store(true, std::memory_order_release);
			bOpen.store(false, std::memory_order_seq_cst);
		}
	}
	InFlight.fetch_sub(1, std::memory_order_seq_cst);

	if (RenderedSamples < NumSamples)
	{
		FMemory::Memzero(OutAudio + RenderedSamples, sizeof(float) * (NumSamples - RenderedSamples));
	}
	return NumSamples;
}

FHarkenNullPullThread::FHarkenNullPullThread(TSharedRef<FHarkenOutputGate, ESPMode::ThreadSafe> InGate,
	int32 InSampleRate, int32 InNumChannels, int32 InPullFrames)
	: Gate(MoveTemp(InGate))
	, SampleRate(FMath::Max(InSampleRate, 8000))
	, NumChannels(FMath::Max(InNumChannels, 1))
	, PullFrames(FMath::Max(InPullFrames, 64))
	, Wake(FPlatformProcess::GetSynchEventFromPool(false))
{
	DiscardBuffer.SetNumZeroed(PullFrames * NumChannels);
	Gate->GeneratorSampleRate.store(SampleRate, std::memory_order_relaxed);
	Gate->GeneratorChannels.store(NumChannels, std::memory_order_relaxed);
	Gate->GeneratorFramesPerCallback.store(PullFrames, std::memory_order_relaxed);
	Thread = FRunnableThread::Create(this, TEXT("HarkenNullPull"), 0, TPri_AboveNormal);
}

FHarkenNullPullThread::~FHarkenNullPullThread()
{
	Stop();
	if (Thread != nullptr)
	{
		Thread->WaitForCompletion();
		delete Thread;
		Thread = nullptr;
	}
	if (Wake != nullptr)
	{
		FPlatformProcess::ReturnSynchEventToPool(Wake);
		Wake = nullptr;
	}
}

void FHarkenNullPullThread::Stop()
{
	bStopRequested.store(true, std::memory_order_seq_cst);
	if (Wake != nullptr)
	{
		Wake->Trigger();
	}
}

uint32 FHarkenNullPullThread::Run()
{
	const double BlockDurationSeconds = static_cast<double>(PullFrames) / static_cast<double>(SampleRate);
	double NextDeadlineSeconds = FPlatformTime::Seconds();

	while (!bStopRequested.load(std::memory_order_seq_cst))
	{
		Gate->RenderBlock(DiscardBuffer.GetData(), DiscardBuffer.Num(), NumChannels);

		NextDeadlineSeconds += BlockDurationSeconds;
		const double NowSeconds = FPlatformTime::Seconds();
		const double RemainingSeconds = NextDeadlineSeconds - NowSeconds;
		if (RemainingSeconds > 0.0005)
		{
			Wake->Wait(FTimespan::FromSeconds(RemainingSeconds));
		}
		else if (RemainingSeconds < -BlockDurationSeconds * 4.0)
		{
			// Avoid unbounded catch-up bursts after debugger pauses or OS stalls.
			NextDeadlineSeconds = NowSeconds;
		}
	}
	return 0;
}

FHarkenSoundGenerator::FHarkenSoundGenerator(TSharedRef<FHarkenOutputGate, ESPMode::ThreadSafe> InGate, int32 InNumChannels)
	: Gate(MoveTemp(InGate))
	, NumChannels(InNumChannels)
{
}

int32 FHarkenSoundGenerator::OnGenerateAudio(float* OutAudio, int32 NumSamples)
{
	return Gate->RenderBlock(OutAudio, NumSamples, NumChannels);
}

bool FHarkenSoundGenerator::IsFinished() const
{
	return Gate->bFinished.load(std::memory_order_relaxed);
}

void UHarkenOutputSound::Configure(int32 InSampleRate, int32 InNumChannels, TSharedPtr<FHarkenOutputGate, ESPMode::ThreadSafe> InGate)
{
	Gate = MoveTemp(InGate);
	NumChannels = InNumChannels;
	SetSampleRate(InSampleRate);
	Duration = INDEFINITELY_LOOPING_DURATION;
	bLooping = true;
	bCanProcessAsync = true;
	VirtualizationMode = EVirtualizationMode::PlayWhenSilent;
}

ISoundGeneratorPtr UHarkenOutputSound::CreateSoundGenerator(const FSoundGeneratorInitParams& InParams)
{
	if (!Gate.IsValid())
	{
		return nullptr;
	}
	Gate->GeneratorSampleRate.store(static_cast<int32>(InParams.SampleRate), std::memory_order_relaxed);
	if (Gate->SessionSampleRate != 0 && static_cast<int32>(InParams.SampleRate) != Gate->SessionSampleRate)
	{
		Gate->FaultKind.store(FHarkenOutputGate::FaultSampleRate, std::memory_order_relaxed);
		Gate->bFaulted.store(true, std::memory_order_release);
		Gate->bOpen.store(false, std::memory_order_seq_cst);
	}
	Gate->GeneratorChannels.store(InParams.NumChannels, std::memory_order_relaxed);
	Gate->GeneratorFramesPerCallback.store(InParams.NumFramesPerCallback, std::memory_order_relaxed);
	return MakeShared<FHarkenSoundGenerator, ESPMode::ThreadSafe>(Gate.ToSharedRef(), NumChannels);
}

void UHarkenOutputSound::Parse(FAudioDevice* AudioDevice, const UPTRINT NodeWaveInstanceHash, FActiveSound& ActiveSound,
	const FSoundParseParameters& ParseParams, TArray<FWaveInstance*>& WaveInstances)
{
	const int32 FirstOwned = WaveInstances.Num();
	Super::Parse(AudioDevice, NodeWaveInstanceHash, ActiveSound, ParseParams, WaveInstances);
	for (int32 Index = FirstOwned; Index < WaveInstances.Num(); ++Index)
	{
		FWaveInstance& Instance = *WaveInstances[Index];
		Instance.bReverb = false;
		Instance.ReverbSendLevel = 0.0f;
		Instance.bEnableSubmixSends = false;
		Instance.SoundSubmixSends.Reset();
		Instance.AttenuationSubmixSends.Reset();
		Instance.bEnableBusSends = false;
		for (TArray<FSoundSourceBusSendInfo>& Sends : Instance.BusSends)
		{
			Sends.Reset();
		}
	}
}

Audio::EAudioMixerStreamDataFormat::Type UHarkenOutputSound::GetGeneratedPCMDataFormat() const
{
	return Audio::EAudioMixerStreamDataFormat::Float;
}
