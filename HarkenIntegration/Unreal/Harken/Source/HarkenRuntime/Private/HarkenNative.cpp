#include "HarkenNative.h"

#include "HAL/PlatformProcess.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"

namespace
{
FHarkenNative GNative;
bool bLoadAttempted = false;
FString GLoadError;

TArray<FString> LibraryNames()
{
#if PLATFORM_WINDOWS
	const TCHAR* Dev = TEXT("HarkenEngineDev.dll");
	const TCHAR* Release = TEXT("HarkenEngine.dll");
#elif PLATFORM_MAC
	const TCHAR* Dev = TEXT("libHarkenEngineDev.dylib");
	const TCHAR* Release = TEXT("libHarkenEngine.dylib");
#else
	const TCHAR* Dev = TEXT("libHarkenEngineDev.so");
	const TCHAR* Release = TEXT("libHarkenEngine.so");
#endif
#if UE_BUILD_SHIPPING
	return {Release};
#else
	return {Dev, Release};
#endif
}

TArray<FString> LibraryDirectories()
{
	const FString Platform = FPlatformProcess::GetBinariesSubdirectory();
	TArray<FString> Directories;
	// Packaged builds stage the native library alongside the executable via RuntimeDependencies.
	Directories.Add(FString(FPlatformProcess::BaseDir()));
	Directories.Add(FPaths::Combine(FPaths::ProjectDir(), TEXT("ThirdParty/Harken"), Platform));
	if (const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("Harken")))
	{
		Directories.Add(FPaths::Combine(Plugin->GetBaseDir(), TEXT("ThirdParty/Harken"), Platform));
	}
	return Directories;
}

template <typename FunctionType>
bool Resolve(void* Handle, const TCHAR* Name, FunctionType& OutFunction, bool bRequired, FString& OutError)
{
	OutFunction = reinterpret_cast<FunctionType>(FPlatformProcess::GetDllExport(Handle, Name));
	if (OutFunction == nullptr && bRequired)
	{
		OutError = FString::Printf(TEXT("Harken library has no entry %s"), Name);
		return false;
	}
	return true;
}
}

const FHarkenNative* FHarkenNative::Load(FString& OutError)
{
	if (bLoadAttempted)
	{
		OutError = GLoadError;
		return GNative.Handle != nullptr ? &GNative : nullptr;
	}
	bLoadAttempted = true;

	void* Handle = nullptr;
	FString Tried;
	for (const FString& Directory : LibraryDirectories())
	{
		for (const FString& Name : LibraryNames())
		{
			const FString Path = FPaths::ConvertRelativePathToFull(FPaths::Combine(Directory, Name));
			Tried += Path + TEXT("; ");
			if (FPaths::FileExists(Path))
			{
				Handle = FPlatformProcess::GetDllHandle(*Path);
			}
			if (Handle != nullptr)
			{
				break;
			}
		}
		if (Handle != nullptr)
		{
			break;
		}
	}
	if (Handle == nullptr)
	{
		GLoadError = FString::Printf(TEXT("Harken library not found. Tried: %s"), *Tried);
		OutError = GLoadError;
		return nullptr;
	}

	FHarkenNative Native;
	const bool bResolved =
		Resolve(Handle, TEXT("Vn_QueryAbiVersion"), Native.QueryAbiVersion, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_QueryPackFormatVersion"), Native.QueryPackFormatVersion, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_Init"), Native.Init, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_Term"), Native.Term, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_Update"), Native.Update, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_QueryHostOutputFormat"), Native.QueryHostOutputFormat, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_RenderHostOutput"), Native.RenderHostOutput, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_InspectCanonicalPackV1"), Native.InspectCanonicalPack, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_ActivateCanonicalPackSetV2"), Native.ActivateCanonicalPackSet, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_UnloadCanonicalPackSetV1"), Native.UnloadCanonicalPackSet, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_BeginStreamSource"), Native.BeginStreamSource, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_QueryStreamSource"), Native.QueryStreamSource, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_CancelStreamSource"), Native.CancelStreamSource, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_CommitStreamSource"), Native.CommitStreamSource, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_UnregisterStreamFile"), Native.UnregisterStreamFile, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_PostAction"), Native.PostAction, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_StopActionFiring"), Native.StopActionFiring, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_QueryActionFiring"), Native.QueryActionFiring, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_ReleaseActionFiring"), Native.ReleaseActionFiring, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SeekActionFiring"), Native.SeekActionFiring, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_QueryActionSeek"), Native.QueryActionSeek, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_ReleaseActionSeek"), Native.ReleaseActionSeek, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_StopAll"), Native.StopAll, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_CreateEmitter"), Native.CreateEmitter, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_DestroyEmitter"), Native.DestroyEmitter, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetEmitterPosition"), Native.SetEmitterPosition, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetEmitterOrientation"), Native.SetEmitterOrientation, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetEmitterDistanceScale"), Native.SetEmitterDistanceScale, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_StopEmitter"), Native.StopEmitter, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetEmitterValue"), Native.SetEmitterValue, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetValue"), Native.SetValue, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetValueByLabelId"), Native.SetValueByLabelId, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_QueryVariable"), Native.QueryVariable, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetListener"), Native.SetListener, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetListenerDistanceReference"), Native.SetListenerDistanceReference, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetBusVolume"), Native.SetBusVolume, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_SetBusMute"), Native.SetBusMute, true, GLoadError) &&
		Resolve(Handle, TEXT("Vn_CaptureSnapshot"), Native.CaptureSnapshot, false, GLoadError);

	VnAbiVersionInfo Version{};
	Version.structSize = sizeof(Version);
	if (bResolved && (Native.QueryAbiVersion(&Version) != VN_OK || Version.major != VN_ABI_VERSION_MAJOR))
	{
		GLoadError = FString::Printf(TEXT("Harken library ABI %u.%u does not match %u.x"),
			Version.major, Version.minor, static_cast<uint32>(VN_ABI_VERSION_MAJOR));
	}

	VnPackFormatVersionInfo PackFormat{};
	PackFormat.structSize = sizeof(PackFormat);
	if (bResolved && GLoadError.IsEmpty())
	{
		if (Native.QueryPackFormatVersion(&PackFormat) != VN_OK || PackFormat.newestReadable < PackFormat.oldestReadable)
		{
			GLoadError = TEXT("Harken library did not return a valid Pack format version range.");
		}
		else
		{
			Native.PackFormatOldest = PackFormat.oldestReadable;
			Native.PackFormatNewest = PackFormat.newestReadable;
		}
	}

	if (!GLoadError.IsEmpty())
	{
		FPlatformProcess::FreeDllHandle(Handle);
		OutError = GLoadError;
		return nullptr;
	}

	Native.Handle = Handle;
	GNative = Native;
	return &GNative;
}

FCriticalSection& HarkenCoreLock()
{
	static FCriticalSection Lock;
	return Lock;
}

std::atomic<int32>& HarkenInspectionsInProgress()
{
	static std::atomic<int32> Count{0};
	return Count;
}
