#pragma once

#include "CoreMinimal.h"
#include "BlueprintAuditSubsystem.h"

#include <atomic>

class IAssetRegistry;
struct FExternalChangeBatch;

/** What a run hands its Phase 2 worker. */
struct FStaleHashJob
{
	/** Auditable entries: hashed against their audits, and read from disk when stale or forced. */
	TArray<FStaleCheckEntry> Entries;
};

/** An incremental batch sorted by what its files on disk allow. */
struct FIncrementalPlan
{
	/** Auditable packages with a .uasset: the Phase 2 entries. */
	TArray<FStaleCheckEntry> Entries;

	/**
	 * Neither a .uasset nor a .umap: the source is absent, so any audit goes.
	 * A package under no mounted root counts as absent too: its plugin was
	 * unmounted, and the sweep would drop the audit as not auditable anyway.
	 */
	TArray<FName> SourceAbsent;

	/** Auditable packages planned as entries that have no audit yet: new files, such as the new side of a folder move. */
	int32 NumWithoutAudit = 0;

	/**
	 * Packages that can leave orphans, once each: removals, absent sources,
	 * and new files with no audit. Enough of them owe the orphan sweep.
	 */
	TSet<FName> SweepWorthy;

	/** Auditable packages that exist only as a .umap. The stale check audits .uasset files only, so they are left to on-save. */
	TArray<FName> MapOnly;
};

namespace StaleCheckWorker
{
	/**
	 * Phase 2, on a worker: the entries whose source hash differs from the
	 * hash stored in their audit, or that are forced. An entry with no audit
	 * compares against an empty hash, so it always differs and gets its
	 * package data read; an unchanged file (a self-save included) is hashed
	 * only. Missing sources and read failures are reported, not dropped.
	 * Takes everything by
	 * value so it shares nothing with the subsystem, except the asset
	 * registry, which outlives the editor subsystems. Stops at the next file
	 * once bCancel is set.
	 */
	FStaleHashResult ComputeStaleEntries(FStaleHashJob Job, TSharedRef<std::atomic<bool>> bCancel,
		const IAssetRegistry* AssetRegistry);

	/** An entry for a package by name, with no asset yet: the disk read decides what to load. */
	FStaleCheckEntry MakePackageEntry(FName Package);

	/**
	 * True if the package has a .uasset or a .umap on disk. False for a
	 * package under no mounted root, which "source absent" therefore includes.
	 * Any thread.
	 */
	bool SourceExists(const FString& PackageName);

	/**
	 * Sort a batch's changed and removed packages, once each. A removed
	 * package whose source is back is planned like a changed one. Packages
	 * outside the audited roots are left out: the registry handler checks
	 * their Blueprints for the load guard from the event's own data. Game
	 * thread (IsAuditable may use the plugin manager).
	 */
	FIncrementalPlan PlanIncrementalBatch(const FExternalChangeBatch& Batch, TFunctionRef<bool(const FString&)> IsAuditable);
}
