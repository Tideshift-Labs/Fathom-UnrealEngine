#pragma once

#include "CoreMinimal.h"
#include "Audit/AuditFileStat.h"
#include "Audit/AuditPackageRead.h"
#include "Audit/ExternalChangeState.h"
#include "UObject/WeakObjectPtrTemplates.h"

class IAssetRegistry;
class UPackage;
struct FStaleCheckEntry;

/**
 * What the dependency walk caches across the entries of one batch (one run,
 * for startup): the registry's hard dependencies per package, and dependency
 * summaries keyed by (package, stat). Identity verdicts are never cached:
 * witnesses and residency change between entries.
 */
struct FReauditWalkCache
{
	struct FCachedSummary
	{
		FAuditFileStat Stat;
		FAuditPackageSummary Summary;
	};

	/** The registry's hard package dependencies of Package. */
	const TArray<FName>& GetRegistryHardDependencies(const IAssetRegistry& Registry, FName Package);

	/**
	 * Package's registry hard dependencies, transitively, without Package,
	 * None and script packages. Entries share most of their closures, so each
	 * is walked once per batch.
	 */
	const TArray<FName>& GetRegistryClosure(const IAssetRegistry& Registry, FName Package);

	/**
	 * The summary of Package's file at Path, if the file still has CurrentStat.
	 * Read through the shared reader, statted on both sides because the read
	 * returns no stat. Returns false if the file moved during the read, or its
	 * summary is invalid: a retry, not a deferral. Only successes are cached.
	 */
	bool GetSummary(FName Package, const FString& Path, const FAuditFileStat& CurrentStat, FAuditPackageSummary& OutSummary);

	void Reset();

	/**
	 * Drop the cached registry dependencies and closures, keeping summaries
	 * (those are keyed by stat). For registry updates and GC boundaries: a
	 * closure cached before a dependency's file changed would miss its new edges.
	 */
	void InvalidateRegistry();

	/** Summary reads that went to disk. For tests and the run's log. */
	int32 NumSummaryReads = 0;

	/** Registry dependency queries that missed the cache. For tests. */
	int32 NumRegistryQueries = 0;

private:
	TMap<FName, TArray<FName>> RegistryHardDependencies;
	TMap<FName, TArray<FName>> RegistryClosures;
	TMap<FName, FCachedSummary> Summaries;
};

enum class EReauditGateOutcome : uint8
{
	/** Load and audit. */
	Proceed,

	/** A resident package's identity failed; Deferral says which and why. */
	Deferred,

	/** The closure reaches a package the load guard forbids. */
	SkippedLoadGuard,

	/** A read failed or a file moved; try again later. */
	Retry
};

/** A resident package the gate verified before the load, for the re-validation after it. */
struct FReauditVerifiedResident
{
	FName Package;
	TWeakObjectPtr<UPackage> Pkg;
	bool bPostInit = false;

	/** The file's stat when it was verified, if it could be statted. */
	TOptional<FAuditFileStat> Stat;
	FString Path;
};

struct FReauditGateResult
{
	EReauditGateOutcome Outcome = EReauditGateOutcome::Proceed;

	/** Set when Deferred. */
	FDeferral Deferral;

	/** The package the load guard forbids, when SkippedLoadGuard. */
	FName SkippedPackage;

	/** Why, when Retry. */
	FString RetryReason;

	/** The entry, if it was resident, and each resident closure package in the witness class set. */
	TArray<FReauditVerifiedResident> Verified;

	/** The walked hard-dependency closure, without the entry. */
	TArray<FName> Closure;
};

struct FReauditGateInputs
{
	FReauditGateInputs(FExternalChangeState& InState, const IAssetRegistry& InRegistry, FReauditWalkCache& InCache)
		: State(InState), Registry(InRegistry), Cache(InCache)
	{
	}

	FExternalChangeState& State;
	const IAssetRegistry& Registry;
	FReauditWalkCache& Cache;

	/** AuditIdentity::OpenLoaderLocksFile, evaluated once per batch by the caller. */
	bool bOpenLoaderLocksFile = false;

	/**
	 * Packages that must not be loaded. Defaults to FAuditLoadGuard::IsUnloadable,
	 * skipped entirely while the guard has none.
	 */
	TFunction<bool(FName)> IsUnloadable;
};

/** The re-audit gate around the one load site. See "Gate (every run kind)" in the plan. */
namespace ReauditGate
{
	/**
	 * Steps 1-4, before the load:
	 * 1. retry if Phase 2's read did not succeed with package data, the summary
	 *    is invalid, or the file's stat changed since;
	 * 2-3. if the entry is resident, its identity, else defer;
	 * 4. the dependency walk: the load guard over the whole closure, then the
	 *    identity of every resident closure package in the witness class set.
	 * Garbage packages and assets count as not resident. A resident witnessed
	 * dependency with no file path (an unmounted root) cannot be compared with
	 * anything, so it defers as unverifiable instead of retrying forever.
	 * Game thread.
	 */
	FReauditGateResult CheckBeforeLoad(const FStaleCheckEntry& Entry, const FReauditGateInputs& Inputs);

	/**
	 * The hard-dependency closure of an entry, without the entry itself. Starts
	 * from the disk dependencies, which carry no flags: an edge the registry
	 * knows and does not mark hard is dropped, one it does not know is kept. A
	 * renamed package also adds its registry hard dependencies. Then follows
	 * the registry's hard dependencies transitively. Script packages are left out.
	 */
	TArray<FName> BuildClosure(FName EntryPackage, const FDiskPackageInfo& Disk, const IAssetRegistry& Registry, FReauditWalkCache& Cache);

	/**
	 * Step 6, after the load and before the gather: false, with a reason, if a
	 * package verified before the load was replaced, relinked, lost or changed
	 * its record kind, or changed stat during the load; or if the load relinked
	 * any resident package (Capture.RelinkedResidents), verified or not, since
	 * the load may have read through it where the walk did not look.
	 */
	bool RevalidateAfterLoad(const FReauditGateResult& Before, const FLoadCapture& Capture,
		const FExternalChangeState& State, FString& OutReason);
}
