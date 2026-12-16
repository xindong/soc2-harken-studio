#include "CoreMinimal.h"

#if !UE_BUILD_SHIPPING

#include "HarkenLog.h"
#include "HarkenSubsystem.h"

#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"

namespace
{
FTSTicker::FDelegateHandle GStopAfterHandle;

void CancelStopAfterTimer()
{
	if (GStopAfterHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(GStopAfterHandle);
		GStopAfterHandle.Reset();
	}
}

UHarkenSubsystem* ResolveSubsystem(UWorld* World)
{
	if (UHarkenSubsystem* Direct = UHarkenSubsystem::Get(World))
	{
		return Direct;
	}
	if (GEngine != nullptr)
	{
		for (const FWorldContext& Context : GEngine->GetWorldContexts())
		{
			if (Context.WorldType == EWorldType::Game || Context.WorldType == EWorldType::PIE)
			{
				if (UHarkenSubsystem* Candidate = UHarkenSubsystem::Get(Context.World()))
				{
					return Candidate;
				}
			}
		}
	}
	return nullptr;
}

const TCHAR* SessionStateText(EHarkenSessionState State)
{
	switch (State)
	{
	case EHarkenSessionState::Stopped: return TEXT("Stopped");
	case EHarkenSessionState::Running: return TEXT("Running");
	case EHarkenSessionState::Suspended: return TEXT("Suspended");
	case EHarkenSessionState::Failed: return TEXT("Failed");
	case EHarkenSessionState::Refused: return TEXT("Refused");
	default: return TEXT("Unknown");
	}
}

const TCHAR* ContentStateText(EHarkenContentState State)
{
	switch (State)
	{
	case EHarkenContentState::None: return TEXT("None");
	case EHarkenContentState::Loading: return TEXT("Loading");
	case EHarkenContentState::Ready: return TEXT("Ready");
	case EHarkenContentState::Failed: return TEXT("Failed");
	default: return TEXT("Unknown");
	}
}

const TCHAR* OutputModeText(EHarkenOutputMode Mode)
{
	switch (Mode)
	{
	case EHarkenOutputMode::None: return TEXT("None");
	case EHarkenOutputMode::AudioMixer: return TEXT("AudioMixer");
	case EHarkenOutputMode::CommandLineNull: return TEXT("CommandLineNull");
	case EHarkenOutputMode::UeNullFallback: return TEXT("UeNullFallback");
	default: return TEXT("Unknown");
	}
}

void LogStats(const UHarkenSubsystem* Subsystem, const TCHAR* Tag)
{
	const FHarkenOutputStats Stats = Subsystem->GetOutputStats();
	UE_LOG(LogHarken, Display,
		TEXT("[%s] session=%s content=%s output=%s ueNull=%d gen=%d rate=%d ch=%d block=%d lead=%d dir=[%s] format=%d..%d renderCalls=%lld failed=%lld frames=%lld req=[%d..%d] renderUs=[avg=%.1f p99=%d max=%d] updates=%lld avgUpdateMs=%.2f maxUpdateMs=%.1f coreAudioUs=[%d/%d] coreUpdateUs=[%d/%d] arenaPeakB=%lld voices=[%d/%d] counters=%d miss=%lld late=%lld drops=%lld lastError=[%s]"),
		Tag,
		SessionStateText(Stats.SessionState),
		ContentStateText(Stats.ContentState),
		OutputModeText(Stats.OutputMode),
		Stats.bUeUsingNullDevice ? 1 : 0,
		Stats.SessionGeneration,
		Stats.SessionSampleRate,
		Stats.SessionChannels,
		Stats.SessionBlockFrames,
		Stats.LeadBlocks,
		*Stats.ContentDirectory,
		Stats.SupportedPackFormatMin,
		Stats.SupportedPackFormatMax,
		static_cast<long long>(Stats.RenderCalls),
		static_cast<long long>(Stats.FailedRenderCalls),
		static_cast<long long>(Stats.RenderedFrames),
		Stats.MinRequestFrames,
		Stats.MaxRequestFrames,
		Stats.AvgRenderMicros,
		Stats.P99RenderMicros,
		Stats.MaxRenderMicros,
		static_cast<long long>(Stats.UpdateCalls),
		Stats.AvgUpdateIntervalMs,
		Stats.MaxUpdateIntervalMs,
		Stats.CoreAudioCpuLastUs,
		Stats.CoreAudioCpuPeakUs,
		Stats.CoreUpdateCpuLastUs,
		Stats.CoreUpdateCpuPeakUs,
		static_cast<long long>(Stats.CoreArenaHighWaterBytes),
		Stats.ActiveVoiceCount,
		Stats.VoiceHighWater,
		Stats.bSchedulingCountersAvailable ? 1 : 0,
		static_cast<long long>(Stats.DeadlineMissQuanta),
		static_cast<long long>(Stats.LateConsumedEvents),
		static_cast<long long>(Stats.NotificationDrops),
		*Stats.LastError);
}

FAutoConsoleCommandWithWorldAndArgs GCmdHarkenSession(
	TEXT("harken.Session"),
	TEXT("Non-shipping Harken session control: harken.Session <start|stop|suspend|resume|stats>"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic([](const TArray<FString>& Args, UWorld* World)
	{
		UHarkenSubsystem* Subsystem = ResolveSubsystem(World);
		if (Subsystem == nullptr)
		{
			UE_LOG(LogHarken, Error, TEXT("harken.Session: no GameInstance world available."));
			return;
		}
		if (Args.Num() < 1)
		{
			UE_LOG(LogHarken, Warning, TEXT("Usage: harken.Session <start|stop|suspend|resume|stats>"));
			return;
		}
		const FString& Verb = Args[0];
		FString Error;
		if (Verb.Equals(TEXT("start"), ESearchCase::IgnoreCase))
		{
			if (Subsystem->StartSession(Error))
			{
				LogStats(Subsystem, TEXT("harken.Session start"));
			}
			else
			{
				UE_LOG(LogHarken, Error, TEXT("harken.Session start failed: %s"), *Error);
			}
		}
		else if (Verb.Equals(TEXT("stop"), ESearchCase::IgnoreCase))
		{
			CancelStopAfterTimer();
			Subsystem->StopSession();
			LogStats(Subsystem, TEXT("harken.Session stop"));
		}
		else if (Verb.Equals(TEXT("suspend"), ESearchCase::IgnoreCase))
		{
			Subsystem->SuspendSession();
			LogStats(Subsystem, TEXT("harken.Session suspend"));
		}
		else if (Verb.Equals(TEXT("resume"), ESearchCase::IgnoreCase))
		{
			Subsystem->ResumeSession();
			LogStats(Subsystem, TEXT("harken.Session resume"));
		}
		else if (Verb.Equals(TEXT("stats"), ESearchCase::IgnoreCase))
		{
			LogStats(Subsystem, TEXT("harken.Session stats"));
		}
		else
		{
			UE_LOG(LogHarken, Warning, TEXT("Unknown harken.Session verb '%s'. Expected start|stop|suspend|resume|stats."), *Verb);
		}
	}));

FAutoConsoleCommandWithWorldAndArgs GCmdHarkenActivate(
	TEXT("harken.Activate"),
	TEXT("Non-shipping Harken UFS pack activation: harken.Activate <UfsDirectory>"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic([](const TArray<FString>& Args, UWorld* World)
	{
		UHarkenSubsystem* Subsystem = ResolveSubsystem(World);
		if (Subsystem == nullptr)
		{
			UE_LOG(LogHarken, Error, TEXT("harken.Activate: no GameInstance world available."));
			return;
		}
		if (Args.Num() < 1)
		{
			UE_LOG(LogHarken, Warning, TEXT("Usage: harken.Activate <UfsDirectory>"));
			return;
		}
		FString Error;
		if (Subsystem->ActivatePackDirectory(Args[0], Error))
		{
			LogStats(Subsystem, TEXT("harken.Activate"));
		}
		else
		{
			UE_LOG(LogHarken, Error, TEXT("harken.Activate failed: %s"), *Error);
		}
	}));

FAutoConsoleCommandWithWorldAndArgs GCmdHarkenPost(
	TEXT("harken.Post"),
	TEXT("Non-shipping Harken Action post: harken.Post <ActionGuid>"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic([](const TArray<FString>& Args, UWorld* World)
	{
		UHarkenSubsystem* Subsystem = ResolveSubsystem(World);
		if (Subsystem == nullptr)
		{
			UE_LOG(LogHarken, Error, TEXT("harken.Post: no GameInstance world available."));
			return;
		}
		if (Args.Num() < 1)
		{
			UE_LOG(LogHarken, Warning, TEXT("Usage: harken.Post <ActionGuid>"));
			return;
		}
		FString Error;
		if (Subsystem->PostAction(Args[0], Error))
		{
			UE_LOG(LogHarken, Display, TEXT("harken.Post succeeded: %s"), *Args[0]);
		}
		else
		{
			UE_LOG(LogHarken, Error, TEXT("harken.Post failed: %s"), *Error);
		}
	}));

FAutoConsoleCommandWithWorldAndArgs GCmdHarkenStream(
	TEXT("harken.Stream"),
	TEXT("Non-shipping Harken UFS stream media control: harken.Stream <register <SoundGuid> <UfsPath> | unregister <SoundGuid>>"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic([](const TArray<FString>& Args, UWorld* World)
	{
		UHarkenSubsystem* Subsystem = ResolveSubsystem(World);
		if (Subsystem == nullptr)
		{
			UE_LOG(LogHarken, Error, TEXT("harken.Stream: no GameInstance world available."));
			return;
		}
		if (Args.Num() < 2)
		{
			UE_LOG(LogHarken, Warning, TEXT("Usage: harken.Stream <register <SoundGuid> <UfsPath> | unregister <SoundGuid>>"));
			return;
		}
		FString Error;
		if (Args[0].Equals(TEXT("register"), ESearchCase::IgnoreCase) && Args.Num() >= 3)
		{
			if (Subsystem->RegisterStreamMedia(Args[1], Args[2], Error))
			{
				UE_LOG(LogHarken, Display, TEXT("harken.Stream register succeeded: %s -> %s"), *Args[1], *Args[2]);
			}
			else
			{
				UE_LOG(LogHarken, Error, TEXT("harken.Stream register failed: %s"), *Error);
			}
		}
		else if (Args[0].Equals(TEXT("unregister"), ESearchCase::IgnoreCase))
		{
			if (Subsystem->UnregisterStreamMedia(Args[1], Error))
			{
				UE_LOG(LogHarken, Display, TEXT("harken.Stream unregister succeeded: %s"), *Args[1]);
			}
			else
			{
				UE_LOG(LogHarken, Error, TEXT("harken.Stream unregister failed: %s"), *Error);
			}
		}
		else
		{
			UE_LOG(LogHarken, Warning, TEXT("Usage: harken.Stream <register <SoundGuid> <UfsPath> | unregister <SoundGuid>>"));
		}
	}));

FAutoConsoleCommandWithWorldAndArgs GCmdHarkenStopAfter(
	TEXT("harken.StopAfter"),
	TEXT("Non-shipping Harken timed stop: harken.StopAfter <Seconds> [StopActionGuid] [quit]"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic([](const TArray<FString>& Args, UWorld* World)
	{
		UHarkenSubsystem* Subsystem = ResolveSubsystem(World);
		if (Subsystem == nullptr)
		{
			UE_LOG(LogHarken, Error, TEXT("harken.StopAfter: no GameInstance world available."));
			return;
		}
		if (Args.Num() < 1)
		{
			UE_LOG(LogHarken, Warning, TEXT("Usage: harken.StopAfter <Seconds> [StopActionGuid] [quit]"));
			return;
		}

		const double DelaySeconds = FMath::Max(0.0, FCString::Atod(*Args[0]));
		FString StopActionId;
		bool bQuit = false;
		for (int32 Index = 1; Index < Args.Num(); ++Index)
		{
			if (Args[Index].Equals(TEXT("quit"), ESearchCase::IgnoreCase))
			{
				bQuit = true;
			}
			else if (StopActionId.IsEmpty())
			{
				StopActionId = Args[Index];
			}
		}

		CancelStopAfterTimer();
		const double StopActionAt = FPlatformTime::Seconds() + DelaySeconds;
		TWeakObjectPtr<UHarkenSubsystem> WeakSubsystem(Subsystem);
		bool bPostedStop = false;
		double FinalStopAt = StopActionAt;

		UE_LOG(LogHarken, Display, TEXT("harken.StopAfter scheduled: delay=%.2fs stopAction=[%s] quit=%d"),
			DelaySeconds, *StopActionId, bQuit ? 1 : 0);

		GStopAfterHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda(
			[WeakSubsystem, StopActionAt, StopActionId, bQuit, bPostedStop, FinalStopAt](float) mutable -> bool
			{
				const double Now = FPlatformTime::Seconds();
				UHarkenSubsystem* Sub = WeakSubsystem.Get();
				if (Sub == nullptr)
				{
					GStopAfterHandle.Reset();
					if (bQuit)
					{
						FPlatformMisc::RequestExit(false);
					}
					return false;
				}
				if (!bPostedStop)
				{
					if (Now < StopActionAt)
					{
						return true;
					}
					LogStats(Sub, TEXT("harken.StopAfter before-stop"));
					if (!StopActionId.IsEmpty())
					{
						FString Error;
						if (!Sub->PostAction(StopActionId, Error))
						{
							UE_LOG(LogHarken, Error, TEXT("harken.StopAfter stop action failed: %s"), *Error);
						}
						bPostedStop = true;
						FinalStopAt = Now + 1.0;
						return true;
					}
					bPostedStop = true;
					FinalStopAt = Now;
				}
				if (Now < FinalStopAt)
				{
					return true;
				}
				LogStats(Sub, TEXT("harken.StopAfter final"));
				Sub->StopSession();
				GStopAfterHandle.Reset();
				if (bQuit)
				{
					FPlatformMisc::RequestExit(false);
				}
				return false;
			}));
	}));
#if WITH_EDITOR
FAutoConsoleCommandWithWorldAndArgs GCmdHarkenHotReload(
	TEXT("harken.HotReload"),
	TEXT("Editor-only Harken Pack hot-reload for the active PIE session: harken.HotReload [async]"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic([](const TArray<FString>& Args, UWorld* World)
	{
		UHarkenSubsystem* Subsystem = ResolveSubsystem(World);
		if (Subsystem == nullptr)
		{
			UE_LOG(LogHarken, Error, TEXT("harken.HotReload: no GameInstance world available."));
			return;
		}
		const bool bAsync = Args.Num() >= 1 && Args[0].Equals(TEXT("async"), ESearchCase::IgnoreCase);
		FString Error;
		if (bAsync)
		{
			if (Subsystem->HotReloadActivePackDirectoryAsync(Error))
			{
				UE_LOG(LogHarken, Display, TEXT("harken.HotReload async started."));
			}
			else
			{
				UE_LOG(LogHarken, Error, TEXT("harken.HotReload async failed: %s"), *Error);
			}
		}
		else
		{
			bool bDeferred = false;
			if (Subsystem->HotReloadActivePackDirectory(Error, &bDeferred))
			{
				const FHarkenOutputStats Stats = Subsystem->GetOutputStats();
				UE_LOG(LogHarken, Display,
					TEXT("harken.HotReload %s: rev=%lld reloadCount=%d identity=[%s]"),
					bDeferred ? TEXT("deferred") : TEXT("succeeded"),
					static_cast<long long>(Stats.ActiveSetRevision),
					Subsystem->GetHotReloadCount(),
					*Stats.ContentIdentity);
			}
			else
			{
				UE_LOG(LogHarken, Error, TEXT("harken.HotReload failed (previous content retained): %s"), *Error);
			}
		}
	}));
#endif
}

void ShutdownHarkenConsoleCommands()
{
	CancelStopAfterTimer();
}

#endif // !UE_BUILD_SHIPPING
