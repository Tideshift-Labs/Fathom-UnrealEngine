#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Audit/BlueprintGraphAuditor.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "GameFramework/Actor.h"
#include "Interfaces/Interface_AssetUserData.h"
#include "K2Node_IfThenElse.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/ScopeExit.h"
#include "UObject/Package.h"

// Variable defaults read from the generated class CDO, zero-valued pin literals
// spelled out, and interface function graphs. Builds a transient Actor Blueprint.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomBlueprintDefaultsTest, "Fathom.Audit.BlueprintDefaults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace
{
	FEdGraphPinType MakePinType(const FName Category, const FName SubCategory = NAME_None, UObject* SubCategoryObject = nullptr,
		const EPinContainerType Container = EPinContainerType::None)
	{
		FEdGraphPinType Type;
		Type.PinCategory = Category;
		Type.PinSubCategory = SubCategory;
		Type.PinSubCategoryObject = SubCategoryObject;
		Type.ContainerType = Container;
		return Type;
	}

	const FVariableAuditData* FindVariable(const FBlueprintAuditData& Data, const TCHAR* Name)
	{
		return Data.Variables.FindByPredicate([Name](const FVariableAuditData& V) { return V.Name == Name; });
	}
}

bool FFathomBlueprintDefaultsTest::RunTest(const FString& Parameters)
{
	UBlueprint* BP = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("BP_FathomDefaultsTest")),
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	if (!TestNotNull(TEXT("Blueprint"), BP))
	{
		return false;
	}
	// CreateBlueprint makes it standalone; let GC take it so editor-wide passes over
	// loaded Blueprints do not meet the fake interface entry
	ON_SCOPE_EXIT
	{
		BP->ImplementedInterfaces.Reset();
		BP->ClearFlags(RF_Standalone | RF_Public);
		BP->MarkAsGarbage();
	};

	FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Blend Time"), MakePinType(UEdGraphSchema_K2::PC_Real, UEdGraphSchema_K2::PC_Double), TEXT("0.25"));
	FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("bEnabled"), MakePinType(UEdGraphSchema_K2::PC_Boolean), TEXT("true"));
	FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Tiny"), MakePinType(UEdGraphSchema_K2::PC_Real, UEdGraphSchema_K2::PC_Double));
	FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Unset"), MakePinType(UEdGraphSchema_K2::PC_Real, UEdGraphSchema_K2::PC_Double));
	FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Offset"), MakePinType(UEdGraphSchema_K2::PC_Struct, NAME_None, TBaseStructure<FVector>::Get()));
	FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Spawn"), MakePinType(UEdGraphSchema_K2::PC_Struct, NAME_None, TBaseStructure<FTransform>::Get()));
	FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Counts"), MakePinType(UEdGraphSchema_K2::PC_Int, NAME_None, nullptr, EPinContainerType::Array));
	FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Label"), MakePinType(UEdGraphSchema_K2::PC_String));
	FBlueprintEditorUtils::SetBlueprintVariableCategory(BP, TEXT("Offset"), nullptr, FText::FromString(TEXT("Rig|Offsets")), true);
	FKismetEditorUtilities::CompileBlueprint(BP);
	if (!TestNotNull(TEXT("Generated class"), BP->GeneratedClass.Get()))
	{
		return false;
	}

	// Values set on the CDO the way the Details panel stores them
	UObject* CDO = BP->GeneratedClass->GetDefaultObject();
	const auto ValuePtr = [CDO](const TCHAR* Name) -> void*
	{
		const FProperty* Prop = FindFProperty<FProperty>(CDO->GetClass(), Name);
		return Prop ? Prop->ContainerPtrToValuePtr<void>(CDO) : nullptr;
	};
	if (double* Tiny = static_cast<double*>(ValuePtr(TEXT("Tiny"))))
	{
		*Tiny = 1e-7;
	}
	if (FVector* Offset = static_cast<FVector*>(ValuePtr(TEXT("Offset"))))
	{
		*Offset = FVector(1.0, 2.5, -3.0);
	}
	if (FTransform* Spawn = static_cast<FTransform*>(ValuePtr(TEXT("Spawn"))))
	{
		Spawn->SetTranslation(FVector(10.0, 0.0, 0.0));
	}
	if (TArray<int32>* Counts = static_cast<TArray<int32>*>(ValuePtr(TEXT("Counts"))))
	{
		*Counts = { 1, 2, 3 };
	}
	if (FString* Label = static_cast<FString*>(ValuePtr(TEXT("Label"))))
	{
		*Label = FString::ChrN(200, TEXT('a'));
	}

	// Interface function with outputs: its graph lives on the interface entry
	UEdGraph* InterfaceGraph = NewObject<UEdGraph>(BP, TEXT("GetValues"), RF_Transient);
	UK2Node_IfThenElse* Branch = NewObject<UK2Node_IfThenElse>(InterfaceGraph, NAME_None, RF_Transient);
	InterfaceGraph->Nodes.Add(Branch);
	Branch->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Exec, UEdGraphSchema_K2::PN_Execute);
	// Empty literal, as macro instances such as DoOnce leave their bool pins
	Branch->CreatePin(EGPD_Input, UEdGraphSchema_K2::PC_Boolean, TEXT("Condition"));
	FBPInterfaceDescription& Interface = BP->ImplementedInterfaces.AddDefaulted_GetRef();
	Interface.Interface = UInterface_AssetUserData::StaticClass();
	Interface.Graphs.Add(InterfaceGraph);

	FBlueprintAuditData Data = FBlueprintGraphAuditor::GatherBlueprintData(BP);

	const auto ExpectDefault = [this, &Data](const TCHAR* Name, const FString& Expected)
	{
		const FVariableAuditData* Var = FindVariable(Data, Name);
		if (TestNotNull(FString::Printf(TEXT("Variable %s"), Name), Var))
		{
			TestEqual(FString::Printf(TEXT("Default of %s"), Name), Var->DefaultValue, Expected);
		}
	};
	ExpectDefault(TEXT("Blend Time"), TEXT("0.25"));
	ExpectDefault(TEXT("bEnabled"), TEXT("True"));
	ExpectDefault(TEXT("Tiny"), TEXT("1e-07"));
	ExpectDefault(TEXT("Unset"), TEXT(""));
	ExpectDefault(TEXT("Offset"), TEXT("(1.0, 2.5, -3.0)"));
	ExpectDefault(TEXT("Spawn"), TEXT("(Translation=(10.0, 0.0, 0.0))"));
	ExpectDefault(TEXT("Counts"), TEXT("[1, 2, 3]"));
	if (const FVariableAuditData* Offset = FindVariable(Data, TEXT("Offset")))
	{
		TestEqual(TEXT("Nested category escaped"), Offset->Category, FString(TEXT("Rig\\|Offsets")));
	}
	if (const FVariableAuditData* Label = FindVariable(Data, TEXT("Label")))
	{
		TestEqual(TEXT("Long default truncated"), Label->DefaultValue.Len(), 120);
		TestTrue(TEXT("Truncation marker"), Label->DefaultValue.EndsWith(TEXT("...")));
	}

	// No source file for a transient asset
	Data.SourceFilePath.Empty();
	const FString Markdown = FBlueprintGraphAuditor::SerializeToMarkdown(Data);
	TestTrue(TEXT("Default column"), Markdown.Contains(TEXT("| Name | Type | Category | Editable | Replicated | Default |")));
	// Category is localized, so match around it. AddMemberVariable sets DisableEditOnInstance.
	TestTrue(TEXT("Default cell"), Markdown.Contains(TEXT("| bEnabled | bool | ")) && Markdown.Contains(TEXT(" | No | No | True |")));
	TestTrue(TEXT("Interface graph heading"), Markdown.Contains(TEXT("## Function: GetValues()\nInterface: Interface_AssetUserData\n")));
	TestTrue(TEXT("Empty bool literal spelled out"), Markdown.Contains(TEXT("| Branch | Branch | Condition=false |")));

	return true;
}

#endif
