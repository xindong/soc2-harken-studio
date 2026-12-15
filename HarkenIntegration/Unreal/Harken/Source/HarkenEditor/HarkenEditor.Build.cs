using UnrealBuildTool;

public class HarkenEditor : ModuleRules
{
	public HarkenEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject", "Engine", "HarkenRuntime" });
		PrivateDependencyModuleNames.AddRange(new[] { "AssetRegistry", "DirectoryWatcher", "Json", "UnrealEd" });
	}
}
