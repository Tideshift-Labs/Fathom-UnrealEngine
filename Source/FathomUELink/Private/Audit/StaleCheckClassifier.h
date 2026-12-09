#pragma once

#include "CoreMinimal.h"
#include "AssetRegistry/AssetData.h"
#include "UObject/TopLevelAssetPath.h"

class IAssetRegistry;
class UPackage;
struct FStaleCheckEntry;

/** The stale-check classifier's verdict on one asset. */
enum class EStaleCheckClassification : uint8
{
	/** Audited: the entry was filled in. */
	Entry,

	/**
	 * The class is known and no stale-check auditor takes it. Not on its own a
	 * reason to delete an audit: on-save audits a wider set. It casts where this
	 * matches exactly (a UCompositeDataTable), audits extension types outside
	 * /Game/ through IsAuditablePackage, audits a map's level script Blueprint,
	 * and a Blueprint DataAsset's class can arrive in the same sync as the asset.
	 */
	NotAudited,

	/**
	 * The class is not in this run's class sets and does not resolve to a
	 * loaded class: typically a Blueprint class the registry has not seen yet,
	 * or a class from a module that is not loaded. Worth retrying, not deleting.
	 */
	UnknownClass,

	/**
	 * An audited type excluded by a filter: a package outside the auditable
	 * roots, or an asset an extension claims but declines (by path or class).
	 */
	Filtered
};

/** What to do with a package's audit, judged from the package's data on disk. */
enum class EDiskPackageVerdict : uint8
{
	/** Load the entry's asset and audit it. */
	Load,

	/**
	 * Not yet decidable: the read found no assets (it failed), or the primary
	 * asset, or every other candidate, has a class the registry does not know yet.
	 */
	Retry,

	/** The source is gone or is now a redirector: its audit should go. */
	Delete,

	/**
	 * No asset in the package gets a stale-check entry, so no audit is
	 * expected. Not a reason to delete one: see EStaleCheckClassification::NotAudited.
	 */
	NotAudited
};

/**
 * Decides from registry data alone whether an asset gets a stale-check entry,
 * and of which type. Every run kind classifies through here, so they agree on
 * what is audited.
 */
struct FStaleCheckClassifier
{
	/**
	 * The registry's subclasses of UBlueprint and of UDataAsset, each including
	 * the class itself. Blueprint-generated classes are included, which
	 * FAssetData::IsInstanceOf cannot see. A snapshot: recompute it for every
	 * batch, since a sync can add Blueprint classes.
	 */
	static void GetClassSets(IAssetRegistry& AssetRegistry,
		TSet<FTopLevelAssetPath>& OutBlueprintClasses, TSet<FTopLevelAssetPath>& OutDataAssetClasses);

	/**
	 * Classify one asset, in order:
	 * 1. native types that are not DataAssets (Blueprint and its subclasses, and
	 *    exact DataTable, UserDefinedStruct, Material, MaterialInstanceConstant,
	 *    BehaviorTree);
	 * 2. extensions: the first MakeStaleCheckEntry that accepts it wins, and an
	 *    asset any extension's IsHandledAsset claims stops here either way;
	 * 3. any other DataAsset class.
	 * Steps 1 and 3 accept only auditable packages; extensions apply their own
	 * filter. OutEntry is written only for Entry. Game thread only: it resolves
	 * classes with FindObject.
	 */
	static EStaleCheckClassification TryMakeEntry(const FAssetData& Asset,
		const TSet<FTopLevelAssetPath>& BlueprintClasses, const TSet<FTopLevelAssetPath>& DataAssetClasses,
		FStaleCheckEntry& OutEntry);

	/**
	 * Keep one entry per package, as on-save audits one asset per package. The
	 * package's main asset (named after the package) wins, then a top-level
	 * asset, then the first seen. Order of first appearance is kept, and a
	 * dropped entry's bForce carries over. Returns the number of entries removed.
	 */
	static int32 DedupeByPackage(TArray<FStaleCheckEntry>& Entries);

	/**
	 * Judge one package from its assets as read from disk (all in the same
	 * package), in order:
	 * - source absent, or its primary asset a redirector: Delete;
	 * - no assets, or the primary asset's class unknown: Retry;
	 * - any asset that TryMakeEntry accepts: Load, with the entry DedupeByPackage
	 *   would keep in OutEntry;
	 * - any other UnknownClass: Retry;
	 * - otherwise NotAudited, which the caller decides about.
	 * The primary asset is the one DedupeByPackage ranks first. Game thread
	 * only, like TryMakeEntry. OutEntry is written only for Load.
	 */
	static EDiskPackageVerdict ClassifyDiskPackage(TConstArrayView<FAssetData> DiskAssets, bool bSourceExists,
		const TSet<FTopLevelAssetPath>& BlueprintClasses, const TSet<FTopLevelAssetPath>& DataAssetClasses,
		FStaleCheckEntry& OutEntry);

	/**
	 * The object a package's audit is written for, shared by on-save and the
	 * stale re-audit so both write the same content to the same file.
	 * TryAudit is offered, in order: the package's main asset; each other
	 * top-level asset; each Blueprint at any depth (a map's level script). The
	 * first it returns true for is returned, or null.
	 */
	static UObject* SelectAuditedObject(UPackage* Package, TFunctionRef<bool(UObject*)> TryAudit);
};
