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
			// BlueprintAuditSubsystem.h holds an FProgressNotificationHandle by value.
			"Slate",
			"SlateCore",
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"AIModule",
			"AnimGraph",
			"AssetRegistry",
			"BlueprintGraph",
			"ControlRig",
			"ControlRigDeveloper",
			"Json",
			"Projects",
			"RigVM",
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
