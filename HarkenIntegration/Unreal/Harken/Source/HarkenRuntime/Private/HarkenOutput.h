#pragma once

#include "CoreMinimal.h"
#include "HAL/Runnable.h"
#include "Sound/SoundGenerator.h"
#include "Sound/SoundWaveProcedural.h"

#include <atomic>

#include "HarkenOutput.generated.h"

class FEvent;
class FRunnableThread;
struct FHarkenNative;

namespace Audio
{
class IAudioMixerPlatformInterface;
}

bool HarkenIsMixerPlatformUsingNullDevice(const Audio::IAudioMixerPlatformInterface* Platform);

struct FHarkenOutputGate
{
	const FHarkenNative* Native = nullptr;

	std::atomic<bool> bOpen{false};
	std::atomic<bool> bFinished{false};
	std::atomic<bool> bFaulted{false};
	std::atomic<int32> FaultResult{0};
	std::atomic<int32> FaultKind{0};
	int32 Generation = 0;
	int32 SessionSampleRate = 0;

	static constexpr int32 FaultRender = 1;
	static constexpr int32 FaultSampleRate = 2;
	std::atomic<int32> InFlight{0};

	std::atomic<int64> RenderCalls{0};
	std::atomic<int64> FailedRenderCalls{0};
	std::atomic<int64> RenderedFrames{0};
	std::atomic<int32> LastRequestFrames{0};
	std::atomic<int32> MinRequestFrames{MAX_int32};
	std::atomic<int32> MaxRequestFrames{0};
	std::atomic<int32> LastRenderMicros{0};
	std::atomic<int32> MaxRenderMicros{0};
	std::atomic<int64> TotalRenderMicros{0};
	static constexpr int32 RenderHistogramBuckets = 256;
	std::atomic<uint64> RenderMicrosHistogram[RenderHistogramBuckets];
	std::atomic<int32> GeneratorSampleRate{0};
	std::atomic<int32> GeneratorChannels{0};
	std::atomic<int32> GeneratorFramesPerCallback{0};

	FHarkenOutputGate();
	void Close();
	int32 RenderBlock(float* OutAudio, int32 NumSamples, int32 NumChannels);
	float ComputeAvgRenderMicros() const;
	int32 ComputeP99RenderMicros() const;
};

// Self-paced null audio pull thread used when explicit -HarkenNullAudio mode is enabled:
// drives Vn_RenderHostOutput through FHarkenOutputGate and discards the rendered PCM so
// scheduling, mixing, and firing/seek completion callbacks run without a physical audio device.
class FHarkenNullPullThread final : public FRunnable
{
public:
	FHarkenNullPullThread(TSharedRef<FHarkenOutputGate, ESPMode::ThreadSafe> InGate,
		int32 InSampleRate, int32 InNumChannels, int32 InPullFrames);
	virtual ~FHarkenNullPullThread() override;

	virtual uint32 Run() override;
	virtual void Stop() override;

	bool IsRunning() const { return Thread != nullptr; }

private:
	TSharedRef<FHarkenOutputGate, ESPMode::ThreadSafe> Gate;
	int32 SampleRate = 48000;
	int32 NumChannels = 2;
	int32 PullFrames = 512;
	TArray<float> DiscardBuffer;
	FEvent* Wake = nullptr;
	FRunnableThread* Thread = nullptr;
	std::atomic<bool> bStopRequested{false};
};

class FHarkenSoundGenerator final : public ISoundGenerator
{
public:
	FHarkenSoundGenerator(TSharedRef<FHarkenOutputGate, ESPMode::ThreadSafe> InGate, int32 InNumChannels);

	virtual int32 OnGenerateAudio(float* OutAudio, int32 NumSamples) override;
	virtual bool IsFinished() const override;

private:
	TSharedRef<FHarkenOutputGate, ESPMode::ThreadSafe> Gate;
	int32 NumChannels;
};

UCLASS()
class UHarkenOutputSound : public USoundWaveProcedural
{
	GENERATED_BODY()

public:
	void Configure(int32 InSampleRate, int32 InNumChannels, TSharedPtr<FHarkenOutputGate, ESPMode::ThreadSafe> InGate);

	virtual ISoundGeneratorPtr CreateSoundGenerator(const FSoundGeneratorInitParams& InParams) override;
	virtual Audio::EAudioMixerStreamDataFormat::Type GetGeneratedPCMDataFormat() const override;
	// Keeps the Harken output on its single route: whatever the sound class, audio volumes or asset
	// settings ask for, no reverb, submix or bus send is added beside the base submix.
	virtual void Parse(FAudioDevice* AudioDevice, const UPTRINT NodeWaveInstanceHash, FActiveSound& ActiveSound,
		const FSoundParseParameters& ParseParams, TArray<FWaveInstance*>& WaveInstances) override;

private:
	TSharedPtr<FHarkenOutputGate, ESPMode::ThreadSafe> Gate;
};
