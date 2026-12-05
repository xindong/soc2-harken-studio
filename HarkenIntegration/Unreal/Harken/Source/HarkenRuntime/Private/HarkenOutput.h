#pragma once

#include "CoreMinimal.h"
#include "Sound/SoundGenerator.h"
#include "Sound/SoundWaveProcedural.h"

#include <atomic>

#include "HarkenOutput.generated.h"

struct FHarkenNative;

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
	std::atomic<int32> GeneratorSampleRate{0};
	std::atomic<int32> GeneratorChannels{0};
	std::atomic<int32> GeneratorFramesPerCallback{0};

	void Close();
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
