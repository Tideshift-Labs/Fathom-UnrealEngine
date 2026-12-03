#pragma once

#include "CoreMinimal.h"
#include "AssetRegistry/AssetData.h"
#include "UObject/TopLevelAssetPath.h"

class IAssetRegistry;
struct FStaleCheckEntry;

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
	 * FAssetData::IsInstanceOf cannot see.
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
	 * filter. OutEntry is written only when this returns true.
	 */
	static bool TryMakeEntry(const FAssetData& Asset,
		const TSet<FTopLevelAssetPath>& BlueprintClasses, const TSet<FTopLevelAssetPath>& DataAssetClasses,
		FStaleCheckEntry& OutEntry);

	/**
	 * Keep one entry per package, as on-save audits one asset per package. The
	 * package's main asset (named after the package) wins, then a top-level
	 * asset, then the first seen. Order of first appearance is kept. Returns the
	 * number of entries removed.
	 */
	static int32 DedupeByPackage(TArray<FStaleCheckEntry>& Entries);
};
