#include "BlueprintAuditCommandlet.h"

#include "BlueprintAuditor.h"
#include "FathomUELinkModule.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "FathomControlRig.h"
#include "Engine/Blueprint.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "StructUtils/UserDefinedStruct.h"
#include "Audit/AuditFileUtils.h"
#include "Audit/AuditLoadGuard.h"
#include "Audit/MaterialAuditor.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "BehaviorTree/BehaviorTree.h"
#include "Audit/AuditExtensionRegistry.h"
#include "Misc/FileHelper.h"

UBlueprintAuditCommandlet::UBlueprintAuditCommandlet()
{
	IsClient = false;
	IsEditor = true;
	IsServer = false;
	LogToConsole = true;
}

int32 UBlueprintAuditCommandlet::Main(const FString& Params)
{
	// Parse parameters
	FString AssetPath;
	FParse::Value(*Params, TEXT("-AssetPath="), AssetPath);

	FString OutputPath;
	FParse::Value(*Params, TEXT("-Output="), OutputPath);

	// Initialize asset registry
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();
	AssetRegistry.SearchAllAssets(true);

	// Decide which packages are fatal to load before anything is loaded.
	FAuditLoadGuard::Initialize(AssetRegistry);

	// --- Single-asset mode: write one audit file ---
	if (!AssetPath.IsEmpty())
	{
		const FString RequestedPackage = FPackageName::ObjectPathToPackageName(AssetPath);
		if (FAuditLoadGuard::IsUnloadable(RequestedPackage))
		{
			UE_LOG(LogFathomUELink, Error,
				TEXT("Fathom: Refusing to load %s, it cannot be loaded without terminating the editor. See Saved/Fathom/skipped.md."),
				*AssetPath);
			FAuditLoadGuard::WriteSkipReport();
			return 1;
		}

		UBlueprint* BP = Cast<UBlueprint>(FAuditLoadGuard::TryLoadAuditableAsset(RequestedPackage));

		if (!BP)
		{
			UE_LOG(LogFathomUELink, Error, TEXT("Fathom: Blueprint not found: %s"), *AssetPath);
			return 1;
		}

		if (OutputPath.IsEmpty())
		{
			OutputPath = FPaths::ProjectDir() / TEXT("BlueprintAudit.md");
		}

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Auditing 1 Blueprint..."));

		const double StartTime = FPlatformTime::Seconds();
		const FString AuditMarkdown = FBlueprintAuditor::AuditBlueprint(BP);
		if (!FBlueprintAuditor::WriteAuditFile(AuditMarkdown, OutputPath))
		{
			return 1;
		}
		const double Elapsed = FPlatformTime::Seconds() - StartTime;

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Audit complete, wrote %s in %.2fs"), *OutputPath, Elapsed);
		return 0;
	}

	// --- All-assets mode: write per-file audit under Saved/Fathom/Audit/Blueprints/ ---
	TArray<FAssetData> AllBlueprints;
	AssetRegistry.GetAssetsByClass(UBlueprint::StaticClass()->GetClassPathName(), AllBlueprints, true);

	UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Auditing %d Blueprint(s)..."), AllBlueprints.Num());

	const double StartTime = FPlatformTime::Seconds();
	int32 SuccessCount = 0;
	int32 SkipCount = 0;
	int32 FailCount = 0;

	int32 AssetsSinceGC = 0;
	constexpr int32 GCInterval = 50;

	for (const FAssetData& Asset : AllBlueprints)
	{
		if (!FAuditFileUtils::IsAuditablePackage(Asset.PackageName.ToString()))
		{
			++SkipCount;
			continue;
		}

		if (!FBlueprintAuditor::IsSupportedBlueprintClass(Asset.AssetClassPath))
		{
			++SkipCount;
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Skipping unsupported Blueprint class %s (%s)"),
				*Asset.PackageName.ToString(), *Asset.AssetClassPath.ToString());
			continue;
		}

		bool bSkipped = false;
		UBlueprint* BP = Cast<UBlueprint>(FAuditLoadGuard::TryLoadAuditableAsset(Asset, &bSkipped));
		if (bSkipped)
		{
			++SkipCount;
			continue;
		}
		if (!BP)
		{
			++FailCount;
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load asset %s"), *Asset.PackageName.ToString());
			continue;
		}

		FString PerFilePath;
		FString AuditMarkdown;
#if FATHOM_HAS_CONTROLRIG_BLUEPRINT
		if (const UControlRigBlueprint* CRBP = Cast<UControlRigBlueprint>(BP))
		{
			FControlRigAuditData Data = FBlueprintAuditor::GatherControlRigData(CRBP);
			PerFilePath = Data.OutputPath;
			AuditMarkdown = FBlueprintAuditor::SerializeControlRigToMarkdown(Data);
		}
		else
#endif
		{
			PerFilePath = FBlueprintAuditor::GetAuditOutputPath(BP);
			AuditMarkdown = FBlueprintAuditor::AuditBlueprint(BP);
		}
		if (FBlueprintAuditor::WriteAuditFile(AuditMarkdown, PerFilePath))
		{
			++SuccessCount;
		}
		else
		{
			++FailCount;
			UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to write audit for %s"), *BP->GetName());
		}

		if (++AssetsSinceGC >= GCInterval)
		{
			CollectGarbage(RF_NoFlags);
			AssetsSinceGC = 0;
		}
	}

	// --- DataTable batch ---
	{
		TArray<FAssetData> AllDataTables;
		AssetRegistry.GetAssetsByClass(UDataTable::StaticClass()->GetClassPathName(), AllDataTables, false);

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Auditing %d DataTable(s)..."), AllDataTables.Num());

		for (const FAssetData& Asset : AllDataTables)
		{
			if (!FAuditFileUtils::IsAuditablePackage(Asset.PackageName.ToString()))
			{
				++SkipCount;
				continue;
			}

			bool bSkipped = false;
			const UDataTable* DT = Cast<UDataTable>(FAuditLoadGuard::TryLoadAuditableAsset(Asset, &bSkipped));
			if (bSkipped)
			{
				++SkipCount;
				continue;
			}
			if (!DT)
			{
				++FailCount;
				UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load DataTable %s"), *Asset.PackageName.ToString());
				continue;
			}

			FDataTableAuditData Data = FBlueprintAuditor::GatherDataTableData(DT);
			const FString Markdown = FBlueprintAuditor::SerializeDataTableToMarkdown(Data);
			if (FBlueprintAuditor::WriteAuditFile(Markdown, Data.OutputPath))
			{
				++SuccessCount;
			}
			else
			{
				++FailCount;
			}

			if (++AssetsSinceGC >= GCInterval)
			{
				CollectGarbage(RF_NoFlags);
				AssetsSinceGC = 0;
			}
		}
	}

	// --- DataAsset batch ---
	{
		TArray<FAssetData> AllDataAssets;
		AssetRegistry.GetAssetsByClass(UDataAsset::StaticClass()->GetClassPathName(), AllDataAssets, true);

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Auditing %d DataAsset(s)..."), AllDataAssets.Num());

		const auto& Extensions = FAuditExtensionRegistry::Get().GetExtensions();

		for (const FAssetData& Asset : AllDataAssets)
		{
			if (!FAuditFileUtils::IsAuditablePackage(Asset.PackageName.ToString()))
			{
				++SkipCount;
				continue;
			}

			// Skip assets handled by extension auditors (e.g. StateTree inherits UDataAsset)
			bool bHandledByExtension = false;
			for (const auto& Ext : Extensions)
			{
				if (Ext.IsHandledAsset && Ext.IsHandledAsset(Asset))
				{
					bHandledByExtension = true;
					break;
				}
			}
			if (bHandledByExtension)
			{
				continue;
			}

			bool bSkipped = false;
			const UDataAsset* DA = Cast<UDataAsset>(FAuditLoadGuard::TryLoadAuditableAsset(Asset, &bSkipped));
			if (bSkipped)
			{
				++SkipCount;
				continue;
			}
			if (!DA)
			{
				++FailCount;
				UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load DataAsset %s"), *Asset.PackageName.ToString());
				continue;
			}

			FDataAssetAuditData Data = FBlueprintAuditor::GatherDataAssetData(DA);
			const FString Markdown = FBlueprintAuditor::SerializeDataAssetToMarkdown(Data);
			if (FBlueprintAuditor::WriteAuditFile(Markdown, Data.OutputPath))
			{
				++SuccessCount;
			}
			else
			{
				++FailCount;
			}

			if (++AssetsSinceGC >= GCInterval)
			{
				CollectGarbage(RF_NoFlags);
				AssetsSinceGC = 0;
			}
		}
	}

	// --- UserDefinedStruct batch ---
	{
		TArray<FAssetData> AllStructs;
		AssetRegistry.GetAssetsByClass(UUserDefinedStruct::StaticClass()->GetClassPathName(), AllStructs, false);

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Auditing %d UserDefinedStruct(s)..."), AllStructs.Num());

		for (const FAssetData& Asset : AllStructs)
		{
			if (!FAuditFileUtils::IsAuditablePackage(Asset.PackageName.ToString()))
			{
				++SkipCount;
				continue;
			}

			bool bSkipped = false;
			const UUserDefinedStruct* UDS = Cast<UUserDefinedStruct>(FAuditLoadGuard::TryLoadAuditableAsset(Asset, &bSkipped));
			if (bSkipped)
			{
				++SkipCount;
				continue;
			}
			if (!UDS)
			{
				++FailCount;
				UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load UserDefinedStruct %s"), *Asset.PackageName.ToString());
				continue;
			}

			FUserDefinedStructAuditData Data = FBlueprintAuditor::GatherUserDefinedStructData(UDS);
			const FString Markdown = FBlueprintAuditor::SerializeUserDefinedStructToMarkdown(Data);
			if (FBlueprintAuditor::WriteAuditFile(Markdown, Data.OutputPath))
			{
				++SuccessCount;
			}
			else
			{
				++FailCount;
			}

			if (++AssetsSinceGC >= GCInterval)
			{
				CollectGarbage(RF_NoFlags);
				AssetsSinceGC = 0;
			}
		}
	}

	// --- Material batch ---
	{
		TArray<FAssetData> AllMaterials;
		AssetRegistry.GetAssetsByClass(UMaterial::StaticClass()->GetClassPathName(), AllMaterials, false);

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Auditing %d Material(s)..."), AllMaterials.Num());

		for (const FAssetData& Asset : AllMaterials)
		{
			if (!FAuditFileUtils::IsAuditablePackage(Asset.PackageName.ToString()))
			{
				++SkipCount;
				continue;
			}

			bool bSkipped = false;
			const UMaterial* Mat = Cast<UMaterial>(FAuditLoadGuard::TryLoadAuditableAsset(Asset, &bSkipped));
			if (bSkipped)
			{
				++SkipCount;
				continue;
			}
			if (!Mat)
			{
				++FailCount;
				UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load Material %s"), *Asset.PackageName.ToString());
				continue;
			}

			FMaterialAuditData Data = FMaterialAuditor::GatherData(Mat);
			const FString Markdown = FMaterialAuditor::SerializeToMarkdown(Data);
			if (FBlueprintAuditor::WriteAuditFile(Markdown, Data.OutputPath))
			{
				++SuccessCount;
			}
			else
			{
				++FailCount;
			}

			if (++AssetsSinceGC >= GCInterval)
			{
				CollectGarbage(RF_NoFlags);
				AssetsSinceGC = 0;
			}
		}
	}

	// --- MaterialInstance batch ---
	{
		TArray<FAssetData> AllMaterialInstances;
		AssetRegistry.GetAssetsByClass(UMaterialInstanceConstant::StaticClass()->GetClassPathName(), AllMaterialInstances, false);

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Auditing %d MaterialInstance(s)..."), AllMaterialInstances.Num());

		for (const FAssetData& Asset : AllMaterialInstances)
		{
			if (!FAuditFileUtils::IsAuditablePackage(Asset.PackageName.ToString()))
			{
				++SkipCount;
				continue;
			}

			bool bSkipped = false;
			const UMaterialInstanceConstant* MI = Cast<UMaterialInstanceConstant>(FAuditLoadGuard::TryLoadAuditableAsset(Asset, &bSkipped));
			if (bSkipped)
			{
				++SkipCount;
				continue;
			}
			if (!MI)
			{
				++FailCount;
				UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load MaterialInstance %s"), *Asset.PackageName.ToString());
				continue;
			}

			FMaterialAuditData Data = FMaterialAuditor::GatherData(MI);
			const FString Markdown = FMaterialAuditor::SerializeToMarkdown(Data);
			if (FBlueprintAuditor::WriteAuditFile(Markdown, Data.OutputPath))
			{
				++SuccessCount;
			}
			else
			{
				++FailCount;
			}

			if (++AssetsSinceGC >= GCInterval)
			{
				CollectGarbage(RF_NoFlags);
				AssetsSinceGC = 0;
			}
		}
	}

	// BehaviorTree batch
	{
		TArray<FAssetData> AllBTs;
		AssetRegistry.GetAssetsByClass(UBehaviorTree::StaticClass()->GetClassPathName(), AllBTs, false);

		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Auditing %d BehaviorTree(s)..."), AllBTs.Num());

		for (const FAssetData& Asset : AllBTs)
		{
			if (!FAuditFileUtils::IsAuditablePackage(Asset.PackageName.ToString()))
			{
				++SkipCount;
				continue;
			}

			bool bSkipped = false;
			const UBehaviorTree* BT = Cast<UBehaviorTree>(FAuditLoadGuard::TryLoadAuditableAsset(Asset, &bSkipped));
			if (bSkipped)
			{
				++SkipCount;
				continue;
			}
			if (!BT)
			{
				++FailCount;
				UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load BehaviorTree %s"), *Asset.PackageName.ToString());
				continue;
			}

			FBehaviorTreeAuditData Data = FBehaviorTreeAuditor::GatherData(BT);
			const FString Markdown = FBehaviorTreeAuditor::SerializeToMarkdown(Data);
			if (FBlueprintAuditor::WriteAuditFile(Markdown, Data.OutputPath))
			{
				++SuccessCount;
			}
			else
			{
				++FailCount;
			}

			if (++AssetsSinceGC >= GCInterval)
			{
				CollectGarbage(RF_NoFlags);
				AssetsSinceGC = 0;
			}
		}
	}

	// Extension auditors (e.g. StateTree)
	for (const auto& Ext : FAuditExtensionRegistry::Get().GetExtensions())
	{
		if (Ext.BatchAudit)
		{
			Ext.BatchAudit(AssetRegistry, SuccessCount, FailCount, SkipCount);
		}
	}

	// Report what was left out before writing the manifest: the manifest embeds
	// the same skip list.
	FAuditLoadGuard::WriteSkipReport();
	FAuditLoadGuard::ClearBreadcrumb();
	FAuditFileUtils::WriteAuditManifest();

	const double Elapsed = FPlatformTime::Seconds() - StartTime;
	UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Audit complete, %d written, %d skipped, %d failed in %.2fs"),
		SuccessCount, SkipCount, FailCount, Elapsed);
	return 0;
}
