#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/AnimBlueprint.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Audit/AuditExtensionRegistry.h"
#include "Audit/StaleCheckClassifier.h"
#include "BehaviorTree/BehaviorTree.h"
#include "BlueprintAuditSubsystem.h"
#include "Engine/Blueprint.h"
#include "Engine/CompositeDataTable.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "Engine/Texture2D.h"
#include "FathomControlRig.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "StructUtils/UserDefinedStruct.h"

// The stale-check classifier, from hand-built registry data. No asset exists on
// disk or in memory for any of these.

namespace
{
	const TCHAR* TestExtensionName = TEXT("FathomClassifierTest");

	// Fake classes, as the registry would report them.
	FTopLevelAssetPath BlueprintDataAssetClass() { return FTopLevelAssetPath(FName(TEXT("/Game/FathomTest/BP_TestData")), FName(TEXT("BP_TestData_C"))); }
	FTopLevelAssetPath ClaimedDeclinedClass() { return FTopLevelAssetPath(FName(TEXT("/Script/FathomClassifierTest")), FName(TEXT("ClaimedDataAsset"))); }
	FTopLevelAssetPath ClaimedAcceptedClass() { return FTopLevelAssetPath(FName(TEXT("/Script/FathomClassifierTest")), FName(TEXT("ExtensionAsset"))); }

	FAssetData MakeAsset(const TCHAR* PackageName, const TCHAR* AssetName, const FTopLevelAssetPath& ClassPath)
	{
		const FName Package(PackageName);
		return FAssetData(Package, FName(*FPackageName::GetLongPackagePath(PackageName)), FName(AssetName), ClassPath);
	}

	FAssetData MakeAsset(const TCHAR* PackageName, const FTopLevelAssetPath& ClassPath)
	{
		return MakeAsset(PackageName, *FPackageName::GetShortName(PackageName), ClassPath);
	}

	struct FClassifierFixture
	{
		TSet<FTopLevelAssetPath> BlueprintClasses;
		TSet<FTopLevelAssetPath> DataAssetClasses;

		FClassifierFixture()
		{
			BlueprintClasses.Add(UBlueprint::StaticClass()->GetClassPathName());
			BlueprintClasses.Add(UAnimBlueprint::StaticClass()->GetClassPathName());
#if FATHOM_HAS_CONTROLRIG_BLUEPRINT
			BlueprintClasses.Add(UControlRigBlueprint::StaticClass()->GetClassPathName());
#endif
			DataAssetClasses.Add(UDataAsset::StaticClass()->GetClassPathName());
			DataAssetClasses.Add(UPrimaryDataAsset::StaticClass()->GetClassPathName());
			DataAssetClasses.Add(BlueprintDataAssetClass());
			DataAssetClasses.Add(ClaimedDeclinedClass());
			DataAssetClasses.Add(ClaimedAcceptedClass());
		}

		TOptional<FStaleCheckEntry> Classify(const FAssetData& Asset) const
		{
			FStaleCheckEntry Entry;
			if (FStaleCheckClassifier::TryMakeEntry(Asset, BlueprintClasses, DataAssetClasses, Entry))
			{
				return Entry;
			}
			return {};
		}
	};

	/** Expect an entry of the given type, or none when Expected is unset. */
	void ExpectType(FAutomationTestBase& Test, const FClassifierFixture& Fixture, const FAssetData& Asset,
		TOptional<EAuditAssetType> Expected)
	{
		const FString What = FString::Printf(TEXT("%s (%s)"), *Asset.GetObjectPathString(), *Asset.AssetClassPath.ToString());
		const TOptional<FStaleCheckEntry> Entry = Fixture.Classify(Asset);
		if (!Expected.IsSet())
		{
			Test.TestFalse(FString::Printf(TEXT("%s is not audited"), *What), Entry.IsSet());
			return;
		}
		if (!Test.TestTrue(FString::Printf(TEXT("%s is audited"), *What), Entry.IsSet()))
		{
			return;
		}
		Test.TestEqual(FString::Printf(TEXT("%s type"), *What), static_cast<int32>(Entry->AssetType), static_cast<int32>(*Expected));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomStaleCheckClassifierTest, "Fathom.Audit.Classifier",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomStaleCheckClassifierTest::RunTest(const FString& Parameters)
{
	const FClassifierFixture Fixture;
	const TOptional<EAuditAssetType> NotAudited;

	// A test extension: claims two classes, accepts one of them under /Game/ only.
	{
		FAuditExtensionRegistry::FExtension Ext;
		Ext.Name = FName(TestExtensionName);
		Ext.IsHandledAsset = [](const FAssetData& Asset)
		{
			return Asset.AssetClassPath == ClaimedDeclinedClass() || Asset.AssetClassPath == ClaimedAcceptedClass();
		};
		Ext.MakeStaleCheckEntry = [](const FAssetData& Asset, FStaleCheckEntry& OutEntry)
		{
			if (Asset.AssetClassPath != ClaimedAcceptedClass() || !Asset.PackageName.ToString().StartsWith(TEXT("/Game/")))
			{
				return false;
			}
			OutEntry = FStaleCheckEntry::FromAsset(Asset, EAuditAssetType::PCG);
			return true;
		};
		FAuditExtensionRegistry::Get().RegisterExtension(MoveTemp(Ext));
	}
	ON_SCOPE_EXIT { FAuditExtensionRegistry::Get().UnregisterExtension(FName(TestExtensionName)); };

	// Native types, and the fields every entry gets.
	{
		const FAssetData Asset = MakeAsset(TEXT("/Game/FathomTest/BP_Actor"), UBlueprint::StaticClass()->GetClassPathName());
		const TOptional<FStaleCheckEntry> Entry = Fixture.Classify(Asset);
		if (TestTrue(TEXT("Blueprint is audited"), Entry.IsSet()))
		{
			TestEqual(TEXT("Blueprint type"), static_cast<int32>(Entry->AssetType), static_cast<int32>(EAuditAssetType::Blueprint));
			TestEqual(TEXT("PackageName"), Entry->PackageName, FString(TEXT("/Game/FathomTest/BP_Actor")));
			TestEqual(TEXT("Asset kept"), Entry->Asset.GetObjectPathString(), Asset.GetObjectPathString());
			TestFalse(TEXT("SourcePath set"), Entry->SourcePath.IsEmpty());
			TestTrue(TEXT("AuditPath ends in the package"), Entry->AuditPath.EndsWith(TEXT("FathomTest/BP_Actor.md")));
			TestFalse(TEXT("bForce defaults off"), Entry->bForce);
		}
	}
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/ABP_Char"), UAnimBlueprint::StaticClass()->GetClassPathName()),
		EAuditAssetType::Blueprint);
#if FATHOM_HAS_CONTROLRIG_BLUEPRINT
	// Control Rigs go through the Blueprint entry; the gather picks the Control Rig auditor.
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/CR_Rig"), UControlRigBlueprint::StaticClass()->GetClassPathName()),
		EAuditAssetType::Blueprint);
#endif
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/DT_Table"), UDataTable::StaticClass()->GetClassPathName()),
		EAuditAssetType::DataTable);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/S_Struct"), UUserDefinedStruct::StaticClass()->GetClassPathName()),
		EAuditAssetType::UserDefinedStruct);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/M_Mat"), UMaterial::StaticClass()->GetClassPathName()),
		EAuditAssetType::Material);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/MI_Mat"), UMaterialInstanceConstant::StaticClass()->GetClassPathName()),
		EAuditAssetType::Material);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/BT_Tree"), UBehaviorTree::StaticClass()->GetClassPathName()),
		EAuditAssetType::BehaviorTree);

	// Non-Blueprint native types match exactly, as the startup queries always did.
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/CDT_Table"), UCompositeDataTable::StaticClass()->GetClassPathName()),
		NotAudited);

	// DataAssets: native and Blueprint-defined classes, through the class set.
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/DA_Native"), UPrimaryDataAsset::StaticClass()->GetClassPathName()),
		EAuditAssetType::DataAsset);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/DA_FromBP"), BlueprintDataAssetClass()),
		EAuditAssetType::DataAsset);

	// Extensions: one that accepts wins over the DataAsset fallback, and one that
	// claims but declines stops it.
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/EX_Accepted"), ClaimedAcceptedClass()),
		EAuditAssetType::PCG);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/EX_Declined"), ClaimedDeclinedClass()),
		NotAudited);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/ControlRig/FathomTest/EX_Accepted"), ClaimedAcceptedClass()),
		NotAudited);

	// Content roots: engine content, engine plugins, unknown mounts and external
	// actor packages are not audited.
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Engine/FathomTest/BP_Actor"), UBlueprint::StaticClass()->GetClassPathName()),
		NotAudited);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/ControlRig/FathomTest/BP_Actor"), UBlueprint::StaticClass()->GetClassPathName()),
		NotAudited);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/FathomNoSuchMount/BP_Actor"), UBlueprint::StaticClass()->GetClassPathName()),
		NotAudited);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Engine/FathomTest/DA_Native"), UPrimaryDataAsset::StaticClass()->GetClassPathName()),
		NotAudited);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/__ExternalActors__/FathomTest/ABCDEF"), UBlueprint::StaticClass()->GetClassPathName()),
		NotAudited);

	// Classes nothing audits.
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/T_Tex"), UTexture2D::StaticClass()->GetClassPathName()),
		NotAudited);
	ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/DA_Unknown"), FTopLevelAssetPath(FName(TEXT("/Game/FathomTest/BP_Unknown")), FName(TEXT("BP_Unknown_C")))),
		NotAudited);

	// The real extensions' filters, when their plugins are enabled here.
	for (const FAuditExtensionRegistry::FExtension& Ext : FAuditExtensionRegistry::Get().GetExtensions())
	{
		FTopLevelAssetPath ClassPath;
		EAuditAssetType Type = EAuditAssetType::PCG;
		if (Ext.Name == FName(TEXT("PCG")))
		{
			ClassPath = FTopLevelAssetPath(FName(TEXT("/Script/PCG")), FName(TEXT("PCGGraph")));
		}
		else if (Ext.Name == FName(TEXT("StateTree")))
		{
			ClassPath = FTopLevelAssetPath(FName(TEXT("/Script/StateTreeModule")), FName(TEXT("StateTree")));
			Type = EAuditAssetType::StateTree;
		}
		else
		{
			continue;
		}
		ExpectType(*this, Fixture, MakeAsset(TEXT("/Game/FathomTest/EXT_Asset"), ClassPath), Type);
		ExpectType(*this, Fixture, MakeAsset(TEXT("/ControlRig/FathomTest/EXT_Asset"), ClassPath), NotAudited);
	}

	// One entry per package; the asset named after the package wins.
	{
		const FTopLevelAssetPath DataAssetClass = UPrimaryDataAsset::StaticClass()->GetClassPathName();
		TArray<FStaleCheckEntry> Entries;
		Entries.Add(FStaleCheckEntry::FromAsset(MakeAsset(TEXT("/Game/FathomTest/DA_Pair"), TEXT("DA_Other"), DataAssetClass), EAuditAssetType::DataAsset));
		Entries.Add(FStaleCheckEntry::FromAsset(MakeAsset(TEXT("/Game/FathomTest/DA_Single"), DataAssetClass), EAuditAssetType::DataAsset));
		Entries.Add(FStaleCheckEntry::FromAsset(MakeAsset(TEXT("/Game/FathomTest/DA_Pair"), DataAssetClass), EAuditAssetType::DataAsset));
		Entries.Add(FStaleCheckEntry::FromAsset(MakeAsset(TEXT("/Game/FathomTest/DA_Pair"), TEXT("DA_Third"), DataAssetClass), EAuditAssetType::DataAsset));

		TestEqual(TEXT("Dedupe removes two"), FStaleCheckClassifier::DedupeByPackage(Entries), 2);
		if (TestEqual(TEXT("Two packages left"), Entries.Num(), 2))
		{
			TestEqual(TEXT("First package keeps its position"), Entries[0].PackageName, FString(TEXT("/Game/FathomTest/DA_Pair")));
			TestEqual(TEXT("Main asset wins"), Entries[0].Asset.AssetName, FName(TEXT("DA_Pair")));
			TestEqual(TEXT("Other package untouched"), Entries[1].PackageName, FString(TEXT("/Game/FathomTest/DA_Single")));
		}
	}

	// The registry's class sets include the roots and native subclasses.
	{
		IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
		TSet<FTopLevelAssetPath> BlueprintClasses;
		TSet<FTopLevelAssetPath> DataAssetClasses;
		FStaleCheckClassifier::GetClassSets(AssetRegistry, BlueprintClasses, DataAssetClasses);
		TestTrue(TEXT("Blueprint set has UBlueprint"), BlueprintClasses.Contains(UBlueprint::StaticClass()->GetClassPathName()));
		TestTrue(TEXT("Blueprint set has UAnimBlueprint"), BlueprintClasses.Contains(UAnimBlueprint::StaticClass()->GetClassPathName()));
		TestTrue(TEXT("DataAsset set has UDataAsset"), DataAssetClasses.Contains(UDataAsset::StaticClass()->GetClassPathName()));
		TestTrue(TEXT("DataAsset set has UPrimaryDataAsset"), DataAssetClasses.Contains(UPrimaryDataAsset::StaticClass()->GetClassPathName()));
		TestFalse(TEXT("DataAsset set has no Blueprint"), DataAssetClasses.Contains(UBlueprint::StaticClass()->GetClassPathName()));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
