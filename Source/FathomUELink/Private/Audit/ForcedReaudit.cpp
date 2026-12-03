#include "Audit/ForcedReaudit.h"

#include "Audit/AuditWrite.h"
#include "FathomUELinkModule.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

namespace
{
	const TCHAR* InProgressPrefix = TEXT("@in-progress ");
}

FString FForcedReaudit::GetMarkerPath(const FString& InDir)
{
	return InDir / TEXT("writer-revision.txt");
}

FString FForcedReaudit::GetPendingPath(const FString& InDir)
{
	return InDir / TEXT("forced-reaudit-pending.txt");
}

void FForcedReaudit::Load(const FString& InDir, int32 InRevision)
{
	Dir = InDir;
	Revision = InRevision;
	Pending.Reset();
	bPendingChanged = false;
	ResolvedSinceSave = 0;
	LastFailedWriteTime.Reset();
	bWarnedWriteFailure = false;

	FString MarkerText;
	int32 Written = 0;
	const bool bMarkerRead = FFileHelper::LoadFileToString(MarkerText, *GetMarkerPath(Dir))
		&& LexTryParseString(Written, *MarkerText.TrimStartAndEnd());
	bMarkerOwed = !bMarkerRead || Written < Revision;

	TSet<FName> Listed;
	TOptional<int32> InProgress;
	TArray<FString> Lines;
	if (FFileHelper::LoadFileToStringArray(Lines, *GetPendingPath(Dir)))
	{
		for (FString& Line : Lines)
		{
			Line.TrimStartAndEndInline();
			if (Line.StartsWith(InProgressPrefix))
			{
				int32 Value = 0;
				if (LexTryParseString(Value, *Line.Mid(FCString::Strlen(InProgressPrefix))))
				{
					InProgress = Value;
				}
			}
			else if (!Line.IsEmpty() && !Line.StartsWith(TEXT("#")))
			{
				Listed.Add(FName(*Line));
			}
		}
	}

	if (!bMarkerOwed)
	{
		// The pass is complete: the list is what it left.
		bForceAll = false;
		bPassStarted = true;
		Pending = MoveTemp(Listed);
	}
	else if (InProgress.IsSet() && *InProgress == Revision)
	{
		// This revision's pass was interrupted: resume with what it had left.
		bForceAll = false;
		bPassStarted = true;
		Pending = MoveTemp(Listed);
	}
	else
	{
		// Not started, or a list from an older pass: force everything.
		bForceAll = true;
		bPassStarted = false;
	}
	LastSaveTime = 0.0;
}

void FForcedReaudit::BeginFullRun(const TSet<FName>& Candidates, TFunctionRef<bool(FName)> IsGone)
{
	if (bForceAll)
	{
		// From here the pending list is the pass: only what is left is forced.
		Pending = Candidates;
		bForceAll = false;
		bPassStarted = true;
		bPendingChanged = true;
		return;
	}
	for (auto It = Pending.CreateIterator(); It; ++It)
	{
		if (!Candidates.Contains(*It) && IsGone(*It))
		{
			It.RemoveCurrent();
			bPendingChanged = true;
		}
	}
}

void FForcedReaudit::Resolve(FName Package)
{
	if (Pending.Remove(Package) > 0)
	{
		bPendingChanged = true;
		++ResolvedSinceSave;
	}
}

bool FForcedReaudit::CompleteFullRun(bool bCancelled, double Now)
{
	if (!bMarkerOwed || !bPassStarted || bCancelled)
	{
		return false;
	}
	// The pending list first, still in progress: a crash before the marker
	// resumes the pass from it; the other order could lose the list.
	bPendingChanged = true;
	if (!WritePending(/*bInProgress*/ true, Now))
	{
		return false;
	}
	if (!AuditWrite::WriteAtomic(FString::Printf(TEXT("%d\n"), Revision), GetMarkerPath(Dir)))
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Could not write %s; the forced re-audit finishes at a later launch."), *GetMarkerPath(Dir));
		return false;
	}
	bMarkerOwed = false;
	bForceAll = false;
	// A current marker makes the in-progress line moot; the next save drops it.
	bPendingChanged = true;
	return true;
}

bool FForcedReaudit::SavePendingIfDue(double Now, bool bForce)
{
	if (!bPendingChanged || !bPassStarted)
	{
		return false;
	}
	if (!bForce && LastFailedWriteTime.IsSet() && Now - *LastFailedWriteTime < FailedWriteBackoffSeconds)
	{
		return false;
	}
	if (!bForce && bMarkerOwed && Now - LastSaveTime < InProgressSaveSeconds && ResolvedSinceSave < InProgressSaveEveryResolved)
	{
		return false;
	}
	return WritePending(/*bInProgress*/ bMarkerOwed, Now);
}

bool FForcedReaudit::WritePending(bool bInProgress, double Now)
{
	const FString Path = GetPendingPath(Dir);
	bool bWritten = false;
	if (Pending.IsEmpty() && !bInProgress)
	{
		IFileManager& FileManager = IFileManager::Get();
		bWritten = !FileManager.FileExists(*Path) || FileManager.Delete(*Path, false, true, true);
	}
	else
	{
		TArray<FName> Sorted = Pending.Array();
		Sorted.Sort(FNameLexicalLess());
		TStringBuilder<4096> Content;
		Content << TEXT("# Fathom: assets the forced re-audit has not audited yet. Each is re-audited in full by a later run.\n");
		if (bInProgress)
		{
			// Even with nothing left: an empty in-progress list resumes and completes.
			Content.Appendf(TEXT("%s%d\n"), InProgressPrefix, Revision);
		}
		for (const FName Package : Sorted)
		{
			Content << Package << TEXT("\n");
		}
		bWritten = AuditWrite::WriteAtomic(Content.ToString(), Path);
	}

	if (!bWritten)
	{
		LastFailedWriteTime = Now;
		UE_CLOG(!bWarnedWriteFailure, LogFathomUELink, Warning, TEXT("Fathom: Could not write %s; retrying every %.0f s"),
			*Path, FailedWriteBackoffSeconds);
		bWarnedWriteFailure = true;
		return false;
	}
	LastFailedWriteTime.Reset();
	bWarnedWriteFailure = false;
	bPendingChanged = false;
	ResolvedSinceSave = 0;
	LastSaveTime = Now;
	return true;
}
