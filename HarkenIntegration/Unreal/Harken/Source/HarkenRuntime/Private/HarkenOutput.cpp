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
