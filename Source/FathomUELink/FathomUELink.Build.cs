using UnrealBuildTool;

public class FathomUELink : ModuleRules
{
	public FathomUELink(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"EditorSubsystem",
			"HTTPServer",
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"AIModule",
			"AssetRegistry",
			"BlueprintGraph",
			"ControlRig",
			"ControlRigDeveloper",
			"Json",
			"Projects",
			"RigVMDeveloper",
			"UMG",
			"UMGEditor",
			"UnrealEd",
		});

		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			PrivateDependencyModuleNames.Add("LiveCoding");
		}
	}
}
