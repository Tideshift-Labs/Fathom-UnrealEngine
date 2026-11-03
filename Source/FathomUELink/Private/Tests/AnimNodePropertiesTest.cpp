#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AnimGraphNode_StateMachine.h"
#include "AnimGraphNode_TransitionResult.h"
#include "AnimGraphNode_TwoBoneIK.h"
#include "AnimStateAliasNode.h"
#include "AnimStateConduitNode.h"
#include "AnimStateEntryNode.h"
#include "AnimStateNode.h"
#include "AnimStateTransitionNode.h"
#include "AnimationStateMachineGraph.h"
#include "AnimationTransitionGraph.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimNodeFunctionRef.h"
#include "Audit/BlueprintGraphAuditor.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_AnimGetter.h"
#include "K2Node_CallFunction.h"
#include "K2Node_GetArrayItem.h"
#include "K2Node_VariableGet.h"
#include "Kismet/KismetMathLibrary.h"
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

	// Non-editable UPROPERTYs are emitted too; deprecated fields and the node
	// function mirrors are not.
	{
		UEdGraph* MachineGraph = NewObject<UEdGraph>(GetTransientPackage(), NAME_None, RF_Transient);
		UAnimGraphNode_StateMachine* Machine = NewObject<UAnimGraphNode_StateMachine>(MachineGraph, NAME_None, RF_Transient);
		MachineGraph->Nodes.Add(Machine);
		// UPROPERTY(), not EditAnywhere. Compiler-written, but it stands in for any
		// plain UPROPERTY: the gather has no per-field knowledge of bookkeeping
		Machine->Node.StateMachineIndexInClass = 3;
		// Machine Details-panel settings
		Machine->Node.MaxTransitionsPerFrame = 5;
		Machine->Node.bReinitializeOnBecomingRelevant = false;

		const FStructProperty* NodeProp = Machine->GetFNodeProperty();
		const FStructProperty* UpdateFnProp = CastField<FStructProperty>(NodeProp->Struct->FindPropertyByName(TEXT("UpdateFunction")));
		if (TestNotNull(TEXT("FAnimNode_Base::UpdateFunction"), UpdateFnProp))
		{
			UpdateFnProp->ContainerPtrToValuePtr<FAnimNodeFunctionRef>(&Machine->Node)->SetFromFunctionName(TEXT("UpdateMachine"));
		}

		const FGraphAuditData MachineData = FBlueprintGraphAuditor::GatherGraphData(MachineGraph);
		const FNodeAuditData& MachineNode = MachineData.Nodes[0];
		const FDefaultInputData* Index = FindNodeProperty(MachineNode, TEXT("StateMachineIndexInClass"));
		if (TestNotNull(TEXT("Non-editable StateMachineIndexInClass is listed"), Index))
		{
			TestEqual(TEXT("StateMachineIndexInClass value"), Index->Value, FString(TEXT("3")));
		}
		TestNull(TEXT("UpdateFunction mirror is skipped"), FindNodeProperty(MachineNode, TEXT("UpdateFunction")));
		const FDefaultInputData* MaxTransitions = FindNodeProperty(MachineNode, TEXT("MaxTransitionsPerFrame"));
		if (TestNotNull(TEXT("MaxTransitionsPerFrame listed"), MaxTransitions))
		{
			TestEqual(TEXT("MaxTransitionsPerFrame value"), MaxTransitions->Value, FString(TEXT("5")));
		}
		const FDefaultInputData* Reinit = FindNodeProperty(MachineNode, TEXT("bReinitializeOnBecomingRelevant"));
		if (TestNotNull(TEXT("bReinitializeOnBecomingRelevant listed"), Reinit))
		{
			TestEqual(TEXT("bReinitializeOnBecomingRelevant value"), Reinit->Value, FString(TEXT("False")));
		}
		// Machine settings are listed even at their defaults
		const FDefaultInputData* SkipFirst = FindNodeProperty(MachineNode, TEXT("bSkipFirstUpdateTransition"));
		if (TestNotNull(TEXT("Default bSkipFirstUpdateTransition listed"), SkipFirst))
		{
			TestEqual(TEXT("bSkipFirstUpdateTransition value"), SkipFirst->Value, FString(TEXT("True")));
		}
	}

	AnimNode->Node.bNoTwist_DEPRECATED = true;
	const FGraphAuditData DeprecatedData = FBlueprintGraphAuditor::GatherGraphData(Graph);
	TestNull(TEXT("_DEPRECATED field is skipped"), FindNodeProperty(DeprecatedData.Nodes[0], TEXT("bNoTwist_DEPRECATED")));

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

// State machine Details-panel data: transition and state settings, the never-fires
// warning, start-state order, aliases, anim getter targets, and fast-path blockers.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAnimStateMachineTest, "Fathom.Audit.AnimStateMachine",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace
{
	const FGraphAuditData* FindSubGraph(const FGraphAuditData& Data, const TCHAR* Name)
	{
		return Data.SubGraphs.FindByPredicate([Name](const FGraphAuditData& G) { return G.Name == Name; });
	}

	FString JoinLines(const FGraphAuditData& Data)
	{
		return FString::Join(Data.HeaderLines, TEXT("\n"));
	}
}

bool FFathomAnimStateMachineTest::RunTest(const FString& Parameters)
{
	UEdGraph* AnimGraph = NewObject<UEdGraph>(GetTransientPackage(), TEXT("AnimGraph"), RF_Transient);
	UAnimGraphNode_StateMachine* Machine = NewObject<UAnimGraphNode_StateMachine>(AnimGraph, NAME_None, RF_Transient);
	AnimGraph->Nodes.Add(Machine);
	UAnimationStateMachineGraph* MachineGraph = NewObject<UAnimationStateMachineGraph>(Machine, TEXT("Locomotion"), RF_Transient);
	Machine->EditorStateMachineGraph = MachineGraph;

	const auto AddNode = [MachineGraph](auto* InNode)
	{
		MachineGraph->Nodes.Add(InNode);
		InNode->AllocateDefaultPins();
		return InNode;
	};

	UAnimStateEntryNode* Entry = AddNode(NewObject<UAnimStateEntryNode>(MachineGraph, NAME_None, RF_Transient));
	MachineGraph->EntryNode = Entry;

	UAnimStateConduitNode* Conduit = AddNode(NewObject<UAnimStateConduitNode>(MachineGraph, NAME_None, RF_Transient));
	Conduit->BoundGraph = NewObject<UAnimationTransitionGraph>(Conduit, TEXT("StartConduit"), RF_Transient);
	Entry->Pins[0]->MakeLinkTo(Conduit->GetInputPin());

	UAnimStateNode* Walk = AddNode(NewObject<UAnimStateNode>(MachineGraph, NAME_None, RF_Transient));
	Walk->BoundGraph = NewObject<UEdGraph>(Walk, TEXT("Walk"), RF_Transient);
	Walk->bAlwaysResetOnEntry = true;
	Walk->StateEntered.NotifyName = TEXT("OnWalkEntered");

	UAnimStateNode* Jog = AddNode(NewObject<UAnimStateNode>(MachineGraph, NAME_None, RF_Transient));
	Jog->BoundGraph = NewObject<UEdGraph>(Jog, TEXT("Jog"), RF_Transient);
	// Placed nodes get a Guid on every event, set or not
	Jog->StateLeft.Guid = FGuid::NewGuid();

	const auto AddTransition = [&](UAnimStateNodeBase* From, UAnimStateNodeBase* To)
	{
		UAnimStateTransitionNode* Transition = AddNode(NewObject<UAnimStateTransitionNode>(MachineGraph, NAME_None, RF_Transient));
		Transition->CreateConnections(From, To);
		UAnimationTransitionGraph* Rule = NewObject<UAnimationTransitionGraph>(Transition, NAME_None, RF_Transient);
		UAnimGraphNode_TransitionResult* Result = NewObject<UAnimGraphNode_TransitionResult>(Rule, NAME_None, RF_Transient);
		Rule->Nodes.Add(Result);
		// AllocateDefaultPins needs the graph's schema, which a transient graph lacks
		Result->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Boolean, TEXT("bCanEnterTransition"))->DefaultValue = TEXT("false");
		Rule->MyResultNode = Result;
		Transition->BoundGraph = Rule;
		return Transition;
	};

	UAnimStateTransitionNode* ToWalk = AddTransition(Conduit, Walk);
	ToWalk->PriorityOrder = 2;
	UAnimStateTransitionNode* ToJog = AddTransition(Conduit, Jog);
	ToJog->bAutomaticRuleBasedOnSequencePlayerInState = true;
	ToJog->AutomaticRuleTriggerTime = 1.1f;
	ToJog->LogicType = ETransitionLogicType::TLT_Inertialization;
	AddTransition(Walk, Jog);  // rule result left at constant false

	// Shared rules: the second transition reuses the first one's rule graph
	UAnimStateNode* Crouch = AddNode(NewObject<UAnimStateNode>(MachineGraph, NAME_None, RF_Transient));
	Crouch->BoundGraph = NewObject<UEdGraph>(Crouch, TEXT("Crouch"), RF_Transient);
	UAnimStateTransitionNode* WalkToCrouch = AddTransition(Walk, Crouch);
	UAnimStateTransitionNode* JogToCrouch = AddTransition(Jog, Crouch);
	JogToCrouch->BoundGraph = WalkToCrouch->BoundGraph;
	JogToCrouch->bSharedRules = true;
	JogToCrouch->SharedRulesName = TEXT("ToCrouch");

	// Bidirectional is flagged as unsupported; disabled (5.6+, set by reflection) never fires
	AddTransition(Crouch, Walk)->Bidirectional = true;
	UAnimStateTransitionNode* DisabledTransition = AddTransition(Crouch, Jog);
	const FBoolProperty* DisabledProp = FindFProperty<FBoolProperty>(UAnimStateTransitionNode::StaticClass(), TEXT("bDisabled"));
	if (DisabledProp)
	{
		DisabledProp->SetPropertyValue_InContainer(DisabledTransition, true);
	}

	UAnimStateAliasNode* Alias = AddNode(NewObject<UAnimStateAliasNode>(MachineGraph, NAME_None, RF_Transient));
	Alias->StateAliasName = TEXT("AnyMove");
	Alias->GetAliasedStates().Add(Walk);
	Alias->GetAliasedStates().Add(Jog);

	// A global alias covers the conduit, so its transition joins the conduit's order
	UAnimStateAliasNode* AnyState = AddNode(NewObject<UAnimStateAliasNode>(MachineGraph, NAME_None, RF_Transient));
	AnyState->StateAliasName = TEXT("AnyState");
	AnyState->bGlobalAlias = true;
	AddTransition(AnyState, Crouch)->PriorityOrder = 0;

	// A getter inside Walk reading a transition's elapsed time
	UK2Node_AnimGetter* TransitionGetter = NewObject<UK2Node_AnimGetter>(Walk->BoundGraph, NAME_None, RF_Transient);
	Walk->BoundGraph->Nodes.Add(TransitionGetter);
	TransitionGetter->SourceStateNode = ToJog;
	TransitionGetter->CachedTitle = FText::FromString(TEXT("Transition Time Elapsed"));
	TransitionGetter->FunctionReference.SetExternalMember(TEXT("GetInstanceTransitionTimeElapsed"), UAnimInstance::StaticClass());

	// A getter inside Jog reading Walk's weight
	UK2Node_AnimGetter* Getter = NewObject<UK2Node_AnimGetter>(Jog->BoundGraph, NAME_None, RF_Transient);
	Jog->BoundGraph->Nodes.Add(Getter);
	Getter->SourceStateNode = Walk;
	Getter->CachedTitle = FText::FromString(TEXT("State Weight (Walk)"));
	Getter->FunctionReference.SetExternalMember(TEXT("GetInstanceStateWeight"), UAnimInstance::StaticClass());

	// Shared rules span state machines: a second machine reuses Walk to Crouch's rule
	UAnimGraphNode_StateMachine* Combat = NewObject<UAnimGraphNode_StateMachine>(AnimGraph, NAME_None, RF_Transient);
	AnimGraph->Nodes.Add(Combat);
	UAnimationStateMachineGraph* CombatGraph = NewObject<UAnimationStateMachineGraph>(Combat, TEXT("Combat"), RF_Transient);
	Combat->EditorStateMachineGraph = CombatGraph;
	const auto AddCombatState = [CombatGraph](const TCHAR* Name)
	{
		UAnimStateNode* State = NewObject<UAnimStateNode>(CombatGraph, NAME_None, RF_Transient);
		CombatGraph->Nodes.Add(State);
		State->AllocateDefaultPins();
		State->BoundGraph = NewObject<UEdGraph>(State, Name, RF_Transient);
		return State;
	};
	UAnimStateNode* Idle = AddCombatState(TEXT("Idle"));
	UAnimStateNode* Block = AddCombatState(TEXT("Block"));
	UAnimStateTransitionNode* IdleToBlock = NewObject<UAnimStateTransitionNode>(CombatGraph, NAME_None, RF_Transient);
	CombatGraph->Nodes.Add(IdleToBlock);
	IdleToBlock->AllocateDefaultPins();
	IdleToBlock->CreateConnections(Idle, Block);
	IdleToBlock->BoundGraph = WalkToCrouch->BoundGraph;

	// Blueprint-updated anim node: Alpha fed by a math node, Weight by a member variable
	UAnimGraphNode_TwoBoneIK* IK = NewObject<UAnimGraphNode_TwoBoneIK>(AnimGraph, NAME_None, RF_Transient);
	AnimGraph->Nodes.Add(IK);
	UEdGraphPin* AlphaPin = IK->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Real, TEXT("Alpha"));
	UEdGraphPin* WeightPin = IK->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Real, TEXT("Weight"));
	IK->bHasCompilerMessage = true;
	IK->ErrorType = EMessageSeverity::Warning;
	IK->ErrorMsg = TEXT("Node Two Bone IK uses Blueprint to update its values, access member variables directly or use a constant value for better performance.");

	UK2Node_CallFunction* Subtract = NewObject<UK2Node_CallFunction>(AnimGraph, NAME_None, RF_Transient);
	AnimGraph->Nodes.Add(Subtract);
	Subtract->FunctionReference.SetExternalMember(TEXT("Subtract_DoubleDouble"), UKismetMathLibrary::StaticClass());
	Subtract->CreatePin(EGPD_Output, UEdGraphSchema_K2::PC_Real, TEXT("ReturnValue"))->MakeLinkTo(AlphaPin);

	UK2Node_VariableGet* Speed = NewObject<UK2Node_VariableGet>(AnimGraph, NAME_None, RF_Transient);
	AnimGraph->Nodes.Add(Speed);
	Speed->VariableReference.SetSelfMember(TEXT("Speed"));
	Speed->CreatePin(EGPD_Output, UEdGraphSchema_K2::PC_Real, TEXT("Speed"))->MakeLinkTo(WeightPin);

	// One Not over a member variable stays on the fast path; a second Not does not
	const auto AddVariable = [AnimGraph](const TCHAR* Name)
	{
		UK2Node_VariableGet* Get = NewObject<UK2Node_VariableGet>(AnimGraph, NAME_None, RF_Transient);
		AnimGraph->Nodes.Add(Get);
		Get->VariableReference.SetSelfMember(Name);
		return Get->CreatePin(EGPD_Output, UEdGraphSchema_K2::PC_Boolean, Name);
	};
	const auto AddNot = [AnimGraph](UEdGraphPin* Operand)
	{
		UK2Node_CallFunction* Not = NewObject<UK2Node_CallFunction>(AnimGraph, NAME_None, RF_Transient);
		AnimGraph->Nodes.Add(Not);
		Not->FunctionReference.SetExternalMember(TEXT("Not_PreBool"), UKismetMathLibrary::StaticClass());
		Not->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Boolean, TEXT("A"))->MakeLinkTo(Operand);
		return Not->CreatePin(EGPD_Output, UEdGraphSchema_K2::PC_Boolean, TEXT("ReturnValue"));
	};
	AddNot(AddVariable(TEXT("bIdle")))->MakeLinkTo(IK->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Boolean, TEXT("bEnable")));
	AddNot(AddNot(AddVariable(TEXT("bBusy"))))->MakeLinkTo(IK->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Boolean, TEXT("bTwice")));

	// Array "Get (a copy)" with a constant index over a member array stays on the fast path
	UK2Node_GetArrayItem* GetItem = NewObject<UK2Node_GetArrayItem>(AnimGraph, NAME_None, RF_Transient);
	AnimGraph->Nodes.Add(GetItem);
	GetItem->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Real, TEXT("Array"))->MakeLinkTo(AddVariable(TEXT("Weights")));
	GetItem->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Int, TEXT("Dimension 1"))->DefaultValue = TEXT("0");
	GetItem->CreatePin(EGPD_Output, UEdGraphSchema_K2::PC_Real, TEXT("Output"))->MakeLinkTo(
		IK->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Real, TEXT("FromArray")));

	const FGraphAuditData Data = FBlueprintGraphAuditor::GatherGraphData(AnimGraph);

	const FNodeAuditData* IKData = Data.Nodes.FindByPredicate([](const FNodeAuditData& N) { return N.bAnimNode && N.Type == TEXT("Other"); });
	if (TestNotNull(TEXT("IK node"), IKData))
	{
		if (TestEqual(TEXT("Math-fed and double-Not pins block the fast path"), IKData->FastPathBlockers.Num(), 2))
		{
			TestEqual(TEXT("Math blocker"), IKData->FastPathBlockers[0], FString(TEXT("Alpha fed by Subtract_DoubleDouble")));
			TestEqual(TEXT("Nested Not blocker"), IKData->FastPathBlockers[1], FString(TEXT("bTwice fed by Not_PreBool")));
		}
	}

	const FGraphAuditData* MachineData = FindSubGraph(Data, TEXT("Locomotion"));
	if (!TestNotNull(TEXT("State machine sub-graph"), MachineData))
	{
		return false;
	}
	const FString MachineLines = JoinLines(*MachineData);
	TestTrue(TEXT("Entry target"), MachineLines.Contains(TEXT("Entry: StartConduit (conduit, its rule graph is the entry rule)")));
	TestTrue(TEXT("Conduit order by priority, global alias merged"), MachineLines.Contains(
		TEXT("Conduit StartConduit order [priority]: Crouch [0] (via alias AnyState), Jog [1], Walk [2]")));
	// States list their exits too; the disabled Crouch to Jog drops out on 5.6+
	if (DisabledProp)
	{
		TestTrue(TEXT("State order by priority, global alias merged"), MachineData->HeaderLines.Contains(
			TEXT("State Crouch order [priority]: Crouch [0] (via alias AnyState), Walk [1]")));
	}
	else
	{
		TestTrue(TEXT("State order by priority, global alias merged"), MachineLines.Contains(
			TEXT("State Crouch order [priority]: Crouch [0] (via alias AnyState), ")));
	}

	const FGraphAuditData* SharedOwner = FindSubGraph(*MachineData, TEXT("Walk to Crouch"));
	const FGraphAuditData* SharedUser = FindSubGraph(*MachineData, TEXT("Jog to Crouch"));
	if (TestNotNull(TEXT("Shared rule owner"), SharedOwner) && TestNotNull(TEXT("Shared rule user"), SharedUser))
	{
		TestTrue(TEXT("Owner lists the rule graph"), SharedOwner->Nodes.Num() == 1);
		TestEqual(TEXT("User has no copy of the rule graph"), SharedUser->Nodes.Num(), 0);
		const FString Lines = JoinLines(*SharedUser);
		TestTrue(TEXT("Shared rule name"), Lines.Contains(TEXT("SharedRulesName=ToCrouch")));
		TestTrue(TEXT("Shared rule pointer"), SharedUser->HeaderLines.Contains(TEXT("Rule graph: shared, see Transition: Walk to Crouch in Locomotion")));
	}

	const FGraphAuditData* CombatData = FindSubGraph(Data, TEXT("Combat"));
	const FGraphAuditData* CrossMachine = CombatData ? FindSubGraph(*CombatData, TEXT("Idle to Block")) : nullptr;
	if (TestNotNull(TEXT("Cross-machine shared rule"), CrossMachine))
	{
		TestEqual(TEXT("Cross-machine user has no copy"), CrossMachine->Nodes.Num(), 0);
		TestFalse(TEXT("Single exit has no order line"), JoinLines(*CombatData).Contains(TEXT("order [priority]")));
		TestTrue(TEXT("Cross-machine pointer"), CrossMachine->HeaderLines.Contains(
			TEXT("Rule graph: shared, see Transition: Walk to Crouch in Locomotion")));
	}

	const FGraphAuditData* Bidirectional =FindSubGraph(*MachineData, TEXT("Crouch <-> Walk"));
	if (TestNotNull(TEXT("Bidirectional label"), Bidirectional))
	{
		const FString Lines = JoinLines(*Bidirectional);
		TestTrue(TEXT("Bidirectional flagged as unsupported"), Lines.Contains(TEXT("Bidirectional: unsupported")));
		TestTrue(TEXT("Forward direction of a constant-false bidirectional never fires"), Lines.Contains(TEXT("Never fires forward")));
		TestFalse(TEXT("Bidirectional not repeated in Settings"), Lines.Contains(TEXT("Bidirectional=")));
	}
	const FGraphAuditData* Disabled = FindSubGraph(*MachineData, TEXT("Crouch to Jog"));
	if (DisabledProp && TestNotNull(TEXT("Disabled transition"), Disabled))
	{
		TestTrue(TEXT("Disabled never fires"), JoinLines(*Disabled).Contains(TEXT("Never fires: disabled")));
	}

	// The alias transition never gets a never-fires verdict: native bindings for it
	// are keyed by the aliased states' names
	const FGraphAuditData* AliasTransition = FindSubGraph(*MachineData, TEXT("AnyState to Crouch"));
	if (TestNotNull(TEXT("Alias transition"), AliasTransition))
	{
		TestFalse(TEXT("Alias transition not judged"), JoinLines(*AliasTransition).Contains(TEXT("Never fires")));
	}

	const FNodeAuditData* GlobalAlias = MachineData->Nodes.FindByPredicate([](const FNodeAuditData& N) { return N.Name == TEXT("AnyState"); });
	if (TestNotNull(TEXT("Global alias row"), GlobalAlias))
	{
		TestNotNull(TEXT("Global alias flag"), FindNodeProperty(*GlobalAlias, TEXT("bGlobalAlias")));
		TestNull(TEXT("Global alias lists no targets"), FindNodeProperty(*GlobalAlias, TEXT("aliases")));
	}

	const FNodeAuditData* AliasData = MachineData->Nodes.FindByPredicate([](const FNodeAuditData& N) { return N.Type == TEXT("StateAlias"); });
	if (TestNotNull(TEXT("Alias row"), AliasData))
	{
		const FDefaultInputData* Targets = FindNodeProperty(*AliasData, TEXT("aliases"));
		if (TestNotNull(TEXT("Alias targets"), Targets))
		{
			TestEqual(TEXT("Alias targets value"), Targets->Value, FString(TEXT("Jog / Walk")));
		}
	}

	const FGraphAuditData* AutoTransition = FindSubGraph(*MachineData, TEXT("StartConduit to Jog"));
	if (TestNotNull(TEXT("Automatic transition"), AutoTransition))
	{
		const FString Lines = JoinLines(*AutoTransition);
		TestTrue(TEXT("Automatic rule"), Lines.Contains(TEXT("bAutomaticRuleBasedOnSequencePlayerInState=True")));
		TestTrue(TEXT("Trigger time"), Lines.Contains(TEXT("AutomaticRuleTriggerTime=1.1")));
		TestTrue(TEXT("Logic type display name"), Lines.Contains(TEXT("LogicType=Inertialization")));
		TestFalse(TEXT("Default priority omitted"), Lines.Contains(TEXT("PriorityOrder")));
		TestFalse(TEXT("Automatic transition can fire"), Lines.Contains(TEXT("Never fires")));
	}

	const FGraphAuditData* PriorityTransition = FindSubGraph(*MachineData, TEXT("StartConduit to Walk"));
	if (TestNotNull(TEXT("Priority transition"), PriorityTransition))
	{
		TestTrue(TEXT("Priority setting"), JoinLines(*PriorityTransition).Contains(TEXT("PriorityOrder=2")));
	}

	const FGraphAuditData* DeadTransition = FindSubGraph(*MachineData, TEXT("Walk to Jog"));
	if (TestNotNull(TEXT("Constant-false transition"), DeadTransition))
	{
		TestTrue(TEXT("Never fires warning"), JoinLines(*DeadTransition).Contains(TEXT("Never fires")));
	}

	const FGraphAuditData* WalkData = FindSubGraph(*MachineData, TEXT("Walk"));
	if (TestNotNull(TEXT("Walk state"), WalkData))
	{
		const FString Lines = JoinLines(*WalkData);
		TestTrue(TEXT("State entered event"), Lines.Contains(TEXT("StateEntered=OnWalkEntered")));
		TestTrue(TEXT("Always reset on entry"), Lines.Contains(TEXT("bAlwaysResetOnEntry=True")));
		if (TestEqual(TEXT("Walk node count"), WalkData->Nodes.Num(), 1))
		{
			const FDefaultInputData* Target = FindNodeProperty(WalkData->Nodes[0], TEXT("transition"));
			if (TestNotNull(TEXT("Transition getter target"), Target))
			{
				TestEqual(TEXT("Transition getter value"), Target->Value, FString(TEXT("StartConduit to Jog")));
			}
		}
	}

	const FGraphAuditData* JogData = FindSubGraph(*MachineData, TEXT("Jog"));
	if (TestNotNull(TEXT("Jog state"), JogData) && TestEqual(TEXT("Jog node count"), JogData->Nodes.Num(), 1))
	{
		TestFalse(TEXT("Unset event with a Guid is omitted"), JoinLines(*JogData).Contains(TEXT("StateLeft")));
		const FNodeAuditData& GetterData = JogData->Nodes[0];
		TestEqual(TEXT("Getter type"), GetterData.Type, FString(TEXT("AnimGetter")));
		TestEqual(TEXT("Getter title"), GetterData.Name, FString(TEXT("State Weight (Walk)")));
		const FDefaultInputData* Fn = FindNodeProperty(GetterData, TEXT("fn"));
		const FDefaultInputData* SourceMachine = FindNodeProperty(GetterData, TEXT("machine"));
		const FDefaultInputData* SourceState = FindNodeProperty(GetterData, TEXT("state"));
		if (TestNotNull(TEXT("Getter fn"), Fn)) TestEqual(TEXT("Getter fn value"), Fn->Value, FString(TEXT("GetInstanceStateWeight")));
		if (TestNotNull(TEXT("Getter machine"), SourceMachine)) TestEqual(TEXT("Getter machine value"), SourceMachine->Value, FString(TEXT("Locomotion")));
		if (TestNotNull(TEXT("Getter state"), SourceState)) TestEqual(TEXT("Getter state value"), SourceState->Value, FString(TEXT("Walk")));
	}

	const FString Markdown = FBlueprintGraphAuditor::SerializeGraphToMarkdown(Data, TEXT("EventGraph"));
	TestTrue(TEXT("Transition heading with settings"), Markdown.Contains(
		TEXT("#### Transition: StartConduit to Walk\nSettings: PriorityOrder=2\n")));
	TestTrue(TEXT("Blocker line"), Markdown.Contains(TEXT("): Alpha fed by Subtract_DoubleDouble, bTwice fed by Not_PreBool\n")));
	TestTrue(TEXT("Alias row is not marked pure"), Markdown.Contains(TEXT("| StateAlias | AnyMove | aliases=Jog / Walk |")));
	TestTrue(TEXT("Getter row"),Markdown.Contains(TEXT("| AnimGetter | State Weight (Walk) | pure, fn=GetInstanceStateWeight, machine=Locomotion, state=Walk |")));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
