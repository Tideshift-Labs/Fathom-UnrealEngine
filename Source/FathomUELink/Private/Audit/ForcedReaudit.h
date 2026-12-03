#pragma once

#include "CoreMinimal.h"

/**
 * The forced re-audit (bug 8): audits written by an older writer can be
 * wrong although their hash matches the file, so a matching hash proves
 * nothing about them. After an update that bumps WriterRevision, every
 * startup entry is forced once: read in full (summary and registry data)
 * and taken through the gate, as if changed. Whatever that pass leaves
 * unaudited stays pending, and later runs force only those.
 *
 * Two files under Saved/Fathom, both replaced atomically:
 * - writer-revision.txt, the revision whose forced pass completed. Written
 *   when that pass reaches Done uncancelled, after the pending list, so a
 *   crash between the two resumes the pass rather than losing it. With a
 *   current marker the in-progress line is ignored.
 * - forced-reaudit-pending.txt, one package per line: entries not audited
 *   yet. While the pass is in progress the list carries an "@in-progress N"
 *   line and is saved as it shrinks (periodically, and at shutdown), so an
 *   editor closed mid-pass resumes with the remainder instead of starting
 *   over. After the pass, it holds what the pass left (deferred, skipped by
 *   the load guard, parked, failed, requeued); each leaves once an audit of
 *   it lands, and a load-guard skip stays until it is no longer skipped.
 *
 * Plain bookkeeping with the directory and the time passed in, so it is
 * testable. Game thread.
 */
class FForcedReaudit
{
public:
	/**
	 * Bump when audits written before may be wrong with a matching hash.
	 * 1: the verified writer and the re-audit gate, which fix audits that
	 * bugs 2-4 and 14 left with old content under a new hash. Installs from
	 * before have no marker, so they get the pass once.
	 */
	static constexpr int32 WriterRevision = 1;

	/** While the pass is in progress, the pending list is saved at most this often... */
	static constexpr double InProgressSaveSeconds = 60.0;

	/** ...or once this many packages resolved since the last save. */
	static constexpr int32 InProgressSaveEveryResolved = 100;

	/** After a failed write of the pending list, wait this long before the next try. */
	static constexpr double FailedWriteBackoffSeconds = 30.0;

	static FString GetMarkerPath(const FString& Dir);
	static FString GetPendingPath(const FString& Dir);

	/**
	 * Read the marker and the pending list from Dir. A missing, unreadable or
	 * older marker means the pass is not complete. If the pending list says
	 * this revision's pass is in progress, the pass resumes: only the listed
	 * packages are forced. Otherwise every entry is forced, and an older
	 * pending list is ignored. A newer marker (a downgrade) owes nothing.
	 */
	void Load(const FString& InDir, int32 InRevision = WriterRevision);

	/** Every entry is forced: the pass has not started yet for this revision. */
	bool IsFullPassOwed() const { return bForceAll; }

	/** The marker is not written yet: the pass is owed or in progress. */
	bool IsPassIncomplete() const { return bMarkerOwed; }

	/** Force this package's re-audit: every entry is forced, or it is pending. */
	bool ShouldForce(FName Package) const { return bForceAll || Pending.Contains(Package); }

	bool IsPending(FName Package) const { return Pending.Contains(Package); }
	int32 NumPending() const { return Pending.Num(); }

	/**
	 * A full run built its list. Candidates are every package it covers,
	 * entries and load-guard skips alike. While every entry is forced they
	 * all become pending, the pass is in progress from here, and only the
	 * pending packages are forced after this. Otherwise a
	 * pending package the run does not cover is dropped only if IsGone says
	 * so (no source file, or no longer auditable), not for a transient gap
	 * in the list such as an unknown class or a disabled plugin.
	 */
	void BeginFullRun(const TSet<FName>& Candidates, TFunctionRef<bool(FName)> IsGone);

	/** The package is no longer owed an audit: one landed, there is nothing to audit, or its audit was deleted. */
	void Resolve(FName Package);

	/**
	 * A full run reached Done. If the pass is incomplete, was started, and the
	 * run was not cancelled: write the pending list (still in progress, so a
	 * crash before the marker resumes it), then the marker, and the pass is
	 * complete; the next save drops the in-progress line. Returns true if
	 * the marker was written.
	 */
	bool CompleteFullRun(bool bCancelled, double Now);

	/**
	 * Write the pending list if it changed. After the pass, whenever it
	 * changed; in progress, every InProgressSaveSeconds or
	 * InProgressSaveEveryResolved resolutions, or at once with bForce (the
	 * start of the pass, shutdown). Never before the pass has started this
	 * session. A failed write waits FailedWriteBackoffSeconds, unless bForce,
	 * and warns once until a write succeeds. Returns true if it wrote or
	 * deleted the file.
	 */
	bool SavePendingIfDue(double Now, bool bForce = false);

private:
	bool WritePending(bool bInProgress, double Now);

	FString Dir;
	int32 Revision = WriterRevision;

	bool bForceAll = false;
	bool bMarkerOwed = false;

	/** BeginFullRun made the pending list this session, or it was resumed from disk: it may be saved as in progress. */
	bool bPassStarted = false;

	bool bPendingChanged = false;
	int32 ResolvedSinceSave = 0;
	double LastSaveTime = 0.0;
	TOptional<double> LastFailedWriteTime;
	bool bWarnedWriteFailure = false;

	TSet<FName> Pending;
};
