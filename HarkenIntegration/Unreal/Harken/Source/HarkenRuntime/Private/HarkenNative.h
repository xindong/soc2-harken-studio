#pragma once

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"

THIRD_PARTY_INCLUDES_START
#include <harken/Harken.h>
#include <harken/HarkenDevelopment.h>
THIRD_PARTY_INCLUDES_END

// The Core API is externally synchronized: every call except RenderHostOutput holds this lock. It is
// process-wide because a background content load can outlive the session that started it.
FCriticalSection& HarkenCoreLock();

struct FHarkenNative
{
	VnResult (*QueryAbiVersion)(VnAbiVersionInfo*) = nullptr;
	VnResult (*Init)(const VnConfig*) = nullptr;
	VnResult (*Term)() = nullptr;
	VnResult (*Update)() = nullptr;
	VnResult (*QueryHostOutputFormat)(VnHostOutputFormatV1*) = nullptr;
	VnResult (*RenderHostOutput)(float*, uint32_t, uint32_t) = nullptr;
	VnResult (*InspectCanonicalPack)(const VnPackInspectDescV1*, VnPackInspectReportV1*) = nullptr;
	VnResult (*ActivateCanonicalPackSet)(const VnCanonicalPackSetActivationDescV2*, VnCanonicalPackSetActivationReportV1*) = nullptr;
	VnResult (*PostAction)(const VnPostActionDesc*, VnActionFiringHandle*) = nullptr;
	VnResult (*SetValue)(VnVariableId, float) = nullptr;
	VnResult (*SetValueByLabelId)(VnVariableId, VnObjectId, VnEmitterHandle) = nullptr;
	VnResult (*CaptureSnapshot)(VnSnapshot*) = nullptr;

	static const FHarkenNative* Load(FString& OutError);

private:
	void* Handle = nullptr;
};
