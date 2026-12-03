#pragma once

#include "CoreMinimal.h"

class IAssetRegistry;
struct FAssetData;

/** Why a package was excluded from auditing, or flagged as suspect. */
enum class EAuditSkipReason : uint8
{
	/** Blueprint asset whose GeneratedClass tag is None. UBlueprint::PostLoad asserts on it. */
	BrokenGeneratedClass,

	/** Hard-references (transitively) a package that cannot be loaded. */
	TaintedByHardReference,

	/** A previous editor session died while loading this package. */
	QuarantinedAfterCrash,

	/** Loadable, but registry metadata suggests the audit output would be garbage. Not skipped. */
	Suspect,
};

/** One entry in the skip report. */
struct FATHOMUELINK_API FAuditSkipRecord
{
	FString PackageName;
	EAuditSkipReason Reason = EAuditSkipReason::BrokenGeneratedClass;

	/** Free-form context, e.g. the seed package that tainted this one. */
	FString Detail;
};

/**
 * Central guard for every asset load the audit system performs.
 *
 * Some assets are fatal to load: LoadObject does not fail gracefully, the
 * process dies inside PostLoad. The only defence is to decide before the load,
 * from asset registry metadata alone, that a package must not be touched.
 *
 * Two layers:
 *
 * 1. Known failure modes, detected from registry tags. Currently: a Blueprint
 *    whose GeneratedClass tag is None (see FAuditFileUtils and crash class 5 in
 *    docs/learnings/defensive-asset-traversal.md). Hard referencers of such a
 *    package are loaded together with it, so they are tainted too and the whole
 *    transitive hard-referencer closure is excluded.
 *
 * 2. A breadcrumb quarantine for everything else. The package name is written to
 *    disk before each load and cleared after. A breadcrumb that survives to the
 *    next editor launch means the process died on that package, so it is added
 *    to a persistent skip list. Any crash-on-load costs one crash rather than an
 *    infinite crash loop, whatever the cause.
 *
 * Call Initialize once per audit run, after the asset registry has finished
 * scanning, then route every load through TryLoadAuditableAsset.
 */
struct FATHOMUELINK_API FAuditLoadGuard
{
	/**
	 * Build the unloadable set: promote a surviving breadcrumb to quarantine,
	 * scan for broken Blueprints, and walk the transitive hard-referencer closure.
	 * Idempotent; only the first call per process does the work.
	 * Must be called after IAssetRegistry has finished its initial scan.
	 */
	static void Initialize(IAssetRegistry& AssetRegistry);

	/**
	 * Registry-only check: is this Blueprint asset safe to hand to LoadObject?
	 * False when the GeneratedClass tag reads None or is empty. A missing tag is
	 * treated as loadable so pre-4.20 content is not skipped wholesale.
	 */
	static bool IsLoadSafeBlueprintAsset(const FAssetData& AssetData);

	/** True if the package must not be loaded. */
	static bool IsUnloadable(const FString& PackageName);

	/** False when no package is unloadable, so callers can skip per-package checks. */
	static bool HasUnloadablePackages();

	/**
	 * The single choke point for audit loads. Returns null (without loading) for
	 * quarantined or tainted packages, and writes a crash breadcrumb around the
	 * load so an unknown fatal load is caught on the next launch.
	 *
	 * bOutSkipped, when supplied, distinguishes "deliberately not loaded" from
	 * "load failed", so callers can count the two separately.
	 */
	static UObject* TryLoadAuditableAsset(const FAssetData& AssetData, bool* bOutSkipped = nullptr);
	static UObject* TryLoadAuditableAsset(const FString& PackageName, bool* bOutSkipped = nullptr);

	/** Packages that seeded the unloadable set. These are the assets the user needs to repair. */
	static const TArray<FString>& GetSeedPackages();

	/** Every skipped or suspect package, for the report and the audit manifest. */
	static const TArray<FAuditSkipRecord>& GetSkipRecords();

	/** Write Saved/Fathom/skipped.md, or delete it when nothing was skipped. */
	static void WriteSkipReport();

	/** Write the crash breadcrumb for a package. Prefer FScopedAuditBreadcrumb. */
	static void WriteBreadcrumb(const FString& PackageName);

	/** Clear the crash breadcrumb. Call on clean shutdown. */
	static void ClearBreadcrumb();

	/** Stable identifier for a skip reason, used in the report and the manifest JSON. */
	static const TCHAR* ToString(EAuditSkipReason Reason);
};

/**
 * RAII crash breadcrumb.
 *
 * Widen this around everything an asset can crash in, not just the load call.
 * A crash inside a gather pass loops on every editor launch exactly like a crash
 * inside LoadObject, and the quarantine is the only thing that breaks the loop.
 *
 * Re-entrant: nested scopes are no-ops, so wrapping a whole per-asset audit does
 * not fight with the breadcrumb TryLoadAuditableAsset writes internally.
 */
struct FATHOMUELINK_API FScopedAuditBreadcrumb
{
	explicit FScopedAuditBreadcrumb(const FString& PackageName);
	~FScopedAuditBreadcrumb();

	FScopedAuditBreadcrumb(const FScopedAuditBreadcrumb&) = delete;
	FScopedAuditBreadcrumb& operator=(const FScopedAuditBreadcrumb&) = delete;

private:
	/** True when this scope is the outermost one and therefore owns the file. */
	bool bOwnsBreadcrumb = false;
};
