#include "Audit/StaleCheckClassifier.h"

#include "BlueprintAuditSubsystem.h"
#include "FathomUELinkModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Audit/AuditExtensionRegistry.h"
#include "Audit/AuditFileUtils.h"
#include "BehaviorTree/BehaviorTree.h"
#include "Engine/Blueprint.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "StructUtils/UserDefinedStruct.h"

FStaleCheckEntry FStaleCheckEntry::FromAsset(const FAssetData& InAsset, EAuditAssetType InAssetType)
{
	FStaleCheckEntry Entry;
	Entry.Asset = InAsset;
	Entry.PackageName = InAsset.PackageName.ToString();
	Entry.SourcePath = FAuditFileUtils::GetSourceFilePath(Entry.PackageName);
	Entry.AuditPath = FAuditFileUtils::GetAuditOutputPath(Entry.PackageName);
	Entry.AssetType = InAssetType;
	return Entry;
}

namespace
{
	/**
	 * Step 1 of the classifier. Exact class matches except for Blueprints: the
	 * startup list has always queried these types without subclasses, and
	 * changing that would audit types no auditor was written for.
	 */
	TOptional<EAuditAssetType> GetNativeAssetType(const FAssetData& Asset, const TSet<FTopLevelAssetPath>& BlueprintClasses)
	{
		const FTopLevelAssetPath& ClassPath = Asset.AssetClassPath;
		if (BlueprintClasses.Contains(ClassPath))
		{
			return EAuditAssetType::Blueprint;
		}
		if (ClassPath == UDataTable::StaticClass()->GetClassPathName())
		{
			return EAuditAssetType::DataTable;
		}
		if (ClassPath == UUserDefinedStruct::StaticClass()->GetClassPathName())
		{
			return EAuditAssetType::UserDefinedStruct;
		}
		if (ClassPath == UMaterial::StaticClass()->GetClassPathName()
			|| ClassPath == UMaterialInstanceConstant::StaticClass()->GetClassPathName())
		{
			return EAuditAssetType::Material;
		}
		if (ClassPath == UBehaviorTree::StaticClass()->GetClassPathName())
		{
			return EAuditAssetType::BehaviorTree;
		}
		return {};
	}

	/** How strongly an asset represents its package, mirroring UPackage::FindAssetInPackage. */
	int32 GetPrimaryRank(const FAssetData& Asset)
	{
		if (Asset.IsUAsset())
		{
			return 2;
		}
		return Asset.IsTopLevelAsset() ? 1 : 0;
	}
}

void FStaleCheckClassifier::GetClassSets(IAssetRegistry& AssetRegistry,
	TSet<FTopLevelAssetPath>& OutBlueprintClasses, TSet<FTopLevelAssetPath>& OutDataAssetClasses)
{
	// The same expansion GetAssetsByClass does for a recursive query.
	AssetRegistry.GetDerivedClassNames({ UBlueprint::StaticClass()->GetClassPathName() }, {}, OutBlueprintClasses);
	AssetRegistry.GetDerivedClassNames({ UDataAsset::StaticClass()->GetClassPathName() }, {}, OutDataAssetClasses);
}

bool FStaleCheckClassifier::TryMakeEntry(const FAssetData& Asset,
	const TSet<FTopLevelAssetPath>& BlueprintClasses, const TSet<FTopLevelAssetPath>& DataAssetClasses,
	FStaleCheckEntry& OutEntry)
{
	const FString PackageName = Asset.PackageName.ToString();

	// 1. Native types that are not DataAssets.
	if (const TOptional<EAuditAssetType> NativeType = GetNativeAssetType(Asset, BlueprintClasses))
	{
		if (!FAuditFileUtils::IsAuditablePackage(PackageName))
		{
			return false;
		}
		if (*NativeType == EAuditAssetType::Blueprint && !FAuditFileUtils::IsSupportedBlueprintClass(Asset.AssetClassPath))
		{
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Skipping unsupported Blueprint class %s (%s)"),
				*PackageName, *Asset.AssetClassPath.ToString());
			return false;
		}
		OutEntry = FStaleCheckEntry::FromAsset(Asset, *NativeType);
		return true;
	}

	// 2. Extensions. Their types can inherit UDataAsset (StateTree does), so an
	// asset an extension claims must never reach the generic DataAsset auditor,
	// even when the extension declines it.
	bool bClaimedByExtension = false;
	for (const FAuditExtensionRegistry::FExtension& Ext : FAuditExtensionRegistry::Get().GetExtensions())
	{
		if (Ext.MakeStaleCheckEntry)
		{
			FStaleCheckEntry Entry;
			if (Ext.MakeStaleCheckEntry(Asset, Entry))
			{
				OutEntry = MoveTemp(Entry);
				return true;
			}
		}
		bClaimedByExtension = bClaimedByExtension || (Ext.IsHandledAsset && Ext.IsHandledAsset(Asset));
	}
	if (bClaimedByExtension)
	{
		return false;
	}

	// 3. Any other DataAsset, Blueprint-defined classes included.
	if (DataAssetClasses.Contains(Asset.AssetClassPath) && FAuditFileUtils::IsAuditablePackage(PackageName))
	{
		OutEntry = FStaleCheckEntry::FromAsset(Asset, EAuditAssetType::DataAsset);
		return true;
	}

	return false;
}

int32 FStaleCheckClassifier::DedupeByPackage(TArray<FStaleCheckEntry>& Entries)
{
	TMap<FName, int32> IndexByPackage;
	IndexByPackage.Reserve(Entries.Num());

	TArray<FStaleCheckEntry> Kept;
	Kept.Reserve(Entries.Num());

	for (FStaleCheckEntry& Entry : Entries)
	{
		const FName Package(*Entry.PackageName);
		if (const int32* KeptIndex = IndexByPackage.Find(Package))
		{
			FStaleCheckEntry& Existing = Kept[*KeptIndex];
			const bool bReplace = GetPrimaryRank(Entry.Asset) > GetPrimaryRank(Existing.Asset);
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: One audit per package: checking %s, not %s"),
				*(bReplace ? Entry : Existing).Asset.GetObjectPathString(),
				*(bReplace ? Existing : Entry).Asset.GetObjectPathString());
			if (bReplace)
			{
				Existing = MoveTemp(Entry);
			}
			continue;
		}
		IndexByPackage.Add(Package, Kept.Num());
		Kept.Add(MoveTemp(Entry));
	}

	const int32 RemovedCount = Entries.Num() - Kept.Num();
	Entries = MoveTemp(Kept);
	return RemovedCount;
}
