#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "FathomControlRig.h"

#if FATHOM_HAS_CONTROLRIG_BLUEPRINT

#include "Audit/ControlRigAuditor.h"
#include "ControlRig.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/ScopeExit.h"
#include "RigVMBlueprintGeneratedClass.h"
#include "RigVMFunctions/Execution/RigVMFunction_Sequence.h"
#include "RigVMFunctions/Math/RigVMFunction_MathDouble.h"
#include "RigVMModel/RigVMController.h"
#include "RigVMModel/RigVMGraph.h"
#include "RigVMModel/RigVMFunctionLibrary.h"
#include "Rigs/RigHierarchyController.h"
#include "Units/Execution/RigUnit_BeginExecution.h"
#include "Units/Hierarchy/RigUnit_SetControlTransform.h"
#include "Units/Hierarchy/RigUnit_SetTransform.h"
#include "UObject/Package.h"

// Pin literals, hierarchy, function call sites and execution reachability in
// the Control Rig audit. Builds a transient Control Rig Blueprint.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomControlRigAuditTest, "Fathom.Audit.ControlRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace
{
	/** The node table row for a node name, or empty. */
	FString FindRow(const FString& Markdown, const FString& NodeName)
	{
		TArray<FString> Lines;
		Markdown.ParseIntoArrayLines(Lines);
		const FString Needle = FString::Printf(TEXT(" | %s | "), *NodeName);
		const FString* Row = Lines.FindByPredicate([&Needle](const FString& Line) { return Line.StartsWith(TEXT("| ")) && Line.Contains(Needle); });
		return Row ? *Row : FString();
	}

	/** Path of a node's execute pin; it is ExecuteContext or ExecutePin depending on the engine version. */
	FString ExecPin(URigVMController* Controller, const TCHAR* NodeName)
	{
		const URigVMNode* Node = Controller->GetGraph()->FindNodeByName(NodeName);
		const URigVMPin* const* Pin = Node ? Node->GetPins().FindByPredicate([](const URigVMPin* P) { return P->IsExecuteContext(); }) : nullptr;
		return FString::Printf(TEXT("%s.%s"), NodeName, Pin ? *(*Pin)->GetName() : TEXT("ExecuteContext"));
	}
}

bool FFathomControlRigAuditTest::RunTest(const FString& Parameters)
{
	UControlRigBlueprint* CRBP = Cast<UControlRigBlueprint>(FKismetEditorUtilities::CreateBlueprint(UControlRig::StaticClass(), GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UControlRigBlueprint::StaticClass(), TEXT("CR_FathomAuditTest")),
		BPTYPE_Normal, UControlRigBlueprint::StaticClass(), URigVMBlueprintGeneratedClass::StaticClass()));
	if (!TestNotNull(TEXT("Control Rig Blueprint"), CRBP) || !TestNotNull(TEXT("Root graph"), CRBP->GetDefaultModel()))
	{
		return false;
	}
	ON_SCOPE_EXIT
	{
		CRBP->ClearFlags(RF_Standalone | RF_Public);
		CRBP->MarkAsGarbage();
	};

	// --- Hierarchy ---
	URigHierarchyController* Hierarchy = CRBP->GetHierarchyController();
	const FRigElementKey Root = Hierarchy->AddBone(TEXT("root"), FRigElementKey(), FTransform::Identity, true, ERigBoneType::User, false);
	Hierarchy->AddNull(TEXT("offset"), Root, FTransform::Identity, true, false);
	FRigControlSettings Settings;
	Settings.ControlType = ERigControlType::Float;
	Settings.AnimationType = ERigControlAnimationType::AnimationControl;
	Settings.LimitEnabled = { FRigControlLimitEnabled(true, true) };
	Settings.MinimumValue = FRigControlValue::Make<float>(0.f);
	Settings.MaximumValue = FRigControlValue::Make<float>(1.f);
	Hierarchy->AddControl(TEXT("CurlAll"), Root, Settings, FRigControlValue::Make<float>(0.25f), FTransform::Identity, FTransform::Identity, false);
	// Rotators are stored as Euler angles (Roll, Pitch, Yaw); only the roll minimum is enabled
	FRigControlSettings RotatorSettings;
	RotatorSettings.ControlType = ERigControlType::Rotator;
	RotatorSettings.AnimationType = ERigControlAnimationType::AnimationControl;
	RotatorSettings.LimitEnabled = { FRigControlLimitEnabled(true, false), FRigControlLimitEnabled(false, false), FRigControlLimitEnabled(false, false) };
	RotatorSettings.MinimumValue = FRigControlValue::Make<FVector3f>(FVector3f(FRotator(0.0, 0.0, -5.0).Euler()));
	RotatorSettings.MaximumValue = FRigControlValue::Make<FVector3f>(FVector3f::ZeroVector);
	const FRigControlValue TwistValue = FRigControlValue::Make<FVector3f>(FVector3f(FRotator(10.0, 20.0, 30.0).Euler()));
	const FRigElementKey Twist = Hierarchy->AddControl(TEXT("Twist"), Root, RotatorSettings, TwistValue, FTransform::Identity, FTransform::Identity, false);
	// 5.5 reads a rotator's initial value from its preferred Euler angles, which
	// AddControl leaves at zero here; the editor keeps them in sync
	Hierarchy->GetHierarchy()->SetControlValue(Twist, TwistValue, ERigControlValueType::Initial);
	Hierarchy->GetHierarchy()->SetControlPreferredRotator(Twist, FRotator(10.0, 20.0, 30.0), /*bInitial=*/true);
	// Float noise on a value authored as zero
	FRigControlSettings RestSettings = Settings;
	RestSettings.LimitEnabled = { FRigControlLimitEnabled(false, false) };
	Hierarchy->AddControl(TEXT("Rest"), Root, RestSettings, FRigControlValue::Make<float>(-3.5e-15f), FTransform::Identity, FTransform::Identity, false);

	// Used by no node
	CRBP->AddMemberVariable(TEXT("Reach"), TEXT("double"), /*bIsPublic=*/true, /*bIsReadOnly=*/false, TEXT("0.5"));

	// --- Graph ---
	URigVMController* Graph = CRBP->GetOrCreateController(CRBP->GetDefaultModel());
	Graph->AddUnitNode(FRigUnit_BeginExecution::StaticStruct(), TEXT("Execute"), FVector2D::ZeroVector, TEXT("Begin"), false);
	Graph->AddUnitNode(FRigUnit_SetControlFloat::StaticStruct(), TEXT("Execute"), FVector2D::ZeroVector, TEXT("SetCurl"), false);
	Graph->SetPinDefaultValue(TEXT("SetCurl.Control"), TEXT("CurlAll"), true, false);
	Graph->AddLink(ExecPin(Graph, TEXT("Begin")), ExecPin(Graph, TEXT("SetCurl")), false);
	// Feeds SetCurl's value, so it is used though it is not on the execution chain
	Graph->AddUnitNode(FRigVMFunction_MathDoubleRemap::StaticStruct(), TEXT("Execute"), FVector2D::ZeroVector, TEXT("Remap"), false);
	Graph->SetPinDefaultValue(TEXT("Remap.SourceMaximum"), TEXT("2.0"), true, false);
	Graph->SetPinDefaultValue(TEXT("Remap.bClamp"), TEXT("True"), true, false);
	Graph->AddLink(TEXT("Remap.Result"), TEXT("SetCurl.FloatValue"), false);
	Graph->AddUnitNode(FRigUnit_SetTransform::StaticStruct(), TEXT("Execute"), FVector2D::ZeroVector, TEXT("SetRoot"), false);
	Graph->SetPinDefaultValue(TEXT("SetRoot.Item"), TEXT("(Type=Bone,Name=\"root\")"), true, false);
	Graph->AddLink(ExecPin(Graph, TEXT("SetCurl")), ExecPin(Graph, TEXT("SetRoot")), false);
	// Not linked to any event
	Graph->AddUnitNode(FRigUnit_SetControlFloat::StaticStruct(), TEXT("Execute"), FVector2D::ZeroVector, TEXT("Orphan"), false);
	// A third output turns the Sequence into an aggregate node
	Graph->AddUnitNode(FRigVMFunction_Sequence::StaticStruct(), TEXT("Execute"), FVector2D::ZeroVector, TEXT("Fanout"), false);
	Graph->AddAggregatePin(TEXT("Fanout"), FString(), FString(), false);

	URigVMController* Library = CRBP->GetOrCreateController(CRBP->GetLocalFunctionLibrary());
	URigVMLibraryNode* Function = Library->AddFunctionToLibrary(TEXT("Curl"), true, FVector2D::ZeroVector, false);
	if (!TestNotNull(TEXT("Function"), Function))
	{
		return false;
	}
	Graph->AddFunctionReferenceNode(Function, FVector2D::ZeroVector, TEXT("CallCurl"), false);
	Graph->AddLink(ExecPin(Graph, TEXT("SetRoot")), ExecPin(Graph, TEXT("CallCurl")), false);

	FKismetEditorUtilities::CompileBlueprint(CRBP);

	FControlRigAuditData Data = FControlRigAuditor::GatherData(CRBP);
	// No source file for a transient asset
	Data.SourceFilePath.Empty();
	const FString Markdown = FControlRigAuditor::SerializeToMarkdown(Data);

	// Hierarchy
	TestTrue(TEXT("Control row"), Markdown.Contains(TEXT("| CurlAll | Bone 'root' | Float | AnimationControl | Yes | 0.25 | 0.0 | 1.0 |")));
	TestTrue(TEXT("Rotator control row"), Markdown.Contains(TEXT("| Twist | Bone 'root' | Rotator | AnimationControl | Yes | (10.0, 20.0, 30.0) | (Roll=-5.0) |  |")));
	TestTrue(TEXT("Float noise snapped"), Markdown.Contains(TEXT("| Rest | Bone 'root' | Float | AnimationControl | Yes | 0.0 |  |  |")));
	TestTrue(TEXT("Null row"), Markdown.Contains(TEXT("| offset | Bone 'root' |")));
	TestTrue(TEXT("Bone row"), Markdown.Contains(TEXT("| root | (root) |")));

	// Variables
	TestTrue(TEXT("Variable row"), Markdown.Contains(TEXT("| Reach | double | Yes | 0.5 |")));

	// Pin literals
	const FString SetCurl = FindRow(Markdown, TEXT("SetCurl"));
	TestFalse(TEXT("SetCurl row"), SetCurl.IsEmpty());
	TestTrue(TEXT("Control literal"), SetCurl.Contains(TEXT("Control=CurlAll")));
	TestTrue(TEXT("Weight literal"), SetCurl.Contains(TEXT("Weight=1.0")));
	TestFalse(TEXT("Wired value not listed"), SetCurl.Contains(TEXT("FloatValue=")));
	TestTrue(TEXT("Runs on"), SetCurl.Contains(TEXT("runs on Forwards Solve")));
	const FString Remap = FindRow(Markdown, TEXT("Remap"));
	TestFalse(TEXT("Remap row"), Remap.IsEmpty());
	TestTrue(TEXT("Remap range"), Remap.Contains(TEXT("SourceMinimum=0.0")) && Remap.Contains(TEXT("SourceMaximum=2.0")));
	TestTrue(TEXT("Remap clamp"), Remap.Contains(TEXT("bClamp=True")));
	TestFalse(TEXT("Data-fed node reachable"), Remap.Contains(TEXT("unreachable")));
	const FString SetRoot = FindRow(Markdown, TEXT("SetRoot"));
	TestTrue(TEXT("Element key literal"), SetRoot.Contains(TEXT("Item=Bone 'root'")));
	TestTrue(TEXT("Enum literal"), SetRoot.Contains(TEXT("Space=Global Space")));
	TestTrue(TEXT("Unlinked node unreachable"), FindRow(Markdown, TEXT("Orphan")).Contains(TEXT("unreachable")));
	const FString Fanout = FindRow(Markdown, TEXT("Fanout"));
	TestTrue(TEXT("Aggregate node listed as its unit"), Fanout.Contains(TEXT(" | Unit | Fanout | /Script/RigVM.RigVMFunction_Sequence,")));

	// Functions
	TestTrue(TEXT("Function heading"), Markdown.Contains(TEXT("## Function: Curl\n")));
	// New functions are private until made public
	TestTrue(TEXT("Function access"), Markdown.Contains(TEXT("Access: Private\n")));
	TestTrue(TEXT("Call sites"), Markdown.Contains(TEXT("Call sites (1): RigVMModel: CallCurl\n")));
	TestTrue(TEXT("Function reference target"), FindRow(Markdown, TEXT("CallCurl")).Contains(TEXT("calls Curl (local)")));
	// The root graph only: the function library is not a graph section of its own
	int32 GraphSections = 0;
	for (int32 At = Markdown.Find(TEXT("\n## Graph: ")); At != INDEX_NONE; At = Markdown.Find(TEXT("\n## Graph: "), ESearchCase::CaseSensitive, ESearchDir::FromStart, At + 1))
	{
		++GraphSections;
	}
	TestEqual(TEXT("Graph sections"), GraphSections, 1);

	if (HasAnyErrors())
	{
		AddInfo(Markdown);
	}
	return true;
}

#endif // FATHOM_HAS_CONTROLRIG_BLUEPRINT

#endif // WITH_DEV_AUTOMATION_TESTS
