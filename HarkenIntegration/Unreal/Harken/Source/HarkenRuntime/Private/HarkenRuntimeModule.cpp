#include "HarkenLog.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY(LogHarken);

#if !UE_BUILD_SHIPPING
void ShutdownHarkenConsoleCommands();
#endif

class FHarkenRuntimeModule final : public IModuleInterface
{
public:
	virtual void ShutdownModule() override
	{
#if !UE_BUILD_SHIPPING
		ShutdownHarkenConsoleCommands();
#endif
	}
};

IMPLEMENT_MODULE(FHarkenRuntimeModule, HarkenRuntime)
