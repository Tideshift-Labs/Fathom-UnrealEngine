#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AnimGraphNode_TwoBoneIK.h"
#include "AnimStateNode.h"
#include "Audit/BlueprintGraphAuditor.h"
#include "EdGraph/EdGraph.h"
#include "UObject/Package.h"

// Anim graph nodes carry most settings on their inner FAnimNode_* struct, editable
// only in the Details panel. Builds a transient graph with an engine node, so no
// asset or skeleton is needed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAnimNodePropertiesTest, "Fathom.Audit.AnimNodeProperties",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace
{
	const FDefaultInputData* FindNodeProperty(const FNodeAuditData& Node, const TCHAR* Name)
	{
		return Node.NodeProperties.FindByPredicate([Name](const FDefaultInputData& P) { return P.Name == Name; });
	}
}

bool FFathomAnimNodePropertiesTest::RunTest(const FString& Parameters)
{
	UEdGraph* Graph = NewObject<UEdGraph>(GetTransientPackage(), NAME_None, RF_Transient);
	UAnimGraphNode_TwoBoneIK* AnimNode = NewObject<UAnimGraphNode_TwoBoneIK>(Graph, NAME_None, RF_Transient);
	Graph->Nodes.Add(AnimNode);

	// Untouched node: nothing differs from the struct defaults.
	{
		const FGraphAuditData Data = FBlueprintGraphAuditor::GatherGraphData(Graph);
		if (!TestEqual(TEXT("Node count"), Data.Nodes.Num(), 1))
		{
			return false;
		}
		TestEqual(TEXT("Default node has no Details-panel properties"), Data.Nodes[0].NodeProperties.Num(), 0);
	}

	// Details-panel only field.
	AnimNode->Node.bAllowStretching = true;
	// Field exposed as a pin: covered by pin defaults, must not be repeated.
	AnimNode->Node.StartStretchRatio = 2.0;
	FOptionalPinFromProperty StretchPin;
	StretchPin.PropertyName = TEXT("StartStretchRatio");
	StretchPin.bShowPin = true;
	AnimNode->ShowPinForProperties.Add(StretchPin);
	// Pose link internals: must never be listed.
	AnimNode->Node.ComponentPose.LinkID = 7;

	const FGraphAuditData Data = FBlueprintGraphAuditor::GatherGraphData(Graph);
	const FNodeAuditData& NodeData = Data.Nodes[0];

	const FDefaultInputData* Stretch = FindNodeProperty(NodeData, TEXT("bAllowStretching"));
	if (TestNotNull(TEXT("bAllowStretching is listed"), Stretch))
	{
		TestEqual(TEXT("bAllowStretching value"), Stretch->Value, FString(TEXT("True")));
	}
	TestNull(TEXT("Pinned StartStretchRatio is skipped"), FindNodeProperty(NodeData, TEXT("StartStretchRatio")));
	TestNull(TEXT("ComponentPose link is skipped"), FindNodeProperty(NodeData, TEXT("ComponentPose")));
	TestEqual(TEXT("Only the changed field is listed"), NodeData.NodeProperties.Num(), 1);

	const FString Markdown = FBlueprintGraphAuditor::SerializeGraphToMarkdown(Data, TEXT("Function"));
	TestTrue(TEXT("Markdown row contains bAllowStretching=True"), Markdown.Contains(TEXT("bAllowStretching=True")));

	return true;
}

// Pin bindings (property access), node functions, the node tag, and recursion
// into state machine graphs. A node placed in a real AnimBlueprint gets its
// Binding subobject from the blueprint; here it is injected by reflection.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAnimNodeBindingsTest, "Fathom.Audit.AnimNodeBindings",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAnimNodeBindingsTest::RunTest(const FString& Parameters)
{
	// Outer graph holds a state whose bound graph holds the anim node
	UEdGraph* StateMachineGraph = NewObject<UEdGraph>(GetTransientPackage(), NAME_None, RF_Transient);
	UAnimStateNode* State = NewObject<UAnimStateNode>(StateMachineGraph, NAME_None, RF_Transient);
	StateMachineGraph->Nodes.Add(State);
	State->BoundGraph = NewObject<UEdGraph>(State, TEXT("Idle"), RF_Transient);
	UAnimGraphNode_TwoBoneIK* AnimNode = NewObject<UAnimGraphNode_TwoBoneIK>(State->BoundGraph, NAME_None, RF_Transient);
	State->BoundGraph->Nodes.Add(AnimNode);

	UClass* BindingClass = FindObject<UClass>(nullptr, TEXT("/Script/AnimGraph.AnimGraphNodeBinding_Base"));
	FObjectProperty* BindingProp = FindFProperty<FObjectProperty>(UAnimGraphNode_Base::StaticClass(), TEXT("Binding"));
	FNameProperty* TagProp = FindFProperty<FNameProperty>(UAnimGraphNode_Base::StaticClass(), TEXT("Tag"));
	if (!TestNotNull(TEXT("Binding class"), BindingClass) || !TestNotNull(TEXT("Binding property"), BindingProp)
		|| !TestNotNull(TEXT("Tag property"), TagProp))
	{
		return false;
	}
	UObject* Binding = NewObject<UObject>(AnimNode, BindingClass, NAME_None, RF_Transient);
	BindingProp->SetObjectPropertyValue_InContainer(AnimNode, Binding);
	TagProp->SetPropertyValue_InContainer(AnimNode, FName(TEXT("IKTag")));

	FMapProperty* MapProp = FindFProperty<FMapProperty>(BindingClass, TEXT("PropertyBindings"));
	if (!TestNotNull(TEXT("PropertyBindings map"), MapProp))
	{
		return false;
	}
	TMap<FName, FAnimGraphNodePropertyBinding>& Bindings =
		*MapProp->ContainerPtrToValuePtr<TMap<FName, FAnimGraphNodePropertyBinding>>(Binding);

	FAnimGraphNodePropertyBinding Bound;
	Bound.PropertyName = TEXT("StartStretchRatio");
	Bound.PropertyPath = { TEXT("StretchSettings"), TEXT("Ratio") };
	Bound.Type = EAnimGraphNodePropertyBindingType::Property;
	Bound.bIsBound = true;
	Bound.bOnlyUpdateWhenActive = true;
	Bindings.Add(Bound.PropertyName, Bound);

	// Stale entry left behind after unbinding: must not be reported
	FAnimGraphNodePropertyBinding Unbound;
	Unbound.PropertyName = TEXT("MaxStretchScale");
	Unbound.PropertyPath = { TEXT("Unused") };
	Bindings.Add(Unbound.PropertyName, Unbound);

	AnimNode->UpdateFunction.SetSelfMember(TEXT("UpdateIK"));

	const FGraphAuditData Data = FBlueprintGraphAuditor::GatherGraphData(StateMachineGraph);
	if (!TestEqual(TEXT("State sub-graph count"), Data.SubGraphs.Num(), 1))
	{
		return false;
	}
	const FGraphAuditData& StateGraph = Data.SubGraphs[0];
	TestEqual(TEXT("Sub-graph kind"), StateGraph.Kind, FString(TEXT("State")));
	TestEqual(TEXT("Sub-graph name"), StateGraph.Name, FString(TEXT("Idle")));
	TestEqual(TEXT("State node type"), Data.Nodes[0].Type, FString(TEXT("State")));
	if (!TestEqual(TEXT("Anim node count in state"), StateGraph.Nodes.Num(), 1))
	{
		return false;
	}

	const FNodeAuditData& NodeData = StateGraph.Nodes[0];
	if (TestEqual(TEXT("Only bound entries are listed"), NodeData.PinBindings.Num(), 1))
	{
		TestEqual(TEXT("Binding pin"), NodeData.PinBindings[0].Name, FString(TEXT("StartStretchRatio")));
		TestEqual(TEXT("Binding source"), NodeData.PinBindings[0].Value,
			FString(TEXT("StretchSettings.Ratio (only when active)")));
	}

	const FString Markdown = FBlueprintGraphAuditor::SerializeGraphToMarkdown(Data, TEXT("EventGraph"));
	TestTrue(TEXT("State heading"), Markdown.Contains(TEXT("### State: Idle")));
	TestTrue(TEXT("Binding notation"),
		Markdown.Contains(TEXT("StartStretchRatio <- bind StretchSettings.Ratio (only when active)")));
	TestTrue(TEXT("Node function"), Markdown.Contains(TEXT("OnUpdate=UpdateIK")));
	TestTrue(TEXT("Node tag"), Markdown.Contains(TEXT("Tag=IKTag")));
	TestTrue(TEXT("Anim summary line"), Markdown.Contains(
		TEXT("Anim nodes: 1 (fast path 1, Blueprint-updated 0), bound pins: 1, wired pins: 0, node functions: 1")));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
