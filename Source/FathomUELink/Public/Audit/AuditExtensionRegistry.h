#pragma once

#include "CoreMinimal.h"

struct FAssetData;
struct FStaleCheckEntry;
class IAssetRegistry;
class UClass;

/**
 * A background write task.
 *
 * The auditor gathers data on the game thread and captures it into the
 * Serialize closure. The subsystem runs Serialize on the thread pool and writes
 * the result to OutputPath through its verified, atomic write.
 */
struct FATHOMUELINK_API FAuditWriteTask
{
	/** Package the audit belongs to (e.g. "/Game/AI/ST_Enemy"). A newer task for the same package supersedes older ones. */
	FName PackageName;

	/** Audit file to write. */
	FString OutputPath;

	/** Serializes the gathered data to the audit Markdown. Runs on a worker thread. */
	TFunction<FString()> Serialize;
};

/**
 * Registry for optional auditor extensions.
 *
 * Optional modules (e.g. FathomUELinkStateTree) register callbacks during
 * StartupModule(). The commandlet, subsystem, and stale checker invoke these
 * callbacks at the appropriate points in their pipelines.
 *
 * Loading rule for extension authors: never call LoadObject or
 * FAssetData::GetAsset directly. Route every load through
 * FAuditLoadGuard::TryLoadAuditableAsset. Some user assets terminate the process
 * inside LoadObject, and only a pre-load check can prevent it. Stale-check
 * entries made by MakeStaleCheckEntry are filtered centrally, so
 * ReAuditStaleEntry never receives a known-unloadable package, but BatchAudit
 * scans the registry itself and must use the guard.
 */
struct FATHOMUELINK_API FAuditExtensionRegistry
{
	/** A single extension registration. */
	struct FExtension
	{
		FName Name;

		/**
		 * Commandlet batch: scan asset registry, gather, serialize, write.
		 * Accumulate into the provided counters.
		 */
		TFunction<void(IAssetRegistry&, int32& OutSuccess, int32& OutFail, int32& OutSkip)> BatchAudit;

		/**
		 * On-save: attempt to handle a saved object. Gather data on the game
		 * thread and return an FAuditWriteTask whose Serialize closure captures
		 * the gathered POD for background serialization.
		 * Return empty if the object is not handled by this extension.
		 */
		TFunction<TOptional<FAuditWriteTask>(UObject*)> TryAuditSavedObject;

		/**
		 * Stale-check candidates: append the registry assets this extension may
		 * audit. Each one goes through the stale-check classifier, which offers it
		 * to MakeStaleCheckEntry.
		 */
		TFunction<void(IAssetRegistry&, TArray<FAssetData>&)> GatherStaleCheckCandidates;

		/**
		 * Stale-check classification: fill the entry and return true if this
		 * extension audits the asset (FStaleCheckEntry::FromAsset fills the
		 * paths). Owns the content-root filter, so every run kind applies the
		 * same one. Leave the entry untouched when returning false.
		 */
		TFunction<bool(const FAssetData&, FStaleCheckEntry&)> MakeStaleCheckEntry;

		/**
		 * Stale re-audit: load and re-audit a single stale entry. Load
		 * StaleEntry.Asset, never a path built from the package name.
		 * Return empty if this entry's asset type is not handled.
		 */
		TFunction<TOptional<FAuditWriteTask>(const FStaleCheckEntry&)> ReAuditStaleEntry;

		/**
		 * Asset type check for delete/rename cleanup.
		 * Return true if the given asset data is of a type this extension handles.
		 * The stale-check classifier also stops at an asset this returns true for,
		 * so the generic DataAsset auditor never takes it.
		 */
		TFunction<bool(const FAssetData&)> IsHandledAsset;

		/**
		 * Classes whose assets the audits read across packages (an extension's
		 * own asset base classes included), for verifying loaded content against
		 * disk. Nothing reads it yet.
		 */
		TArray<UClass*> WitnessClasses;
	};

	static FAuditExtensionRegistry& Get();

	void RegisterExtension(FExtension&& Extension);
	void UnregisterExtension(FName Name);

	const TArray<FExtension>& GetExtensions() const { return Extensions; }

private:
	TArray<FExtension> Extensions;
};
