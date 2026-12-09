#pragma once

#include "CoreMinimal.h"
#include "Audit/ExternalChangeState.h"

/** What the reload notification knows about one blocking package. Plain data, so the offer is testable. */
struct FReloadCandidateFacts
{
	/** Loaded and not garbage. A package that is gone blocks nothing: its next load reads the disk. */
	bool bResident = false;

	/** Unsaved changes. Reloading would discard them, so a dirty package is never offered. */
	bool bDirty = false;

	/**
	 * Safe to reload in place: under /Game or a project plugin's content, with
	 * a file on disk, not compiled in, holding no rooted object (engine
	 * statics such as default materials point at those), and no map, world or
	 * level. Anything else is never offered.
	 */
	bool bReloadable = false;

	/**
	 * The file on disk was read and every asset in it passes
	 * FAuditLoadGuard::IsLoadSafeBlueprintAsset, and the load guard does not
	 * list the package. Unset: not read for the file's current stat yet.
	 */
	TOptional<bool> bLoadSafeOnDisk;
};

/** What the reload notification offers, from the deferrals. */
struct FReloadOffer
{
	/** Distinct clean blocking packages, deferred as changed or unverifiable, safe to load from disk. Sorted. */
	TArray<FName> Packages;

	/** Deferred audits blocked by an offered package. */
	int32 NumWaitingOnOffered = 0;

	/** Deferred audits waiting on a resident package with unsaved changes (dependency-dirty, or dirtied since). Never offered. */
	int32 NumWaitingOnDirty = 0;

	/** Distinct dirty blocking packages. */
	int32 NumDirtyPackages = 0;

	/** Distinct clean blocking packages whose file on disk is not safe to load, or could not be read. Never offered. Sorted. */
	TArray<FName> UnsafePackages;

	/** Distinct clean blocking packages that cannot be reloaded in place (see FReloadCandidateFacts::bReloadable). Never offered. Sorted. */
	TArray<FName> NotReloadablePackages;

	/** Blocking packages not offered for either reason. */
	int32 NumNotOffered() const { return UnsafePackages.Num() + NotReloadablePackages.Num(); }

	/** Clean blocking packages whose file has not been read for its current stat. The caller reads them and computes again. Sorted. */
	TArray<FName> NeedsDiskRead;

	/** Blocking packages no longer resident: their deferrals are resolved and can be re-checked. Sorted. */
	TArray<FName> GoneBlocking;

	bool HasOffer() const { return !Packages.IsEmpty(); }

	bool operator==(const FReloadOffer& Other) const
	{
		return Packages == Other.Packages && NumWaitingOnOffered == Other.NumWaitingOnOffered
			&& NumWaitingOnDirty == Other.NumWaitingOnDirty && NumDirtyPackages == Other.NumDirtyPackages
			&& UnsafePackages == Other.UnsafePackages && NotReloadablePackages == Other.NotReloadablePackages;
	}
	bool operator!=(const FReloadOffer& Other) const { return !(*this == Other); }
};

namespace ReloadOffer
{
	/**
	 * The notification's offer: the distinct blocking packages that are
	 * resident, clean, reloadable in place, deferred as changed or
	 * unverifiable, and safe to load from disk. A clean package's reload loses nothing. Dependency-dirty
	 * deferrals, and those whose blocking package was dirtied since, are
	 * counted separately and never offered. GetFacts is called once per
	 * distinct blocking package.
	 */
	FReloadOffer Compute(const TMap<FName, FDeferral>& Deferrals, TFunctionRef<FReloadCandidateFacts(FName)> GetFacts);

	/**
	 * What to re-check after Reloaded were reloaded: the reloaded packages,
	 * their hard referencers, and every package whose deferral one of them
	 * blocked, once each, kept only if IsAuditable. GetHardReferencers
	 * appends a package's direct hard referencers.
	 */
	TSet<FName> PackagesToRecheck(const TSet<FName>& Reloaded, const TMap<FName, FDeferral>& Deferrals,
		TFunctionRef<void(FName, TArray<FName>&)> GetHardReferencers, TFunctionRef<bool(FName)> IsAuditable);
}
