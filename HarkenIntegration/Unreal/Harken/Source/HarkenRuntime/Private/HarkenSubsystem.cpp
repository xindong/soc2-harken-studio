#include "HarkenSubsystem.h"

#include "AudioDevice.h"
#include "Components/AudioComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "HarkenLog.h"
#include "HarkenNative.h"
#include "HarkenOutput.h"
#include "HarkenUpdateThread.h"
#include "Misc/ScopeLock.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
TWeakObjectPtr<UHarkenSubsystem> GActiveSession;

bool ParseObjectId(const FString& Text, VnObjectId& OutId)
{
	FGuid Guid;
	if (!FGuid::Parse(Text, Guid) || !Guid.IsValid())
	{
		return false;
	}
	OutId.high = (static_cast<uint64>(Guid.A) << 32) | Guid.B;
	OutId.low = (static_cast<uint64>(Guid.C) << 32) | Guid.D;
	return true;
}

struct FLoosePack
{
	FString Path;
	TArray<uint8> Bytes;
	TArray<ANSICHAR> Utf8Path;
	VnObjectId RootAction{};
	uint64 StableId = 0;
	bool bInit = false;
};

VnPackByteSpan MakeSpan(const TArray<uint8>& Bytes)
{
	VnPackByteSpan Span{};
	Span.structSize = sizeof(Span);
	Span.bytes = Bytes.GetData();
	Span.byteCount = static_cast<uint64>(Bytes.Num());
	return Span;
}
}

UHarkenSubsystem::UHarkenSubsystem() = default;

UHarkenSubsystem::~UHarkenSubsystem() = default;

UHarkenSubsystem* UHarkenSubsystem::Get(const UObject* WorldContextObject)
{
	if (GEngine == nullptr || WorldContextObject == nullptr)
	{
		return nullptr;
	}
	const UWorld* World = GEngine->GetWorldFromContextObject(WorldContextObject, EGetWorldErrorMode::ReturnNull);
	const UGameInstance* GameInstance = World != nullptr ? World->GetGameInstance() : nullptr;
	return GameInstance != nullptr ? GameInstance->GetSubsystem<UHarkenSubsystem>() : nullptr;
}

void UHarkenSubsystem::Deinitialize()
{
	StopSession();
	Super::Deinitialize();
}

bool UHarkenSubsystem::StartSession(FString& OutError)
{
	const bool bSucceeded = StartSessionInternal(OutError);
	if (bSucceeded)
	{
		UE_LOG(LogHarken, Log, TEXT("Session started: %d Hz, %d channels, block %d frames, lead %d blocks."), SessionSampleRate, SessionChannels, SessionBlockFrames, LeadBlocks);
	}
	else
	{
		UE_LOG(LogHarken, Error, TEXT("StartSession failed: %s"), *OutError);
	}
	return bSucceeded;
}

bool UHarkenSubsystem::StartSessionInternal(FString& OutError)
{
	OutError.Reset();
	if (State == EHarkenSessionState::Running)
	{
		return true;
	}
	if (GActiveSession.IsValid() && GActiveSession.Get() != this)
	{
		OutError = TEXT("Another Harken session is active in this process.");
		return false;
	}

	Native = FHarkenNative::Load(OutError);
	if (Native == nullptr)
	{
		State = EHarkenSessionState::Failed;
		return false;
	}

	FAudioDeviceHandle Device;
	if (const UGameInstance* GameInstance = GetGameInstance())
	{
		if (const UWorld* World = GameInstance->GetWorld())
		{
			Device = World->GetAudioDevice();
		}
	}
	if (!Device.IsValid() && GEngine != nullptr)
	{
		Device = GEngine->GetMainAudioDevice();
	}
	if (!Device.IsValid())
	{
		OutError = TEXT("No Unreal audio device is available.");
		State = EHarkenSessionState::Failed;
		return false;
	}

	VnConfig Config{};
	Config.structSize = sizeof(Config);
	Config.deviceMode = VN_DEVICE_HOST;
	Config.sampleRate = static_cast<uint32>(Device->GetSampleRate());
	Config.mixChannelLayout = VN_CHANNEL_LAYOUT_STEREO;
	Config.deviceChannelLayout = VN_CHANNEL_LAYOUT_STEREO;
	Config.scheduleLeadBlocks = static_cast<uint32>(FMath::Max(LeadBlocks, 0));
	const VnResult Initialized = Native->Init(&Config);
	if (Initialized != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_Init failed with %d."), static_cast<int32>(Initialized));
		State = EHarkenSessionState::Failed;
		return false;
	}

	VnHostOutputFormatV1 Format{};
	Format.structSize = sizeof(Format);
	const VnResult Queried = Native->QueryHostOutputFormat(&Format);
	if (Queried != VN_OK)
	{
		Native->Term();
		OutError = FString::Printf(TEXT("Vn_QueryHostOutputFormat failed with %d."), static_cast<int32>(Queried));
		State = EHarkenSessionState::Failed;
		return false;
	}
	SessionSampleRate = static_cast<int32>(Format.sampleRate);
	SessionChannels = static_cast<int32>(Format.channelCount);
	SessionBlockFrames = static_cast<int32>(Format.blockFrames);

	Gate = MakeShared<FHarkenOutputGate, ESPMode::ThreadSafe>();
	Gate->Native = Native;

	OutputSound = NewObject<UHarkenOutputSound>(this);
	OutputSound->Configure(SessionSampleRate, SessionChannels, Gate);

	OutputComponent = NewObject<UAudioComponent>(this);
	OutputComponent->bAutoDestroy = false;
	OutputComponent->bStopWhenOwnerDestroyed = false;
	OutputComponent->bAllowSpatialization = false;
	OutputComponent->bIsUISound = true;
	OutputComponent->bAlwaysPlay = true;
	OutputComponent->bIgnoreForFlushing = true;
	OutputComponent->AudioDeviceID = Device.GetDeviceID();
	OutputComponent->SetSound(OutputSound);

	Gate->bOpen.store(true, std::memory_order_seq_cst);
	OutputComponent->Play();

	bSawGameFrame = false;
	MaxGameFrameMs = 0.0f;
	bContentActivated = false;
	UpdateThread = MakeUnique<FHarkenUpdateThread>(Native, &ControlLock, FMath::Max(UpdateIntervalMs, 1.0f) / 1000.0f);
	TickHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateUObject(this, &UHarkenSubsystem::Tick));
	GActiveSession = this;
	State = EHarkenSessionState::Running;
	return true;
}

void UHarkenSubsystem::StopSession()
{
	if (TickHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
		TickHandle.Reset();
	}
	UpdateThread.Reset();
	if (Gate.IsValid())
	{
		Gate->Close();
		Gate->bFinished.store(true, std::memory_order_relaxed);
	}
	if (OutputComponent != nullptr)
	{
		OutputComponent->Stop();
	}
	if (State == EHarkenSessionState::Running && Native != nullptr)
	{
		FScopeLock Lock(&ControlLock);
		Native->Term();
	}
	OutputComponent = nullptr;
	OutputSound = nullptr;
	Gate.Reset();
	if (GActiveSession.Get() == this)
	{
		GActiveSession.Reset();
	}
	State = EHarkenSessionState::Stopped;
}

bool UHarkenSubsystem::Tick(float DeltaSeconds)
{
	const double Now = FPlatformTime::Seconds();
	if (bSawGameFrame)
	{
		MaxGameFrameMs = FMath::Max(MaxGameFrameMs, static_cast<float>((Now - LastGameFrameSeconds) * 1000.0));
	}
	bSawGameFrame = true;
	LastGameFrameSeconds = Now;
	return true;
}

bool UHarkenSubsystem::ActivatePackDirectory(const FString& Directory, FString& OutError)
{
	const bool bSucceeded = ActivatePackDirectoryInternal(Directory, OutError);
	if (bSucceeded)
	{
		UE_LOG(LogHarken, Log, TEXT("Activated packs from %s."), *Directory);
	}
	else
	{
		UE_LOG(LogHarken, Error, TEXT("ActivatePackDirectory failed: %s"), *OutError);
	}
	return bSucceeded;
}

bool UHarkenSubsystem::ActivatePackDirectoryInternal(const FString& Directory, FString& OutError)
{
	OutError.Reset();
	if (State != EHarkenSessionState::Running)
	{
		OutError = TEXT("The Harken session is not running.");
		return false;
	}
	if (bContentActivated)
	{
		OutError = TEXT("Content is already activated for this session.");
		return false;
	}

	TArray<FString> Names;
	IFileManager::Get().FindFiles(Names, *FPaths::Combine(Directory, TEXT("*.bytes")), true, false);
	Names.Sort();

	TArray<FLoosePack> Packs;
	for (const FString& Name : Names)
	{
		FLoosePack Pack;
		Pack.Path = FPaths::ConvertRelativePathToFull(FPaths::Combine(Directory, Name));
		Pack.bInit = FPaths::GetBaseFilename(Name) == TEXT("Init");
		if (!FFileHelper::LoadFileToArray(Pack.Bytes, *Pack.Path))
		{
			OutError = FString::Printf(TEXT("Cannot read %s."), *Pack.Path);
			return false;
		}
		if (!Pack.bInit)
		{
			FString CompanionText;
			TSharedPtr<FJsonObject> Companion;
			FString ActionId;
			const FString CompanionPath = FPaths::ChangeExtension(Pack.Path, TEXT("json"));
			if (!FFileHelper::LoadFileToString(CompanionText, *CompanionPath) ||
				!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(CompanionText), Companion) ||
				!Companion.IsValid() || !Companion->TryGetStringField(TEXT("guid"), ActionId) ||
				!ParseObjectId(ActionId, Pack.RootAction))
			{
				OutError = FString::Printf(TEXT("Cannot read the Action identity from %s."), *CompanionPath);
				return false;
			}
		}
		const FTCHARToUTF8 Utf8(*Pack.Path);
		Pack.Utf8Path.Append(Utf8.Get(), Utf8.Length());
		Pack.Utf8Path.Add('\0');
		Packs.Add(MoveTemp(Pack));
	}

	FScopeLock Lock(&ControlLock);
	const int32 InitIndex = Packs.IndexOfByPredicate([](const FLoosePack& Pack) { return Pack.bInit; });
	if (InitIndex == INDEX_NONE)
	{
		OutError = FString::Printf(TEXT("No Init.bytes in %s."), *Directory);
		return false;
	}
	Packs.Swap(0, InitIndex);

	for (FLoosePack& Pack : Packs)
	{
		VnPackInspectDescV1 Inspect{};
		Inspect.structSize = sizeof(Inspect);
		Inspect.pack = MakeSpan(Pack.Bytes);
		if (!Pack.bInit)
		{
			Inspect.init = MakeSpan(Packs[0].Bytes);
			Inspect.rootActionId = Pack.RootAction;
		}
		Inspect.maxInputBytes = static_cast<uint64>(Pack.Bytes.Num()) + static_cast<uint64>(Packs[0].Bytes.Num()) + 4096;
		VnPackInspectReportV1 Report{};
		Report.structSize = sizeof(Report);
		const VnResult Inspected = Native->InspectCanonicalPack(&Inspect, &Report);
		if (Inspected != VN_OK)
		{
			OutError = FString::Printf(TEXT("Inspecting %s failed with %d."), *Pack.Path, static_cast<int32>(Inspected));
			return false;
		}
		Pack.StableId = Report.packStableId;
	}
	Algo::Sort(MakeArrayView(Packs.GetData() + 1, Packs.Num() - 1),
		[](const FLoosePack& Left, const FLoosePack& Right) { return Left.StableId < Right.StableId; });

	TArray<VnCanonicalPackSetMemberV2> Members;
	TArray<VnCanonicalPackSetMemberResultV1> Results;
	for (const FLoosePack& Pack : Packs)
	{
		VnCanonicalPackSetMemberV2 Member{};
		Member.structSize = sizeof(Member);
		Member.operation = VN_PACK_MEMBER_CONTENT;
		Member.source.structSize = sizeof(Member.source);
		Member.source.packStableId = Pack.StableId;
		Member.source.packKind = Pack.bInit ? VN_CANONICAL_PACK_SET_MEMBER_INIT : VN_CANONICAL_PACK_SET_MEMBER_CONTENT;
		Member.source.utf8Path = Pack.Utf8Path.GetData();
		Members.Add(Member);

		VnCanonicalPackSetMemberResultV1 Result{};
		Result.structSize = sizeof(Result);
		Results.Add(Result);
	}

	VnCanonicalPackSetActivationDescV2 Activation{};
	Activation.structSize = sizeof(Activation);
	Activation.setRevision = 1;
	Activation.memberCount = static_cast<uint32>(Members.Num());
	Activation.memberStructSize = sizeof(VnCanonicalPackSetMemberV2);
	Activation.members = Members.GetData();
	Activation.outputMemberCapacity = static_cast<uint32>(Results.Num());
	Activation.outputMemberStructSize = sizeof(VnCanonicalPackSetMemberResultV1);
	Activation.outputMembers = Results.GetData();
	VnCanonicalPackSetActivationReportV1 Report{};
	Report.structSize = sizeof(Report);
	const VnResult Activated = Native->ActivateCanonicalPackSet(&Activation, &Report);
	if (Activated != VN_OK)
	{
		OutError = FString::Printf(TEXT("Activating %d packs from %s failed with %d."), Members.Num(), *Directory, static_cast<int32>(Activated));
		return false;
	}
	bContentActivated = true;
	return true;
}

bool UHarkenSubsystem::PostAction(const FString& ActionId, FString& OutError)
{
	const bool bSucceeded = PostActionInternal(ActionId, OutError);
	if (bSucceeded)
	{
		UE_LOG(LogHarken, Log, TEXT("Posted Action %s."), *ActionId);
	}
	else
	{
		UE_LOG(LogHarken, Error, TEXT("PostAction failed: %s"), *OutError);
	}
	return bSucceeded;
}

bool UHarkenSubsystem::PostActionInternal(const FString& ActionId, FString& OutError)
{
	OutError.Reset();
	if (State != EHarkenSessionState::Running)
	{
		OutError = TEXT("The Harken session is not running.");
		return false;
	}
	VnPostActionDesc Desc{};
	Desc.structSize = sizeof(Desc);
	if (!ParseObjectId(ActionId, Desc.actionId))
	{
		OutError = FString::Printf(TEXT("'%s' is not an Action identity."), *ActionId);
		return false;
	}
	VnActionFiringHandle Firing = 0;
	FScopeLock Lock(&ControlLock);
	const VnResult Posted = Native->PostAction(&Desc, &Firing);
	if (Posted != VN_OK)
	{
		OutError = FString::Printf(TEXT("Vn_PostAction failed with %d."), static_cast<int32>(Posted));
		return false;
	}
	return true;
}

FHarkenOutputStats UHarkenSubsystem::GetOutputStats() const
{
	FHarkenOutputStats Stats;
	Stats.SessionSampleRate = SessionSampleRate;
	Stats.SessionChannels = SessionChannels;
	Stats.SessionBlockFrames = SessionBlockFrames;
	Stats.LeadBlocks = LeadBlocks;
	Stats.MaxGameFrameMs = MaxGameFrameMs;
	if (UpdateThread.IsValid())
	{
		Stats.UpdateCalls = UpdateThread->UpdateCalls();
		Stats.MaxUpdateIntervalMs = UpdateThread->MaxIntervalMs();
	}
	if (Gate.IsValid())
	{
		Stats.GeneratorSampleRate = Gate->GeneratorSampleRate.load(std::memory_order_relaxed);
		Stats.GeneratorChannels = Gate->GeneratorChannels.load(std::memory_order_relaxed);
		Stats.GeneratorFramesPerCallback = Gate->GeneratorFramesPerCallback.load(std::memory_order_relaxed);
		Stats.RenderCalls = Gate->RenderCalls.load(std::memory_order_relaxed);
		Stats.FailedRenderCalls = Gate->FailedRenderCalls.load(std::memory_order_relaxed);
		Stats.RenderedFrames = Gate->RenderedFrames.load(std::memory_order_relaxed);
		Stats.LastRequestFrames = Gate->LastRequestFrames.load(std::memory_order_relaxed);
		Stats.MaxRequestFrames = Gate->MaxRequestFrames.load(std::memory_order_relaxed);
		Stats.MinRequestFrames = Stats.RenderCalls > 0 ? Gate->MinRequestFrames.load(std::memory_order_relaxed) : 0;
		Stats.LastRenderMicros = Gate->LastRenderMicros.load(std::memory_order_relaxed);
		Stats.MaxRenderMicros = Gate->MaxRenderMicros.load(std::memory_order_relaxed);
	}
	if (State == EHarkenSessionState::Running && Native != nullptr && Native->CaptureSnapshot != nullptr)
	{
		TUniquePtr<VnSnapshot> Snapshot = MakeUnique<VnSnapshot>();
		FMemory::Memzero(Snapshot.Get(), sizeof(VnSnapshot));
		Snapshot->structSize = sizeof(VnSnapshot);
		FScopeLock Lock(&const_cast<UHarkenSubsystem*>(this)->ControlLock);
		if (Native->CaptureSnapshot(Snapshot.Get()) == VN_OK)
		{
			Stats.bSchedulingCountersAvailable = true;
			Stats.DeadlineMissQuanta = static_cast<int64>(Snapshot->deadlineMissQuanta);
			Stats.LateConsumedEvents = static_cast<int64>(Snapshot->lateConsumedEvents);
			Stats.NotificationDrops = static_cast<int64>(Snapshot->notificationDropCount);
		}
	}
	return Stats;
}
