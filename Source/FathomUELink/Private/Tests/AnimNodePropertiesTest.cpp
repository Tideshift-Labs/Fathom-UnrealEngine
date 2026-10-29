#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AnimGraphNode_TwoBoneIK.h"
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

#endif // WITH_DEV_AUTOMATION_TESTS
