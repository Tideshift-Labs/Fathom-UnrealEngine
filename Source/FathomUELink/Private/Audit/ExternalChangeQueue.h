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
	 * Retries of runs still requeue: they finish work a run started.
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

	/**
	 * The delete rule, which every in-session delete goes through: an audit is
	 * deleted only when its source is absent or the package on disk is now a
	 * redirector (Delete). NotAudited never deletes, and neither does an
	 * unknown class (Retry). Verdict is unset when the file was not classified.
	 */
	static bool ShouldDeleteAudit(bool bSourceExists, TOptional<EDiskPackageVerdict> Verdict = {});

	/**
	 * The orphan sweep's rule for one audit file: never while its package has
	 * a change or removal pending; otherwise when the package is no longer
	 * auditable, the registry has no assets for it, or its source is gone
	 * (SourceExists is called only if the rest leaves it open).
	 */
	static bool ShouldSweepAudit(bool bAuditable, bool bPending, bool bRegistryHasAssets, TFunctionRef<bool()> SourceExists);

	/**
	 * May the orphan sweep run now: nothing pending, the registry quiet for a
	 * gap, and not gathering. Mid-sync, a package can be Removed while its new
	 * file is still in the gatherer, and "no registry assets" would delete a
	 * valid audit.
	 */
	bool CanSweepNow(double Now, bool bRegistryGathering) const;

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
