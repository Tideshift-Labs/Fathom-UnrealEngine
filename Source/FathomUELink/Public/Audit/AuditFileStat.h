#pragma once

#include "CoreMinimal.h"
#include "Misc/DateTime.h"

/**
 * Size and last write time of a source file. On Windows the time is the raw
 * NTFS value (100 ns); IFileManager::GetStatData rounds it to whole seconds,
 * which would miss a same-size rewrite within the same second. Creation time
 * is deliberately left out: NTFS tunneling can restore it when a file is
 * replaced.
 *
 * Public only so FStaleCheckEntry can hold one by value; Read is internal.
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
