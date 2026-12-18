using UnrealBuildTool;

public class TickProfiler : ModuleRules
{
	public TickProfiler(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		CppStandard = CppStandardVersion.Cpp20;

		// FactoryGame transitive dependencies (the subset this mod's headers pull in).
		PublicDependencyModuleNames.AddRange(new string[] {
			"Core", "CoreUObject",
			"Engine",
			"DeveloperSettings",
			"PhysicsCore",
			"InputCore",
			"GeometryCollectionEngine",
			"AnimGraphRuntime",
			"AssetRegistry",
			"NavigationSystem",
			"AIModule",
			"GameplayTasks",
			"SlateCore", "Slate", "UMG",
			"RenderCore",
			"CinematicCamera",
			"Foliage",
			"EnhancedInput",
			"NetCore",
			"GameplayTags",
			"Json", "JsonUtilities"
		});

		// Header stubs
		PublicDependencyModuleNames.AddRange(new string[] {
			"DummyHeaders",
		});

		if (Target.Type == TargetRules.TargetType.Editor) {
			PublicDependencyModuleNames.AddRange(new string[] {"AnimGraph"});
		}
		PublicDependencyModuleNames.AddRange(new string[] {"FactoryGame", "SML"});

		PrivateDependencyModuleNames.AddRange(new string[] {
			"Projects", // IPluginManager, for the mod's own version
			"RHI", // the GPU frame time and adapter name (TPClient.cpp); DXGI is loaded at run time, not linked
			"AbstractInstance", // lightweight instance hooks (TPRenderDiag.cpp)
		});

		// Development aids: busy/stall test commands and the test stage driver. false for every public release.
		const bool DevCommands = false;
		PublicDefinitions.Add("TICKPROFILER_DEV_COMMANDS=" + (DevCommands ? "1" : "0"));
	}
}
