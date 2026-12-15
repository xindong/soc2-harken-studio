#include "HarkenPieHotReloadWatcher.h"

#include "Modules/ModuleManager.h"

class FHarkenEditorModule final : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		PieHotReloadWatcher = MakeUnique<FHarkenPieHotReloadWatcher>();
		PieHotReloadWatcher->Startup();
	}

	virtual void ShutdownModule() override
	{
		if (PieHotReloadWatcher.IsValid())
		{
			PieHotReloadWatcher->Shutdown();
			PieHotReloadWatcher.Reset();
		}
	}

private:
	TUniquePtr<FHarkenPieHotReloadWatcher> PieHotReloadWatcher;
};

IMPLEMENT_MODULE(FHarkenEditorModule, HarkenEditor)
