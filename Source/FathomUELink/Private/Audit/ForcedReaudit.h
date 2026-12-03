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
 *   crash between the two forces everything again rather than nothing.
 * - forced-reaudit-pending.txt, one package per line: entries the pass did
 *   not audit (deferred, skipped by the load guard, parked, failed, or
 *   requeued). Each leaves the list once an audit of it lands; a load-guard
 *   skip stays until it is no longer skipped.
 *
 * Plain bookkeeping with the directory passed in, so it is testable. Game thread.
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

	static FString GetMarkerPath(const FString& Dir);
	static FString GetPendingPath(const FString& Dir);

	/**
	 * Read the marker and the pending list from Dir. A missing, unreadable or
	 * older marker means the full pass is owed; the pending list then does
	 * not matter, since every entry is forced. A newer marker (a downgrade)
	 * owes nothing.
	 */
	void Load(const FString& InDir, int32 InRevision = WriterRevision);

	bool IsFullPassOwed() const { return bFullPassOwed; }

	/** Force this package's re-audit: the full pass is owed, or it is pending. */
	bool ShouldForce(FName Package) const { return bFullPassOwed || Pending.Contains(Package); }

	bool IsPending(FName Package) const { return Pending.Contains(Package); }
	int32 NumPending() const { return Pending.Num(); }

	/**
	 * A full run built its list. Candidates are every package it covers,
	 * entries and load-guard skips alike. While the full pass is owed they
	 * all become pending; otherwise pending packages the run no longer
	 * covers (deleted, or no longer audited) are dropped.
	 */
	void BeginFullRun(const TSet<FName>& Candidates);

	/** The package is no longer owed an audit: one landed, there is nothing to audit, or its audit was deleted. */
	void Resolve(FName Package);

	/**
	 * A full run reached Done. If the full pass was owed and the run was not
	 * cancelled, write the pending list, then the marker, and stop owing the
	 * pass. Returns true if the marker was written.
	 */
	bool CompleteFullRun(bool bCancelled);

	/**
	 * Write the pending list if it changed since the last write, deleting
	 * the file when nothing is pending. Not while the full pass is owed: the
	 * next launch forces every entry anyway. Returns true if it wrote or
	 * deleted the file.
	 */
	bool SavePendingIfChanged();

private:
	bool WritePending();

	FString Dir;
	int32 Revision = WriterRevision;
	bool bFullPassOwed = false;
	bool bPendingChanged = false;
	TSet<FName> Pending;
};
