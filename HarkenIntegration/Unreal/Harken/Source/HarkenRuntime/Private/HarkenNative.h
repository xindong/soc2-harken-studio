#pragma once

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"

THIRD_PARTY_INCLUDES_START
#include <harken/Harken.h>
#include <harken/HarkenDevelopment.h>
THIRD_PARTY_INCLUDES_END

#include <atomic>

// The Core API is externally synchronized: every call except RenderHostOutput holds this lock. It is
// process-wide because a background content load can outlive the session that started it.
FCriticalSection& HarkenCoreLock();

// Non-zero while a content inspection holds or is about to take the Core lock, which can take hundreds
// of milliseconds for a large pack. Diagnostics on the game thread then do not wait for the lock.
std::atomic<int32>& HarkenInspectionsInProgress();

struct FHarkenNative
{
	VnResult (*QueryAbiVersion)(VnAbiVersionInfo*) = nullptr;
	VnResult (*QueryPackFormatVersion)(VnPackFormatVersionInfo*) = nullptr;
	VnResult (*Init)(const VnConfig*) = nullptr;
	VnResult (*Term)() = nullptr;
	VnResult (*Update)() = nullptr;
	VnResult (*QueryHostOutputFormat)(VnHostOutputFormatV1*) = nullptr;
	VnResult (*RenderHostOutput)(float*, uint32_t, uint32_t) = nullptr;
	VnResult (*InspectCanonicalPack)(const VnPackInspectDescV1*, VnPackInspectReportV1*) = nullptr;
	VnResult (*ActivateCanonicalPackSet)(const VnCanonicalPackSetActivationDescV2*, VnCanonicalPackSetActivationReportV1*) = nullptr;
	VnResult (*UnloadCanonicalPackSet)(const VnCanonicalPackSetUnloadDescV1*) = nullptr;
	VnResult (*BeginStreamSource)(VnSoundId, uint32_t, const VnByteSourceDescV1*, VnStreamSourceRequest*) = nullptr;
	VnResult (*QueryStreamSource)(VnStreamSourceRequest, VnStreamSourceInfoV1*) = nullptr;
	VnResult (*CancelStreamSource)(VnStreamSourceRequest) = nullptr;
	VnResult (*CommitStreamSource)(VnStreamSourceRequest) = nullptr;
	VnResult (*UnregisterStreamFile)(VnSoundId) = nullptr;
	VnResult (*PostAction)(const VnPostActionDesc*, VnActionFiringHandle*) = nullptr;
	VnResult (*StopActionFiring)(VnActionFiringHandle, uint32_t) = nullptr;
	VnResult (*QueryActionFiring)(VnActionFiringHandle, VnActionFiringInfo*) = nullptr;
	VnResult (*ReleaseActionFiring)(VnActionFiringHandle) = nullptr;
	VnResult (*SeekActionFiring)(const VnActionSeekDescV1*, VnActionSeekTicket*) = nullptr;
	VnResult (*QueryActionSeek)(VnActionSeekTicket, VnActionSeekInfoV1*) = nullptr;
	VnResult (*ReleaseActionSeek)(VnActionSeekTicket) = nullptr;
	VnResult (*StopAll)(uint32_t) = nullptr;
	VnResult (*CreateEmitter)(VnEmitterHandle*) = nullptr;
	VnResult (*DestroyEmitter)(VnEmitterHandle) = nullptr;
	VnResult (*SetEmitterPosition)(VnEmitterHandle, VnVec3) = nullptr;
	VnResult (*SetEmitterOrientation)(VnEmitterHandle, VnVec3) = nullptr;
	VnResult (*SetEmitterDistanceScale)(VnEmitterHandle, float) = nullptr;
	VnResult (*StopEmitter)(VnEmitterHandle, uint32_t) = nullptr;
	VnResult (*SetEmitterValue)(VnEmitterHandle, VnVariableId, float) = nullptr;
	VnResult (*SetValue)(VnVariableId, float) = nullptr;
	VnResult (*SetValueByLabelId)(VnVariableId, VnObjectId, VnEmitterHandle) = nullptr;
	VnResult (*QueryVariable)(const VnVariableQueryDescV1*, VnVariableQueryResultV1*) = nullptr;
	VnResult (*SetListener)(VnVec3, VnVec3, VnVec3) = nullptr;
	VnResult (*SetListenerDistanceReference)(VnEmitterHandle) = nullptr;
	VnResult (*SetBusVolume)(VnBusId, float, uint32_t) = nullptr;
	VnResult (*SetBusMute)(VnBusId, uint32_t, uint32_t) = nullptr;
	VnResult (*CaptureSnapshot)(VnSnapshot*) = nullptr;

	uint32 PackFormatOldest = 0;
	uint32 PackFormatNewest = 0;

	static const FHarkenNative* Load(FString& OutError);

private:
	void* Handle = nullptr;
};
