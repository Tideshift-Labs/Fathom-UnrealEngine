#pragma once

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"
#include "Misc/DateTime.h"

#include <atomic>

/**
 * Size and last write time of a source file. On Windows the time is the raw
 * NTFS value (100 ns); IFileManager::GetStatData rounds it to whole seconds,
 * which would miss a same-size rewrite within the same second. Creation time
 * is deliberately left out: NTFS tunneling can restore it when a file is
 * replaced.
 */
struct FAuditFileStat
{
	int64 Size = -1;
	FDateTime ModificationTime;

	bool operator==(const FAuditFileStat& Other) const
	{
		return Size == Other.Size && ModificationTime == Other.ModificationTime;
	}
	bool operator!=(const FAuditFileStat& Other) const { return !(*this == Other); }

	/** Unset when the file is missing or cannot be statted. */
	static TOptional<FAuditFileStat> Read(const FString& Path);
};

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

	/** Set once Deinitialize gives up waiting on workers. Late workers then write nothing. */
	std::atomic<bool> bShuttingDown{false};

	/** Issue a new generation for Package, superseding every earlier one. */
	uint32 BeginGeneration(FName Package);

	/** True if Generation is still the latest one issued for Package. */
	bool IsLatestGeneration(FName Package, uint32 Generation);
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
	 * OutputPath untouched, if any check fails.
	 */
	bool WriteVerified(const FString& Content, const FString& OutputPath, const FAuditWriteContext& Context);

	/** Atomic but unverified replace, for callers with no context (commandlet, manifest, skip report). */
	bool WriteAtomic(const FString& Content, const FString& OutputPath);

	/** Delete leftover *.md.*.tmp and *.json.*.tmp files under Dir older than MaxAge. */
	void SweepStaleTempFiles(const FString& Dir, FTimespan MaxAge);
}
