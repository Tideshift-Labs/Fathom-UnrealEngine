#pragma once

#include "CoreMinimal.h"

// --- POD audit data structs (no UObject pointers, safe to move across threads) ---

struct FVariableAuditData
{
	FString Name;
	FString Type;
	FString Category;
	bool bInstanceEditable = false;
	bool bReplicated = false;
	// Control Rig variables only: public but read-only (no AnimGraph input pin)
	bool bReadOnly = false;
	// Blueprint and Control Rig variables: CDO value when it differs from the
	// type's default, one line and table-escaped
	FString DefaultValue;
};

struct FPropertyOverrideData
{
	FString Name;
	FString Value;
};

struct FComponentAuditData
{
	FString Name;
	FString Class;
	FString ParentComponentName;
	TArray<FPropertyOverrideData> PropertyOverrides;
};

struct FTimelineAuditData
{
	FString Name;
	float Length = 0.f;
	bool bLooping = false;
	bool bAutoPlay = false;
	int32 FloatTrackCount = 0;
	int32 VectorTrackCount = 0;
	int32 LinearColorTrackCount = 0;
	int32 EventTrackCount = 0;
};

struct FDefaultInputData
{
	FString Name;
	FString Value;
};

struct FGraphParamData
{
	FString Name;
	FString Type;
	// Control Rig function arguments only: one-line default value
	FString DefaultValue;
};

struct FNodeAuditData
{
	int32 Id = 0;
	FString Type;    // "FunctionEntry", "FunctionResult", "Event", "CustomEvent",
	                 // "CallFunction", "Branch", "Sequence", "VariableGet",
	                 // "VariableSet", "MacroInstance", "Timeline",
	                 // "CollapsedNode", "Tunnel", "StateMachine", "State",
	                 // "Conduit", "Transition", "StateAlias", "AnimGetter", "Other"
	FString Name;
	FString Target;  // owning class for CallFunction (empty otherwise)
	bool bIsNative = false;
	bool bPure = false;
	bool bLatent = false;
	TArray<FDefaultInputData> DefaultInputs;
	FString CompilerMessage;  // e.g. "Error: Accessed None trying to read property Health"

	// --- Anim graph nodes (UAnimGraphNode_Base) only ---
	bool bAnimNode = false;
	TArray<FDefaultInputData> NodeProperties;  // non-default, non-pin FAnimNode_* fields; also
	                                           // state alias settings and anim getter targets
	TArray<FDefaultInputData> PinBindings;     // Name = pin, Value = bound path plus qualifiers
	TArray<FDefaultInputData> NodeFunctions;   // e.g. OnUpdate=UpdateFoo
	FString Tag;                               // anim node reference tag
	int32 WiredValuePins = 0;                  // linked non-pose input pins
	TArray<FString> FastPathBlockers;          // e.g. "Alpha fed by Subtract_DoubleDouble",
	                                           // only for nodes with the Blueprint-usage warning
};

struct FExecEdge
{
	int32 SourceNodeId = 0;
	FString SourcePinName;  // "Then", "True", "False", "Completed", etc.
	int32 TargetNodeId = 0;
};

struct FDataEdge
{
	int32 SourceNodeId = 0;
	FString SourcePinName;  // "ReturnValue", etc.
	int32 TargetNodeId = 0;
	FString TargetPinName;  // "Condition", "InString", etc.
};

struct FGraphAuditData
{
	FString Name;

	// Function/macro signature (populated for function and macro graphs)
	TArray<FGraphParamData> Inputs;
	TArray<FGraphParamData> Outputs;

	// Graph topology
	TArray<FNodeAuditData> Nodes;
	TArray<FExecEdge> ExecFlows;
	TArray<FDataEdge> DataFlows;

	// Sub-graphs owned by nodes (collapsed graphs, state machines, states,
	// transitions, ...), can nest recursively
	TArray<FGraphAuditData> SubGraphs;

	// Heading label when rendered as a sub-graph: "Collapsed", "State Machine",
	// "State", "Conduit", "Transition", "Sub-graph"
	FString Kind;

	// Lines rendered under the heading: owner node settings (states, transitions),
	// transition warnings (Never fires, Bidirectional), shared rule graph
	// pointers, entry/conduit order
	TArray<FString> HeaderLines;
};

struct FWidgetAuditData
{
	FString Name;
	FString Class;
	bool bIsVariable = false;
	FString SlotName;  // Non-empty when this widget is content placed in a named slot
	TArray<FWidgetAuditData> Children;
};

// --- DataTable audit data ---

struct FDataTableColumnDef
{
	FString Name;
	FString Type;
};

struct FDataTableRowData
{
	FString RowName;
	TArray<FString> Values;
};

struct FDataTableAuditData
{
	FString Name;
	FString Path;
	FString PackageName;
	FString RowStructName;
	FString RowStructPath;
	FString SourceFilePath;
	FString OutputPath;
	TArray<FDataTableColumnDef> Columns;
	TArray<FDataTableRowData> Rows;
};

// --- DataAsset audit data ---

struct FDataAssetAuditData
{
	FString Name;
	FString Path;
	FString PackageName;
	FString NativeClass;
	FString NativeClassPath;
	FString SourceFilePath;
	FString OutputPath;
	TArray<FPropertyOverrideData> Properties;
};

// --- UserDefinedStruct audit data ---

struct FStructFieldDef
{
	FString Name;
	FString Type;
	FString DefaultValue;
};

struct FUserDefinedStructAuditData
{
	FString Name;
	FString Path;
	FString PackageName;
	FString SourceFilePath;
	FString OutputPath;
	TArray<FStructFieldDef> Fields;
};

// --- ControlRig audit data ---

struct FRigVMNodeAuditData
{
	int32 Id = 0;
	FString Type;          // "Unit", "Variable", "FunctionRef", "FunctionEntry",
	                       // "FunctionReturn", "Collapse", "Other"
	FString Name;
	FString StructPath;    // for Unit nodes: e.g. "FRigUnit_SetBoneTransform"
	FString MethodName;    // for Unit nodes: e.g. "Execute"
	bool bIsMutable = false;
	bool bIsPure = false;
	bool bIsEvent = false;
	FString EventName;     // for event nodes: "Forwards Solve", "Construction", ...
	// Unwired input values, Pin=Value, one line and table-escaped
	TArray<FDefaultInputData> PinLiterals;
	// FunctionRef nodes: "calls Name (local)" or "calls Name (from /Game/Path/Asset)";
	// Variable nodes: "get Name" or "set Name"
	FString Target;
	// Events whose execution reaches the node (root graph, mutable nodes)
	TArray<FString> RunsOn;
	// Neither on an execution chain nor feeding a node that is
	bool bUnreachable = false;
};

struct FRigVMEdgeAuditData
{
	int32 SourceNodeId = 0;
	FString SourcePinPath;
	int32 TargetNodeId = 0;
	FString TargetPinPath;
};

struct FRigVMGraphAuditData
{
	FString Name;
	// "Graph", "Function" (function library entry) or "Collapsed"
	FString Kind = TEXT("Graph");
	bool bIsRootGraph = false;
	// Functions only
	bool bIsPublic = false;
	FString Description;
	FString Category;
	FString Keywords;
	// Functions only: "Graph: Node" for each reference in this asset
	TArray<FString> CallSites;
	TArray<FGraphParamData> Inputs;
	TArray<FGraphParamData> Outputs;
	TArray<FRigVMNodeAuditData> Nodes;
	TArray<FRigVMEdgeAuditData> Edges;
};

struct FRigElementAuditData
{
	FString Name;
	FString Parent;        // "" for a root; "Type 'Name'", or a plain name for a bone's parent bone
};

struct FRigControlAuditData
{
	FString Name;
	FString Parent;
	FString ControlType;   // "Float", "Transform", ...
	FString AnimationType; // "AnimationControl", "AnimationChannel", "ProxyControl", "VisualCue"
	bool bAnimatable = false;
	FString InitialValue;
	FString Minimum;       // enabled limit channels only
	FString Maximum;
};

struct FControlRigAuditData
{
	FString Name;
	FString Path;
	FString PackageName;
	FString ParentClass;
	FString SourceFilePath;
	FString OutputPath;

	TArray<FVariableAuditData> Variables;
	TArray<FRigElementAuditData> Bones;
	TArray<FRigElementAuditData> Nulls;
	TArray<FRigControlAuditData> Controls;
	TArray<FRigVMGraphAuditData> Graphs;
};

struct FBlueprintAuditData
{
	FString Name;
	FString Path;
	FString PackageName;
	FString ParentClass;
	FString BlueprintType;
	FString CompileStatus;  // e.g. "Error", "UpToDate", "Dirty"
	FString SourceFilePath;
	FString OutputPath;

	TArray<FVariableAuditData> Variables;
	TArray<FPropertyOverrideData> PropertyOverrides;
	TArray<FString> Interfaces;
	TArray<FComponentAuditData> Components;
	TArray<FTimelineAuditData> Timelines;
	TArray<FGraphAuditData> EventGraphs;
	TArray<FGraphAuditData> FunctionGraphs;
	TArray<FGraphAuditData> MacroGraphs;

	/** Set if this is a Widget Blueprint. */
	TOptional<FWidgetAuditData> WidgetTree;
};

// --- Material audit data ---

struct FMaterialParameterData
{
	FString Name;
	FString Value;
};

struct FMaterialExpressionData
{
	int32 Id = 0;
	FString Type;   // e.g. "TextureSample", "Multiply", "ScalarParameter"
	FString Name;   // parameter name if available, otherwise caption
	TArray<FDefaultInputData> DefaultInputs;  // unconnected input pin defaults
};

struct FMaterialEdgeData
{
	int32 SourceNodeId = 0;
	FString SourceOutput;  // output pin name
	int32 TargetNodeId = 0;
	FString TargetInput;   // input pin name
};

struct FMaterialOutputConnection
{
	FString OutputName;    // "BaseColor", "Metallic", "Roughness", etc.
	int32 SourceNodeId = 0;
	FString SourceOutput;
};

struct FMaterialAuditData
{
	FString Name;
	FString Path;
	FString PackageName;
	FString SourceFilePath;
	FString OutputPath;

	bool bIsMaterialInstance = false;
	FString ParentPath;

	FString MaterialDomain;
	FString BlendMode;
	FString ShadingModel;
	bool bTwoSided = false;

	int32 ExpressionCount = 0;
	int32 TextureSampleCount = 0;

	TArray<FMaterialParameterData> ScalarParameters;
	TArray<FMaterialParameterData> VectorParameters;
	TArray<FMaterialParameterData> TextureParameters;
	TArray<FMaterialParameterData> StaticSwitchParameters;

	// All editable properties from the Details panel
	TArray<FPropertyOverrideData> Properties;

	// Expression graph (base materials only)
	TArray<FMaterialExpressionData> Expressions;
	TArray<FMaterialEdgeData> Edges;
	TArray<FMaterialOutputConnection> OutputConnections;
};

// --- BehaviorTree audit data ---

struct FBTDecoratorAuditData
{
	FString ClassName;
	FString AbortMode;         // "None", "Self", "LowerPriority", "Both"
	bool bInversed = false;
	TArray<FPropertyOverrideData> Properties;  // all edit-visible properties
};

struct FBTServiceAuditData
{
	FString ClassName;
	float Interval = 0.5f;
	float RandomDeviation = 0.f;
	TArray<FPropertyOverrideData> Properties;  // all edit-visible properties
};

struct FBTNodeAuditData
{
	FString Type;              // "Selector", "Sequence", "SimpleParallel", "Task"
	FString ClassName;
	FString DecoratorLogic;    // combined decorator expression e.g. "(A) AND (B)"
	TArray<FPropertyOverrideData> Properties;  // all edit-visible properties
	TArray<FBTDecoratorAuditData> Decorators;
	TArray<FBTServiceAuditData> Services;
	TArray<FBTNodeAuditData> Children;  // recursive
	FString FinishMode;        // SimpleParallel only: "AbortBackground" or "WaitForBackground"
};

struct FBlackboardKeyAuditData
{
	FString Name;
	FString Type;              // "Bool", "Float", "Object (AActor)", "Enum (EAIState)"
	bool bInherited = false;
};

struct FBehaviorTreeAuditData
{
	FString Name;
	FString Path;
	FString PackageName;
	FString SourceFilePath;
	FString OutputPath;
	FString BlackboardAssetName;
	FString BlackboardAssetPath;
	TArray<FBlackboardKeyAuditData> BlackboardKeys;
	FBTNodeAuditData RootNode;
};
