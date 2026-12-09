#pragma once

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"
#include "Audit/AuditFileStat.h"

#include <atomic>

/**
 * Shared by the subsystem and its in-flight write workers. Workers hold it by
 * shared reference, never the subsystem, so a worker that outlives Deinitialize
 * touches nothing that has been destroyed.
 */
struct FAuditWriteState
{
	/**
	 * Guards LatestGeneration and NextGeneration only, so the game thread never
	 * waits on file I/O when it issues a generation.
	 */
	FCriticalSection GenerationLock;

	/**
	 * Held by a worker across its final checks and the replace, so two workers
	 * never interleave check and replace for the same file. A generation issued
	 * in that window is fine: its own write lands afterwards and replaces ours.
	 */
	FCriticalSection WriteLock;

	/** Latest generation issued per package. Only that generation may write. Guarded by GenerationLock. */
	TMap<FName, uint32> LatestGeneration;

	/** Guarded by GenerationLock. */
	uint32 NextGeneration = 0;

	/**
	 * Packages whose write was rejected because the source changed (hash or
	 * stat) or failed to land, for the game thread to retry. A superseded
	 * write is never requeued: the newer one owns the package. Guarded by
	 * GenerationLock.
	 */
	TArray<FName> Requeue;

	/**
	 * Packages whose verified write landed, so the game thread can reset their
	 * retry counts: a re-audit only counts as successful once its write does,
	 * or a write that keeps failing would never park. Guarded by GenerationLock.
	 */
	TArray<FName> Landed;

	/** Set once Deinitialize gives up waiting on workers. Late workers then write nothing. */
	std::atomic<bool> bShuttingDown{false};

	/** Issue a new generation for Package, superseding every earlier one. */
	uint32 BeginGeneration(FName Package);

	/** True if Generation is still the latest one issued for Package. */
	bool IsLatestGeneration(FName Package, uint32 Generation);

	/** Ask the game thread to try Package again. Any thread. */
	void AddRequeue(FName Package);

	/** Take the requeued packages. Game thread. */
	TArray<FName> TakeRequeue();

	void AddLanded(FName Package);
	TArray<FName> TakeLanded();
};

/** What a verified write checks before it replaces the audit file. */
struct FAuditWriteContext
{
	explicit FAuditWriteContext(TSharedRef<FAuditWriteState> InState)
		: State(MoveTemp(InState))
	{
	}

	TSharedRef<FAuditWriteState> State;
	uint32 Generation = 0;
	FName Package;

	/** The package's file on disk. Needed only when Stat is set. */
	FString SourcePath;

	/** When set, the source must still have this stat at write time. */
	TOptional<FAuditFileStat> Stat;

	/** When non-empty, the content's Hash: line must equal this. */
	FString ExpectedHash;
};

namespace AuditWrite
{
	/**
	 * Write Content to a temp file, then check the generation, ExpectedHash and
	 * Stat and atomically replace OutputPath. Returns false, and leaves
	 * OutputPath untouched, if any check fails. A hash or stat mismatch, or a
	 * write that fails, requeues the package; a superseded one does not.
	 */
	bool WriteVerified(const FString& Content, const FString& OutputPath, const FAuditWriteContext& Context);

	/** Atomic but unverified replace, for callers with no context (commandlet, manifest, skip report). */
	bool WriteAtomic(const FString& Content, const FString& OutputPath);

	/** Delete leftover *.md.*.tmp, *.json.*.tmp and *.txt.*.tmp files under Dir older than MaxAge. */
	void SweepStaleTempFiles(const FString& Dir, FTimespan MaxAge);
}
