#pragma once

#include "CoreMinimal.h"
#include "Audit/ExternalChangeState.h"
#include "Audit/StaleCheckClassifier.h"

/** What a registry removal or rename asks for, for the old package's audit. */
enum class ERemovedAuditAction : uint8
{
	/** No audit there, or nothing to do now. */
	None,

	/** Queued: the batch deletes the audit if the source is gone, else classifies it. */
	Queue,

	/** WatchExternalChanges is off: delete the audit at once, as before PR5. */
	DeleteNow
};

/** The packages one incremental run takes from the queue. */
/** What the orphan sweep does with one audit file. */
enum class ESweepAction : uint8
{
	Keep,
	Delete,
	/** The file exists but the registry has no assets for it: the next batch's delete rule decides. */
	Requeue,
};

struct FExternalChangeBatch
{
	/** Added, updated on disk, retried or requeued: hashed, and re-audited if changed. */
	TArray<FName> Changed;

	/**
	 * Old paths of removed or renamed packages that had an audit. The batch
	 * deletes the audit if the source is absent, else treats them as Changed.
	 */
	TArray<FName> Removed;

	int32 Num() const { return Changed.Num() + Removed.Num(); }
	bool IsEmpty() const { return Changed.IsEmpty() && Removed.IsEmpty(); }
};

/** NoteRetry's result. */
struct FRetryOutcome
{
	/** Attempts so far, this one included. */
	int32 Attempt = 0;

	/** This attempt was the last: the package is parked until an event or Fathom.Reaudit. */
	bool bParked = false;

	/** It was parked already: nothing was counted, and there is nothing new to report. */
	bool bAlreadyParked = false;
};

/**
 * The external-change trigger's bookkeeping: pending changes, the registry
 * event clock that batches and loads wait on, retry counts and parking.
 * Plain data with the time passed in, so the rules are testable without an
 * editor or a clock. Game thread only.
 */
class FExternalChangeQueue
{
public:
	/** Batches and loads wait for this long without a registry event. */
	static constexpr double QuietGapSeconds = 3.0;

	/** A batch starts after this long pending, quiet or not, so a busy registry cannot hold it forever. */
	static constexpr double BatchCapSeconds = 120.0;

	/** A run's loads go ahead after waiting this long for a quiet gap (anti-starvation). */
	static constexpr double LoadQuietCapSeconds = 300.0;

	/** Attempts before a package is parked. */
	static constexpr int32 MaxAttempts = 5;

	/**
	 * Fathom.Audit.WatchExternalChanges. Off: events still move the clock, but
	 * queue nothing and requeue no deferral, and removals delete at once.
	 * Retries of runs still requeue, and so do deferrals whose blocking
	 * package is resolved (saved, reloaded, unloaded, clean again): they
	 * finish work a run started.
	 */
	void SetWatching(bool bInWatching) { bWatching = bInWatching; }
	bool IsWatching() const { return bWatching; }

	//~ Registry events.

	/** Any registry event, before any filtering: restarts the quiet gap. */
	void NoteRegistryEvent(double Now);

	/**
	 * Added or updated on disk, for a package the caller decided to keep.
	 * Un-parks it, resets its retries and queues it. False, doing nothing,
	 * when not watching.
	 */
	bool OnPackageChanged(FName Package, double Now);

	/**
	 * Removed, or the old path of a rename. Never tests the class: whether an
	 * audit exists at the old path is all that counts. Un-parks and resets the
	 * package either way when watching.
	 */
	ERemovedAuditAction OnPackageRemoved(FName Package, bool bAuditExists, double Now);

	/**
	 * Queue every deferred package whose BlockingPackage is Blocking, skipping
	 * parked ones. For an event on Blocking, or its save. Returns how many.
	 * Does nothing when not watching.
	 */
	int32 RequeueBlockedBy(FName Blocking, const TMap<FName, FDeferral>& Deferrals, double Now);

	/** RequeueBlockedBy for every package in Blocking, in one pass over the deferrals. */
	int32 RequeueBlockedBy(const TSet<FName>& Blocking, const TMap<FName, FDeferral>& Deferrals, double Now);

	/**
	 * Packages to re-check after a reload (see ReloadOffer::PackagesToRecheck):
	 * un-parked, retries reset, and queued, as a change is. Even when not
	 * watching: a reload resolves resident state, it is not a change on disk,
	 * so it finishes what a run started, as a retry does. Returns how many
	 * were queued.
	 */
	int32 OnPackagesReloaded(const TSet<FName>& Packages, double Now);

	/**
	 * Every deferral whose blocking package is in Resolved (saved, reloaded,
	 * unloaded, or clean again) is un-parked, its retries reset, and queued,
	 * even when not watching, for the same reason. Unlike RequeueBlockedBy,
	 * which a registry event drives. Returns how many.
	 */
	int32 RequeueResolved(const TSet<FName>& Resolved, const TMap<FName, FDeferral>& Deferrals, double Now);

	//~ Retries and parking.

	/**
	 * One more failed attempt: requeued for the next batch, which waits a quiet
	 * gap from now, or parked on the MaxAttempts-th.
	 */
	FRetryOutcome NoteRetry(FName Package, double Now);

	/** A successful audit, or the package is gone. */
	void ClearRetries(FName Package);

	int32 GetRetryCount(FName Package) const;
	bool IsParked(FName Package) const { return Parked.Contains(Package); }
	int32 NumParked() const { return Parked.Num(); }

	/** Fathom.Reaudit: un-park everything and reset every count. */
	void ClearParked();

	/** Forget a package entirely: its audit was deleted. */
	void Forget(FName Package);

	//~ Batches.

	bool HasPending() const { return !PendingChanged.IsEmpty() || !PendingRemoved.IsEmpty(); }
	bool IsChangePending(FName Package) const { return PendingChanged.Contains(Package); }
	bool IsRemovalPending(FName Package) const { return PendingRemoved.Contains(Package); }

	/** Something is pending, and the registry (and the last requeue) has been quiet a gap, or it has pended BatchCapSeconds. */
	bool IsBatchDue(double Now) const;

	/** Take everything pending. */
	FExternalChangeBatch TakeBatch();

	/** Cancel: drop the pending changes, keeping the removals, which must still delete. Returns how many were dropped. */
	int32 ClearChangedKeepRemovals();

	//~ The gate's quiet rule for loads.

	/** A run starts: re-arm the load wait. */
	void BeginRunLoadWait();

	/**
	 * May a load start now: no registry event for QuietGapSeconds, or this
	 * run has waited LoadQuietCapSeconds without one, which then holds for
	 * the rest of the run. The wait is continuous: a quiet gap restarts it.
	 */
	bool CanLoad(double Now);

	bool IsLoadWaitBypassed() const { return bLoadWaitBypassed; }

	/** Seconds since the last registry event, or a large value if none. */
	double SecondsSinceEvent(double Now) const;

	/** Seconds an owed sweep waits for CanSweepNow before it runs anyway. */
	static constexpr double SweepOwedCapSeconds = 600.0;

	/**
	 * The delete rule for an audit whose package still exists in some form:
	 * deleted only when its source is absent or the package on disk is now a
	 * redirector (Delete). NotAudited never deletes, and neither does an
	 * unknown class (Retry). Verdict is unset when the file was not classified.
	 * The batch, the hash's missing sources, a save as a redirector and the
	 * sweep's source check go through it. Two deletes do not: a removal with
	 * watching off (the registry's word, as before PR5) and the sweep's drop
	 * of a package that is no longer auditable (policy, not existence).
	 */
	static bool ShouldDeleteAudit(bool bSourceExists, TOptional<EDiskPackageVerdict> Verdict = {});

	/**
	 * The orphan sweep's rule for one audit file. Kept while its package is
	 * pending or parked. Deleted when the package is no longer auditable or
	 * its source is absent. When the file exists but the registry has no
	 * assets for it, requeued rather than deleted: the registry can lag the
	 * disk in ways no API reports (the directory watcher's own gather, or a
	 * locked or partial file that broadcasts nothing), so the batch decides.
	 * SourceExists is called only for an auditable package that is not held.
	 */
	static ESweepAction DecideSweep(bool bAuditable, bool bHeld, bool bRegistryHasAssets, TFunctionRef<bool()> SourceExists);

	/** Held from the sweep: a change or removal pending, or parked. */
	bool IsHeldFromSweep(FName Package) const;

	/**
	 * May the orphan sweep run now: nothing pending, the registry quiet for a
	 * gap, and not gathering. Only a courtesy to a sync in progress: the
	 * sweep is safe without it, since DecideSweep never deletes a file that
	 * exists for want of registry assets.
	 */
	bool CanSweepNow(double Now, bool bRegistryGathering) const;

	/** CanSweepNow, or the sweep has been owed since OwedSince for SweepOwedCapSeconds, so a busy editor cannot starve it. */
	bool CanRunOwedSweep(double Now, double OwedSince, bool bRegistryGathering) const;

private:
	void AddPending(TSet<FName>& Set, FName Package, double Now);
	void Unpark(FName Package);

	/** Forget when pending began once nothing is, so a later change waits its own quiet gap. */
	void ResetPendingTimeIfEmpty();

	bool bWatching = true;

	TOptional<double> LastEventTime;
	TOptional<double> LastRequeueTime;
	TOptional<double> FirstPendingTime;

	TSet<FName> PendingChanged;
	TSet<FName> PendingRemoved;

	TMap<FName, int32> RetryCounts;
	TSet<FName> Parked;

	TOptional<double> LoadWaitStart;
	bool bLoadWaitBypassed = false;
};
