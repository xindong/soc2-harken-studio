using System.IO;
using UnrealBuildTool;

public class HarkenRuntime : ModuleRules
{
	public HarkenRuntime(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject", "Engine" });
		PrivateDependencyModuleNames.AddRange(new[] { "AudioMixer", "AudioExtensions", "Json", "Projects" });

		string EngineSource = Path.GetFullPath(Path.Combine(ModuleDirectory, "../../../../../HarkenEngine/Source"));
		PrivateIncludePaths.Add(Path.Combine(EngineSource, "Core/api/include"));
		PrivateIncludePaths.Add(Path.Combine(EngineSource, "Development/include"));
	}
}
