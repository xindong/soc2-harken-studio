#include "HarkenOutput.h"

#include "Audio.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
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

FHarkenSoundGenerator::FHarkenSoundGenerator(TSharedRef<FHarkenOutputGate, ESPMode::ThreadSafe> InGate, int32 InNumChannels)
	: Gate(MoveTemp(InGate))
	, NumChannels(InNumChannels)
{
}

int32 FHarkenSoundGenerator::OnGenerateAudio(float* OutAudio, int32 NumSamples)
{
	const int32 Frames = NumChannels > 0 ? NumSamples / NumChannels : 0;
	int32 RenderedSamples = 0;

	Gate->InFlight.fetch_add(1, std::memory_order_seq_cst);
	if (Frames > 0 && Gate->bOpen.load(std::memory_order_seq_cst))
	{
		const uint64 Start = FPlatformTime::Cycles64();
		const VnResult Result = Gate->Native->RenderHostOutput(
			OutAudio, static_cast<uint32>(Frames), static_cast<uint32>(NumChannels));
		const int32 Micros = static_cast<int32>(
			FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - Start) * 1000.0);

		Gate->RenderCalls.fetch_add(1, std::memory_order_relaxed);
		Gate->LastRequestFrames.store(Frames, std::memory_order_relaxed);
		StoreMin(Gate->MinRequestFrames, Frames);
		StoreMax(Gate->MaxRequestFrames, Frames);
		Gate->LastRenderMicros.store(Micros, std::memory_order_relaxed);
		StoreMax(Gate->MaxRenderMicros, Micros);
		if (Result == VN_OK)
		{
			RenderedSamples = Frames * NumChannels;
			Gate->RenderedFrames.fetch_add(Frames, std::memory_order_relaxed);
		}
		else
		{
			Gate->FailedRenderCalls.fetch_add(1, std::memory_order_relaxed);
			Gate->FaultResult.store(static_cast<int32>(Result), std::memory_order_relaxed);
			Gate->FaultKind.store(FHarkenOutputGate::FaultRender, std::memory_order_relaxed);
			Gate->bFaulted.store(true, std::memory_order_release);
			Gate->bOpen.store(false, std::memory_order_seq_cst);
		}
	}
	Gate->InFlight.fetch_sub(1, std::memory_order_seq_cst);

	if (RenderedSamples < NumSamples)
	{
		FMemory::Memzero(OutAudio + RenderedSamples, sizeof(float) * (NumSamples - RenderedSamples));
	}
	return NumSamples;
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
