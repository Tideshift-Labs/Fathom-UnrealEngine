#include "Audit/ExternalChangeQueue.h"

void FExternalChangeQueue::NoteRegistryEvent(double Now)
{
	LastEventTime = Now;
}

bool FExternalChangeQueue::OnPackageChanged(FName Package, double Now)
{
	if (!bWatching || Package.IsNone())
	{
		return false;
	}
	// A new event is a new chance: whatever failed before may have settled.
	Unpark(Package);
	RetryCounts.Remove(Package);
	AddPending(PendingChanged, Package, Now);
	return true;
}

ERemovedAuditAction FExternalChangeQueue::OnPackageRemoved(FName Package, bool bAuditExists, double Now)
{
	if (Package.IsNone())
	{
		return ERemovedAuditAction::None;
	}
	if (!bWatching)
	{
		return bAuditExists ? ERemovedAuditAction::DeleteNow : ERemovedAuditAction::None;
	}
	Unpark(Package);
	RetryCounts.Remove(Package);
	if (!bAuditExists)
	{
		return ERemovedAuditAction::None;
	}
	// The file may come back (delete then create), so the batch decides.
	AddPending(PendingRemoved, Package, Now);
	return ERemovedAuditAction::Queue;
}

int32 FExternalChangeQueue::RequeueBlockedBy(FName Blocking, const TMap<FName, FDeferral>& Deferrals, double Now)
{
	if (Blocking.IsNone())
	{
		return 0;
	}
	TSet<FName> One;
	One.Add(Blocking);
	return RequeueBlockedBy(One, Deferrals, Now);
}

int32 FExternalChangeQueue::RequeueBlockedBy(const TSet<FName>& Blocking, const TMap<FName, FDeferral>& Deferrals, double Now)
{
	if (!bWatching || Blocking.IsEmpty() || Deferrals.IsEmpty())
	{
		return 0;
	}
	int32 Count = 0;
	for (const TPair<FName, FDeferral>& Pair : Deferrals)
	{
		if (Blocking.Contains(Pair.Value.BlockingPackage) && !Parked.Contains(Pair.Key))
		{
			AddPending(PendingChanged, Pair.Key, Now);
			++Count;
		}
	}
	return Count;
}

int32 FExternalChangeQueue::RequeueResolved(const TSet<FName>& Resolved, const TMap<FName, FDeferral>& Deferrals, double Now)
{
	TSet<FName> Blocked;
	for (const TPair<FName, FDeferral>& Pair : Deferrals)
	{
		const FName Blocking = Pair.Value.BlockingPackage.IsNone() ? Pair.Key : Pair.Value.BlockingPackage;
		if (Resolved.Contains(Blocking))
		{
			Blocked.Add(Pair.Key);
		}
	}
	return OnPackagesReloaded(Blocked, Now);
}

int32 FExternalChangeQueue::OnPackagesReloaded(const TSet<FName>& Packages, double Now)
{
	int32 Count = 0;
	for (const FName Package : Packages)
	{
		if (Package.IsNone())
		{
			continue;
		}
		// The resident copy now matches the file: a new chance, as a change is.
		Unpark(Package);
		RetryCounts.Remove(Package);
		AddPending(PendingChanged, Package, Now);
		++Count;
	}
	return Count;
}

FRetryOutcome FExternalChangeQueue::NoteRetry(FName Package, double Now)
{
	FRetryOutcome Outcome;
	if (Parked.Contains(Package))
	{
		// A write requeue can still arrive for a parked package; it is not another attempt.
		Outcome.Attempt = GetRetryCount(Package);
		Outcome.bParked = true;
		Outcome.bAlreadyParked = true;
		return Outcome;
	}
	Outcome.Attempt = ++RetryCounts.FindOrAdd(Package);
	if (Outcome.Attempt >= MaxAttempts)
	{
		Outcome.bParked = true;
		Parked.Add(Package);
		PendingChanged.Remove(Package);
		ResetPendingTimeIfEmpty();
		return Outcome;
	}
	// The next batch waits a quiet gap from now, so a file still being
	// written gets time to settle instead of spinning through its attempts.
	LastRequeueTime = Now;
	AddPending(PendingChanged, Package, Now);
	return Outcome;
}

void FExternalChangeQueue::ClearRetries(FName Package)
{
	RetryCounts.Remove(Package);
}

int32 FExternalChangeQueue::GetRetryCount(FName Package) const
{
	const int32* Count = RetryCounts.Find(Package);
	return Count != nullptr ? *Count : 0;
}

void FExternalChangeQueue::ClearParked()
{
	Parked.Reset();
	RetryCounts.Reset();
}

void FExternalChangeQueue::Forget(FName Package)
{
	Parked.Remove(Package);
	RetryCounts.Remove(Package);
}

bool FExternalChangeQueue::IsBatchDue(double Now) const
{
	if (!HasPending())
	{
		return false;
	}
	if (FirstPendingTime.IsSet() && Now - *FirstPendingTime >= BatchCapSeconds)
	{
		return true;
	}
	const double LastActivity = FMath::Max(LastEventTime.Get(-UE_DOUBLE_BIG_NUMBER), LastRequeueTime.Get(-UE_DOUBLE_BIG_NUMBER));
	return Now - LastActivity >= QuietGapSeconds;
}

FExternalChangeBatch FExternalChangeQueue::TakeBatch()
{
	FExternalChangeBatch Batch;
	Batch.Changed = PendingChanged.Array();
	Batch.Removed = PendingRemoved.Array();
	PendingChanged.Reset();
	PendingRemoved.Reset();
	FirstPendingTime.Reset();
	return Batch;
}

int32 FExternalChangeQueue::ClearChangedKeepRemovals()
{
	const int32 Count = PendingChanged.Num();
	PendingChanged.Reset();
	ResetPendingTimeIfEmpty();
	return Count;
}

void FExternalChangeQueue::BeginRunLoadWait()
{
	LoadWaitStart.Reset();
	bLoadWaitBypassed = false;
}

bool FExternalChangeQueue::CanLoad(double Now)
{
	if (bLoadWaitBypassed)
	{
		return true;
	}
	if (SecondsSinceEvent(Now) >= QuietGapSeconds)
	{
		LoadWaitStart.Reset();
		return true;
	}
	if (!LoadWaitStart.IsSet())
	{
		LoadWaitStart = Now;
	}
	if (Now - *LoadWaitStart >= LoadQuietCapSeconds)
	{
		bLoadWaitBypassed = true;
		return true;
	}
	return false;
}

double FExternalChangeQueue::SecondsSinceEvent(double Now) const
{
	return LastEventTime.IsSet() ? Now - *LastEventTime : UE_DOUBLE_BIG_NUMBER;
}

bool FExternalChangeQueue::ShouldDeleteAudit(bool bSourceExists, TOptional<EDiskPackageVerdict> Verdict)
{
	return !bSourceExists || (Verdict.IsSet() && *Verdict == EDiskPackageVerdict::Delete);
}

ESweepAction FExternalChangeQueue::DecideSweep(bool bAuditable, bool bHeld, bool bRegistryHasAssets, TFunctionRef<bool()> SourceExists)
{
	if (bHeld)
	{
		return ESweepAction::Keep;
	}
	if (!bAuditable)
	{
		return ESweepAction::Delete;
	}
	if (ShouldDeleteAudit(SourceExists()))
	{
		return ESweepAction::Delete;
	}
	return bRegistryHasAssets ? ESweepAction::Keep : ESweepAction::Requeue;
}

bool FExternalChangeQueue::IsHeldFromSweep(FName Package) const
{
	return IsChangePending(Package) || IsRemovalPending(Package) || IsParked(Package);
}

bool FExternalChangeQueue::CanSweepNow(double Now, bool bRegistryGathering) const
{
	return !bRegistryGathering && !HasPending() && SecondsSinceEvent(Now) >= QuietGapSeconds;
}

bool FExternalChangeQueue::CanRunOwedSweep(double Now, double OwedSince, bool bRegistryGathering) const
{
	return CanSweepNow(Now, bRegistryGathering) || Now - OwedSince >= SweepOwedCapSeconds;
}

void FExternalChangeQueue::AddPending(TSet<FName>& Set, FName Package, double Now)
{
	if (Package.IsNone())
	{
		return;
	}
	Set.Add(Package);
	if (!FirstPendingTime.IsSet())
	{
		FirstPendingTime = Now;
	}
}

void FExternalChangeQueue::Unpark(FName Package)
{
	Parked.Remove(Package);
}

void FExternalChangeQueue::ResetPendingTimeIfEmpty()
{
	if (!HasPending())
	{
		FirstPendingTime.Reset();
	}
}
