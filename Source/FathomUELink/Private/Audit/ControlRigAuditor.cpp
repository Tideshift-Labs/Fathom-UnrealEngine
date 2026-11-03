#include "Audit/ControlRigAuditor.h"

#include "Audit/AuditFileUtils.h"
#include "Audit/AuditHelpers.h"
#include "FathomUELinkModule.h"
#include "FathomControlRig.h"

#if FATHOM_HAS_CONTROLRIG_BLUEPRINT

#include "Misc/OutputDeviceNull.h"
#include "Rigs/RigHierarchy.h"
#include "RigVMModel/RigVMFunctionLibrary.h"
#include "RigVMModel/RigVMGraph.h"
#include "RigVMModel/RigVMNode.h"
#include "RigVMModel/RigVMPin.h"
#include "RigVMModel/Nodes/RigVMAggregateNode.h"
#include "RigVMModel/Nodes/RigVMUnitNode.h"
#include "RigVMModel/Nodes/RigVMVariableNode.h"
#include "RigVMModel/Nodes/RigVMFunctionReferenceNode.h"
#include "RigVMModel/Nodes/RigVMFunctionEntryNode.h"
#include "RigVMModel/Nodes/RigVMFunctionReturnNode.h"
#include "RigVMModel/Nodes/RigVMCollapseNode.h"
#include "RigVMModel/Nodes/RigVMLibraryNode.h"
#include "RigVMModel/Nodes/RigVMRerouteNode.h"
#include "RigVMModel/Nodes/RigVMCommentNode.h"
#include "UObject/StructOnScope.h"

using namespace FathomAuditHelpers;

namespace
{
	/** Follow target-direction links through URigVMRerouteNode nodes to find real endpoints. */
	TArray<URigVMPin*> TraceThroughReroutes(URigVMPin* Pin, TSet<URigVMNode*>& Visited)
	{
		TArray<URigVMPin*> Result;
		for (URigVMPin* Linked : Pin->GetLinkedTargetPins())
		{
			// Corrupted graphs can hold null or orphaned pin links
			if (!Linked)
			{
				continue;
			}
			URigVMNode* Owner = Linked->GetNode();
			if (!Owner)
			{
				continue;
			}
			if (URigVMRerouteNode* Reroute = Cast<URigVMRerouteNode>(Owner))
			{
				bool bAlreadyVisited = false;
				Visited.Add(Reroute, &bAlreadyVisited);
				if (bAlreadyVisited)
				{
					continue;
				}

				// Reroute has a single IO pin; follow its downstream targets,
				// including links leaving its sub-pins (Value.X)
				Result.Append(TraceThroughReroutes(Linked, Visited));
				for (URigVMPin* SubPin : Linked->GetAllSubPinsRecursively())
				{
					if (SubPin)
					{
						Result.Append(TraceThroughReroutes(SubPin, Visited));
					}
				}
			}
			else
			{
				Result.Add(Linked);
			}
		}
		return Result;
	}

	/** Nodes fed by any of Pin's links, sub-pins included, through reroutes. */
	void AddTargetNodes(URigVMPin* Pin, TArray<URigVMNode*>& OutNodes)
	{
		TSet<URigVMNode*> Visited;
		for (const URigVMPin* Target : TraceThroughReroutes(Pin, Visited))
		{
			OutNodes.AddUnique(Target->GetNode());
		}
		for (URigVMPin* SubPin : Pin->GetSubPins())
		{
			if (SubPin)
			{
				AddTargetNodes(SubPin, OutNodes);
			}
		}
	}

	/** Nodes that feed Node's data pins (sub-pins included), through reroutes. */
	void AddSourceNodes(const URigVMNode* Node, TArray<URigVMNode*>& OutNodes, TSet<const URigVMNode*>& VisitedReroutes)
	{
		for (const URigVMPin* Pin : Node->GetAllPinsRecursively())
		{
			if (!Pin || Pin->IsExecuteContext())
			{
				continue;
			}
			for (URigVMPin* Source : Pin->GetLinkedSourcePins(false))
			{
				URigVMNode* SourceNode = Source ? Source->GetNode() : nullptr;
				if (!SourceNode)
				{
					continue;
				}
				if (Cast<URigVMRerouteNode>(SourceNode))
				{
					bool bAlreadyVisited = false;
					VisitedReroutes.Add(SourceNode, &bAlreadyVisited);
					if (!bAlreadyVisited)
					{
						AddSourceNodes(SourceNode, OutNodes, VisitedReroutes);
					}
				}
				else
				{
					OutNodes.AddUnique(SourceNode);
				}
			}
		}
	}

	/** "Control 'Name'"; "None" for an unset key. */
	FString FormatElementKey(const FRigElementKey& Key)
	{
		if (Key.Name.IsNone())
		{
			return TEXT("None");
		}
		const FString Type = StaticEnum<ERigElementType>()->GetNameStringByValue(static_cast<int64>(Key.Type));
		return FString::Printf(TEXT("%s '%s'"), *Type, *Key.Name.ToString());
	}

	/**
	 * One-line value of a pin from its default value text: element keys as
	 * Type 'Name', reals in their shortest form, enum display names, structs
	 * as (Field=Value, ...) over the fields that differ from the struct's
	 * defaults, arrays element by element.
	 */
	FString FormatPinValue(const URigVMPin* Pin)
	{
		if (Pin->IsArray())
		{
			FString Out = TEXT("[");
			for (const URigVMPin* Element : Pin->GetSubPins())
			{
				if (Out.Len() > MaxShortValueLen)
				{
					break;
				}
				if (Out.Len() > 1) Out += TEXT(", ");
				Out += FormatPinValue(Element);
			}
			return Out + TEXT("]");
		}

		const FString Default = Pin->GetDefaultValue();
		const UObject* TypeObject = Pin->GetCPPTypeObject();
		if (const UScriptStruct* Struct = Cast<UScriptStruct>(TypeObject))
		{
			FStructOnScope Value(Struct);
			if (!Default.IsEmpty())
			{
				FOutputDeviceNull Errors;
				if (!Struct->ImportText(*Default, Value.GetStructMemory(), nullptr, PPF_None, &Errors, Struct->GetName()))
				{
					return CleanExportedValue(Default);
				}
			}
			if (Struct == FRigElementKey::StaticStruct())
			{
				return FormatElementKey(*reinterpret_cast<const FRigElementKey*>(Value.GetStructMemory()));
			}
			return FormatShortStruct(Struct, Value.GetStructMemory());
		}
		if (const UEnum* Enum = Cast<UEnum>(TypeObject))
		{
			int64 EnumValue = Enum->GetValueByNameString(Default);
			if (Default.IsEmpty())
			{
				// A pin with no stored value compiles to zeroed memory; a struct
				// member keeps the struct's own default
				EnumValue = 0;
				const URigVMPin* Parent = Pin->GetParentPin();
				const UScriptStruct* Owner = Parent ? Cast<UScriptStruct>(Parent->GetCPPTypeObject()) : nullptr;
				if (const FProperty* Member = Owner ? Owner->FindPropertyByName(Pin->GetFName()) : nullptr)
				{
					FStructOnScope StructDefault(Owner);
					const void* MemberPtr = Member->ContainerPtrToValuePtr<void>(StructDefault.GetStructMemory());
					if (const FEnumProperty* EnumProp = CastField<FEnumProperty>(Member))
					{
						EnumValue = EnumProp->GetUnderlyingProperty()->GetSignedIntPropertyValue(MemberPtr);
					}
					else if (const FByteProperty* ByteProp = CastField<FByteProperty>(Member))
					{
						EnumValue = ByteProp->GetPropertyValue(MemberPtr);
					}
				}
			}
			return EnumValue == INDEX_NONE ? Default : FormatEnumValue(Enum, EnumValue);
		}

		const FString CPPType = Pin->GetCPPType();
		if (CPPType == TEXT("bool"))
		{
			return Default.ToBool() ? TEXT("True") : TEXT("False");
		}
		if (CPPType == TEXT("float") || CPPType == TEXT("double"))
		{
			return FormatReal(FCString::Atod(*Default), CPPType == TEXT("float"));
		}
		if (CPPType == TEXT("FString"))
		{
			return QuoteString(Default);
		}
		if (Default.IsEmpty())
		{
			return CPPType == TEXT("FName") || TypeObject ? TEXT("None") : TEXT("0");
		}
		return CleanExportedValue(Default);
	}

	/**
	 * Unwired input values as Path=Value. A pin with a wired sub-pin (a struct
	 * member or array element) lists its other sub-pins one by one. Only
	 * incoming links count: an IO pin wired out but not in keeps its value.
	 */
	void GatherPinLiterals(const URigVMPin* Pin, const FString& Path, TArray<FDefaultInputData>& Out)
	{
		// An unresolved template pin has no value
		if (Pin->GetSourceLinks(false).Num() > 0 || Pin->IsWildCard())
		{
			return;
		}
		if (Pin->GetSourceLinks(true).Num() == 0)
		{
			Out.Add({ EscapeCell(Path), EscapeCell(TruncateValue(FormatPinValue(Pin))) });
			return;
		}
		// A long array with one wired element would otherwise list every other element
		constexpr int32 MaxSubPinLiterals = 8;
		int32 Listed = 0;
		for (const URigVMPin* SubPin : Pin->GetSubPins())
		{
			if (!SubPin)
			{
				continue;
			}
			if (SubPin->GetSourceLinks(true).Num() == 0 && ++Listed > MaxSubPinLiterals)
			{
				Out.Add({ EscapeCell(Path + TEXT(".*")), TEXT("...") });
				break;
			}
			GatherPinLiterals(SubPin, Path + TEXT(".") + SubPin->GetName(), Out);
		}
	}

	void GatherNodeLiterals(const URigVMNode* Node, TArray<FDefaultInputData>& Out)
	{
		for (const URigVMPin* Pin : Node->GetPins())
		{
			if (!Pin || Pin->IsExecuteContext())
			{
				continue;
			}
			// Visible pins are constants that cannot be wired
			const ERigVMPinDirection Direction = Pin->GetDirection();
			if (Direction != ERigVMPinDirection::Input && Direction != ERigVMPinDirection::IO
				&& Direction != ERigVMPinDirection::Visible)
			{
				continue;
			}
			GatherPinLiterals(Pin, Pin->GetName(), Out);
		}
	}

	/**
	 * Marks nodes reached by execution from the graph's events (or its entry
	 * node, for function and collapsed graphs), then nodes that feed a reached
	 * node's data pins. A mutable node feeding data without being on an
	 * execution chain never runs (the RigVM compiler rejects it), so it stays
	 * unreached. Mutable nodes record the events that reach them. The
	 * return node counts as reached: its inputs are the graph's results, and a
	 * pure function has no execution chain to reach it.
	 */
	void AnalyzeExecution(const URigVMGraph* Graph, TMap<const URigVMNode*, TSet<FString>>& OutRunsOn, TSet<const URigVMNode*>& OutReached)
	{
		TArray<URigVMNode*> Queue;
		for (URigVMNode* Node : Graph->GetNodes())
		{
			if (!Node)
			{
				continue;
			}
			if (Node->IsEvent())
			{
				OutRunsOn.FindOrAdd(Node).Add(Node->GetEventName().ToString());
				Queue.Add(Node);
			}
			else if (Cast<URigVMFunctionEntryNode>(Node))
			{
				OutRunsOn.FindOrAdd(Node);
				Queue.Add(Node);
			}
		}

		// Execution: a node runs on every event whose chain reaches it
		while (Queue.Num() > 0)
		{
			URigVMNode* Node = Queue.Pop(EAllowShrinking::No);
			const TSet<FString> Events = OutRunsOn.FindChecked(Node);
			TArray<URigVMNode*> Targets;
			for (URigVMPin* Pin : Node->GetPins())
			{
				if (Pin && Pin->IsExecuteContext()
					&& (Pin->GetDirection() == ERigVMPinDirection::Output || Pin->GetDirection() == ERigVMPinDirection::IO))
				{
					AddTargetNodes(Pin, Targets);
				}
			}
			for (URigVMNode* Target : Targets)
			{
				TSet<FString>& TargetEvents = OutRunsOn.FindOrAdd(Target);
				const int32 Before = TargetEvents.Num();
				const bool bNew = !OutReached.Contains(Target);
				TargetEvents.Append(Events);
				OutReached.Add(Target);
				if (bNew || TargetEvents.Num() != Before)
				{
					Queue.Add(Target);
				}
			}
		}

		// Data: walk back from every reached node through the wires that feed it
		TArray<const URigVMNode*> DataQueue;
		for (const TPair<const URigVMNode*, TSet<FString>>& Pair : OutRunsOn)
		{
			OutReached.Add(Pair.Key);
		}
		for (URigVMNode* Node : Graph->GetNodes())
		{
			if (Cast<URigVMFunctionReturnNode>(Node))
			{
				OutReached.Add(Node);
			}
		}
		DataQueue = OutReached.Array();
		TSet<const URigVMNode*> VisitedReroutes;
		while (DataQueue.Num() > 0)
		{
			const URigVMNode* Node = DataQueue.Pop(EAllowShrinking::No);
			TArray<URigVMNode*> Sources;
			AddSourceNodes(Node, Sources, VisitedReroutes);
			for (URigVMNode* Source : Sources)
			{
				if (Source->IsMutable() && !OutRunsOn.Contains(Source))
				{
					continue;
				}
				bool bAlreadyReached = false;
				OutReached.Add(Source, &bAlreadyReached);
				if (!bAlreadyReached)
				{
					DataQueue.Add(Source);
				}
			}
		}
	}

	/** Display order: construction, the solve events, interaction, then custom events. */
	TArray<FString> SortEvents(const TSet<FString>& Events)
	{
		TArray<FString> Sorted = Events.Array();
		const auto Rank = [](const FString& Event)
		{
			static const TArray<FString> Known = { TEXT("Construction"), TEXT("PostConstruction"), TEXT("Pre Forwards Solve"),
				TEXT("Forwards Solve"), TEXT("Post Forwards Solve"), TEXT("Backwards Solve"), TEXT("Interaction"), TEXT("Connector") };
			const int32 Index = Known.IndexOfByKey(Event);
			return Index == INDEX_NONE ? Known.Num() : Index;
		};
		Sorted.Sort([&Rank](const FString& A, const FString& B)
		{
			const int32 RankA = Rank(A);
			const int32 RankB = Rank(B);
			return RankA != RankB ? RankA < RankB : A < B;
		});
		return Sorted;
	}

	// --- Hierarchy ---

	/**
	 * Named components of a control value, in the order of the settings'
	 * LimitEnabled channels; empty names for single-channel types. Rotators
	 * are stored as Euler angles (Roll, Pitch, Yaw); Euler transforms keep
	 * their authored angles, which a round trip through a quaternion would
	 * rewrap. Other transforms store a quaternion; PreferredRotation, when
	 * given, supplies the Euler angles the Details panel shows instead.
	 */
	TArray<TPair<FString, double>> GetControlChannels(const FRigControlValue& Value, const FRigControlSettings& Settings,
		const FRotator* PreferredRotation = nullptr)
	{
		switch (Settings.ControlType)
		{
		case ERigControlType::Float:
		case ERigControlType::ScaleFloat:
			return { { FString(), Value.Get<float>() } };
		case ERigControlType::Integer:
			return { { FString(), static_cast<double>(Value.Get<int32>()) } };
		case ERigControlType::Vector2D:
		{
			const FVector3f V = Value.Get<FVector3f>();
			return { { TEXT("X"), V.X }, { TEXT("Y"), V.Y } };
		}
		case ERigControlType::Position:
		case ERigControlType::Scale:
		{
			const FVector3f V = Value.Get<FVector3f>();
			return { { TEXT("X"), V.X }, { TEXT("Y"), V.Y }, { TEXT("Z"), V.Z } };
		}
		case ERigControlType::Rotator:
		{
			const FVector3f V = Value.Get<FVector3f>();
			return { { TEXT("Roll"), V.X }, { TEXT("Pitch"), V.Y }, { TEXT("Yaw"), V.Z } };
		}
		case ERigControlType::EulerTransform:
		{
			const FRigControlValue::FEulerTransform_Float E = Value.Get<FRigControlValue::FEulerTransform_Float>();
			return { { TEXT("X"), E.TranslationX }, { TEXT("Y"), E.TranslationY }, { TEXT("Z"), E.TranslationZ },
				{ TEXT("Pitch"), E.RotationPitch }, { TEXT("Yaw"), E.RotationYaw }, { TEXT("Roll"), E.RotationRoll },
				{ TEXT("ScaleX"), E.ScaleX }, { TEXT("ScaleY"), E.ScaleY }, { TEXT("ScaleZ"), E.ScaleZ } };
		}
		case ERigControlType::Transform:
		case ERigControlType::TransformNoScale:
		{
			const FTransform T = Value.GetAsTransform(Settings.ControlType, Settings.PrimaryAxis);
			const FVector L = T.GetLocation();
			const FRotator R = PreferredRotation ? *PreferredRotation : T.Rotator();
			const FVector S = T.GetScale3D();
			return { { TEXT("X"), L.X }, { TEXT("Y"), L.Y }, { TEXT("Z"), L.Z },
				{ TEXT("Pitch"), R.Pitch }, { TEXT("Yaw"), R.Yaw }, { TEXT("Roll"), R.Roll },
				{ TEXT("ScaleX"), S.X }, { TEXT("ScaleY"), S.Y }, { TEXT("ScaleZ"), S.Z } };
		}
		default:
			return {};
		}
	}

	FString FormatChannel(const double Value, const FRigControlSettings& Settings)
	{
		if (Settings.ControlType != ERigControlType::Integer)
		{
			// Float rounding leaves noise (tiny values, -0.0) on values authored as zero
			return FormatReal(FMath::Abs(Value) < 1e-6 ? 0.0 : Value, /*bSinglePrecision=*/true);
		}
		return Settings.ControlEnum
			? FormatEnumValue(Settings.ControlEnum, static_cast<int64>(Value))
			: LexToString(static_cast<int64>(Value));
	}

	FString FormatControlValue(const FRigControlValue& Value, const FRigControlSettings& Settings, const FRotator* PreferredRotation = nullptr)
	{
		if (Settings.ControlType == ERigControlType::Bool)
		{
			return Value.Get<bool>() ? TEXT("True") : TEXT("False");
		}
		const TArray<TPair<FString, double>> Channels = GetControlChannels(Value, Settings, PreferredRotation);
		if (Channels.Num() == 1)
		{
			return FormatChannel(Channels[0].Value, Settings);
		}
		if (Channels.Num() == 9)
		{
			// Transforms read better grouped
			const auto Group = [&Channels, &Settings](int32 First)
			{
				return FString::Printf(TEXT("(%s, %s, %s)"), *FormatChannel(Channels[First].Value, Settings),
					*FormatChannel(Channels[First + 1].Value, Settings), *FormatChannel(Channels[First + 2].Value, Settings));
			};
			FString Out = FString::Printf(TEXT("(Translation=%s, Rotation=%s"), *Group(0), *Group(3));
			if (Settings.ControlType != ERigControlType::TransformNoScale)
			{
				Out += TEXT(", Scale=") + Group(6);
			}
			return Out + TEXT(")");
		}
		TArray<FString> Parts;
		for (const TPair<FString, double>& Channel : Channels)
		{
			Parts.Add(FormatChannel(Channel.Value, Settings));
		}
		// (Pitch, Yaw, Roll), like rotators elsewhere in the audit
		if (Settings.ControlType == ERigControlType::Rotator && Parts.Num() == 3)
		{
			Parts = { Parts[1], Parts[2], Parts[0] };
		}
		return TEXT("(") + FString::Join(Parts, TEXT(", ")) + TEXT(")");
	}

	/** Limit value of the channels with that limit enabled; empty when none is. */
	FString FormatControlLimit(const FRigControlValue& Limit, const FRigControlSettings& Settings, const bool bMinimum)
	{
		const TArray<TPair<FString, double>> Channels = GetControlChannels(Limit, Settings);
		// Rotator channels are stored (Roll, Pitch, Yaw); list them (Pitch, Yaw, Roll)
		TArray<int32> Order;
		for (int32 Index = 0; Index < Channels.Num(); ++Index)
		{
			Order.Add(Index);
		}
		if (Settings.ControlType == ERigControlType::Rotator && Order.Num() == 3)
		{
			Order = { 1, 2, 0 };
		}
		TArray<FString> Parts;
		for (const int32 Index : Order)
		{
			if (Index >= Settings.LimitEnabled.Num())
			{
				continue;
			}
			const FRigControlLimitEnabled& Enabled = Settings.LimitEnabled[Index];
			if (bMinimum ? !Enabled.bMinimum : !Enabled.bMaximum)
			{
				continue;
			}
			const FString Formatted = FormatChannel(Channels[Index].Value, Settings);
			Parts.Add(Channels[Index].Key.IsEmpty() ? Formatted : Channels[Index].Key + TEXT("=") + Formatted);
		}
		if (Parts.Num() == 1 && Channels.Num() == 1)
		{
			return Parts[0];
		}
		return Parts.Num() > 0 ? TEXT("(") + FString::Join(Parts, TEXT(", ")) + TEXT(")") : FString();
	}

	void GatherHierarchy(const URigHierarchy* Hierarchy, FControlRigAuditData& Data)
	{
		const auto ParentOf = [Hierarchy](const FRigElementKey& Key, const bool bBoneNamesOnly)
		{
			const FRigElementKey Parent = Hierarchy->GetFirstParent(Key);
			if (!Parent.IsValid())
			{
				return FString();
			}
			return EscapeCell(bBoneNamesOnly && Parent.Type == ERigElementType::Bone ? Parent.Name.ToString() : FormatElementKey(Parent));
		};

		for (const FRigElementKey& Key : Hierarchy->GetAllKeys(true, ERigElementType::Bone))
		{
			Data.Bones.Add({ EscapeCell(Key.Name.ToString()), ParentOf(Key, true) });
		}
		for (const FRigElementKey& Key : Hierarchy->GetAllKeys(true, ERigElementType::Null))
		{
			Data.Nulls.Add({ EscapeCell(Key.Name.ToString()), ParentOf(Key, false) });
		}
		for (const FRigElementKey& Key : Hierarchy->GetAllKeys(true, ERigElementType::Control))
		{
			const FRigControlElement* Control = Hierarchy->Find<FRigControlElement>(Key);
			if (!Control)
			{
				continue;
			}
			const FRigControlSettings& Settings = Control->Settings;
			FRigControlAuditData ControlData;
			ControlData.Name = EscapeCell(Key.Name.ToString());
			ControlData.Parent = ParentOf(Key, false);
			ControlData.ControlType = StaticEnum<ERigControlType>()->GetNameStringByValue(static_cast<int64>(Settings.ControlType));
			ControlData.AnimationType = StaticEnum<ERigControlAnimationType>()->GetNameStringByValue(static_cast<int64>(Settings.AnimationType));
			ControlData.bAnimatable = Settings.IsAnimatable();
			const bool bQuatTransform = Settings.ControlType == ERigControlType::Transform || Settings.ControlType == ERigControlType::TransformNoScale;
			const FRotator Preferred = bQuatTransform ? Hierarchy->GetControlPreferredRotator(Key, /*bInitial=*/true) : FRotator::ZeroRotator;
			ControlData.InitialValue = EscapeCell(FormatControlValue(Hierarchy->GetControlValue(Key, ERigControlValueType::Initial), Settings,
				bQuatTransform ? &Preferred : nullptr));
			ControlData.Minimum = EscapeCell(FormatControlLimit(Settings.MinimumValue, Settings, /*bMinimum=*/true));
			ControlData.Maximum = EscapeCell(FormatControlLimit(Settings.MaximumValue, Settings, /*bMinimum=*/false));
			Data.Controls.Add(MoveTemp(ControlData));
		}
	}

	/** The library node a graph is the contents of, or null for a top-level graph. */
	const URigVMLibraryNode* GetOwningLibraryNode(const URigVMGraph* Graph)
	{
		return Cast<URigVMLibraryNode>(Graph->GetOuter());
	}

	bool IsFunctionGraph(const URigVMGraph* Graph)
	{
		const URigVMLibraryNode* Owner = GetOwningLibraryNode(Graph);
		return Owner && Owner->GetGraph() && Owner->GetGraph()->IsA<URigVMFunctionLibrary>();
	}

	/**
	 * Heading name: the function name for function graphs, the node path
	 * ("Outer|Inner") for collapsed graphs, whose node names repeat across graphs.
	 */
	FString GetGraphLabel(const URigVMGraph* Graph)
	{
		const URigVMLibraryNode* Owner = GetOwningLibraryNode(Graph);
		if (!Owner)
		{
			return EscapeCell(Graph->GetName());
		}
		return EscapeCell(IsFunctionGraph(Graph) ? Owner->GetName() : Owner->GetNodePath(true));
	}

	/** A function input (entry pin) or output (return pin); outputs only have a default when unwired. */
	FGraphParamData MakeParam(const URigVMPin* Pin)
	{
		FGraphParamData Param;
		Param.Name = EscapeCell(Pin->GetName());
		Param.Type = Pin->GetCPPType();
		if (Pin->GetSourceLinks(true).Num() == 0)
		{
			Param.DefaultValue = EscapeCell(TruncateValue(FormatPinValue(Pin)));
		}
		return Param;
	}
}

FControlRigAuditData FControlRigAuditor::GatherData(const UControlRigBlueprint* CRBP)
{
	FControlRigAuditData Data;

	// --- Metadata ---
	Data.Name = CRBP->GetName();
	Data.Path = CRBP->GetPathName();
	Data.PackageName = CRBP->GetOutermost()->GetName();
	Data.ParentClass = CRBP->ParentClass ? CRBP->ParentClass->GetPathName() : TEXT("None");
	Data.SourceFilePath = FAuditFileUtils::GetSourceFilePath(Data.PackageName);
	Data.OutputPath = FAuditFileUtils::GetAuditOutputPath(Data.PackageName);

	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Gathering ControlRig data for %s"), *Data.Name);

	// --- Variables ---
	// The member variables themselves; a graph's variable descriptions only
	// cover the variables that graph has nodes for. Defaults come from the
	// compiled class, like Blueprint variables.
	const UClass* GeneratedClass = CRBP->Status != BS_Error ? CRBP->GeneratedClass.Get() : nullptr;
	const UObject* CDO = GeneratedClass ? GeneratedClass->GetDefaultObject(false) : nullptr;
	Data.Variables.Reserve(CRBP->NewVariables.Num());
	for (const FBPVariableDescription& Var : CRBP->NewVariables)
	{
		FVariableAuditData VarData;
		VarData.Name = EscapeCell(Var.VarName.ToString());
		// FRigVMExternalVariable's rule: public unless Disable Edit On Instance
		VarData.bInstanceEditable = !(Var.PropertyFlags & CPF_DisableEditOnInstance);
		VarData.bReadOnly = (Var.PropertyFlags & CPF_BlueprintReadOnly) != 0;
		const FProperty* Prop = GeneratedClass ? FindFProperty<FProperty>(GeneratedClass, Var.VarName) : nullptr;
		VarData.Type = EscapeCell(Prop ? GetSafeCPPType(Prop) : Var.VarType.PinCategory.ToString());
		const void* ValuePtr = Prop && CDO ? Prop->ContainerPtrToValuePtr<void>(CDO) : nullptr;
		if (ValuePtr && !HasBrokenTypeMetadata(Prop) && !IsTypeDefault(Prop, ValuePtr))
		{
			const FString Value = FormatShortValue(Prop, ValuePtr);
			if (Value != TEXT("()"))
			{
				VarData.DefaultValue = EscapeCell(TruncateValue(Value));
			}
		}
		Data.Variables.Add(MoveTemp(VarData));
	}

	URigVMGraph* DefaultModel = CRBP->GetDefaultModel();

	// --- Hierarchy ---
	if (const URigHierarchy* Hierarchy = CRBP->GetHierarchy())
	{
		GatherHierarchy(Hierarchy, Data);
	}

	// --- Graphs ---
	TArray<URigVMGraph*> AllModels = CRBP->GetAllModels();

	// Local function call sites, by function name
	TMap<FString, TArray<FString>> CallSites;
	for (const URigVMGraph* Graph : AllModels)
	{
		if (!Graph || Graph->IsA<URigVMFunctionLibrary>())
		{
			continue;
		}
		for (const URigVMNode* Node : Graph->GetNodes())
		{
			if (const URigVMFunctionReferenceNode* Ref = Cast<URigVMFunctionReferenceNode>(Node))
			{
				const FRigVMGraphFunctionHeader& Header = Ref->GetReferencedFunctionHeader();
				if (Header.LibraryPointer.HostObject.GetLongPackageName() == Data.PackageName)
				{
					CallSites.FindOrAdd(EscapeCell(Header.Name.ToString())).Add(GetGraphLabel(Graph) + TEXT(": ") + EscapeCell(Ref->GetName()));
				}
			}
		}
	}

	Data.Graphs.Reserve(AllModels.Num());

	for (URigVMGraph* Graph : AllModels)
	{
		// The function library lists the functions, each audited as its own graph.
		// A multi-input node (Add with 3+ pins) keeps its expansion in an
		// internal graph, an implementation detail of that one node.
		if (!Graph || Graph->IsA<URigVMFunctionLibrary>() || Cast<URigVMAggregateNode>(Graph->GetOuter()))
		{
			continue;
		}

		FRigVMGraphAuditData GraphData;
		GraphData.Name = GetGraphLabel(Graph);
		GraphData.bIsRootGraph = (Graph == DefaultModel);
		if (const URigVMLibraryNode* Owner = GetOwningLibraryNode(Graph))
		{
			GraphData.Kind = IsFunctionGraph(Graph) ? TEXT("Function") : TEXT("Collapsed");
			if (GraphData.Kind == TEXT("Function"))
			{
				GraphData.bIsPublic = CRBP->IsFunctionPublic(Owner->GetFName());
				GraphData.Description = EscapeCell(Owner->GetNodeDescription());
				GraphData.Category = EscapeCell(Owner->GetNodeCategory());
				GraphData.Keywords = EscapeCell(Owner->GetNodeKeywords());
				if (const TArray<FString>* Sites = CallSites.Find(GraphData.Name))
				{
					GraphData.CallSites = *Sites;
				}
			}
		}

		TMap<const URigVMNode*, TSet<FString>> RunsOn;
		TSet<const URigVMNode*> Reached;
		AnalyzeExecution(Graph, RunsOn, Reached);
		const bool bHasEvents = Graph->GetNodes().ContainsByPredicate([](const URigVMNode* Node) { return Node && Node->IsEvent(); });

		// Build node list, skipping reroute and comment nodes
		TMap<URigVMNode*, int32> NodeIdMap;
		int32 NextId = 0;

		for (URigVMNode* Node : Graph->GetNodes())
		{
			if (!Node) continue;

			if (Cast<URigVMRerouteNode>(Node) || Cast<URigVMCommentNode>(Node))
			{
				continue;
			}

			const int32 NodeId = NextId++;
			NodeIdMap.Add(Node, NodeId);

			FRigVMNodeAuditData NodeData;
			NodeData.Id = NodeId;
			NodeData.Name = EscapeCell(Node->GetName());
			NodeData.bIsMutable = Node->IsMutable();
			NodeData.bIsPure = Node->IsPure();
			NodeData.bIsEvent = Node->IsEvent();
			if (NodeData.bIsEvent)
			{
				NodeData.EventName = EscapeCell(Node->GetEventName().ToString());
			}

			// Classify by subclass
			if (const URigVMUnitNode* UnitNode = Cast<URigVMUnitNode>(Node))
			{
				NodeData.Type = TEXT("Unit");
				if (UScriptStruct* Struct = UnitNode->GetScriptStruct())
				{
					NodeData.StructPath = Struct->GetPathName();
				}
				NodeData.MethodName = UnitNode->GetMethodName().ToString();
			}
			else if (const URigVMVariableNode* VariableNode = Cast<URigVMVariableNode>(Node))
			{
				NodeData.Type = TEXT("Variable");
				NodeData.Target = EscapeCell(FString::Printf(TEXT("%s %s"),
					VariableNode->IsGetter() ? TEXT("get") : TEXT("set"), *VariableNode->GetVariableName().ToString()));
			}
			else if (const URigVMFunctionReferenceNode* Ref = Cast<URigVMFunctionReferenceNode>(Node))
			{
				NodeData.Type = TEXT("FunctionRef");
				const FRigVMGraphFunctionHeader& Header = Ref->GetReferencedFunctionHeader();
				const FString Host = Header.LibraryPointer.HostObject.GetLongPackageName();
				NodeData.Target = EscapeCell(Host == Data.PackageName
					? FString::Printf(TEXT("calls %s (local)"), *Header.Name.ToString())
					: FString::Printf(TEXT("calls %s (from %s)"), *Header.Name.ToString(), Host.IsEmpty() ? TEXT("unknown asset") : *Host));
			}
			else if (Cast<URigVMFunctionEntryNode>(Node))
			{
				NodeData.Type = TEXT("FunctionEntry");

				// Extract input parameters from the entry node's pins
				for (URigVMPin* Pin : Node->GetPins())
				{
					if (Pin && Pin->GetDirection() == ERigVMPinDirection::Output && !Pin->IsExecuteContext())
					{
						GraphData.Inputs.Add(MakeParam(Pin));
					}
				}
			}
			else if (Cast<URigVMFunctionReturnNode>(Node))
			{
				NodeData.Type = TEXT("FunctionReturn");

				// Extract output parameters from the return node's pins
				for (URigVMPin* Pin : Node->GetPins())
				{
					if (Pin && Pin->GetDirection() == ERigVMPinDirection::Input && !Pin->IsExecuteContext())
					{
						GraphData.Outputs.Add(MakeParam(Pin));
					}
				}
			}
			else if (const URigVMAggregateNode* Aggregate = Cast<URigVMAggregateNode>(Node))
			{
				// A unit with extra inputs or outputs (a 3-input Add, a 5-output
				// Sequence) is stored as a collapse node chaining copies of it
				const URigVMUnitNode* Inner = Cast<URigVMUnitNode>(Aggregate->GetFirstInnerNode());
				NodeData.Type = Inner ? TEXT("Unit") : TEXT("Other");
				if (Inner)
				{
					if (UScriptStruct* Struct = Inner->GetScriptStruct())
					{
						NodeData.StructPath = Struct->GetPathName();
					}
					NodeData.MethodName = Inner->GetMethodName().ToString();
				}
			}
			else if (Cast<URigVMCollapseNode>(Node))
			{
				NodeData.Type = TEXT("Collapse");
			}
			else
			{
				NodeData.Type = TEXT("Other");
			}

			// The return node's unwired inputs are listed as output defaults
			if (!Cast<URigVMFunctionReturnNode>(Node))
			{
				GatherNodeLiterals(Node, NodeData.PinLiterals);
			}

			if (bHasEvents && NodeData.bIsMutable && !NodeData.bIsEvent)
			{
				if (const TSet<FString>* Events = RunsOn.Find(Node))
				{
					NodeData.RunsOn = SortEvents(*Events);
				}
			}
			NodeData.bUnreachable = !Reached.Contains(Node) && !NodeData.bIsEvent
				&& !Cast<URigVMFunctionEntryNode>(Node) && !Cast<URigVMFunctionReturnNode>(Node);

			GraphData.Nodes.Add(MoveTemp(NodeData));
		}

		// --- Edges (trace through reroute nodes to find real endpoints) ---
		for (const auto& Pair : NodeIdMap)
		{
			URigVMNode* Node = Pair.Key;
			const int32 SourceId = Pair.Value;

			// Sub-pins too: a split struct output wires from its members
			for (URigVMPin* Pin : Node->GetAllPinsRecursively())
			{
				if (!Pin) continue;
				if (Pin->GetDirection() != ERigVMPinDirection::Output
					&& Pin->GetDirection() != ERigVMPinDirection::IO)
				{
					continue;
				}

				TSet<URigVMNode*> Visited;
				TArray<URigVMPin*> ResolvedPins = TraceThroughReroutes(Pin, Visited);

				for (URigVMPin* TargetPin : ResolvedPins)
				{
					URigVMNode* TargetNode = TargetPin->GetNode();
					const int32* TargetIdPtr = NodeIdMap.Find(TargetNode);
					if (!TargetIdPtr) continue;

					FRigVMEdgeAuditData Edge;
					Edge.SourceNodeId = SourceId;
					Edge.SourcePinPath = Pin->GetPinPath();
					Edge.TargetNodeId = *TargetIdPtr;
					Edge.TargetPinPath = TargetPin->GetPinPath();
					GraphData.Edges.Add(MoveTemp(Edge));
				}
			}
		}

		Data.Graphs.Add(MoveTemp(GraphData));
	}

	return Data;
}

#else // !FATHOM_HAS_CONTROLRIG_BLUEPRINT

// Stub: ControlRig header not available on this engine version.
// ControlRig assets are still audited via the generic Blueprint code path.
FControlRigAuditData FControlRigAuditor::GatherData(const UControlRigBlueprint* /*CRBP*/)
{
	return FControlRigAuditData();
}

#endif // FATHOM_HAS_CONTROLRIG_BLUEPRINT

namespace
{
	FString FormatParam(const FGraphParamData& Param)
	{
		FString Line = FString::Printf(TEXT("- %s (%s)"), *Param.Name, *Param.Type);
		if (!Param.DefaultValue.IsEmpty())
		{
			Line += TEXT(" = ") + Param.DefaultValue;
		}
		return Line + TEXT("\n");
	}

	FString ParentCell(const FString& Parent)
	{
		return Parent.IsEmpty() ? FString(TEXT("(root)")) : Parent;
	}
}

FString FControlRigAuditor::SerializeToMarkdown(const FControlRigAuditData& Data)
{
	FString Result;
	Result.Reserve(4096);

	// --- Header block ---
	Result += FString::Printf(TEXT("# %s\n"), *Data.Name);
	Result += FString::Printf(TEXT("Path: %s\n"), *Data.Path);
	Result += FString::Printf(TEXT("Parent: %s\n"), *Data.ParentClass);
	Result += TEXT("Type: ControlRig\n");

	if (!Data.SourceFilePath.IsEmpty())
	{
		Result += FString::Printf(TEXT("SourcePath: %s\n"), *FAuditFileUtils::ToProjectRelativeSourcePath(Data.SourceFilePath));
		Result += FString::Printf(TEXT("Hash: %s\n"), *FAuditFileUtils::ComputeFileHash(Data.SourceFilePath));
	}

	// --- Variables ---
	if (Data.Variables.Num() > 0)
	{
		Result += TEXT("\n## Variables\n");
		Result += TEXT("| Name | Type | Public | Default |\n");
		Result += TEXT("|------|------|--------|---------|\n");
		for (const FVariableAuditData& Var : Data.Variables)
		{
			const TCHAR* Public = !Var.bInstanceEditable ? TEXT("No") : Var.bReadOnly ? TEXT("Read-only") : TEXT("Yes");
			Result += FString::Printf(TEXT("| %s | %s | %s | %s |\n"), *Var.Name, *Var.Type, Public, *Var.DefaultValue);
		}
	}

	// --- Hierarchy ---
	if (Data.Controls.Num() > 0 || Data.Nulls.Num() > 0 || Data.Bones.Num() > 0)
	{
		Result += TEXT("\n## Hierarchy\n");
		if (Data.Controls.Num() > 0)
		{
			Result += TEXT("\n### Controls\n");
			Result += TEXT("| Name | Parent | Type | Animation Type | Animatable | Initial | Min | Max |\n");
			Result += TEXT("|------|--------|------|----------------|------------|---------|-----|-----|\n");
			for (const FRigControlAuditData& Control : Data.Controls)
			{
				Result += FString::Printf(TEXT("| %s | %s | %s | %s | %s | %s | %s | %s |\n"),
					*Control.Name, *ParentCell(Control.Parent), *Control.ControlType, *Control.AnimationType,
					Control.bAnimatable ? TEXT("Yes") : TEXT("No"), *Control.InitialValue, *Control.Minimum, *Control.Maximum);
			}
		}
		for (const auto& Section : { TPair<const TCHAR*, const TArray<FRigElementAuditData>*>(TEXT("Nulls"), &Data.Nulls),
			TPair<const TCHAR*, const TArray<FRigElementAuditData>*>(TEXT("Bones"), &Data.Bones) })
		{
			if (Section.Value->Num() == 0)
			{
				continue;
			}
			Result += FString::Printf(TEXT("\n### %s\n"), Section.Key);
			Result += TEXT("| Name | Parent |\n");
			Result += TEXT("|------|--------|\n");
			for (const FRigElementAuditData& Element : *Section.Value)
			{
				Result += FString::Printf(TEXT("| %s | %s |\n"), *Element.Name, *ParentCell(Element.Parent));
			}
		}
	}

	// --- Graphs ---
	for (const FRigVMGraphAuditData& Graph : Data.Graphs)
	{
		Result += FString::Printf(TEXT("\n## %s: %s\n"), *Graph.Kind, *Graph.Name);

		if (Graph.bIsRootGraph)
		{
			Result += TEXT("(root graph)\n");
		}

		if (Graph.Kind == TEXT("Function"))
		{
			Result += FString::Printf(TEXT("Access: %s\n"), Graph.bIsPublic ? TEXT("Public") : TEXT("Private"));
			if (!Graph.Description.IsEmpty()) Result += FString::Printf(TEXT("Description: %s\n"), *Graph.Description);
			if (!Graph.Category.IsEmpty()) Result += FString::Printf(TEXT("Category: %s\n"), *Graph.Category);
			if (!Graph.Keywords.IsEmpty()) Result += FString::Printf(TEXT("Keywords: %s\n"), *Graph.Keywords);
			Result += Graph.CallSites.Num() > 0
				? FString::Printf(TEXT("Call sites (%d): %s\n"), Graph.CallSites.Num(), *FString::Join(Graph.CallSites, TEXT(", ")))
				: FString(TEXT("Call sites: none in this asset\n"));
		}

		// Signature (inputs/outputs)
		if (Graph.Inputs.Num() > 0)
		{
			Result += TEXT("\n### Inputs\n");
			for (const FGraphParamData& Param : Graph.Inputs)
			{
				Result += FormatParam(Param);
			}
		}

		if (Graph.Outputs.Num() > 0)
		{
			Result += TEXT("\n### Outputs\n");
			for (const FGraphParamData& Param : Graph.Outputs)
			{
				Result += FormatParam(Param);
			}
		}

		// Nodes
		if (Graph.Nodes.Num() > 0)
		{
			Result += TEXT("\n### Nodes\n");
			Result += TEXT("| Id | Type | Name | Details |\n");
			Result += TEXT("|----|------|------|---------|\n");
			for (const FRigVMNodeAuditData& Node : Graph.Nodes)
			{
				TArray<FString> Details;
				if (!Node.StructPath.IsEmpty())
				{
					Details.Add(Node.StructPath);
				}
				if (Node.bIsEvent)
				{
					Details.Add(Node.EventName.IsEmpty() ? FString(TEXT("event")) : TEXT("event ") + Node.EventName);
				}
				if (Node.bIsMutable)
				{
					Details.Add(TEXT("mutable"));
				}
				if (Node.bIsPure)
				{
					Details.Add(TEXT("pure"));
				}
				if (!Node.Target.IsEmpty())
				{
					Details.Add(Node.Target);
				}
				if (Node.RunsOn.Num() > 0)
				{
					Details.Add(TEXT("runs on ") + FString::Join(Node.RunsOn, TEXT(" + ")));
				}
				if (Node.bUnreachable)
				{
					Details.Add(TEXT("unreachable"));
				}
				for (const FDefaultInputData& Literal : Node.PinLiterals)
				{
					Details.Add(FString::Printf(TEXT("%s=%s"), *Literal.Name, *Literal.Value));
				}

				Result += FString::Printf(TEXT("| %d | %s | %s | %s |\n"),
					Node.Id, *Node.Type, *Node.Name, *FString::Join(Details, TEXT(", ")));
			}
		}

		// Edges
		if (Graph.Edges.Num() > 0)
		{
			Result += TEXT("\n### Edges\n");
			for (const FRigVMEdgeAuditData& Edge : Graph.Edges)
			{
				Result += FString::Printf(TEXT("%d.%s -> %d.%s\n"),
					Edge.SourceNodeId, *Edge.SourcePinPath,
					Edge.TargetNodeId, *Edge.TargetPinPath);
			}
		}
	}

	return Result;
}
