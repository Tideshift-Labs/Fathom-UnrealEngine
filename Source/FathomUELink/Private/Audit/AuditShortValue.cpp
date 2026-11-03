#include "Audit/AuditHelpers.h"

#include "Internationalization/Text.h"
#include "StructUtils/InstancedStruct.h"
#include "StructUtils/PropertyBag.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"
#include <cstdio>

using namespace FathomAuditHelpers;

/** Escape a value rendered inside a Markdown table cell or a one-line list. */
FString FathomAuditHelpers::EscapeCell(FString Value)
{
	Value.ReplaceInline(TEXT("|"), TEXT("\\|"));
	Value.ReplaceInline(TEXT("\r"), TEXT(""));
	Value.ReplaceInline(TEXT("\n"), TEXT(" "));
	return Value;
}

/** True when a value equals a freshly initialized one of its type (zero, or a struct's own defaults). */
bool FathomAuditHelpers::IsTypeDefault(const FProperty* Prop, const void* ValuePtr)
{
	void* Fresh = FMemory::Malloc(Prop->GetSize(), Prop->GetMinAlignment());
	Prop->InitializeValue(Fresh);
	const bool bDefault = Prop->Identical(ValuePtr, Fresh);
	Prop->DestroyValue(Fresh);
	FMemory::Free(Fresh);
	return bDefault;
}

FString FathomAuditHelpers::TruncateValue(FString Value)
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
FString FathomAuditHelpers::FormatReal(const double Value, const bool bSinglePrecision)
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
FString FathomAuditHelpers::FormatEnumValue(const UEnum* Enum, const int64 Value)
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
FString FathomAuditHelpers::QuoteString(const FString& Value)
{
	static const TArray<TCHAR> Escaped = { TEXT('\\'), TEXT('"'), TEXT('\n'), TEXT('\r') };
	return TEXT("\"") + Value.ReplaceCharWithEscapedChar(&Escaped) + TEXT("\"");
}

FString FathomAuditHelpers::FormatShortStruct(const UScriptStruct* Struct, const void* StructPtr)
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
	if (Struct == TBaseStructure<FQuat>::Get())
	{
		const FQuat& Q = *static_cast<const FQuat*>(StructPtr);
		return Tuple({ Q.X, Q.Y, Q.Z, Q.W });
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
FString FathomAuditHelpers::FormatShortValue(const FProperty* Prop, const void* ValuePtr)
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
