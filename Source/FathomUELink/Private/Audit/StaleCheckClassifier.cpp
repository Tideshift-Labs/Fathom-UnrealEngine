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
#include "UObject/Package.h"
#include "UObject/UObjectHash.h"

FStaleCheckEntry FStaleCheckEntry::FromAsset(const FAssetData& InAsset, EAuditAssetType InAssetType)
{
	FStaleCheckEntry Entry;
	Entry.SetAsset(InAsset);
	Entry.AssetType = InAssetType;
	return Entry;
}

void FStaleCheckEntry::SetAsset(const FAssetData& InAsset)
{
	Asset = InAsset;
	PackageName = InAsset.PackageName.ToString();
	SourcePath = FAuditFileUtils::GetSourceFilePath(PackageName);
	AuditPath = FAuditFileUtils::GetAuditOutputPath(PackageName);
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

	EStaleCheckClassification Classify(const FAssetData& Asset,
		const TSet<FTopLevelAssetPath>& BlueprintClasses, const TSet<FTopLevelAssetPath>& DataAssetClasses,
		FStaleCheckEntry& OutEntry)
	{
		const FString PackageName = Asset.PackageName.ToString();
		const FTopLevelAssetPath& ClassPath = Asset.AssetClassPath;

		// 1. Native types that are not DataAssets.
		if (const TOptional<EAuditAssetType> NativeType = GetNativeAssetType(Asset, BlueprintClasses))
		{
			if (!FAuditFileUtils::IsAuditablePackage(PackageName))
			{
				return EStaleCheckClassification::Filtered;
			}
			if (*NativeType == EAuditAssetType::Blueprint && !FAuditFileUtils::IsSupportedBlueprintClass(ClassPath))
			{
				UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Skipping unsupported Blueprint class %s (%s)"),
					*PackageName, *ClassPath.ToString());
				return EStaleCheckClassification::NotAudited;
			}
			OutEntry = FStaleCheckEntry::FromAsset(Asset, *NativeType);
			return EStaleCheckClassification::Entry;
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
					return EStaleCheckClassification::Entry;
				}
			}
			bClaimedByExtension = bClaimedByExtension || (Ext.IsHandledAsset && Ext.IsHandledAsset(Asset));
		}
		if (bClaimedByExtension)
		{
			return EStaleCheckClassification::Filtered;
		}

		// 3. Any other DataAsset, Blueprint-defined classes included.
		if (DataAssetClasses.Contains(ClassPath))
		{
			if (!FAuditFileUtils::IsAuditablePackage(PackageName))
			{
				return EStaleCheckClassification::Filtered;
			}
			OutEntry = FStaleCheckEntry::FromAsset(Asset, EAuditAssetType::DataAsset);
			return EStaleCheckClassification::Entry;
		}

		// Not in the sets. A class that does not resolve, or resolves to a type the
		// sets should have held, means the sets are behind the registry or memory.
		if (ClassPath.IsNull())
		{
			return EStaleCheckClassification::UnknownClass;
		}
		const UClass* Class = FindObject<UClass>(ClassPath);
		if (Class == nullptr || Class->IsChildOf<UDataAsset>() || Class->IsChildOf<UBlueprint>())
		{
			return EStaleCheckClassification::UnknownClass;
		}
		return EStaleCheckClassification::NotAudited;
	}
}

void FStaleCheckClassifier::GetClassSets(IAssetRegistry& AssetRegistry,
	TSet<FTopLevelAssetPath>& OutBlueprintClasses, TSet<FTopLevelAssetPath>& OutDataAssetClasses)
{
	// The same expansion GetAssetsByClass does for a recursive query.
	AssetRegistry.GetDerivedClassNames({ UBlueprint::StaticClass()->GetClassPathName() }, {}, OutBlueprintClasses);
	AssetRegistry.GetDerivedClassNames({ UDataAsset::StaticClass()->GetClassPathName() }, {}, OutDataAssetClasses);
}

EStaleCheckClassification FStaleCheckClassifier::TryMakeEntry(const FAssetData& Asset,
	const TSet<FTopLevelAssetPath>& BlueprintClasses, const TSet<FTopLevelAssetPath>& DataAssetClasses,
	FStaleCheckEntry& OutEntry)
{
	// FindObject, here and in extensions' IsHandledAsset, is fatal off the game
	// thread during garbage collection or a save.
	check(IsInGameThread());

	FStaleCheckEntry Entry;
	const EStaleCheckClassification Result = Classify(Asset, BlueprintClasses, DataAssetClasses, Entry);
	if (Result != EStaleCheckClassification::Entry)
	{
		return Result;
	}

	// An extension's entry must load the asset it was made for, and dedupe and
	// the write generation key on PackageName.
	if (!ensureMsgf(Entry.Asset.IsValid() && Entry.Asset.GetSoftObjectPath() == Asset.GetSoftObjectPath()
		&& Entry.Asset.PackageName == FName(*Entry.PackageName),
		TEXT("Fathom: stale-check entry for %s has a missing or mismatched asset; use FStaleCheckEntry::FromAsset"),
		*Asset.GetObjectPathString()))
	{
		return EStaleCheckClassification::NotAudited;
	}

	OutEntry = MoveTemp(Entry);
	return Result;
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
			const bool bForce = Existing.bForce || Entry.bForce;
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: One audit per package: checking %s, not %s"),
				*(bReplace ? Entry : Existing).Asset.GetObjectPathString(),
				*(bReplace ? Existing : Entry).Asset.GetObjectPathString());
			if (bReplace)
			{
				Existing = MoveTemp(Entry);
			}
			Existing.bForce = bForce;
			continue;
		}
		IndexByPackage.Add(Package, Kept.Num());
		Kept.Add(MoveTemp(Entry));
	}

	const int32 RemovedCount = Entries.Num() - Kept.Num();
	Entries = MoveTemp(Kept);
	return RemovedCount;
}

EDiskPackageVerdict FStaleCheckClassifier::ClassifyDiskPackage(TConstArrayView<FAssetData> DiskAssets, bool bSourceExists,
	const TSet<FTopLevelAssetPath>& BlueprintClasses, const TSet<FTopLevelAssetPath>& DataAssetClasses,
	FStaleCheckEntry& OutEntry)
{
	if (!bSourceExists)
	{
		return EDiskPackageVerdict::Delete;
	}
	if (DiskAssets.IsEmpty())
	{
		return EDiskPackageVerdict::Retry;
	}

	// The package's primary asset, ranked as DedupeByPackage ranks entries.
	const FAssetData* Primary = &DiskAssets[0];
	for (const FAssetData& Asset : DiskAssets)
	{
		if (GetPrimaryRank(Asset) > GetPrimaryRank(*Primary))
		{
			Primary = &Asset;
		}
	}
	if (Primary->IsRedirector())
	{
		return EDiskPackageVerdict::Delete;
	}

	TArray<FStaleCheckEntry> Entries;
	bool bAnyUnknown = false;
	for (const FAssetData& Asset : DiskAssets)
	{
		FStaleCheckEntry Entry;
		switch (TryMakeEntry(Asset, BlueprintClasses, DataAssetClasses, Entry))
		{
		case EStaleCheckClassification::Entry:
			Entries.Add(MoveTemp(Entry));
			break;
		case EStaleCheckClassification::UnknownClass:
			// The primary asset is what the audit is normally written for; until
			// its class is known, auditing another asset could pick the wrong one.
			if (&Asset == Primary)
			{
				return EDiskPackageVerdict::Retry;
			}
			bAnyUnknown = true;
			break;
		default:
			break;
		}
	}

	// An entry wins over an unknown secondary asset: any asset loads the
	// package, and the re-audit selects the audited object after the load.
	if (!Entries.IsEmpty())
	{
		DedupeByPackage(Entries);
		// Assets of one file share a package, unless an extension filled the entry wrong.
		ensureMsgf(Entries.Num() == 1, TEXT("Fathom: disk assets of %s span %d packages"),
			*DiskAssets[0].PackageName.ToString(), Entries.Num());
		OutEntry = MoveTemp(Entries[0]);
		return EDiskPackageVerdict::Load;
	}
	return bAnyUnknown ? EDiskPackageVerdict::Retry : EDiskPackageVerdict::NotAudited;
}

UObject* FStaleCheckClassifier::SelectAuditedObject(UPackage* Package, TFunctionRef<bool(UObject*)> TryAudit)
{
	if (Package == nullptr)
	{
		return nullptr;
	}

	UObject* const Primary = Package->FindAssetInPackage();
	if (Primary != nullptr && TryAudit(Primary))
	{
		return Primary;
	}

	// No auditable main asset: the first auditable top-level asset.
	UObject* Audited = nullptr;
	ForEachObjectWithPackage(Package, [&TryAudit, &Audited, Primary](UObject* Object)
	{
		if (Object != Primary && Object->IsAsset() && TryAudit(Object))
		{
			Audited = Object;
		}
		return Audited == nullptr;
	}, /*bIncludeNestedObjects*/ false);
	if (Audited != nullptr)
	{
		return Audited;
	}

	// A map's level script Blueprint lives inside its level. Only Blueprints,
	// so instanced objects on placed actors (PCG graph instances, for one)
	// cannot take its place.
	ForEachObjectWithPackage(Package, [&TryAudit, &Audited](UObject* Object)
	{
		if (Object->IsA<UBlueprint>() && TryAudit(Object))
		{
			Audited = Object;
		}
		return Audited == nullptr;
	});
	return Audited;
}
