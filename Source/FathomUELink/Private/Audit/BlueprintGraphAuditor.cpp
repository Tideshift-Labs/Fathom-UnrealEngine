#include "Audit/BlueprintGraphAuditor.h"

#include "Audit/AuditHelpers.h"
#include "Audit/AuditFileUtils.h"
#include "FathomUELinkModule.h"
#include "AnimGraphNode_Base.h"
#include "AnimGraphNode_StateMachineBase.h"
#include "AnimGraphNode_TransitionResult.h"
#include "AnimStateAliasNode.h"
#include "AnimStateConduitNode.h"
#include "AnimStateEntryNode.h"
#include "AnimStateNode.h"
#include "AnimStateTransitionNode.h"
#include "AnimationGraphSchema.h"
#include "AnimationStateMachineGraph.h"
#include "AnimationTransitionGraph.h"
#include "K2Node_AnimGetter.h"
#include "K2Node_BreakStruct.h"
#include "K2Node_CallArrayFunction.h"
#include "K2Node_GetArrayItem.h"
#include "Kismet/KismetMathLibrary.h"

#include "Animation/AnimInstance.h"
#include "Animation/AnimNodeBase.h"
#include "Animation/AnimNodeFunctionRef.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "Engine/Blueprint.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/TimelineTemplate.h"
#include "K2Node_CallFunction.h"
#include "K2Node_Composite.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_Event.h"
#include "K2Node_MacroInstance.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "K2Node_IfThenElse.h"
#include "K2Node_ExecutionSequence.h"
#include "K2Node_Knot.h"
#include "K2Node_Timeline.h"
#include "K2Node_Tunnel.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "UObject/StructOnScope.h"
#include "Internationalization/Text.h"
#include "StructUtils/InstancedStruct.h"
#include "StructUtils/PropertyBag.h"
#include <cstdio>
#include "UObject/UnrealType.h"
#include "WidgetBlueprint.h"
#include "Blueprint/WidgetTree.h"
#include "Components/NamedSlotInterface.h"
#include "Components/Widget.h"
#include "Components/PanelWidget.h"

// ============================================================================
// Internal helpers (Blueprint-graph-specific)
// ============================================================================

namespace
{
	/**
	 * Follow pin connections through UK2Node_Knot reroute nodes to find real
	 * endpoints. Pin is the original walking pin (an output pin when called
	 * from edge enumeration); we walk downstream through knot chains.
	 *
	 * To continue downstream past a knot we need the knot's same-direction
	 * pin (matching Pin->Direction): for an Output Pin, the knot's Output
	 * pin, whose own LinkedTo gives the next downstream input pins. Picking
	 * the opposite direction would walk back upstream and produce self-edges.
	 */
	TArray<UEdGraphPin*> TraceThroughKnots(UEdGraphPin* Pin, TSet<UEdGraphNode*>& Visited)
	{
		TArray<UEdGraphPin*> Result;
		for (UEdGraphPin* Linked : Pin->LinkedTo)
		{
			// Corrupted/partially-loaded graphs can hold null or orphaned
			// pin links. GetOwningNode() would check()-fail on a null owner.
			if (!Linked)
			{
				continue;
			}
			UEdGraphNode* Owner = Linked->GetOwningNodeUnchecked();
			if (!Owner)
			{
				continue;
			}
			if (UK2Node_Knot* Knot = Cast<UK2Node_Knot>(Owner))
			{
				// Guard against cyclic knot chains (corrupted graphs)
				bool bAlreadyVisited = false;
				Visited.Add(Knot, &bAlreadyVisited);
				if (bAlreadyVisited)
				{
					continue;
				}

				// Recurse from the knot's same-direction pin to continue downstream.
				for (UEdGraphPin* KnotPin : Knot->Pins)
				{
					if (!KnotPin || KnotPin->Direction != Pin->Direction)
					{
						continue;
					}
					Result.Append(TraceThroughKnots(KnotPin, Visited));
				}
			}
			else
			{
				Result.Add(Linked);
			}
		}
		return Result;
	}

	/** Returns true if a node has no exec pins (i.e. it is a pure node). */
	bool IsNodePure(const UEdGraphNode* Node)
	{
		for (const UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
			{
				return false;
			}
		}
		return true;
	}

	/**
	 * Collect every UPROPERTY of an anim graph node's inner FAnimNode_* struct
	 * that differs from the struct's defaults, editable or not. Skipped: fields
	 * currently exposed as pins (rendered as pin defaults, wires, or bindings),
	 * pose links (compiler-assigned link IDs), node function refs (rendered
	 * as OnX=), _DEPRECATED fields, which can keep stale pre-upgrade values
	 * that no longer take effect, and transient fields, which are never saved.
	 */
	void GatherAnimNodeProperties(const UAnimGraphNode_Base* AnimNode, TArray<FDefaultInputData>& Out)
	{
		const FStructProperty* NodeProp = AnimNode->GetFNodeProperty();
		if (!NodeProp || !NodeProp->Struct)
		{
			return;
		}
		const UScriptStruct* NodeStruct = NodeProp->Struct;
		const void* NodeMemory = NodeProp->ContainerPtrToValuePtr<void>(AnimNode);

		TSet<FName> PinnedProperties;
		for (const FOptionalPinFromProperty& OptionalPin : AnimNode->ShowPinForProperties)
		{
			if (OptionalPin.bShowPin)
			{
				PinnedProperties.Add(OptionalPin.PropertyName);
			}
		}

		const FStructOnScope Defaults(NodeStruct);

		for (TFieldIterator<FProperty> PropIt(NodeStruct); PropIt; ++PropIt)
		{
			const FProperty* Prop = *PropIt;

			// Transient fields are never saved, so they hold runtime state, not settings
			if (Prop->HasAnyPropertyFlags(CPF_Deprecated | CPF_Transient))
			{
				continue;
			}
			if (PinnedProperties.Contains(Prop->GetFName()))
			{
				continue;
			}
			if (const FStructProperty* StructProp = CastField<FStructProperty>(Prop))
			{
				if (StructProp->Struct && StructProp->Struct->IsChildOf(FPoseLinkBase::StaticStruct()))
				{
					continue;
				}
				// FAnimNode_Base's Initial/BecomeRelevant/Update function refs are
				// mirrored from the graph node and rendered as OnX= node functions
				if (StructProp->Struct == StaticStruct<FAnimNodeFunctionRef>())
				{
					continue;
				}
			}
			if (FathomAuditHelpers::HasBrokenTypeMetadata(Prop))
			{
				continue;
			}

			for (int32 Index = 0; Index < Prop->ArrayDim; ++Index)
			{
				const void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(NodeMemory, Index);
				const void* DefaultPtr = Prop->ContainerPtrToValuePtr<void>(Defaults.GetStructMemory(), Index);
				if (Prop->Identical(ValuePtr, DefaultPtr))
				{
					continue;
				}

				// Delta export against the default keeps struct values to the changed fields.
				FString Exported;
				Prop->ExportTextItem_Direct(Exported, ValuePtr, DefaultPtr, nullptr, PPF_None);
				Exported = FathomAuditHelpers::CleanExportedValue(Exported);
				// Rendered inside a Markdown table cell.
				Exported.ReplaceInline(TEXT("|"), TEXT("\\|"));
				Exported.ReplaceInline(TEXT("\r"), TEXT(""));
				Exported.ReplaceInline(TEXT("\n"), TEXT(" "));

				FDefaultInputData Entry;
				Entry.Name = Prop->ArrayDim > 1
					? FString::Printf(TEXT("%s[%d]"), *Prop->GetName(), Index)
					: Prop->GetName();
				Entry.Value = MoveTemp(Exported);
				Out.Add(MoveTemp(Entry));
			}
		}
	}

	/**
	 * Collect the bound pins of an anim graph node (the pin "bind" dropdown,
	 * i.e. property access). The binding map lives on the node's Binding
	 * subobject. UAnimGraphNodeBinding is declared in AnimGraph's Internal
	 * headers, which UBT does not expose to project plugins, and its default
	 * subclass is Private, so both are reached by reflection: the "Binding"
	 * object property, then any FName -> FAnimGraphNodePropertyBinding map on
	 * it. Pre-5.1 PropertyBindings_DEPRECATED data is migrated into Binding by
	 * UAnimGraphNode_Base::Serialize on load.
	 */
	void GatherAnimNodeBindings(const UAnimGraphNode_Base* AnimNode, TArray<FDefaultInputData>& Out)
	{
		static const FObjectProperty* BindingProp =
			FindFProperty<FObjectProperty>(UAnimGraphNode_Base::StaticClass(), TEXT("Binding"));
		const UObject* Binding = BindingProp ? BindingProp->GetObjectPropertyValue_InContainer(AnimNode) : nullptr;
		if (!Binding)
		{
			return;
		}

		for (TFieldIterator<FMapProperty> PropIt(Binding->GetClass()); PropIt; ++PropIt)
		{
			const FMapProperty* MapProp = *PropIt;
			const FStructProperty* ValueProp = CastField<FStructProperty>(MapProp->ValueProp);
			if (!CastField<FNameProperty>(MapProp->KeyProp) || !ValueProp
				|| ValueProp->Struct != FAnimGraphNodePropertyBinding::StaticStruct())
			{
				continue;
			}

			using FBindingMap = TMap<FName, FAnimGraphNodePropertyBinding>;
			const FBindingMap& Bindings = *MapProp->ContainerPtrToValuePtr<FBindingMap>(Binding);
			for (const TPair<FName, FAnimGraphNodePropertyBinding>& Pair : Bindings)
			{
				const FAnimGraphNodePropertyBinding& B = Pair.Value;
				if (!B.bIsBound)
				{
					continue;
				}

				FString Source = FString::Join(B.PropertyPath, TEXT("."));
				if (Source.IsEmpty())
				{
					Source = B.PathAsText.ToString();
				}
				if (B.Type == EAnimGraphNodePropertyBindingType::Function)
				{
					Source += TEXT(" (function)");
				}
				if (B.bIsPromotion)
				{
					Source += FString::Printf(TEXT(" (promoted from %s)"),
						*FAuditFileUtils::GetVariableTypeString(B.PromotedPinType));
				}
				if (B.bOnlyUpdateWhenActive)
				{
					Source += TEXT(" (only when active)");
				}
				if (!B.CompiledContext.IsEmpty())
				{
					Source += FString::Printf(TEXT(" (context: %s)"), *B.CompiledContext.ToString());
				}
				Source.ReplaceInline(TEXT("|"), TEXT("\\|"));

				FDefaultInputData Entry;
				Entry.Name = Pair.Key.ToString();
				Entry.Value = MoveTemp(Source);
				Out.Add(MoveTemp(Entry));
			}
		}
	}

	/** Collect the node functions (OnInitialUpdate / OnBecomeRelevant / OnUpdate) of an anim graph node. */
	void GatherAnimNodeFunctions(const UAnimGraphNode_Base* AnimNode, TArray<FDefaultInputData>& Out)
	{
		const auto Add = [&Out](const TCHAR* Label, const FMemberReference& Ref)
		{
			const FName FunctionName = Ref.GetMemberName();
			if (!FunctionName.IsNone())
			{
				Out.Add({ Label, FunctionName.ToString() });
			}
		};
		Add(TEXT("OnInitialUpdate"), AnimNode->InitialUpdateFunction);
		Add(TEXT("OnBecomeRelevant"), AnimNode->BecomeRelevantFunction);
		Add(TEXT("OnUpdate"), AnimNode->UpdateFunction);
	}

	/** Heading label for a sub-graph, from the node that owns it. */
	FString GetSubGraphKind(const UEdGraphNode* Owner)
	{
		if (Cast<UK2Node_Composite>(Owner)) return TEXT("Collapsed");
		if (Cast<UAnimGraphNode_StateMachineBase>(Owner)) return TEXT("State Machine");
		if (Cast<UAnimStateNode>(Owner)) return TEXT("State");
		if (Cast<UAnimStateConduitNode>(Owner)) return TEXT("Conduit");
		if (Cast<UAnimStateTransitionNode>(Owner)) return TEXT("Transition");
		return TEXT("Sub-graph");
	}

	/** Escape a value rendered inside a Markdown table cell or a one-line list. */
	FString EscapeCell(FString Value)
	{
		Value.ReplaceInline(TEXT("|"), TEXT("\\|"));
		Value.ReplaceInline(TEXT("\r"), TEXT(""));
		Value.ReplaceInline(TEXT("\n"), TEXT(" "));
		return Value;
	}

	FString JoinSettings(const TArray<FDefaultInputData>& Settings)
	{
		FString Out;
		for (const FDefaultInputData& Setting : Settings)
		{
			if (!Out.IsEmpty()) Out += TEXT(", ");
			Out += FString::Printf(TEXT("%s=%s"), *Setting.Name, *Setting.Value);
		}
		return Out;
	}

	/**
	 * GetPreviousState / GetNextState / GetTransitionList index Pins[0] and
	 * Pins[1] unchecked; corrupted assets can have fewer pins.
	 */
	bool HasStatePins(const UEdGraphNode* Node)
	{
		if (Node->Pins.Num() < 2 || !Node->Pins[0] || !Node->Pins[1])
		{
			return false;
		}
		// They also dereference every LinkedTo entry
		for (const UEdGraphPin* Pin : { Node->Pins[0], Node->Pins[1] })
		{
			for (const UEdGraphPin* Linked : Pin->LinkedTo)
			{
				if (!Linked || !Linked->GetOwningNodeUnchecked())
				{
					return false;
				}
			}
		}
		return true;
	}

	/**
	 * "A to B" for a transition ("A <-> B" when bidirectional). The node title
	 * is the shared rule name when rules are shared, which hides the endpoints.
	 */
	FString GetTransitionLabel(const UAnimStateTransitionNode* Transition)
	{
		const UAnimStateNodeBase* Prev = HasStatePins(Transition) ? Transition->GetPreviousState() : nullptr;
		const UAnimStateNodeBase* Next = HasStatePins(Transition) ? Transition->GetNextState() : nullptr;
		if (Prev && Next)
		{
			return FString::Printf(TEXT("%s %s %s"), *Prev->GetStateName(),
				Transition->Bidirectional ? TEXT("<->") : TEXT("to"), *Next->GetStateName());
		}
		return Transition->GetNodeTitle(ENodeTitleType::ListView).ToString();
	}

	/** Value of a state machine node setting: asset paths, enum display names, short floats. */
	FString FormatNodeSetting(const FProperty* Prop, const void* ValuePtr, const void* DefaultPtr)
	{
		if (const FObjectPropertyBase* ObjectProp = CastField<FObjectPropertyBase>(Prop))
		{
			const UObject* Object = ObjectProp->GetObjectPropertyValue(ValuePtr);
			return Object ? Object->GetPathName() : TEXT("None");
		}
		if (const FFloatProperty* FloatProp = CastField<FFloatProperty>(Prop))
		{
			return FString::Printf(TEXT("%g"), FloatProp->GetPropertyValue(ValuePtr));
		}
		if (const FDoubleProperty* DoubleProp = CastField<FDoubleProperty>(Prop))
		{
			return FString::Printf(TEXT("%g"), DoubleProp->GetPropertyValue(ValuePtr));
		}
		const UEnum* Enum = nullptr;
		int64 EnumValue = 0;
		if (const FEnumProperty* EnumProp = CastField<FEnumProperty>(Prop))
		{
			Enum = EnumProp->GetEnum();
			EnumValue = EnumProp->GetUnderlyingProperty()->GetSignedIntPropertyValue(ValuePtr);
		}
		else if (const FByteProperty* ByteProp = CastField<FByteProperty>(Prop))
		{
			Enum = ByteProp->Enum;
			EnumValue = ByteProp->GetPropertyValue(ValuePtr);
		}
		if (Enum)
		{
			return Enum->GetDisplayNameTextByValue(EnumValue).ToString();
		}
		FString Exported;
		Prop->ExportTextItem_Direct(Exported, ValuePtr, DefaultPtr, nullptr, PPF_None);
		return FathomAuditHelpers::CleanExportedValue(Exported);
	}

	/** True when a value equals a freshly initialized one of its type (zero, or a struct's own defaults). */
	bool IsTypeDefault(const FProperty* Prop, const void* ValuePtr)
	{
		void* Fresh = FMemory::Malloc(Prop->GetSize(), Prop->GetMinAlignment());
		Prop->InitializeValue(Fresh);
		const bool bDefault = Prop->Identical(ValuePtr, Fresh);
		Prop->DestroyValue(Fresh);
		FMemory::Free(Fresh);
		return bDefault;
	}

	constexpr int32 MaxShortValueLen = 120;

	FString TruncateValue(FString Value)
	{
		if (Value.Len() > MaxShortValueLen)
		{
			int32 Keep = MaxShortValueLen - 3;
			// Do not split a UTF-16 surrogate pair
			const TCHAR Last = Value[Keep - 1];
			if (Last >= 0xD800 && Last <= 0xDBFF)
			{
				--Keep;
			}
			Value.LeftInline(Keep);
			Value += TEXT("...");
		}
		return Value;
	}

	/**
	 * Shortest text that reads back as the same value (1.1, not 1.100000;
	 * 1e-07 is kept rather than rounded to 0), with ".0" on whole numbers.
	 */
	FString FormatReal(const double Value, const bool bSinglePrecision)
	{
		// printf spells these differently per platform
		if (FMath::IsNaN(Value))
		{
			return TEXT("nan");
		}
		if (!FMath::IsFinite(Value))
		{
			return Value < 0 ? TEXT("-inf") : TEXT("inf");
		}
		ANSICHAR Buffer[40];
		int32 Precision = 1;
		for (; Precision <= 17; ++Precision)
		{
			snprintf(Buffer, sizeof(Buffer), "%.*g", Precision, Value);
			const double Parsed = FCStringAnsi::Atod(Buffer);
			if (bSinglePrecision ? static_cast<float>(Parsed) == static_cast<float>(Value) : Parsed == Value)
			{
				break;
			}
		}
		// %g switches to exponent form once the integer digits exceed the
		// precision (10 prints as 1e+01). Keep fixed form below 1e16 (1e9 for
		// floats, past which fixed form only shows float noise).
		const double Magnitude = FMath::Abs(Value);
		if (Magnitude >= 1.0 && Magnitude < (bSinglePrecision ? 1e9 : 1e16))
		{
			// Counted, not log10, which can land just under a power of ten
			int32 IntegerDigits = 1;
			for (double Power = 10.0; Magnitude >= Power && IntegerDigits < 17; Power *= 10.0)
			{
				++IntegerDigits;
			}
			snprintf(Buffer, sizeof(Buffer), "%.*g", FMath::Max(FMath::Min(Precision, 17), IntegerDigits), Value);
		}
		FString Out(ANSI_TO_TCHAR(Buffer));
		// printf follows the C locale; keep the output the same on every machine
		Out.ReplaceCharInline(TEXT(','), TEXT('.'));
		if (!Out.Contains(TEXT(".")) && !Out.Contains(TEXT("e")))
		{
			Out += TEXT(".0");
		}
		return Out;
	}

	/** Display name, falling back to the entry name and then the number for values not in the enum. */
	FString FormatEnumValue(const UEnum* Enum, const int64 Value)
	{
		// Source string, so the audit does not depend on the editor language
		const FText DisplayName = Enum->GetDisplayNameTextByValue(Value);
		const FString* Source = FTextInspector::GetSourceString(DisplayName);
		FString Name = Source ? *Source : DisplayName.ToString();
		if (Name.IsEmpty())
		{
			Name = Enum->GetNameStringByValue(Value);
		}
		return Name.IsEmpty() ? LexToString(Value) : Name;
	}

	/** Quoted, with quotes, backslashes and line breaks escaped so the value stays on one line. */
	FString QuoteString(const FString& Value)
	{
		static const TArray<TCHAR> Escaped = { TEXT('\\'), TEXT('"'), TEXT('\n'), TEXT('\r') };
		return TEXT("\"") + Value.ReplaceCharWithEscapedChar(&Escaped) + TEXT("\"");
	}

	FString FormatShortValue(const FProperty* Prop, const void* ValuePtr);

	/**
	 * (Field=Value, ...) over the fields that differ from the struct's own
	 * defaults. Vectors and rotators are tuples; instanced structs print their
	 * inner type, property bags all their fields.
	 */
	FString FormatShortStruct(const UScriptStruct* Struct, const void* StructPtr)
	{
		const auto Tuple = [](std::initializer_list<double> Values)
		{
			FString Out = TEXT("(");
			for (const double Value : Values)
			{
				if (Out.Len() > 1) Out += TEXT(", ");
				Out += FormatReal(Value, /*bSinglePrecision=*/false);
			}
			return Out + TEXT(")");
		};
		if (Struct == TBaseStructure<FVector>::Get())
		{
			const FVector& V = *static_cast<const FVector*>(StructPtr);
			return Tuple({ V.X, V.Y, V.Z });
		}
		if (Struct == TBaseStructure<FVector2D>::Get())
		{
			const FVector2D& V = *static_cast<const FVector2D*>(StructPtr);
			return Tuple({ V.X, V.Y });
		}
		if (Struct == TBaseStructure<FRotator>::Get())
		{
			const FRotator& R = *static_cast<const FRotator*>(StructPtr);
			return Tuple({ R.Pitch, R.Yaw, R.Roll });
		}
		// Dynamic-schema wrappers keep their contents outside reflected fields
		if (Struct == FInstancedStruct::StaticStruct())
		{
			const FInstancedStruct& Instanced = *static_cast<const FInstancedStruct*>(StructPtr);
			const UScriptStruct* Inner = Instanced.GetScriptStruct();
			return Inner ? Inner->GetName() + FormatShortStruct(Inner, Instanced.GetMemory()) : FString(TEXT("None"));
		}
		const UScriptStruct* FieldStruct = Struct;
		const void* FieldMemory = StructPtr;
		const bool bBag = Struct == FInstancedPropertyBag::StaticStruct();
		if (bBag)
		{
			const FConstStructView View = static_cast<const FInstancedPropertyBag*>(StructPtr)->GetValue();
			FieldStruct = View.GetScriptStruct();
			FieldMemory = View.GetMemory();
			if (!FieldStruct || !FieldMemory)
			{
				return TEXT("()");
			}
		}
		if (FieldStruct->GetStructureSize() <= 0)
		{
			return TEXT("()");
		}

		const FStructOnScope Defaults(FieldStruct);
		FString Out = TEXT("(");
		for (TFieldIterator<FProperty> FieldIt(FieldStruct); FieldIt && Out.Len() <= MaxShortValueLen; ++FieldIt)
		{
			const FProperty* Field = *FieldIt;
			// Transient fields are derived, never saved (a tag container's ParentTags)
			if (Field->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated) || FathomAuditHelpers::HasBrokenTypeMetadata(Field))
			{
				continue;
			}
			for (int32 Index = 0; Index < Field->ArrayDim; ++Index)
			{
				const void* FieldValue = Field->ContainerPtrToValuePtr<void>(FieldMemory, Index);
				// A bag's own struct carries no meaningful defaults, so all its fields are listed
				if (!bBag && Field->Identical(FieldValue, Field->ContainerPtrToValuePtr<void>(Defaults.GetStructMemory(), Index)))
				{
					continue;
				}
				const FString FieldText = FormatShortValue(Field, FieldValue);
				// A nested struct that differs only in transient fields
				if (!bBag && FieldText == TEXT("()"))
				{
					continue;
				}
				if (Out.Len() > 1) Out += TEXT(", ");
				Out += Field->GetAuthoredName();
				if (Field->ArrayDim > 1)
				{
					Out += FString::Printf(TEXT("[%d]"), Index);
				}
				Out += TEXT("=") + FieldText;
			}
		}
		return Out + TEXT(")");
	}

	/**
	 * One-line value for a table cell: numbers, True/False, enum display names,
	 * vectors and rotators as tuples, object refs as paths, strings quoted,
	 * structs as (Field=Value, ...), containers as [a, b] and {k: v}.
	 * Containers stop adding elements once past the length cap; the caller
	 * truncates.
	 */
	FString FormatShortValue(const FProperty* Prop, const void* ValuePtr)
	{
		if (FathomAuditHelpers::HasBrokenTypeMetadata(Prop))
		{
			return TEXT("(unavailable)");
		}
		if (const FBoolProperty* BoolProp = CastField<FBoolProperty>(Prop))
		{
			return BoolProp->GetPropertyValue(ValuePtr) ? TEXT("True") : TEXT("False");
		}
		if (const FFloatProperty* FloatProp = CastField<FFloatProperty>(Prop))
		{
			return FormatReal(FloatProp->GetPropertyValue(ValuePtr), /*bSinglePrecision=*/true);
		}
		if (const FDoubleProperty* DoubleProp = CastField<FDoubleProperty>(Prop))
		{
			return FormatReal(DoubleProp->GetPropertyValue(ValuePtr), /*bSinglePrecision=*/false);
		}
		if (const FEnumProperty* EnumProp = CastField<FEnumProperty>(Prop))
		{
			return FormatEnumValue(EnumProp->GetEnum(), EnumProp->GetUnderlyingProperty()->GetSignedIntPropertyValue(ValuePtr));
		}
		if (const FByteProperty* ByteProp = CastField<FByteProperty>(Prop); ByteProp && ByteProp->Enum)
		{
			return FormatEnumValue(ByteProp->Enum, ByteProp->GetPropertyValue(ValuePtr));
		}
		if (const FSoftObjectProperty* SoftProp = CastField<FSoftObjectProperty>(Prop))
		{
			const FSoftObjectPath Path = SoftProp->GetPropertyValue(ValuePtr).ToSoftObjectPath();
			return Path.IsNull() ? FString(TEXT("None")) : Path.ToString();
		}
		if (const FObjectPropertyBase* ObjectProp = CastField<FObjectPropertyBase>(Prop))
		{
			const UObject* Object = ObjectProp->GetObjectPropertyValue(ValuePtr);
			if (!Object)
			{
				return TEXT("None");
			}
			// An instanced subobject's path is the transient CDO path; its class says more
			if (!Object->IsA<UClass>() && !Object->HasAnyFlags(RF_ClassDefaultObject) && Object->IsTemplate(RF_ClassDefaultObject))
			{
				return Object->GetClass()->GetName() + TEXT(" (instanced)");
			}
			return Object->GetPathName();
		}
		if (const FStrProperty* StrProp = CastField<FStrProperty>(Prop))
		{
			return QuoteString(StrProp->GetPropertyValue(ValuePtr));
		}
		if (const FTextProperty* TextProp = CastField<FTextProperty>(Prop))
		{
			// Source string, so the audit does not depend on the editor language
			const FText& Text = TextProp->GetPropertyValue(ValuePtr);
			const FString* Source = FTextInspector::GetSourceString(Text);
			return QuoteString(Source ? *Source : Text.ToString());
		}
		if (const FStructProperty* StructProp = CastField<FStructProperty>(Prop))
		{
			return FormatShortStruct(StructProp->Struct, ValuePtr);
		}
		if (const FArrayProperty* ArrayProp = CastField<FArrayProperty>(Prop))
		{
			FScriptArrayHelper Helper(ArrayProp, ValuePtr);
			FString Out = TEXT("[");
			for (int32 Index = 0; Index < Helper.Num() && Out.Len() <= MaxShortValueLen; ++Index)
			{
				if (Index > 0) Out += TEXT(", ");
				Out += FormatShortValue(ArrayProp->Inner, Helper.GetRawPtr(Index));
			}
			return Out + TEXT("]");
		}
		if (const FSetProperty* SetProp = CastField<FSetProperty>(Prop))
		{
			FScriptSetHelper Helper(SetProp, ValuePtr);
			FString Out = TEXT("[");
			for (FScriptSetHelper::FIterator It(Helper); It && Out.Len() <= MaxShortValueLen; ++It)
			{
				if (Out.Len() > 1) Out += TEXT(", ");
				Out += FormatShortValue(SetProp->ElementProp, Helper.GetElementPtr(It));
			}
			return Out + TEXT("]");
		}
		if (const FMapProperty* MapProp = CastField<FMapProperty>(Prop))
		{
			FScriptMapHelper Helper(MapProp, ValuePtr);
			FString Out = TEXT("{");
			for (FScriptMapHelper::FIterator It(Helper); It && Out.Len() <= MaxShortValueLen; ++It)
			{
				if (Out.Len() > 1) Out += TEXT(", ");
				Out += FormatShortValue(MapProp->KeyProp, Helper.GetKeyPtr(It)) + TEXT(": ")
					+ FormatShortValue(MapProp->ValueProp, Helper.GetValuePtr(It));
			}
			return Out + TEXT("}");
		}
		FString Exported;
		Prop->ExportTextItem_Direct(Exported, ValuePtr, nullptr, nullptr, PPF_None);
		return FathomAuditHelpers::CleanExportedValue(Exported);
	}

	/**
	 * Details-panel settings of a state machine node (state, conduit, transition,
	 * alias) that differ from the class defaults. Read by reflection so fields
	 * that differ between engine versions need no guards. Notify events (state
	 * entered/left/fully blended, transition start/end/interrupt) print their
	 * custom event name, the blend profile wrapper prints the profile's path.
	 */
	void GatherStateNodeSettings(const UAnimStateNodeBase* Node, TArray<FDefaultInputData>& Out)
	{
		const UObject* Defaults = Node->GetClass()->GetDefaultObject();
		for (TFieldIterator<FProperty> PropIt(Node->GetClass()); PropIt; ++PropIt)
		{
			const FProperty* Prop = *PropIt;
			const UClass* Owner = Prop->GetOwnerClass();
			if (!Owner || !Owner->IsChildOf(UAnimStateNodeBase::StaticClass()))
			{
				continue;
			}
			if (!Prop->HasAnyPropertyFlags(CPF_Edit) || Prop->HasAnyPropertyFlags(CPF_Deprecated))
			{
				continue;
			}
			if (FathomAuditHelpers::HasBrokenTypeMetadata(Prop))
			{
				continue;
			}
			const void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(Node);
			const void* DefaultPtr = Prop->ContainerPtrToValuePtr<void>(Defaults);
			if (Prop->Identical(ValuePtr, DefaultPtr))
			{
				continue;
			}

			FDefaultInputData Entry;
			Entry.Name = Prop->GetName();
			if (const FStructProperty* StructProp = CastField<FStructProperty>(Prop))
			{
				const FNameProperty* NotifyNameProp = FindFProperty<FNameProperty>(StructProp->Struct, TEXT("NotifyName"));
				const FObjectPropertyBase* ProfileProp = FindFProperty<FObjectPropertyBase>(StructProp->Struct, TEXT("BlendProfile"));
				if (NotifyNameProp)
				{
					// Unset events still differ from the CDO by their per-node Guid
					const FName NotifyName = NotifyNameProp->GetPropertyValue_InContainer(ValuePtr);
					if (NotifyName.IsNone())
					{
						continue;
					}
					Entry.Value = NotifyName.ToString();
				}
				else if (ProfileProp)
				{
					if (const UObject* Profile = ProfileProp->GetObjectPropertyValue_InContainer(ValuePtr))
					{
						Entry.Name = TEXT("BlendProfile");
						Entry.Value = Profile->GetPathName();
					}
				}
			}
			if (Entry.Value.IsEmpty())
			{
				Entry.Value = FormatNodeSetting(Prop, ValuePtr, DefaultPtr);
			}
			Entry.Value = EscapeCell(MoveTemp(Entry.Value));
			Out.Add(MoveTemp(Entry));
		}
	}

	/**
	 * Constant value ("true" / "false") of a rule graph's result, or empty when
	 * the result pin is wired or bound.
	 */
	FString GetConstantRuleResult(UEdGraph* RuleGraph)
	{
		UAnimationTransitionGraph* TransitionGraph = Cast<UAnimationTransitionGraph>(RuleGraph);
		UAnimGraphNode_TransitionResult* Result = TransitionGraph ? TransitionGraph->GetResultNode() : nullptr;
		if (!Result)
		{
			return FString();
		}
		static const FName ResultPinName(TEXT("bCanEnterTransition"));
		const UEdGraphPin* Pin = Result->FindPin(ResultPinName);
		if (!Pin || Pin->LinkedTo.Num() > 0)
		{
			return FString();
		}
		TArray<FDefaultInputData> Bindings;
		GatherAnimNodeBindings(Result, Bindings);
		if (Bindings.ContainsByPredicate([](const FDefaultInputData& B) { return B.Name == ResultPinName.ToString(); }))
		{
			return FString();
		}
		// Same parse as the engine's "will never be taken" check
		return Pin->DefaultValue.ToBool() ? TEXT("true") : TEXT("false");
	}

	/**
	 * True when the native parent anim instance binds a C++ rule to this
	 * transition (AddNativeTransitionBinding). The runtime checks that delegate
	 * before the rule graph, so an unwired rule still fires.
	 */
	bool HasNativeTransitionRule(const UAnimStateTransitionNode* Transition)
	{
		const UBlueprint* Blueprint = Transition->GetTypedOuter<UBlueprint>();
		const UAnimInstance* ParentCDO = Blueprint && Blueprint->ParentClass
			? Cast<UAnimInstance>(Blueprint->ParentClass->GetDefaultObject())
			: nullptr;
		const UEdGraph* MachineGraph = Transition->GetGraph();
		const UAnimStateNodeBase* Prev = HasStatePins(Transition) ? Transition->GetPreviousState() : nullptr;
		const UAnimStateNodeBase* Next = HasStatePins(Transition) ? Transition->GetNextState() : nullptr;
		if (!ParentCDO || !MachineGraph || !Prev || !Next)
		{
			return false;
		}
		FName BindingName;
		return const_cast<UAnimInstance*>(ParentCDO)->HasNativeTransitionBinding(MachineGraph->GetFName(),
			FName(*Prev->GetStateName()), FName(*Next->GetStateName()), BindingName);
	}

	/**
	 * Transition rule graphs already gathered, to the transition they were
	 * listed under. Shared rules can span every state machine of a Blueprint,
	 * so the map lives for the outermost gather (GatherBlueprintData, or a
	 * direct GatherGraphData call) and nested calls reuse it. Game thread only.
	 */
	TMap<const UEdGraph*, FString>* GSharedRuleGraphOwners = nullptr;

	/** bDisabled was added in UE 5.6, so it is read by reflection. */
	bool IsTransitionDisabled(const UAnimStateTransitionNode* Transition)
	{
		static const FBoolProperty* DisabledProp =
			FindFProperty<FBoolProperty>(UAnimStateTransitionNode::StaticClass(), TEXT("bDisabled"));
		return DisabledProp && DisabledProp->GetPropertyValue_InContainer(Transition);
	}

	/** Settings line and never-fires warning under a transition's rule graph heading. */
	void GatherTransitionHeader(const UAnimStateTransitionNode* Transition, TArray<FString>& OutLines)
	{
		TArray<FDefaultInputData> Settings;
		GatherStateNodeSettings(Transition, Settings);
		// Covered by the "<->" heading and the Bidirectional / Never fires lines
		Settings.RemoveAll([](const FDefaultInputData& S) { return S.Name == TEXT("Bidirectional") || S.Name == TEXT("bDisabled"); });
		if (Transition->bSharedRules)
		{
			Settings.Add({ TEXT("SharedRulesName"), EscapeCell(Transition->SharedRulesName) });
		}
		if (Transition->bSharedCrossfade)
		{
			Settings.Add({ TEXT("SharedCrossfadeName"), EscapeCell(Transition->SharedCrossfadeName) });
		}
		if (Settings.Num() > 0)
		{
			OutLines.Add(TEXT("Settings: ") + JoinSettings(Settings));
		}
		if (Transition->Bidirectional)
		{
			// AnimGraphNode_StateMachineBase bakes the reverse end as a self-transition
			// on the next state with an inverted rule, and warns "not supported yet"
			OutLines.Add(TEXT("Bidirectional: unsupported by the anim compiler; the reverse end compiles as a self-transition on the next state, taken when the rule is false"));
		}
		const TCHAR* NeverFires = Transition->Bidirectional
			? TEXT("Never fires forward; the reverse self-transition passes on every update and is taken unless a higher-priority exit passes first")
			: TEXT("Never fires: automatic rule is off, the rule result is a constant false, and no native rule is bound");
		// Alias transitions are baked per aliased state, and native bindings are
		// keyed by those state names, so the lookup below cannot see them
		const bool bAliasEnd = HasStatePins(Transition)
			&& (Cast<UAnimStateAliasNode>(Transition->GetPreviousState()) || Cast<UAnimStateAliasNode>(Transition->GetNextState()));
		if (IsTransitionDisabled(Transition))
		{
			// The state machine compiler drops disabled transitions
			OutLines.Add(TEXT("Never fires: disabled"));
		}
		else if (!Transition->bAutomaticRuleBasedOnSequencePlayerInState && !bAliasEnd
			&& GetConstantRuleResult(Transition->BoundGraph) == TEXT("false")
			&& !HasNativeTransitionRule(Transition))
		{
			OutLines.Add(NeverFires);
		}
	}

	/**
	 * Start-state resolution of a state machine: the Entry target, and the
	 * outgoing transitions of each state or conduit with more than one exit in
	 * priority order (lower first, as the runtime evaluates them). When several
	 * rules pass, the first wins. Mirrors UAnimGraphNode_StateMachineBase's
	 * baking: transitions of aliases covering the node are merged into its
	 * list, disabled ones are dropped.
	 */
	void GatherStateMachineOrder(const UAnimationStateMachineGraph* MachineGraph, TArray<FString>& OutLines)
	{
		const UAnimStateEntryNode* Entry = MachineGraph->EntryNode;
		const UEdGraphPin* EntryPin = Entry && Entry->Pins.Num() > 0 ? Entry->Pins[0] : nullptr;
		const UEdGraphPin* EntryLink = EntryPin && EntryPin->LinkedTo.Num() > 0 ? EntryPin->LinkedTo[0] : nullptr;
		if (const UEdGraphNode* EntryTarget = EntryLink ? EntryLink->GetOwningNodeUnchecked() : nullptr)
		{
			FString Line = TEXT("Entry: ") + EntryTarget->GetNodeTitle(ENodeTitleType::ListView).ToString();
			if (Cast<UAnimStateConduitNode>(EntryTarget))
			{
				Line += TEXT(" (conduit, its rule graph is the entry rule)");
			}
			OutLines.Add(MoveTemp(Line));
		}

		TArray<const UAnimStateAliasNode*> Aliases;
		for (const UEdGraphNode* Node : MachineGraph->Nodes)
		{
			if (const UAnimStateAliasNode* Alias = Cast<UAnimStateAliasNode>(Node))
			{
				Aliases.Add(Alias);
			}
		}

		for (const UEdGraphNode* Node : MachineGraph->Nodes)
		{
			const UAnimStateNodeBase* StateNode = Cast<UAnimStateNodeBase>(Node);
			const bool bConduit = Cast<UAnimStateConduitNode>(Node) != nullptr;
			if (!StateNode || !(bConduit || Cast<UAnimStateNode>(Node)) || !HasStatePins(StateNode))
			{
				continue;
			}
			// Same list construction as the baker, so ties in PriorityOrder come out
			// in the runtime's order: alias lists unsorted (the alias multimap
			// returns them newest first), then GetTransitionList appends the
			// node's own and sorts the whole array
			TArray<UAnimStateTransitionNode*> Transitions;
			TMap<const UAnimStateTransitionNode*, const UAnimStateAliasNode*> ViaAlias;
			for (int32 AliasIndex = Aliases.Num() - 1; AliasIndex >= 0; --AliasIndex)
			{
				const UAnimStateAliasNode* Alias = Aliases[AliasIndex];
				if (!HasStatePins(Alias)
					|| (!Alias->bGlobalAlias && !Alias->GetAliasedStates().Contains(
						TWeakObjectPtr<UAnimStateNodeBase>(const_cast<UAnimStateNodeBase*>(StateNode)))))
				{
					continue;
				}
				const int32 First = Transitions.Num();
				Alias->GetTransitionList(Transitions);
				for (int32 Index = First; Index < Transitions.Num(); ++Index)
				{
					ViaAlias.Add(Transitions[Index], Alias);
				}
			}
			StateNode->GetTransitionList(Transitions, /*bWantSortedList=*/true);

			FString Order;
			int32 ExitCount = 0;
			for (const UAnimStateTransitionNode* Transition : Transitions)
			{
				if (IsTransitionDisabled(Transition) || !HasStatePins(Transition))
				{
					continue;
				}
				// The baker uses the next state as is, so the reverse end of a
				// bidirectional transition shows up as a self-transition
				const UAnimStateNodeBase* Target = Transition->GetNextState();
				++ExitCount;
				if (!Order.IsEmpty()) Order += TEXT(", ");
				Order += FString::Printf(TEXT("%s [%d]"),
					Target ? *Target->GetStateName() : TEXT("(unlinked)"), Transition->PriorityOrder);
				if (const UAnimStateAliasNode* const* Alias = ViaAlias.Find(Transition))
				{
					Order += FString::Printf(TEXT(" (via alias %s)"), *(*Alias)->GetStateName());
				}
			}
			// A single exit has no order to show
			if (ExitCount > 1)
			{
				OutLines.Add(FString::Printf(TEXT("%s %s order [priority]: %s"),
					bConduit ? TEXT("Conduit") : TEXT("State"), *StateNode->GetStateName(), *Order));
			}
		}
	}

	/**
	 * Enclosing state machines and states of an object, outermost first,
	 * e.g. "Locomotion > Walk > Walk States".
	 */
	FString GetStateMachinePath(const UObject* Object)
	{
		TArray<FString> Parts;
		for (const UObject* Outer = Object->GetOuter(); Outer; Outer = Outer->GetOuter())
		{
			if (const UAnimGraphNode_StateMachineBase* Machine = Cast<UAnimGraphNode_StateMachineBase>(Outer))
			{
				Parts.Insert(Machine->GetNodeTitle(ENodeTitleType::ListView).ToString(), 0);
			}
			else if (const UAnimStateNodeBase* State = Cast<UAnimStateNodeBase>(Outer))
			{
				Parts.Insert(State->GetStateName(), 0);
			}
			else if (Cast<UBlueprint>(Outer))
			{
				break;
			}
		}
		return FString::Join(Parts, TEXT(" > "));
	}

	/**
	 * What an anim getter (GetInstanceStateWeight and friends) reads: its
	 * function, plus the source state machine, state, transition or asset
	 * player node it was spawned for.
	 */
	void GatherAnimGetterTargets(const UK2Node_AnimGetter* Getter, TArray<FDefaultInputData>& Out)
	{
		Out.Add({ TEXT("fn"), Getter->FunctionReference.GetMemberName().ToString() });
		if (const UAnimStateNodeBase* StateNode = Getter->SourceStateNode)
		{
			Out.Add({ TEXT("machine"), EscapeCell(GetStateMachinePath(StateNode)) });
			if (const UAnimStateTransitionNode* Transition = Cast<UAnimStateTransitionNode>(StateNode))
			{
				Out.Add({ TEXT("transition"), EscapeCell(GetTransitionLabel(Transition)) });
			}
			else if (Cast<UAnimStateAliasNode>(StateNode))
			{
				Out.Add({ TEXT("alias"), EscapeCell(StateNode->GetStateName()) });
			}
			else
			{
				Out.Add({ TEXT("state"), EscapeCell(StateNode->GetStateName()) });
			}
		}
		else if (const UAnimGraphNode_Base* Source = Getter->SourceNode)
		{
			const FString Path = GetStateMachinePath(Source);
			const FString Title = Source->GetNodeTitle(ENodeTitleType::ListView).ToString();
			if (Cast<UAnimGraphNode_StateMachineBase>(Source))
			{
				Out.Add({ TEXT("machine"), EscapeCell(Path.IsEmpty() ? Title : Path + TEXT(" > ") + Title) });
			}
			else
			{
				Out.Add({ TEXT("asset player"), EscapeCell(Path.IsEmpty() ? Title : FString::Printf(TEXT("%s (in %s)"), *Title, *Path)) });
			}
		}
	}

	/** Output pin feeding an input pin, following reroute knots upstream. */
	const UEdGraphPin* FindSourcePin(const UEdGraphPin* Pin)
	{
		TSet<const UEdGraphNode*> Visited;
		const UEdGraphPin* Source = Pin->LinkedTo.Num() > 0 ? Pin->LinkedTo[0] : nullptr;
		while (Source)
		{
			const UK2Node_Knot* Knot = Cast<UK2Node_Knot>(Source->GetOwningNodeUnchecked());
			if (!Knot)
			{
				break;
			}
			bool bAlreadyVisited = false;
			Visited.Add(Knot, &bAlreadyVisited);
			if (bAlreadyVisited)
			{
				return nullptr;
			}
			const UEdGraphPin* const* KnotInput = Knot->Pins.FindByPredicate(
				[](const UEdGraphPin* P) { return P && P->Direction == EGPD_Input; });
			Source = KnotInput && (*KnotInput)->LinkedTo.Num() > 0 ? (*KnotInput)->LinkedTo[0] : nullptr;
		}
		return Source;
	}

	/**
	 * First non-exec, non-self input pin: the struct of a break node, the
	 * operand of Not. Hidden pins count, as in the compiler's FindFirstInputPin,
	 * so a split input fails the chain there too.
	 */
	const UEdGraphPin* FindFirstDataInput(const UEdGraphNode* Node)
	{
		for (const UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->Direction == EGPD_Input && Pin->PinName != UEdGraphSchema_K2::PN_Self
				&& Pin->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec)
			{
				return Pin;
			}
		}
		return nullptr;
	}

	/**
	 * Mirrors the anim compiler's fast-path check on one wired pin
	 * (UAnimBlueprintExtension_Base::FEvaluationHandlerRecord, CheckForVariableGet
	 * and friends): the pin stays on the fast path when fed by a member variable
	 * of the anim instance, optionally through struct breaks, a constant-index
	 * array get, or one boolean Not. Returns the node that breaks the chain.
	 */
	const UEdGraphNode* FindFastPathBlocker(const UEdGraphPin* Pin, bool bAllowNot, bool bAllowArray = true, int32 Depth = 0)
	{
		const UEdGraphPin* Source = FindSourcePin(Pin);
		const UEdGraphNode* Node = Source ? Source->GetOwningNodeUnchecked() : nullptr;
		if (!Node || Depth > 32)
		{
			return Node;
		}
		if (const UK2Node_VariableGet* Get = Cast<UK2Node_VariableGet>(Node))
		{
			return IsNodePure(Get) && Get->VariableReference.IsSelfContext() ? nullptr : Node;
		}
		const UEdGraphPin* Next = nullptr;
		bool bNextAllowsArray = true;
		if (Cast<UK2Node_BreakStruct>(Node))
		{
			Next = FindFirstDataInput(Node);
		}
		else if (const UK2Node_GetArrayItem* GetItem = Cast<UK2Node_GetArrayItem>(Node))
		{
			// The placeable array "Get (a copy)" expands to Array_Get before the
			// compiler's check runs; "Get (a ref)" does not and stays a blocker
			if (bAllowArray && GetItem->Pins.Num() >= 3 && GetItem->GetResultPin()
				&& !GetItem->GetResultPin()->PinType.bIsReference
				&& GetItem->GetIndexPin() && GetItem->GetIndexPin()->LinkedTo.Num() == 0)
			{
				Next = GetItem->GetTargetArrayPin();
				bNextAllowsArray = false;
			}
		}
		else if (const UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node))
		{
			const FName Fn = Call->FunctionReference.GetMemberName();
			const bool bMathLibrary = Call->FunctionReference.GetMemberParentClass() == UKismetMathLibrary::StaticClass();
			if (bMathLibrary && ((bAllowNot && Fn == TEXT("Not_PreBool"))
				|| Fn == TEXT("BreakVector") || Fn == TEXT("BreakVector2D") || Fn == TEXT("BreakRotator")))
			{
				Next = FindFirstDataInput(Node);
			}
			else if (bAllowArray && Cast<UK2Node_CallArrayFunction>(Node) && Fn == TEXT("Array_Get"))
			{
				const UEdGraphPin* IndexPin = Node->FindPin(TEXT("Index"));
				if (IndexPin && IndexPin->LinkedTo.Num() == 0)
				{
					Next = Node->FindPin(TEXT("TargetArray"));
					// CheckForArrayAccess accepts only a variable get or a break on the array
					bNextAllowsArray = false;
				}
			}
		}
		return Next ? FindFastPathBlocker(Next, /*bAllowNot=*/false, bNextAllowsArray, Depth + 1) : Node;
	}

	/** Short name for a blocking node: the function for calls, else the node title. */
	FString DescribeBlocker(const UEdGraphNode* Node)
	{
		if (const UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node))
		{
			return Call->FunctionReference.GetMemberName().ToString();
		}
		if (const UK2Node_VariableGet* Get = Cast<UK2Node_VariableGet>(Node))
		{
			return FString::Printf(TEXT("%s (not a pure self member get)"), *Get->GetVarName().ToString());
		}
		return Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
	}

	/** Strip SKEL_ prefix and _C suffix from class names. */
	FString CleanClassName(const FString& RawName)
	{
		FString Name = RawName;
		if (Name.StartsWith(TEXT("SKEL_")))
		{
			Name.RightChopInline(5);
		}
		if (Name.EndsWith(TEXT("_C")))
		{
			Name.LeftChopInline(2);
		}
		return Name;
	}
}

// ============================================================================
// Game-thread gather functions
// ============================================================================

FBlueprintAuditData FBlueprintGraphAuditor::GatherBlueprintData(const UBlueprint* BP)
{
	FBlueprintAuditData Data;

	// One shared rule graph map across all of this Blueprint's graphs
	TMap<const UEdGraph*, FString> SharedRuleGraphOwners;
	TGuardValue<TMap<const UEdGraph*, FString>*> SharedRuleScope(GSharedRuleGraphOwners, &SharedRuleGraphOwners);

	// --- Metadata ---
	Data.Name = BP->GetName();
	Data.Path = BP->GetPathName();
	Data.PackageName = BP->GetOutermost()->GetName();
	Data.ParentClass = BP->ParentClass ? BP->ParentClass->GetPathName() : TEXT("None");
	Data.BlueprintType = StaticEnum<EBlueprintType>()->GetNameStringByValue(static_cast<int64>(BP->BlueprintType));
	Data.CompileStatus = StaticEnum<EBlueprintStatus>()->GetNameStringByValue(static_cast<int64>(BP->Status));

	// Store the source file path so the hash can be computed on a background thread
	Data.SourceFilePath = FAuditFileUtils::GetSourceFilePath(Data.PackageName);
	Data.OutputPath = FAuditFileUtils::GetAuditOutputPath(Data.PackageName);

	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Gathering data for %s (Parent: %s)"),
		*Data.Name, BP->ParentClass ? *BP->ParentClass->GetName() : TEXT("None"));

	// --- Variables ---
	// Defaults are read from the generated class CDO, which is unusable after a
	// failed compile (same guard as the property overrides below)
	const UObject* VariableCDO = BP->GeneratedClass && BP->Status != BS_Error
		? BP->GeneratedClass->GetDefaultObject()
		: nullptr;
	Data.Variables.Reserve(BP->NewVariables.Num());
	for (const FBPVariableDescription& Var : BP->NewVariables)
	{
		FVariableAuditData VarData;
		VarData.Name = Var.VarName.ToString();
		VarData.Type = FAuditFileUtils::GetVariableTypeString(Var.VarType);
		// Nested categories use '|' as the separator
		VarData.Category = EscapeCell(Var.Category.ToString());
		// The eye icon in the My Blueprint panel: editable and not DisableEditOnInstance
		VarData.bInstanceEditable =
			(Var.PropertyFlags & CPF_Edit) != 0 &&
			(Var.PropertyFlags & CPF_DisableEditOnInstance) == 0;
		VarData.bReplicated = (Var.PropertyFlags & CPF_Net) != 0;
		if (VariableCDO)
		{
			const FProperty* Prop = FindFProperty<FProperty>(BP->GeneratedClass, Var.VarName);
			if (Prop && !FathomAuditHelpers::HasBrokenTypeMetadata(Prop))
			{
				const void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(VariableCDO);
				if (!IsTypeDefault(Prop, ValuePtr))
				{
					const FString Value = FormatShortValue(Prop, ValuePtr);
					// "()" when only transient struct fields differ
					if (Value != TEXT("()"))
					{
						VarData.DefaultValue = EscapeCell(TruncateValue(Value));
					}
				}
			}
		}
		Data.Variables.Add(MoveTemp(VarData));
	}

	// --- Property Overrides (CDO Diff) ---
	// Skip if the Blueprint has compile errors; the generated class may exist
	// as a skeleton with no usable CDO, which would crash GetDefaultObject().
	if (UClass* GeneratedClass = BP->GeneratedClass)
	{
		if (BP->Status != BS_Error && GeneratedClass->GetSuperClass())
		{
			UClass* SuperClass = GeneratedClass->GetSuperClass();
			const UObject* CDO = GeneratedClass->GetDefaultObject();
			const UObject* SuperCDO = SuperClass->GetDefaultObject();

			for (TFieldIterator<FProperty> PropIt(GeneratedClass); PropIt; ++PropIt)
			{
				const FProperty* Prop = *PropIt;

				if (Prop->GetOwner<UClass>() == GeneratedClass)
				{
					continue;
				}

				if (!Prop->HasAnyPropertyFlags(CPF_Edit | CPF_Config | CPF_DisableEditOnInstance))
				{
					continue;
				}

				if (Prop->HasAnyPropertyFlags(CPF_Transient))
				{
					continue;
				}

				// Identical/ExportText crash on properties whose backing type
				// asset (class, enum, struct) was deleted.
				if (FathomAuditHelpers::HasBrokenTypeMetadata(Prop))
				{
					continue;
				}

				const void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(CDO);
				const void* SuperValuePtr = Prop->ContainerPtrToValuePtr<void>(SuperCDO);

				if (!Prop->Identical(ValuePtr, SuperValuePtr))
				{
					FPropertyOverrideData Override;
					Override.Name = Prop->GetName();
					Override.Value = FathomAuditHelpers::FormatPropertyValue(Prop, ValuePtr, /*IndentDepth=*/0);
					Data.PropertyOverrides.Add(MoveTemp(Override));
				}
			}
		}
	}

	// --- Interfaces ---
	for (const FBPInterfaceDescription& Interface : BP->ImplementedInterfaces)
	{
		if (Interface.Interface)
		{
			Data.Interfaces.Add(Interface.Interface->GetName());
		}
	}

	// --- Components (Actor-based BPs) ---
	if (BP->SimpleConstructionScript)
	{
		// Build a map from node to parent for hierarchy
		TMap<const USCS_Node*, const USCS_Node*> ParentMap;
		for (const USCS_Node* Node : BP->SimpleConstructionScript->GetAllNodes())
		{
			if (!Node) continue;
			for (const USCS_Node* Child : Node->ChildNodes)
			{
				if (Child)
				{
					ParentMap.Add(Child, Node);
				}
			}
		}

		for (const USCS_Node* Node : BP->SimpleConstructionScript->GetAllNodes())
		{
			if (!Node || !Node->ComponentClass) continue;

			FComponentAuditData CompData;
			CompData.Name = Node->GetVariableName().ToString();
			CompData.Class = Node->ComponentClass->GetName();

			// Parent hierarchy
			if (const USCS_Node** ParentPtr = ParentMap.Find(Node))
			{
				CompData.ParentComponentName = (*ParentPtr)->GetVariableName().ToString();
			}

			// Per-component property overrides (compare template against class defaults)
			if (UActorComponent* Template = Node->ComponentTemplate)
			{
				const UObject* ClassDefaults = Node->ComponentClass->GetDefaultObject();
				for (TFieldIterator<FProperty> PropIt(Node->ComponentClass); PropIt; ++PropIt)
				{
					const FProperty* Prop = *PropIt;

					if (!Prop->HasAnyPropertyFlags(CPF_Edit | CPF_Config | CPF_DisableEditOnInstance))
					{
						continue;
					}

					if (Prop->HasAnyPropertyFlags(CPF_Transient))
					{
						continue;
					}

					if (FathomAuditHelpers::HasBrokenTypeMetadata(Prop))
					{
						continue;
					}

					const void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(Template);
					const void* DefaultPtr = Prop->ContainerPtrToValuePtr<void>(ClassDefaults);

					if (!Prop->Identical(ValuePtr, DefaultPtr))
					{
						FPropertyOverrideData Override;
						Override.Name = Prop->GetName();
						Override.Value = FathomAuditHelpers::FormatPropertyValue(Prop, ValuePtr, /*IndentDepth=*/0);
						CompData.PropertyOverrides.Add(MoveTemp(Override));
					}
				}
			}

			Data.Components.Add(MoveTemp(CompData));
		}
	}

	// --- Timelines ---
	for (const UTimelineTemplate* Timeline : BP->Timelines)
	{
		if (!Timeline) continue;

		FTimelineAuditData TLData;
		TLData.Name = Timeline->GetName();
		TLData.Length = Timeline->TimelineLength;
		TLData.bLooping = Timeline->bLoop;
		TLData.bAutoPlay = Timeline->bAutoPlay;
		TLData.FloatTrackCount = Timeline->FloatTracks.Num();
		TLData.VectorTrackCount = Timeline->VectorTracks.Num();
		TLData.LinearColorTrackCount = Timeline->LinearColorTracks.Num();
		TLData.EventTrackCount = Timeline->EventTracks.Num();
		Data.Timelines.Add(MoveTemp(TLData));
	}

	// --- Widget Tree (Widget Blueprints) ---
	if (const UWidgetBlueprint* WidgetBP = Cast<UWidgetBlueprint>(BP))
	{
		if (WidgetBP->WidgetTree && WidgetBP->WidgetTree->RootWidget)
		{
			Data.WidgetTree = GatherWidgetData(WidgetBP->WidgetTree->RootWidget);
		}
	}

	// --- Event Graphs (UbergraphPages) ---
	Data.EventGraphs.Reserve(BP->UbergraphPages.Num());
	for (UEdGraph* Graph : BP->UbergraphPages)
	{
		if (!Graph) continue;
		Data.EventGraphs.Add(GatherGraphData(Graph));
	}

	// --- Function Graphs ---
	Data.FunctionGraphs.Reserve(BP->FunctionGraphs.Num());
	for (UEdGraph* Graph : BP->FunctionGraphs)
	{
		if (!Graph) continue;
		Data.FunctionGraphs.Add(GatherGraphData(Graph));
	}

	// --- Interface Graphs ---
	// Interface functions that cannot be events (outputs, const, thread-safe)
	// and anim layers are implemented as graphs owned by the interface entry,
	// not by FunctionGraphs. The rest are events in the event graph.
	for (const FBPInterfaceDescription& Interface : BP->ImplementedInterfaces)
	{
		for (UEdGraph* Graph : Interface.Graphs)
		{
			if (!Graph) continue;
			FGraphAuditData GraphData = GatherGraphData(Graph);
			GraphData.HeaderLines.Insert(TEXT("Interface: ") + (Interface.Interface ? Interface.Interface->GetName() : FString(TEXT("(missing)"))), 0);
			Data.FunctionGraphs.Add(MoveTemp(GraphData));
		}
	}

	// --- Macro Graphs (full topology, same as event/function graphs) ---
	Data.MacroGraphs.Reserve(BP->MacroGraphs.Num());
	for (UEdGraph* Graph : BP->MacroGraphs)
	{
		if (!Graph) continue;
		Data.MacroGraphs.Add(GatherGraphData(Graph));
	}

	return Data;
}

FGraphAuditData FBlueprintGraphAuditor::GatherGraphData(const UEdGraph* Graph)
{
	FGraphAuditData Data;
	if (!Graph)
	{
		return Data;
	}
	Data.Name = Graph->GetName();

	if (const UAnimationStateMachineGraph* MachineGraph = Cast<UAnimationStateMachineGraph>(Graph))
	{
		GatherStateMachineOrder(MachineGraph, Data.HeaderLines);
	}

	// ---- Pass 1: Build node list ----

	TMap<UEdGraphNode*, int32> NodeIdMap;
	int32 NextId = 0;
	TArray<FGraphAuditData> CollectedSubGraphs;
	// The outermost call owns the shared rule graph map; nested calls reuse it
	TMap<const UEdGraph*, FString> LocalSharedRuleGraphOwners;
	TGuardValue<TMap<const UEdGraph*, FString>*> SharedRuleScope(GSharedRuleGraphOwners,
		GSharedRuleGraphOwners ? GSharedRuleGraphOwners : &LocalSharedRuleGraphOwners);
	TMap<const UEdGraph*, FString>& SharedRuleGraphOwners = *GSharedRuleGraphOwners;
	TMap<FString, int32> TransitionLabelCounts;
	for (const UEdGraphNode* Node : Graph->Nodes)
	{
		if (const UAnimStateTransitionNode* Transition = Cast<UAnimStateTransitionNode>(Node))
		{
			++TransitionLabelCounts.FindOrAdd(GetTransitionLabel(Transition));
		}
	}

	for (UEdGraphNode* Node : Graph->Nodes)
	{
		// Skip null entries (corrupted graphs) and reroute/knot nodes
		if (!Node || Cast<UK2Node_Knot>(Node))
		{
			continue;
		}

		const int32 NodeId = NextId++;
		NodeIdMap.Add(Node, NodeId);

		FNodeAuditData NodeData;
		NodeData.Id = NodeId;
		// State machine nodes have no exec pins but are not pure in any useful sense
		NodeData.bPure = !Cast<UAnimStateNodeBase>(Node) && IsNodePure(Node);

		// Classify node type
		// Check CustomEvent before Event (CustomEvent inherits from Event)
		if (Cast<UK2Node_FunctionEntry>(Node))
		{
			NodeData.Type = TEXT("FunctionEntry");
			NodeData.Name = Data.Name;

			// Extract function input parameters from the entry node's output pins
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				if (!Pin) continue;
				if (Pin->Direction != EGPD_Output) continue;
				if (Pin->bHidden) continue;
				if (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec) continue;

				FGraphParamData Param;
				Param.Name = Pin->PinName.ToString();
				Param.Type = FAuditFileUtils::GetVariableTypeString(Pin->PinType);
				Data.Inputs.Add(MoveTemp(Param));
			}
		}
		else if (Cast<UK2Node_FunctionResult>(Node))
		{
			NodeData.Type = TEXT("FunctionResult");
			NodeData.Name = TEXT("Return");

			// All FunctionResult nodes in a graph share the same signature, so only
			// collect outputs from the first one to avoid duplicating return params.
			if (Data.Outputs.Num() == 0)
			{
				for (const UEdGraphPin* Pin : Node->Pins)
				{
					if (!Pin) continue;
					if (Pin->Direction != EGPD_Input) continue;
					if (Pin->bHidden) continue;
					if (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec) continue;

					FGraphParamData Param;
					Param.Name = Pin->PinName.ToString();
					Param.Type = FAuditFileUtils::GetVariableTypeString(Pin->PinType);
					Data.Outputs.Add(MoveTemp(Param));
				}
			}
		}
		else if (const UK2Node_CustomEvent* CustomEvent = Cast<UK2Node_CustomEvent>(Node))
		{
			NodeData.Type = TEXT("CustomEvent");
			NodeData.Name = CustomEvent->CustomFunctionName.ToString();
		}
		else if (const UK2Node_Event* EventNode = Cast<UK2Node_Event>(Node))
		{
			NodeData.Type = TEXT("Event");
			NodeData.Name = EventNode->GetNodeTitle(ENodeTitleType::ListView).ToString();
		}
		// Check AnimGetter before CallFunction (UK2Node_AnimGetter inherits from UK2Node_CallFunction)
		else if (const UK2Node_AnimGetter* Getter = Cast<UK2Node_AnimGetter>(Node))
		{
			// The title names the target, e.g. "State Weight (Walk)"
			NodeData.Type = TEXT("AnimGetter");
			NodeData.Name = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
			if (NodeData.Name.IsEmpty())
			{
				NodeData.Name = Getter->FunctionReference.GetMemberName().ToString();
			}
			GatherAnimGetterTargets(Getter, NodeData.NodeProperties);
		}
		else if (const UK2Node_CallFunction* CallNode = Cast<UK2Node_CallFunction>(Node))
		{
			NodeData.Type = TEXT("CallFunction");
			NodeData.Name = CallNode->FunctionReference.GetMemberName().ToString();

			NodeData.Target = TEXT("Self");
			const UFunction* Func = CallNode->GetTargetFunction();
			if (Func)
			{
				if (const UClass* OwnerClass = Func->GetOwnerClass())
				{
					NodeData.Target = CleanClassName(OwnerClass->GetName());
				}
				NodeData.bIsNative = Func->IsNative();
				NodeData.bLatent = Func->HasMetaData(TEXT("Latent"));
			}

		}
		else if (Cast<UK2Node_IfThenElse>(Node))
		{
			NodeData.Type = TEXT("Branch");
			NodeData.Name = TEXT("Branch");
		}
		else if (Cast<UK2Node_ExecutionSequence>(Node))
		{
			NodeData.Type = TEXT("Sequence");
			NodeData.Name = TEXT("Sequence");
		}
		else if (const UK2Node_VariableGet* GetNode = Cast<UK2Node_VariableGet>(Node))
		{
			NodeData.Type = TEXT("VariableGet");
			NodeData.Name = GetNode->GetVarName().ToString();
		}
		else if (const UK2Node_VariableSet* SetNode = Cast<UK2Node_VariableSet>(Node))
		{
			NodeData.Type = TEXT("VariableSet");
			NodeData.Name = SetNode->GetVarName().ToString();
		}
		else if (const UK2Node_MacroInstance* MacroNode = Cast<UK2Node_MacroInstance>(Node))
		{
			NodeData.Type = TEXT("MacroInstance");
			NodeData.Name = MacroNode->GetMacroGraph()
				? MacroNode->GetMacroGraph()->GetName()
				: TEXT("Unknown");
		}
		else if (Cast<UK2Node_Timeline>(Node))
		{
			NodeData.Type = TEXT("Timeline");
			NodeData.Name = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		}
		// Check Composite before Tunnel (UK2Node_Composite inherits from UK2Node_Tunnel)
		else if (Cast<UK2Node_Composite>(Node))
		{
			NodeData.Type = TEXT("CollapsedNode");
			NodeData.Name = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		}
		else if (Cast<UK2Node_Tunnel>(Node))
		{
			NodeData.Type = TEXT("Tunnel");
			NodeData.Name = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		}
		else if (Cast<UAnimGraphNode_StateMachineBase>(Node))
		{
			NodeData.Type = TEXT("StateMachine");
			NodeData.Name = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		}
		else if (Cast<UAnimStateNode>(Node))
		{
			NodeData.Type = TEXT("State");
			NodeData.Name = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		}
		else if (Cast<UAnimStateConduitNode>(Node))
		{
			NodeData.Type = TEXT("Conduit");
			NodeData.Name = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		}
		else if (const UAnimStateTransitionNode* TransitionNode = Cast<UAnimStateTransitionNode>(Node))
		{
			NodeData.Type = TEXT("Transition");
			NodeData.Name = GetTransitionLabel(TransitionNode);
			if (TransitionLabelCounts.FindRef(NodeData.Name) > 1)
			{
				// Parallel transitions between the same states: keep headings unique
				NodeData.Name += FString::Printf(TEXT(" #%d"), NodeId);
			}
		}
		else if (const UAnimStateAliasNode* Alias = Cast<UAnimStateAliasNode>(Node))
		{
			// Aliases own no graph, so their settings go on the row
			NodeData.Type = TEXT("StateAlias");
			NodeData.Name = Alias->GetStateName();
			GatherStateNodeSettings(Alias, NodeData.NodeProperties);
			if (!Alias->bGlobalAlias)
			{
				TArray<FString> Targets;
				for (const TWeakObjectPtr<UAnimStateNodeBase>& Target : Alias->GetAliasedStates())
				{
					if (const UAnimStateNodeBase* TargetState = Target.Get())
					{
						Targets.Add(TargetState->GetStateName());
					}
				}
				Targets.Sort();
				if (Targets.Num() > 0)
				{
					NodeData.NodeProperties.Add({ TEXT("aliases"), EscapeCell(FString::Join(Targets, TEXT(" / "))) });
				}
			}
		}
		else
		{
			NodeData.Type = TEXT("Other");
			NodeData.Name = Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
		}

		// Sub-graphs owned by this node: collapsed graphs, state machines, states,
		// conduits, transition rules, blend space graphs
		TArray<UEdGraph*> SubGraphs = Node->GetSubGraphs();
		const UAnimStateTransitionNode* OwnerTransition = Cast<UAnimStateTransitionNode>(Node);
		if (OwnerTransition && OwnerTransition->BoundGraph && !SubGraphs.Contains(OwnerTransition->BoundGraph))
		{
			// GetSubGraphs omits a rule graph shared between transitions; every
			// transition still gets a heading for its settings
			SubGraphs.Insert(OwnerTransition->BoundGraph, 0);
		}
		for (UEdGraph* SubGraph : SubGraphs)
		{
			if (!SubGraph) continue;
			FGraphAuditData SubData;
			const bool bRuleGraph = OwnerTransition && SubGraph == OwnerTransition->BoundGraph;
			const FString* SharedWith = bRuleGraph ? SharedRuleGraphOwners.Find(SubGraph) : nullptr;
			if (SharedWith)
			{
				SubData.HeaderLines.Add(FString::Printf(TEXT("Rule graph: shared, see Transition: %s"), **SharedWith));
			}
			else
			{
				SubData = GatherGraphData(SubGraph);
			}
			SubData.Kind = GetSubGraphKind(Node);
			if (OwnerTransition)
			{
				// Transition graphs have generic names; "A to B" identifies them
				if (!bRuleGraph)
				{
					SubData.Name = NodeData.Name + TEXT(" (custom blend)");
				}
				else
				{
					SubData.Name = NodeData.Name;
					if (!SharedWith)
					{
						const FString MachinePath = GetStateMachinePath(OwnerTransition);
						SharedRuleGraphOwners.Add(SubGraph, MachinePath.IsEmpty()
							? NodeData.Name
							: FString::Printf(TEXT("%s in %s"), *NodeData.Name, *MachinePath));
					}
					TArray<FString> TransitionLines;
					GatherTransitionHeader(OwnerTransition, TransitionLines);
					SubData.HeaderLines.Insert(TransitionLines, 0);
				}
			}
			else if (const UAnimStateNode* StateNode = Cast<UAnimStateNode>(Node))
			{
				TArray<FDefaultInputData> Settings;
				GatherStateNodeSettings(StateNode, Settings);
				if (Settings.Num() > 0)
				{
					SubData.HeaderLines.Insert(TEXT("Settings: ") + JoinSettings(Settings), 0);
				}
			}
			CollectedSubGraphs.Add(MoveTemp(SubData));
		}

		// Anim graph node data that is not on pins: Details-panel settings,
		// pin bindings, node functions, tag
		TSet<FName> BoundPins;
		if (const UAnimGraphNode_Base* AnimNode = Cast<UAnimGraphNode_Base>(Node))
		{
			NodeData.bAnimNode = true;
			GatherAnimNodeProperties(AnimNode, NodeData.NodeProperties);
			GatherAnimNodeBindings(AnimNode, NodeData.PinBindings);
			GatherAnimNodeFunctions(AnimNode, NodeData.NodeFunctions);
			if (!AnimNode->GetTag().IsNone())
			{
				NodeData.Tag = AnimNode->GetTag().ToString();
			}
			for (const FDefaultInputData& Bound : NodeData.PinBindings)
			{
				BoundPins.Add(FName(*Bound.Name));
			}
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				if (Pin && Pin->Direction == EGPD_Input && !Pin->bHidden && Pin->LinkedTo.Num() > 0
					&& !UAnimationGraphSchema::IsPosePin(Pin->PinType))
				{
					++NodeData.WiredValuePins;
				}
			}
		}

		// Capture default values for unconnected input pins (all node types)
		for (const UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin) continue;
			if (Pin->Direction != EGPD_Input) continue;
			if (Pin->bHidden) continue;
			if (Pin->LinkedTo.Num() > 0) continue;
			if (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec) continue;
			if (Pin->PinName == UEdGraphSchema_K2::PN_Self) continue;
			// A bound pin's default is unused; the binding is rendered instead
			if (BoundPins.Contains(Pin->PinName)) continue;

			FString DisplayValue;
			if (!Pin->DefaultValue.IsEmpty())
			{
				DisplayValue = Pin->DefaultValue;
			}
			else if (Pin->DefaultObject != nullptr)
			{
				DisplayValue = Pin->DefaultObject->GetName();
			}
			else if (!Pin->DefaultTextValue.IsEmpty())
			{
				DisplayValue = Pin->DefaultTextValue.ToString();
			}
			else if (!Pin->PinType.IsContainer()
				&& !GetDefault<UEdGraphSchema_K2>()->ShouldHidePinDefaultValue(const_cast<UEdGraphPin*>(Pin)))
			{
				// An empty literal compiles as the type's zero. Macro instance pins
				// (DoOnce Start Closed) copy the macro's empty default, so spell it out.
				// Pins whose default the engine ignores (by-ref inputs that need a
				// wire) have no literal to show.
				const FName Category = Pin->PinType.PinCategory;
				if (Category == UEdGraphSchema_K2::PC_Boolean)
				{
					DisplayValue = TEXT("false");
				}
				else if (Category == UEdGraphSchema_K2::PC_Int || Category == UEdGraphSchema_K2::PC_Int64
					|| (Category == UEdGraphSchema_K2::PC_Byte && !Pin->PinType.PinSubCategoryObject.IsValid()))
				{
					DisplayValue = TEXT("0");
				}
				else if (Category == UEdGraphSchema_K2::PC_Real)
				{
					DisplayValue = TEXT("0.0");
				}
			}

			if (!DisplayValue.IsEmpty())
			{
				FDefaultInputData InputData;
				InputData.Name = Pin->PinName.ToString();
				InputData.Value = MoveTemp(DisplayValue);
				NodeData.DefaultInputs.Add(MoveTemp(InputData));
			}
		}

		// Capture compiler message if the node has one
		if (Node->bHasCompilerMessage && !Node->ErrorMsg.IsEmpty())
		{
			FString Severity;
			// ErrorType is ordered most-to-least severe. Use <= so that
			// CriticalError (removed in 5.7, value 0 in 5.5/5.6) is
			// covered without referencing the deprecated enumerator.
			if (Node->ErrorType <= EMessageSeverity::Error)
			{
				Severity = TEXT("Error");
			}
			else if (Node->ErrorType <= EMessageSeverity::Warning)
			{
				Severity = TEXT("Warning");
			}
			else
			{
				Severity = TEXT("Info");
			}
			NodeData.CompilerMessage = FString::Printf(TEXT("%s: %s"), *Severity, *Node->ErrorMsg);
		}

		// Name the wires that keep a Blueprint-updated anim node off the fast path
		if (NodeData.bAnimNode && NodeData.CompilerMessage.Contains(TEXT("uses Blueprint to update")))
		{
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				if (!Pin || Pin->Direction != EGPD_Input || Pin->bHidden || Pin->LinkedTo.Num() == 0
					|| UAnimationGraphSchema::IsPosePin(Pin->PinType))
				{
					continue;
				}
				// Split sub-pins go through the compiler's CheckForSplitPinAccess, which never allows Not
				if (const UEdGraphNode* Blocker = FindFastPathBlocker(Pin, /*bAllowNot=*/Pin->ParentPin == nullptr))
				{
					NodeData.FastPathBlockers.AddUnique(EscapeCell(FString::Printf(TEXT("%s fed by %s"),
						*Pin->PinName.ToString(), *DescribeBlocker(Blocker))));
				}
			}
		}

		Data.Nodes.Add(MoveTemp(NodeData));
	}

	// Move collected collapsed sub-graphs into Data
	Data.SubGraphs = MoveTemp(CollectedSubGraphs);

	// ---- Pass 2: Build edges (walk OUTPUT pins only to avoid duplicates) ----

	for (const auto& Pair : NodeIdMap)
	{
		UEdGraphNode* Node = Pair.Key;
		const int32 SourceId = Pair.Value;

		for (const UEdGraphPin* Pin : Node->Pins)
		{
			if (!Pin) continue;
			if (Pin->Direction != EGPD_Output) continue;
			if (Pin->bHidden) continue;
			if (Pin->LinkedTo.Num() == 0) continue;

			const bool bIsExec = Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec;
			const FString SrcPinName = Pin->PinName.ToString();

			// Resolve through knot/reroute nodes (visited set prevents cycles)
			TSet<UEdGraphNode*> Visited;
			TArray<UEdGraphPin*> ResolvedPins = TraceThroughKnots(const_cast<UEdGraphPin*>(Pin), Visited);

			for (UEdGraphPin* TargetPin : ResolvedPins)
			{
				UEdGraphNode* TargetNode = TargetPin->GetOwningNodeUnchecked();
				if (!TargetNode) continue;
				const int32* TargetIdPtr = NodeIdMap.Find(TargetNode);
				if (!TargetIdPtr) continue;

				if (bIsExec)
				{
					FExecEdge Edge;
					Edge.SourceNodeId = SourceId;
					Edge.SourcePinName = SrcPinName;
					Edge.TargetNodeId = *TargetIdPtr;
					Data.ExecFlows.Add(MoveTemp(Edge));
				}
				else
				{
					FDataEdge Edge;
					Edge.SourceNodeId = SourceId;
					Edge.SourcePinName = SrcPinName;
					Edge.TargetNodeId = *TargetIdPtr;
					Edge.TargetPinName = TargetPin->PinName.ToString();
					Data.DataFlows.Add(MoveTemp(Edge));
				}
			}
		}
	}

	return Data;
}

FWidgetAuditData FBlueprintGraphAuditor::GatherWidgetData(UWidget* Widget)
{
	FWidgetAuditData Data;
	if (!Widget)
	{
		return Data;
	}

	Data.Name = Widget->GetName();
	Data.Class = Widget->GetClass()->GetName();
	Data.bIsVariable = Widget->bIsVariable;

	if (UPanelWidget* Panel = Cast<UPanelWidget>(Widget))
	{
		Data.Children.Reserve(Panel->GetChildrenCount());
		for (int32 i = 0; i < Panel->GetChildrenCount(); ++i)
		{
			if (UWidget* Child = Panel->GetChildAt(i))
			{
				Data.Children.Add(GatherWidgetData(Child));
			}
		}
	}

	// Named slot content (template widgets / user widgets with slots)
	if (INamedSlotInterface* SlotHost = Cast<INamedSlotInterface>(Widget))
	{
		TArray<FName> SlotNames;
		SlotHost->GetSlotNames(SlotNames);
		for (const FName& SlotName : SlotNames)
		{
			if (UWidget* Content = SlotHost->GetContentForSlot(SlotName))
			{
				FWidgetAuditData SlotData = GatherWidgetData(Content);
				SlotData.SlotName = SlotName.ToString();
				Data.Children.Add(MoveTemp(SlotData));
			}
		}
	}

	return Data;
}

// ============================================================================
// Thread-safe serialize functions (POD structs to Markdown, no UObject access)
// ============================================================================

FString FBlueprintGraphAuditor::SerializeToMarkdown(const FBlueprintAuditData& Data)
{
	FString Result;
	Result.Reserve(4096);

	// --- Header block ---
	Result += FString::Printf(TEXT("# %s\n"), *Data.Name);
	Result += FString::Printf(TEXT("Path: %s\n"), *Data.Path);
	Result += FString::Printf(TEXT("Parent: %s\n"), *Data.ParentClass);
	Result += FString::Printf(TEXT("Type: %s\n"), *Data.BlueprintType);
	if (!Data.CompileStatus.IsEmpty())
	{
		Result += FString::Printf(TEXT("Status: %s\n"), *Data.CompileStatus);
	}

	if (!Data.SourceFilePath.IsEmpty())
	{
		Result += FString::Printf(TEXT("SourcePath: %s\n"), *FAuditFileUtils::ToProjectRelativeSourcePath(Data.SourceFilePath));
		Result += FString::Printf(TEXT("Hash: %s\n"), *FAuditFileUtils::ComputeFileHash(Data.SourceFilePath));
	}

	// --- Variables ---
	if (Data.Variables.Num() > 0)
	{
		Result += TEXT("\n## Variables\n");
		Result += TEXT("| Name | Type | Category | Editable | Replicated | Default |\n");
		Result += TEXT("|------|------|----------|----------|------------|---------|\n");
		for (const FVariableAuditData& Var : Data.Variables)
		{
			Result += FString::Printf(TEXT("| %s | %s | %s | %s | %s | %s |\n"),
				*Var.Name, *Var.Type, *Var.Category,
				Var.bInstanceEditable ? TEXT("Yes") : TEXT("No"),
				Var.bReplicated ? TEXT("Yes") : TEXT("No"),
				*Var.DefaultValue);
		}
	}

	// --- Property Overrides ---
	if (Data.PropertyOverrides.Num() > 0)
	{
		Result += TEXT("\n## Property Overrides\n");
		FathomAuditHelpers::FPropertyRenderStyle Style;
		Style.Indent = TEXT("");
		Style.bUseBullet = true;
		Style.InlineSeparator = TEXT(" = ");
		FathomAuditHelpers::SerializePropertyOverridesToMarkdown(Result, Data.PropertyOverrides, Style);
	}

	// --- Interfaces ---
	if (Data.Interfaces.Num() > 0)
	{
		Result += TEXT("\n## Interfaces\n");
		for (const FString& Iface : Data.Interfaces)
		{
			Result += FString::Printf(TEXT("- %s\n"), *Iface);
		}
	}

	// --- Components ---
	if (Data.Components.Num() > 0)
	{
		Result += TEXT("\n## Components\n");

		// Build hierarchy tree using parent references
		TMap<FString, TArray<const FComponentAuditData*>> ChildMap;
		TArray<const FComponentAuditData*> Roots;

		for (const FComponentAuditData& Comp : Data.Components)
		{
			if (Comp.ParentComponentName.IsEmpty())
			{
				Roots.Add(&Comp);
			}
			else
			{
				ChildMap.FindOrAdd(Comp.ParentComponentName).Add(&Comp);
			}
		}

		// Recursive tree renderer
		TFunction<void(const FComponentAuditData*, int32)> RenderTree =
			[&](const FComponentAuditData* Comp, int32 Depth)
		{
			for (int32 i = 0; i < Depth; ++i) Result += TEXT("  ");
			Result += FString::Printf(TEXT("- %s (%s)\n"), *Comp->Name, *Comp->Class);

			if (const TArray<const FComponentAuditData*>* Children = ChildMap.Find(Comp->Name))
			{
				for (const FComponentAuditData* Child : *Children)
				{
					RenderTree(Child, Depth + 1);
				}
			}
		};

		for (const FComponentAuditData* Root : Roots)
		{
			RenderTree(Root, 0);
		}

		// Per-component property override sections
		for (const FComponentAuditData& Comp : Data.Components)
		{
			if (Comp.PropertyOverrides.Num() == 0) continue;

			Result += FString::Printf(TEXT("\n### %s (%s)\n"), *Comp.Name, *Comp.Class);
			FathomAuditHelpers::FPropertyRenderStyle CompStyle;
			CompStyle.Indent = TEXT("");
			CompStyle.bUseBullet = true;
			CompStyle.InlineSeparator = TEXT(" = ");
			FathomAuditHelpers::SerializePropertyOverridesToMarkdown(Result, Comp.PropertyOverrides, CompStyle);
		}
	}

	// --- Timelines ---
	if (Data.Timelines.Num() > 0)
	{
		Result += TEXT("\n## Timelines\n");
		Result += TEXT("| Name | Length | Loop | AutoPlay | Float | Vector | Color | Event |\n");
		Result += TEXT("|------|--------|------|----------|-------|--------|-------|-------|\n");
		for (const FTimelineAuditData& TL : Data.Timelines)
		{
			Result += FString::Printf(TEXT("| %s | %.2f | %s | %s | %d | %d | %d | %d |\n"),
				*TL.Name, TL.Length,
				TL.bLooping ? TEXT("Yes") : TEXT("No"),
				TL.bAutoPlay ? TEXT("Yes") : TEXT("No"),
				TL.FloatTrackCount, TL.VectorTrackCount,
				TL.LinearColorTrackCount, TL.EventTrackCount);
		}
	}

	// --- Widget Tree ---
	if (Data.WidgetTree.IsSet())
	{
		Result += TEXT("\n## Widget Tree\n");
		Result += SerializeWidgetToMarkdown(Data.WidgetTree.GetValue(), 0);
	}

	// --- Event Graphs ---
	for (const FGraphAuditData& Graph : Data.EventGraphs)
	{
		Result += TEXT("\n");
		Result += SerializeGraphToMarkdown(Graph, TEXT("EventGraph"));
	}

	// --- Function Graphs ---
	for (const FGraphAuditData& Graph : Data.FunctionGraphs)
	{
		Result += TEXT("\n");
		Result += SerializeGraphToMarkdown(Graph, TEXT("Function"));
	}

	// --- Macro Graphs ---
	for (const FGraphAuditData& Graph : Data.MacroGraphs)
	{
		Result += TEXT("\n");
		Result += SerializeGraphToMarkdown(Graph, TEXT("Macro"));
	}

	return Result;
}

// ============================================================================
// Graph partitioning helpers (issue #38: separate event-graph entry-point flows)
// ============================================================================

namespace
{
	/**
	 * Build a "## " / "### " heading prefix at the given level. Caps at h6.
	 */
	FString MakeHeadingHashes(int32 Level)
	{
		const int32 N = FMath::Clamp(Level, 1, 6);
		FString Out;
		Out.Reserve(N + 1);
		for (int32 i = 0; i < N; ++i) Out += TEXT("#");
		Out += TEXT(" ");
		return Out;
	}

	/**
	 * A node is an exec entry iff it has at least one outgoing exec edge AND zero
	 * incoming exec edges. This catches Event / CustomEvent / FunctionEntry /
	 * Tunnel(Inputs) / input-action Other nodes uniformly via topology.
	 */
	TArray<int32> FindEntryNodeIds(const FGraphAuditData& Data)
	{
		TSet<int32> WithIncomingExec;
		TSet<int32> WithOutgoingExec;
		for (const FExecEdge& E : Data.ExecFlows)
		{
			WithIncomingExec.Add(E.TargetNodeId);
			WithOutgoingExec.Add(E.SourceNodeId);
		}
		TArray<int32> Entries;
		for (const FNodeAuditData& N : Data.Nodes)
		{
			if (WithOutgoingExec.Contains(N.Id) && !WithIncomingExec.Contains(N.Id))
			{
				Entries.Add(N.Id);
			}
		}
		Entries.Sort();
		return Entries;
	}

	struct FGraphPartition
	{
		TArray<int32> EntryIds;
		TMap<int32, TSet<int32>> NodesByEntry;       // entry id -> nodes in section
		TMap<int32, TArray<int32>> EntriesPerNode;   // node id -> sorted list of entries that own it
		TArray<int32> OrphanNodeIds;                 // not reachable from any entry
	};

	/**
	 * For each entry: forward-BFS along exec to collect reachable exec nodes, then
	 * close over data-input dependencies (recursing through pure sources). Records
	 * both per-entry membership and the inverted entries-per-node map for shared
	 * annotations.
	 */
	FGraphPartition ComputePartition(const FGraphAuditData& Data, const TArray<int32>& EntryIds)
	{
		FGraphPartition Part;
		Part.EntryIds = EntryIds;

		TMap<int32, TArray<int32>> OutExec;
		TMap<int32, TArray<int32>> InData;
		for (const FExecEdge& E : Data.ExecFlows)
		{
			OutExec.FindOrAdd(E.SourceNodeId).Add(E.TargetNodeId);
		}
		for (const FDataEdge& D : Data.DataFlows)
		{
			InData.FindOrAdd(D.TargetNodeId).Add(D.SourceNodeId);
		}

		// "Pure" for the closure-recursion decision: marked pure OR not part of any exec edge.
		TSet<int32> AnyExec;
		for (const FExecEdge& E : Data.ExecFlows)
		{
			AnyExec.Add(E.SourceNodeId);
			AnyExec.Add(E.TargetNodeId);
		}
		TMap<int32, bool> IsPure;
		for (const FNodeAuditData& N : Data.Nodes)
		{
			IsPure.Add(N.Id, N.bPure || !AnyExec.Contains(N.Id));
		}

		for (int32 Entry : EntryIds)
		{
			TSet<int32> Section;
			TArray<int32> Queue;
			Section.Add(Entry);
			Queue.Add(Entry);

			// Forward exec BFS.
			while (Queue.Num() > 0)
			{
				const int32 N = Queue.Pop(EAllowShrinking::No);
				if (const TArray<int32>* Outs = OutExec.Find(N))
				{
					for (int32 T : *Outs)
					{
						bool bAlready = false;
						Section.Add(T, &bAlready);
						if (!bAlready) Queue.Add(T);
					}
				}
			}

			// Data-input closure: for each node currently in Section, pull its data
			// sources. Recurse through pure sources only (impure nodes anchor on their
			// own exec chain elsewhere).
			TArray<int32> DataQueue = Section.Array();
			while (DataQueue.Num() > 0)
			{
				const int32 N = DataQueue.Pop(EAllowShrinking::No);
				if (const TArray<int32>* Sources = InData.Find(N))
				{
					for (int32 S : *Sources)
					{
						bool bAlready = false;
						Section.Add(S, &bAlready);
						if (!bAlready && IsPure.FindRef(S))
						{
							DataQueue.Add(S);
						}
					}
				}
			}

			for (int32 N : Section)
			{
				Part.EntriesPerNode.FindOrAdd(N).Add(Entry);
			}
			Part.NodesByEntry.Add(Entry, MoveTemp(Section));
		}

		// Sort entries-per-node lists for deterministic shared-annotation output.
		for (auto& Kvp : Part.EntriesPerNode)
		{
			Kvp.Value.Sort();
		}

		// Orphans = any node not in any entry's section (typically standalone comments
		// or disconnected dead code).
		for (const FNodeAuditData& N : Data.Nodes)
		{
			if (!Part.EntriesPerNode.Contains(N.Id))
			{
				Part.OrphanNodeIds.Add(N.Id);
			}
		}
		return Part;
	}

	/** Display name for an entry node, used in shared-annotation lists. */
	FString MakeEntryDisplayName(const FNodeAuditData& Node)
	{
		return Node.Name.IsEmpty() ? Node.Type : Node.Name;
	}

	/** Render one node-table row. SharedWith is empty for the flat / single-entry case. */
	void AppendNodeRow(FString& Out, const FNodeAuditData& Node, const TArray<FString>& SharedWith)
	{
		FString Details;
		if (!Node.Target.IsEmpty())
		{
			Details += Node.Target;
		}
		if (Node.bPure)
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += TEXT("pure");
		}
		if (Node.bLatent)
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += TEXT("latent");
		}
		if (!Node.bIsNative && Node.Type == TEXT("CallFunction"))
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += TEXT("not-native");
		}
		for (const FDefaultInputData& Bound : Node.PinBindings)
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += FString::Printf(TEXT("%s <- bind %s"), *Bound.Name, *Bound.Value);
		}
		for (const FDefaultInputData& Input : Node.DefaultInputs)
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += FString::Printf(TEXT("%s=%s"), *Input.Name, *Input.Value);
		}
		for (const FDefaultInputData& Prop : Node.NodeProperties)
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += FString::Printf(TEXT("%s=%s"), *Prop.Name, *Prop.Value);
		}
		for (const FDefaultInputData& Function : Node.NodeFunctions)
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += FString::Printf(TEXT("%s=%s"), *Function.Name, *Function.Value);
		}
		if (!Node.Tag.IsEmpty())
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += FString::Printf(TEXT("Tag=%s"), *Node.Tag);
		}
		if (!Node.CompilerMessage.IsEmpty())
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += Node.CompilerMessage;
		}
		if (SharedWith.Num() > 0)
		{
			if (!Details.IsEmpty()) Details += TEXT(", ");
			Details += TEXT("[shared with: ");
			for (int32 i = 0; i < SharedWith.Num(); ++i)
			{
				if (i > 0) Details += TEXT(", ");
				Details += SharedWith[i];
			}
			Details += TEXT("]");
		}
		Out += FString::Printf(TEXT("| %d | %s | %s | %s |\n"),
			Node.Id, *Node.Type, *Node.Name, *Details);
	}

	/**
	 * Render a node table for a subset of node ids (preserving Data.Nodes order, which
	 * is id-ordered). When EntriesPerNode is non-null and a node is shared across
	 * multiple entries, the row gets a "[shared with: ...]" annotation excluding the
	 * current section's entry id.
	 */
	void AppendNodeTable(FString& Out,
	                     const FGraphAuditData& Data,
	                     const TSet<int32>& NodeIds,
	                     const TMap<int32, FString>& EntryDisplayNameById,
	                     const TMap<int32, TArray<int32>>* EntriesPerNode,
	                     int32 OmitFromSharedListId)
	{
		if (NodeIds.Num() == 0) return;
		Out += TEXT("| Id | Type | Name | Details |\n");
		Out += TEXT("|----|------|------|---------|\n");
		for (const FNodeAuditData& Node : Data.Nodes)
		{
			if (!NodeIds.Contains(Node.Id)) continue;
			TArray<FString> SharedWith;
			if (EntriesPerNode)
			{
				if (const TArray<int32>* Entries = EntriesPerNode->Find(Node.Id))
				{
					if (Entries->Num() > 1)
					{
						for (int32 EId : *Entries)
						{
							if (EId == OmitFromSharedListId) continue;
							SharedWith.Add(EntryDisplayNameById.FindRef(EId));
						}
					}
				}
			}
			AppendNodeRow(Out, Node, SharedWith);
		}
	}

	/**
	 * Append "Exec: ..." and "Data: ..." lines limited to edges where both endpoints
	 * are in NodeIds. Pin-name elision for "then" mirrors the flat renderer.
	 */
	void AppendExecAndDataLines(FString& Out, const FGraphAuditData& Data, const TSet<int32>& NodeIds)
	{
		bool bWroteExec = false;
		for (const FExecEdge& E : Data.ExecFlows)
		{
			if (!NodeIds.Contains(E.SourceNodeId) || !NodeIds.Contains(E.TargetNodeId)) continue;
			if (!bWroteExec)
			{
				Out += TEXT("\nExec: ");
				bWroteExec = true;
			}
			else
			{
				Out += TEXT(", ");
			}
			if (E.SourcePinName.Equals(TEXT("then"), ESearchCase::IgnoreCase))
			{
				Out += FString::Printf(TEXT("%d->%d"), E.SourceNodeId, E.TargetNodeId);
			}
			else
			{
				Out += FString::Printf(TEXT("%d-[%s]->%d"), E.SourceNodeId, *E.SourcePinName, E.TargetNodeId);
			}
		}
		if (bWroteExec) Out += TEXT("\n");

		bool bWroteData = false;
		for (const FDataEdge& D : Data.DataFlows)
		{
			if (!NodeIds.Contains(D.SourceNodeId) || !NodeIds.Contains(D.TargetNodeId)) continue;
			if (!bWroteData)
			{
				Out += TEXT("Data: ");
				bWroteData = true;
			}
			else
			{
				Out += TEXT(", ");
			}
			Out += FString::Printf(TEXT("%d.%s->%d.%s"),
				D.SourceNodeId, *D.SourcePinName, D.TargetNodeId, *D.TargetPinName);
		}
		if (bWroteData) Out += TEXT("\n");
	}

	/** Forward declaration so internal recursion can target the level-aware variant. */
	FString SerializeGraphAtLevel(const FGraphAuditData& Data, const FString& Prefix, int32 HeadingLevel);

	void AppendGraphHeading(FString& Out, const FGraphAuditData& Data, const FString& Prefix, int32 HeadingLevel)
	{
		const FString H = MakeHeadingHashes(HeadingLevel);

		if (Prefix == TEXT("Function"))
		{
			Out += H + TEXT("Function: ") + Data.Name + TEXT("(");
			for (int32 i = 0; i < Data.Inputs.Num(); ++i)
			{
				if (i > 0) Out += TEXT(", ");
				Out += Data.Inputs[i].Name + TEXT(": ") + Data.Inputs[i].Type;
			}
			Out += TEXT(")");
			if (Data.Outputs.Num() > 0)
			{
				Out += TEXT(" -> ");
				for (int32 i = 0; i < Data.Outputs.Num(); ++i)
				{
					if (i > 0) Out += TEXT(", ");
					Out += Data.Outputs[i].Name + TEXT(": ") + Data.Outputs[i].Type;
				}
			}
			Out += TEXT("\n");
		}
		else if (Prefix == TEXT("Macro"))
		{
			Out += H + TEXT("Macro: ") + Data.Name;
			if (Data.Inputs.Num() > 0 || Data.Outputs.Num() > 0)
			{
				Out += TEXT("(");
				for (int32 i = 0; i < Data.Inputs.Num(); ++i)
				{
					if (i > 0) Out += TEXT(", ");
					Out += Data.Inputs[i].Name + TEXT(": ") + Data.Inputs[i].Type;
				}
				Out += TEXT(")");
				if (Data.Outputs.Num() > 0)
				{
					Out += TEXT(" -> ");
					for (int32 i = 0; i < Data.Outputs.Num(); ++i)
					{
						if (i > 0) Out += TEXT(", ");
						Out += Data.Outputs[i].Name + TEXT(": ") + Data.Outputs[i].Type;
					}
				}
			}
			Out += TEXT("\n");
		}
		else if (Prefix == TEXT("EventGraph"))
		{
			Out += FString::Printf(TEXT("%s%s\n"), *H, *Data.Name);
		}
		else
		{
			// Sub-graphs: "Collapsed: X", "State Machine: X", "State: X", "Transition: A to B", ...
			Out += FString::Printf(TEXT("%s%s: %s\n"), *H, *Prefix, *Data.Name);
		}
	}

	/**
	 * One-line binding/perf summary for graphs containing anim nodes. Wired pins
	 * exclude pose links. Blueprint-updated nodes are those carrying the anim
	 * compiler's "uses Blueprint to update its values" warning (persisted on the
	 * node); the rest of the anim nodes are on the fast path. The warning is
	 * matched by its English text: BlueprintUsage is transient, so the saved
	 * message is the only record, and a localized editor reports 0.
	 */
	void AppendAnimGraphSummary(FString& Out, const FGraphAuditData& Data)
	{
		int32 AnimNodes = 0, BoundPins = 0, WiredPins = 0, NodeFunctions = 0, BlueprintUpdated = 0;
		for (const FNodeAuditData& Node : Data.Nodes)
		{
			if (!Node.bAnimNode) continue;
			++AnimNodes;
			BoundPins += Node.PinBindings.Num();
			WiredPins += Node.WiredValuePins;
			NodeFunctions += Node.NodeFunctions.Num();
			if (Node.CompilerMessage.Contains(TEXT("uses Blueprint to update")))
			{
				++BlueprintUpdated;
			}
		}
		if (AnimNodes == 0) return;
		Out += FString::Printf(
			TEXT("Anim nodes: %d (fast path %d, Blueprint-updated %d), bound pins: %d, wired pins: %d, node functions: %d\n"),
			AnimNodes, AnimNodes - BlueprintUpdated, BlueprintUpdated, BoundPins, WiredPins, NodeFunctions);

		// One line per Blueprint-updated node naming what blocks the fast path
		for (const FNodeAuditData& Node : Data.Nodes)
		{
			if (!Node.bAnimNode || !Node.CompilerMessage.Contains(TEXT("uses Blueprint to update"))) continue;
			Out += FString::Printf(TEXT("Blueprint-updated %d (%s): %s\n"), Node.Id, *Node.Name,
				Node.FastPathBlockers.Num() > 0
					? *FString::Join(Node.FastPathBlockers, TEXT(", "))
					: TEXT("no blocking wire found (a warning saved before the graph last changed, a split pin left at defaults, or fast-path member access disabled in project settings)"));
		}
		Out += TEXT("\n");
	}

	/** Owner settings, warnings and start-state order rendered right under a graph heading. */
	void AppendHeaderLines(FString& Out, const FGraphAuditData& Data)
	{
		if (Data.HeaderLines.Num() == 0) return;
		for (const FString& Line : Data.HeaderLines)
		{
			Out += Line + TEXT("\n");
		}
		// A heading-only entry (shared rule graph) is followed by the sub-graph separator
		if (Data.Nodes.Num() > 0)
		{
			Out += TEXT("\n");
		}
	}

	FString SerializeGraphAtLevel(const FGraphAuditData& Data, const FString& Prefix, int32 HeadingLevel)
	{
		FString Result;
		Result.Reserve(2048);

		AppendGraphHeading(Result, Data, Prefix, HeadingLevel);
		AppendHeaderLines(Result, Data);
		AppendAnimGraphSummary(Result, Data);

		// Decide whether to partition by entry node. Functions/macros and simple
		// single-event graphs fall back to the original flat layout.
		const TArray<int32> EntryIds = FindEntryNodeIds(Data);
		const bool bPartition = EntryIds.Num() > 1;

		if (!bPartition)
		{
			TSet<int32> AllIds;
			AllIds.Reserve(Data.Nodes.Num());
			for (const FNodeAuditData& N : Data.Nodes) AllIds.Add(N.Id);
			AppendNodeTable(Result, Data, AllIds, /*EntryNames=*/{}, /*EntriesPerNode=*/nullptr, INDEX_NONE);
			AppendExecAndDataLines(Result, Data, AllIds);
		}
		else
		{
			const FGraphPartition Part = ComputePartition(Data, EntryIds);

			TMap<int32, FString> EntryDisplayNameById;
			for (const FNodeAuditData& N : Data.Nodes)
			{
				if (Part.NodesByEntry.Contains(N.Id))
				{
					EntryDisplayNameById.Add(N.Id, MakeEntryDisplayName(N));
				}
			}

			const FString EntryHeading = MakeHeadingHashes(HeadingLevel + 1);
			for (int32 EId : EntryIds)
			{
				Result += FString::Printf(TEXT("\n%sEntry: %s\n"),
					*EntryHeading, *EntryDisplayNameById[EId]);
				const TSet<int32>& Section = Part.NodesByEntry[EId];
				AppendNodeTable(Result, Data, Section, EntryDisplayNameById, &Part.EntriesPerNode, EId);
				AppendExecAndDataLines(Result, Data, Section);
			}

			if (Part.OrphanNodeIds.Num() > 0)
			{
				Result += FString::Printf(TEXT("\n%sOther Nodes\n"), *EntryHeading);
				const TSet<int32> OrphanSet(Part.OrphanNodeIds);
				AppendNodeTable(Result, Data, OrphanSet, EntryDisplayNameById, /*EntriesPerNode=*/nullptr, INDEX_NONE);
				// Orphans have no edges to other nodes; AppendExecAndDataLines would emit nothing.
			}
		}

		// Recursive sub-graphs nest one heading level deeper.
		for (const FGraphAuditData& Sub : Data.SubGraphs)
		{
			Result += TEXT("\n");
			Result += SerializeGraphAtLevel(Sub, Sub.Kind.IsEmpty() ? FString(TEXT("Collapsed")) : Sub.Kind, HeadingLevel + 1);
		}

		return Result;
	}
}

FString FBlueprintGraphAuditor::SerializeGraphToMarkdown(const FGraphAuditData& Data, const FString& Prefix)
{
	// Top-level graphs (EventGraph / Function / Macro) render at heading level 2.
	// Collapsed sub-graphs reached via the recursion bump to level 3+.
	return SerializeGraphAtLevel(Data, Prefix, 2);
}

FString FBlueprintGraphAuditor::SerializeWidgetToMarkdown(const FWidgetAuditData& Data, int32 Indent)
{
	FString Result;

	// Build indent string (two spaces per level)
	FString IndentStr;
	for (int32 i = 0; i < Indent; ++i)
	{
		IndentStr += TEXT("  ");
	}

	Result += IndentStr;
	Result += FString::Printf(TEXT("- %s (%s)"), *Data.Name, *Data.Class);
	if (Data.bIsVariable)
	{
		Result += TEXT(" [var]");
	}
	if (!Data.SlotName.IsEmpty())
	{
		Result += FString::Printf(TEXT(" [slot:%s]"), *Data.SlotName);
	}
	Result += TEXT("\n");

	for (const FWidgetAuditData& Child : Data.Children)
	{
		Result += SerializeWidgetToMarkdown(Child, Indent + 1);
	}

	return Result;
}
