#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/AnimBlueprint.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Audit/AuditExtensionRegistry.h"
#include "Audit/AuditFileUtils.h"
#include "Audit/StaleCheckClassifier.h"
#include "BehaviorTree/BehaviorTree.h"
#include "BlueprintAuditSubsystem.h"
#include "Curves/CurveFloat.h"
#include "Engine/Blueprint.h"
#include "Engine/CompositeDataTable.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "Engine/Texture2D.h"
#include "FathomControlRig.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "StructUtils/UserDefinedStruct.h"
#include "UObject/Package.h"
#include "UObject/UObjectHash.h"

// The stale-check classifier, from hand-built registry data, and the audited
// object selection, from in-memory objects. Nothing is read from or written to disk.

namespace
{
	using EResult = EStaleCheckClassification;

	const TCHAR* TestExtensionA = TEXT("FathomClassifierTestA");
	const TCHAR* TestExtensionB = TEXT("FathomClassifierTestB");

	FTopLevelAssetPath MakeClassPath(const TCHAR* Package, const TCHAR* Name)
	{
		return FTopLevelAssetPath(FName(Package), FName(Name));
	}

	// Fake classes, as the registry would report them.
	FTopLevelAssetPath BlueprintDataAssetClass() { return MakeClassPath(TEXT("/Game/FathomTest/BP_TestData"), TEXT("BP_TestData_C")); }
	FTopLevelAssetPath ClaimedDeclinedClass() { return MakeClassPath(TEXT("/Script/FathomClassifierTest"), TEXT("ClaimedDataAsset")); }
	FTopLevelAssetPath ClaimedAcceptedClass() { return MakeClassPath(TEXT("/Script/FathomClassifierTest"), TEXT("ExtensionAsset")); }
	FTopLevelAssetPath SharedAcceptedClass() { return MakeClassPath(TEXT("/Script/FathomClassifierTest"), TEXT("SharedAsset")); }

	FAssetData MakeAsset(const TCHAR* PackageName, const TCHAR* AssetName, const FTopLevelAssetPath& ClassPath)
	{
		return FAssetData(FName(PackageName), FName(*FPackageName::GetLongPackagePath(PackageName)), FName(AssetName), ClassPath);
	}

	FAssetData MakeAsset(const TCHAR* PackageName, const FTopLevelAssetPath& ClassPath)
	{
		return MakeAsset(PackageName, *FPackageName::GetShortName(PackageName), ClassPath);
	}

	FTopLevelAssetPath ClassPathOf(const UClass* Class)
	{
		return Class->GetClassPathName();
	}

	const TCHAR* ToString(EResult Result)
	{
		switch (Result)
		{
		case EResult::Entry:        return TEXT("Entry");
		case EResult::NotAudited:   return TEXT("NotAudited");
		case EResult::UnknownClass: return TEXT("UnknownClass");
		case EResult::Filtered:     return TEXT("Filtered");
		}
		return TEXT("?");
	}

	struct FClassifierFixture
	{
		TSet<FTopLevelAssetPath> BlueprintClasses;
		TSet<FTopLevelAssetPath> DataAssetClasses;

		FClassifierFixture()
		{
			BlueprintClasses.Add(ClassPathOf(UBlueprint::StaticClass()));
			BlueprintClasses.Add(ClassPathOf(UAnimBlueprint::StaticClass()));
#if FATHOM_HAS_CONTROLRIG_BLUEPRINT
			BlueprintClasses.Add(ClassPathOf(UControlRigBlueprint::StaticClass()));
#endif
			DataAssetClasses.Add(ClassPathOf(UDataAsset::StaticClass()));
			DataAssetClasses.Add(ClassPathOf(UPrimaryDataAsset::StaticClass()));
			DataAssetClasses.Add(BlueprintDataAssetClass());
			DataAssetClasses.Add(ClaimedDeclinedClass());
			DataAssetClasses.Add(ClaimedAcceptedClass());
			DataAssetClasses.Add(SharedAcceptedClass());
		}

		EResult Classify(const FAssetData& Asset, FStaleCheckEntry& OutEntry) const
		{
			return FStaleCheckClassifier::TryMakeEntry(Asset, BlueprintClasses, DataAssetClasses, OutEntry);
		}
	};

	/** Expect a verdict, and for Entry the asset type. */
	void Expect(FAutomationTestBase& Test, const FClassifierFixture& Fixture, const FAssetData& Asset,
		EResult ExpectedResult, EAuditAssetType ExpectedType = EAuditAssetType::Blueprint)
	{
		const FString What = FString::Printf(TEXT("%s (%s)"), *Asset.GetObjectPathString(), *Asset.AssetClassPath.ToString());
		FStaleCheckEntry Entry;
		const EResult Result = Fixture.Classify(Asset, Entry);
		if (!Test.TestEqual(FString::Printf(TEXT("%s is %s"), *What, ToString(ExpectedResult)),
			FString(ToString(Result)), FString(ToString(ExpectedResult))))
		{
			return;
		}
		if (Result == EResult::Entry)
		{
			Test.TestEqual(FString::Printf(TEXT("%s type"), *What), static_cast<int32>(Entry.AssetType), static_cast<int32>(ExpectedType));
		}
		else
		{
			Test.TestTrue(FString::Printf(TEXT("%s leaves the entry untouched"), *What), Entry.PackageName.IsEmpty());
		}
	}

	FStaleCheckEntry MakeDataAssetEntry(const FAssetData& Asset, bool bForce = false)
	{
		FStaleCheckEntry Entry = FStaleCheckEntry::FromAsset(Asset, EAuditAssetType::DataAsset);
		Entry.bForce = bForce;
		return Entry;
	}

	/** Register a test extension that accepts the given classes, with the given entry type. */
	void RegisterTestExtension(const TCHAR* Name, TArray<FTopLevelAssetPath> Claimed,
		TFunction<bool(const FAssetData&)> Accepts, EAuditAssetType Type)
	{
		FAuditExtensionRegistry::FExtension Ext;
		Ext.Name = FName(Name);
		Ext.IsHandledAsset = [Claimed](const FAssetData& Asset) { return Claimed.Contains(Asset.AssetClassPath); };
		Ext.MakeStaleCheckEntry = [Accepts, Type](const FAssetData& Asset, FStaleCheckEntry& OutEntry)
		{
			if (!Accepts(Asset))
			{
				return false;
			}
			OutEntry = FStaleCheckEntry::FromAsset(Asset, Type);
			return true;
		};
		FAuditExtensionRegistry::Get().RegisterExtension(MoveTemp(Ext));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomStaleCheckClassifierTest, "Fathom.Audit.Classifier",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomStaleCheckClassifierTest::RunTest(const FString& Parameters)
{
	const FClassifierFixture Fixture;

	// A claims three classes: accepts one under its own folder only, and one
	// that B also accepts. A is registered first, so it wins the shared one.
	RegisterTestExtension(TestExtensionA, { ClaimedDeclinedClass(), ClaimedAcceptedClass(), SharedAcceptedClass() },
		[](const FAssetData& Asset)
		{
			return Asset.AssetClassPath == SharedAcceptedClass()
				|| (Asset.AssetClassPath == ClaimedAcceptedClass() && Asset.PackageName.ToString().StartsWith(TEXT("/Game/FathomTest/Accepted/")));
		},
		EAuditAssetType::PCG);
	RegisterTestExtension(TestExtensionB, { SharedAcceptedClass() },
		[](const FAssetData& Asset) { return Asset.AssetClassPath == SharedAcceptedClass(); },
		EAuditAssetType::StateTree);
	ON_SCOPE_EXIT
	{
		FAuditExtensionRegistry::Get().UnregisterExtension(FName(TestExtensionA));
		FAuditExtensionRegistry::Get().UnregisterExtension(FName(TestExtensionB));
	};

	// Native types, and the fields every entry gets.
	{
		const FAssetData Asset = MakeAsset(TEXT("/Game/FathomTest/BP_Actor"), ClassPathOf(UBlueprint::StaticClass()));
		FStaleCheckEntry Entry;
		if (TestEqual(TEXT("Blueprint is an entry"), FString(ToString(Fixture.Classify(Asset, Entry))), FString(TEXT("Entry"))))
		{
			TestEqual(TEXT("Blueprint type"), static_cast<int32>(Entry.AssetType), static_cast<int32>(EAuditAssetType::Blueprint));
			TestEqual(TEXT("PackageName"), Entry.PackageName, FString(TEXT("/Game/FathomTest/BP_Actor")));
			TestEqual(TEXT("Asset kept"), Entry.Asset.GetObjectPathString(), Asset.GetObjectPathString());
			TestFalse(TEXT("SourcePath set"), Entry.SourcePath.IsEmpty());
			TestTrue(TEXT("AuditPath ends in the package"), Entry.AuditPath.EndsWith(TEXT("FathomTest/BP_Actor.md")));
			TestFalse(TEXT("bForce defaults off"), Entry.bForce);
		}
	}
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/ABP_Char"), ClassPathOf(UAnimBlueprint::StaticClass())),
		EResult::Entry, EAuditAssetType::Blueprint);
#if FATHOM_HAS_CONTROLRIG_BLUEPRINT
	// Control Rigs go through the Blueprint entry; the gather picks the Control Rig auditor.
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/CR_Rig"), ClassPathOf(UControlRigBlueprint::StaticClass())),
		EResult::Entry, EAuditAssetType::Blueprint);
#endif
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/DT_Table"), ClassPathOf(UDataTable::StaticClass())),
		EResult::Entry, EAuditAssetType::DataTable);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/S_Struct"), ClassPathOf(UUserDefinedStruct::StaticClass())),
		EResult::Entry, EAuditAssetType::UserDefinedStruct);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/M_Mat"), ClassPathOf(UMaterial::StaticClass())),
		EResult::Entry, EAuditAssetType::Material);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/MI_Mat"), ClassPathOf(UMaterialInstanceConstant::StaticClass())),
		EResult::Entry, EAuditAssetType::Material);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/BT_Tree"), ClassPathOf(UBehaviorTree::StaticClass())),
		EResult::Entry, EAuditAssetType::BehaviorTree);

	// A file renamed outside the editor: the asset keeps its old name. The entry
	// must load that object, not one named after the package (bug 5).
	{
		const FAssetData Asset = MakeAsset(TEXT("/Game/FathomTest/BP_Renamed"), TEXT("BP_OldName"), ClassPathOf(UBlueprint::StaticClass()));
		FStaleCheckEntry Entry;
		if (TestEqual(TEXT("Renamed asset is an entry"), FString(ToString(Fixture.Classify(Asset, Entry))), FString(TEXT("Entry"))))
		{
			TestEqual(TEXT("Renamed asset loads by its own name"), Entry.Asset.GetObjectPathString(), FString(TEXT("/Game/FathomTest/BP_Renamed.BP_OldName")));
			TestEqual(TEXT("Renamed asset's package"), Entry.PackageName, FString(TEXT("/Game/FathomTest/BP_Renamed")));
			TestTrue(TEXT("Renamed asset's audit follows the package"), Entry.AuditPath.EndsWith(TEXT("FathomTest/BP_Renamed.md")));
		}
	}

	// Non-Blueprint native types match exactly, as the startup queries always did.
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/CDT_Table"), ClassPathOf(UCompositeDataTable::StaticClass())),
		EResult::NotAudited);
	if (const UClass* PreviewMaterial = FindObject<UClass>(MakeClassPath(TEXT("/Script/UnrealEd"), TEXT("PreviewMaterial"))))
	{
		Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/M_Preview"), ClassPathOf(PreviewMaterial)), EResult::NotAudited);
	}
	else
	{
		AddInfo(TEXT("UPreviewMaterial not loaded; skipped the Material subclass case."));
	}

	// DataAssets: native and Blueprint-defined classes, through the class set.
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/DA_Native"), ClassPathOf(UPrimaryDataAsset::StaticClass())),
		EResult::Entry, EAuditAssetType::DataAsset);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/DA_FromBP"), BlueprintDataAssetClass()),
		EResult::Entry, EAuditAssetType::DataAsset);

	// Extensions: an accepting one wins over the DataAsset fallback, the first
	// registered of two accepting ones wins, and one that claims but declines
	// stops the fallback even in an auditable package.
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/Accepted/EX_Asset"), ClaimedAcceptedClass()),
		EResult::Entry, EAuditAssetType::PCG);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/EX_Shared"), SharedAcceptedClass()),
		EResult::Entry, EAuditAssetType::PCG);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/Other/EX_Asset"), ClaimedAcceptedClass()),
		EResult::Filtered);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/EX_Declined"), ClaimedDeclinedClass()),
		EResult::Filtered);

	// Content roots: engine content, engine plugins, unknown mounts and external
	// actor packages are filtered.
	Expect(*this, Fixture, MakeAsset(TEXT("/Engine/FathomTest/BP_Actor"), ClassPathOf(UBlueprint::StaticClass())), EResult::Filtered);
	Expect(*this, Fixture, MakeAsset(TEXT("/ControlRig/FathomTest/BP_Actor"), ClassPathOf(UBlueprint::StaticClass())), EResult::Filtered);
	Expect(*this, Fixture, MakeAsset(TEXT("/FathomNoSuchMount/BP_Actor"), ClassPathOf(UBlueprint::StaticClass())), EResult::Filtered);
	Expect(*this, Fixture, MakeAsset(TEXT("/Engine/FathomTest/DA_Native"), ClassPathOf(UPrimaryDataAsset::StaticClass())), EResult::Filtered);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/__ExternalActors__/FathomTest/ABCDEF"), ClassPathOf(UBlueprint::StaticClass())), EResult::Filtered);

	// Known classes nothing audits, and classes that cannot be resolved.
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/T_Tex"), ClassPathOf(UTexture2D::StaticClass())), EResult::NotAudited);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/DA_Unknown"), MakeClassPath(TEXT("/Game/FathomTest/BP_Unknown"), TEXT("BP_Unknown_C"))),
		EResult::UnknownClass);
	Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/X_Unknown"), MakeClassPath(TEXT("/Script/FathomNoSuchModule"), TEXT("Thing"))),
		EResult::UnknownClass);

	// The real extensions: /Game/ only, exact classes.
	const FString PluginPackage = TEXT("/FathomUELink/FathomTest/EXT_Asset");
	const bool bHavePluginMount = FAuditFileUtils::IsAuditablePackage(PluginPackage);
	struct FRealExtension
	{
		const TCHAR* Name;
		TArray<FTopLevelAssetPath> Classes;
		EAuditAssetType Type;
	};
	const FRealExtension RealExtensions[] = {
		{ TEXT("PCG"), { MakeClassPath(TEXT("/Script/PCG"), TEXT("PCGGraph")), MakeClassPath(TEXT("/Script/PCG"), TEXT("PCGGraphInstance")) }, EAuditAssetType::PCG },
		{ TEXT("StateTree"), { MakeClassPath(TEXT("/Script/StateTreeModule"), TEXT("StateTree")) }, EAuditAssetType::StateTree },
	};
	for (const FRealExtension& Real : RealExtensions)
	{
		const bool bRegistered = FAuditExtensionRegistry::Get().GetExtensions().ContainsByPredicate(
			[&Real](const FAuditExtensionRegistry::FExtension& Ext) { return Ext.Name == FName(Real.Name); });
		if (!bRegistered)
		{
			AddInfo(FString::Printf(TEXT("The %s extension is not registered here; skipped its cases."), Real.Name));
			continue;
		}

		for (const FTopLevelAssetPath& ClassPath : Real.Classes)
		{
			Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/EXT_Asset"), ClassPath), EResult::Entry, Real.Type);
			Expect(*this, Fixture, MakeAsset(TEXT("/Engine/FathomTest/EXT_Asset"), ClassPath), EResult::Filtered);

			// Auditable for core, but the extensions audit /Game/ only.
			if (bHavePluginMount)
			{
				Expect(*this, Fixture, MakeAsset(*PluginPackage, ClassPath), EResult::Filtered);
			}

			// A native subclass is claimed through IsInstanceOf but not audited.
			TArray<UClass*> Subclasses;
			if (const UClass* Base = FindObject<UClass>(ClassPath))
			{
				GetDerivedClasses(Base, Subclasses);
			}
			Subclasses.RemoveAll([](const UClass* Class) { return !Class->HasAnyClassFlags(CLASS_Native); });
			if (Subclasses.Num() > 0)
			{
				Expect(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/EXT_Sub"), ClassPathOf(Subclasses[0])), EResult::Filtered);
			}
			else
			{
				AddInfo(FString::Printf(TEXT("No native subclass of %s; skipped its subclass case."), *ClassPath.ToString()));
			}
		}
	}
	if (bHavePluginMount)
	{
		// Core's own filter does accept the project plugin.
		Expect(*this, Fixture, MakeAsset(*PluginPackage, ClassPathOf(UPrimaryDataAsset::StaticClass())), EResult::Entry, EAuditAssetType::DataAsset);
	}
	else
	{
		AddInfo(TEXT("Fathom is not a project plugin here; skipped the project plugin mount cases."));
	}

	// One entry per package: the main asset beats a top-level one, which beats a
	// nested one; ties keep the first; a dropped entry's bForce carries over.
	{
		const FTopLevelAssetPath DataAssetClass = ClassPathOf(UPrimaryDataAsset::StaticClass());
		FAssetData Nested = MakeAsset(TEXT("/Game/FathomTest/DA_Nest"), TEXT("Inner"), DataAssetClass);
#if WITH_EDITORONLY_DATA
		Nested.SetOptionalOuterPathName(FName(TEXT("/Game/FathomTest/DA_Nest.Outer")));
#endif
		TestFalse(TEXT("Nested asset is not top level"), Nested.IsTopLevelAsset());

		TArray<FStaleCheckEntry> Entries;
		Entries.Add(MakeDataAssetEntry(MakeAsset(TEXT("/Game/FathomTest/DA_Pair"), TEXT("DA_Other"), DataAssetClass), /*bForce*/ true));
		Entries.Add(MakeDataAssetEntry(MakeAsset(TEXT("/Game/FathomTest/DA_Single"), DataAssetClass)));
		Entries.Add(MakeDataAssetEntry(MakeAsset(TEXT("/Game/FathomTest/DA_Pair"), DataAssetClass)));
		Entries.Add(MakeDataAssetEntry(MakeAsset(TEXT("/Game/FathomTest/DA_Pair"), TEXT("DA_Third"), DataAssetClass)));
		Entries.Add(MakeDataAssetEntry(MakeAsset(TEXT("/Game/FathomTest/DA_Tie"), TEXT("First"), DataAssetClass)));
		Entries.Add(MakeDataAssetEntry(MakeAsset(TEXT("/Game/FathomTest/DA_Tie"), TEXT("Second"), DataAssetClass)));
		Entries.Add(MakeDataAssetEntry(Nested));
		Entries.Add(MakeDataAssetEntry(MakeAsset(TEXT("/Game/FathomTest/DA_Nest"), TEXT("TopLevel"), DataAssetClass)));

		TestEqual(TEXT("Dedupe removes four"), FStaleCheckClassifier::DedupeByPackage(Entries), 4);
		if (TestEqual(TEXT("Four packages left"), Entries.Num(), 4))
		{
			TestEqual(TEXT("First package keeps its position"), Entries[0].PackageName, FString(TEXT("/Game/FathomTest/DA_Pair")));
			TestEqual(TEXT("Main asset wins"), Entries[0].Asset.AssetName.ToString(), FString(TEXT("DA_Pair")));
			TestTrue(TEXT("Loser's bForce carries over"), Entries[0].bForce);
			TestEqual(TEXT("Other package untouched"), Entries[1].PackageName, FString(TEXT("/Game/FathomTest/DA_Single")));
			TestFalse(TEXT("Untouched bForce"), Entries[1].bForce);
			TestEqual(TEXT("Tie keeps the first"), Entries[2].Asset.AssetName.ToString(), FString(TEXT("First")));
			TestEqual(TEXT("Top level beats nested"), Entries[3].Asset.AssetName.ToString(), FString(TEXT("TopLevel")));
		}
	}

	// SetAsset follows a new asset, as a disk read of a renamed package needs.
	{
		FStaleCheckEntry Entry = MakeDataAssetEntry(MakeAsset(TEXT("/Game/FathomTest/DA_Before"), ClassPathOf(UPrimaryDataAsset::StaticClass())));
		Entry.SetAsset(MakeAsset(TEXT("/Game/FathomTest/Moved/DA_After"), ClassPathOf(UPrimaryDataAsset::StaticClass())));
		TestEqual(TEXT("SetAsset package"), Entry.PackageName, FString(TEXT("/Game/FathomTest/Moved/DA_After")));
		TestTrue(TEXT("SetAsset audit path"), Entry.AuditPath.EndsWith(TEXT("FathomTest/Moved/DA_After.md")));
		TestTrue(TEXT("SetAsset source path"), Entry.SourcePath.EndsWith(TEXT("FathomTest/Moved/DA_After.uasset")));
		TestEqual(TEXT("SetAsset keeps the type"), static_cast<int32>(Entry.AssetType), static_cast<int32>(EAuditAssetType::DataAsset));
	}

	// The registry's class sets include the roots and native subclasses.
	{
		IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
		TSet<FTopLevelAssetPath> BlueprintClasses;
		TSet<FTopLevelAssetPath> DataAssetClasses;
		FStaleCheckClassifier::GetClassSets(AssetRegistry, BlueprintClasses, DataAssetClasses);
		TestTrue(TEXT("Blueprint set has UBlueprint"), BlueprintClasses.Contains(ClassPathOf(UBlueprint::StaticClass())));
		TestTrue(TEXT("Blueprint set has UAnimBlueprint"), BlueprintClasses.Contains(ClassPathOf(UAnimBlueprint::StaticClass())));
		TestTrue(TEXT("DataAsset set has UDataAsset"), DataAssetClasses.Contains(ClassPathOf(UDataAsset::StaticClass())));
		TestTrue(TEXT("DataAsset set has UPrimaryDataAsset"), DataAssetClasses.Contains(ClassPathOf(UPrimaryDataAsset::StaticClass())));
		TestFalse(TEXT("DataAsset set has no Blueprint"), DataAssetClasses.Contains(ClassPathOf(UBlueprint::StaticClass())));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditedObjectSelectionTest, "Fathom.Audit.ObjectSelection",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditedObjectSelectionTest::RunTest(const FString& Parameters)
{
	TArray<UObject*> Created;
	ON_SCOPE_EXIT
	{
		for (UObject* Object : Created)
		{
			Object->ClearFlags(RF_Public | RF_Standalone);
			Object->MarkAsGarbage();
		}
	};

	const auto MakePackage = [&Created]()
	{
		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/FathomTest/Select_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits)));
		Created.Add(Package);
		return Package;
	};
	const auto MakeObject = [&Created](UClass* Class, UObject* Outer, const FString& Name, EObjectFlags Flags = RF_Public | RF_Standalone)
	{
		UObject* Object = NewObject<UObject>(Outer, Class, FName(*Name), Flags);
		Created.Add(Object);
		return Object;
	};

	// A composite table named after the package plus another top-level table:
	// on-save and startup both take the main asset.
	{
		UPackage* Package = MakePackage();
		UObject* Main = MakeObject(UCompositeDataTable::StaticClass(), Package, FPackageName::GetShortName(Package));
		UObject* Other = MakeObject(UDataTable::StaticClass(), Package, TEXT("Other"));

		TestTrue(TEXT("Main asset wins"),
			FStaleCheckClassifier::SelectAuditedObject(Package, [](UObject* O) { return O->IsA<UDataTable>(); }) == Main);
		TestTrue(TEXT("Next top-level asset when the main one is declined"),
			FStaleCheckClassifier::SelectAuditedObject(Package, [](UObject* O) { return O->GetClass() == UDataTable::StaticClass(); }) == Other);
		TestNull(TEXT("Nothing auditable"),
			FStaleCheckClassifier::SelectAuditedObject(Package, [](UObject*) { return false; }));
	}

	// Top-level assets before a nested Blueprint (a map's level script), and no
	// nested object other than a Blueprint.
	{
		UPackage* Package = MakePackage();
		UObject* Main = MakeObject(UCurveFloat::StaticClass(), Package, FPackageName::GetShortName(Package));
		UObject* Second = MakeObject(UCurveFloat::StaticClass(), Package, TEXT("Second"));
		UObject* LevelScript = MakeObject(UBlueprint::StaticClass(), Main, TEXT("LevelScript"), RF_Transient);
		UObject* NestedCurve = MakeObject(UCurveFloat::StaticClass(), Main, TEXT("NestedCurve"));

		TestTrue(TEXT("Nested Blueprint as a last resort"),
			FStaleCheckClassifier::SelectAuditedObject(Package, [](UObject* O) { return O->IsA<UBlueprint>(); }) == LevelScript);
		TestTrue(TEXT("Another top-level asset before a nested Blueprint"),
			FStaleCheckClassifier::SelectAuditedObject(Package, [Main](UObject* O) { return O != Main; }) == Second);
		TestNull(TEXT("Nested non-Blueprints are never taken"),
			FStaleCheckClassifier::SelectAuditedObject(Package, [NestedCurve](UObject* O) { return O == NestedCurve; }));
	}

	TestNull(TEXT("No package"), FStaleCheckClassifier::SelectAuditedObject(nullptr, [](UObject*) { return true; }));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
