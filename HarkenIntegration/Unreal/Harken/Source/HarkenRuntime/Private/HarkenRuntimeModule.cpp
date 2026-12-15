#include "HarkenLog.h"
#include "Modules/ModuleManager.h"

#if WITH_EDITOR
#include "HarkenFileSource.h"
#endif

DEFINE_LOG_CATEGORY(LogHarken);

#if !UE_BUILD_SHIPPING
void ShutdownHarkenConsoleCommands();
#endif

class FHarkenRuntimeModule final : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
#if WITH_EDITOR
		FHarkenUfsByteSource::CleanupStaleShadowFiles(false);
#endif
	}

	virtual void ShutdownModule() override
	{
#if !UE_BUILD_SHIPPING
		ShutdownHarkenConsoleCommands();
#endif
#if WITH_EDITOR
		FHarkenUfsByteSource::CleanupStaleShadowFiles(true);
#endif
	}
};

IMPLEMENT_MODULE(FHarkenRuntimeModule, HarkenRuntime)
