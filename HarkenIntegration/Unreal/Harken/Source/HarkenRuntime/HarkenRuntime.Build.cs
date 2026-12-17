using System.Collections.Generic;
using System.IO;
using UnrealBuildTool;

public class HarkenRuntime : ModuleRules
{
	public HarkenRuntime(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject", "Engine" });
		PrivateDependencyModuleNames.AddRange(new[] { "AudioMixer", "AudioMixerCore", "AudioExtensions", "Json", "Projects" });
		if (Target.bBuildEditor)
		{
			PrivateDependencyModuleNames.Add("TargetPlatform");
		}

		ConfigureNativeHeaders();
		StageNativeLibraries(Target);
	}

	private void ConfigureNativeHeaders()
	{
		string BundledIncludeDir = Path.Combine(PluginDirectory, "ThirdParty", "Harken", "Include");
		if (File.Exists(Path.Combine(BundledIncludeDir, "harken", "Harken.h"))
			&& File.Exists(Path.Combine(BundledIncludeDir, "harken", "HarkenDevelopment.h")))
		{
			PrivateIncludePaths.Add(BundledIncludeDir);
			return;
		}

		string EngineSource = Path.GetFullPath(Path.Combine(ModuleDirectory, "../../../../../HarkenEngine/Source"));
		string CoreIncludeDir = Path.Combine(EngineSource, "Core/api/include");
		string DevIncludeDir = Path.Combine(EngineSource, "Development/include");
		if (File.Exists(Path.Combine(CoreIncludeDir, "harken", "Harken.h"))
			&& File.Exists(Path.Combine(DevIncludeDir, "harken", "HarkenDevelopment.h")))
		{
			PrivateIncludePaths.Add(CoreIncludeDir);
			PrivateIncludePaths.Add(DevIncludeDir);
			return;
		}

		throw new BuildException(
			$"Harken C ABI headers not found. Checked '{BundledIncludeDir}' and '{EngineSource}'. "
			+ "Place harken/Harken.h and harken/HarkenDevelopment.h under ThirdParty/Harken/Include/.");
	}

	private void StageNativeLibraries(ReadOnlyTargetRules Target)
	{
		string PlatformSubdir = null;
		string DevLib = null;
		string ReleaseLib = null;

		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			PlatformSubdir = "Win64";
			DevLib = "HarkenEngineDev.dll";
			ReleaseLib = "HarkenEngine.dll";
		}
		else if (Target.Platform == UnrealTargetPlatform.Mac)
		{
			PlatformSubdir = "Mac";
			DevLib = "libHarkenEngineDev.dylib";
			ReleaseLib = "libHarkenEngine.dylib";
		}
		else if (Target.Platform == UnrealTargetPlatform.Linux)
		{
			PlatformSubdir = "Linux";
			DevLib = "libHarkenEngineDev.so";
			ReleaseLib = "libHarkenEngine.so";
		}

		if (string.IsNullOrEmpty(PlatformSubdir))
		{
			return;
		}

		List<string> SearchDirs = new List<string>();
		if (Target.ProjectFile != null)
		{
			SearchDirs.Add(Path.Combine(Target.ProjectFile.Directory.FullName, "ThirdParty", "Harken", PlatformSubdir));
		}
		SearchDirs.Add(Path.Combine(PluginDirectory, "ThirdParty", "Harken", PlatformSubdir));

		List<string> Candidates = new List<string>();
		if (Target.Configuration == UnrealTargetConfiguration.Shipping)
		{
			Candidates.Add(ReleaseLib);
		}
		else
		{
			Candidates.Add(DevLib);
			Candidates.Add(ReleaseLib);
		}

		foreach (string LibName in Candidates)
		{
			foreach (string Dir in SearchDirs)
			{
				string SourcePath = Path.Combine(Dir, LibName);
				if (File.Exists(SourcePath))
				{
					RuntimeDependencies.Add(Path.Combine("$(BinaryOutputDir)", LibName), SourcePath, StagedFileType.NonUFS);
					break;
				}
			}
		}
	}
}
