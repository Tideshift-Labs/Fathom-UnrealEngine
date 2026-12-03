#include "Audit/ForcedReaudit.h"

#include "Audit/AuditWrite.h"
#include "FathomUELinkModule.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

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

	FString MarkerText;
	int32 Written = 0;
	const bool bMarkerRead = FFileHelper::LoadFileToString(MarkerText, *GetMarkerPath(Dir))
		&& LexTryParseString(Written, *MarkerText.TrimStartAndEnd());
	bFullPassOwed = !bMarkerRead || Written < Revision;
	if (bFullPassOwed)
	{
		return;
	}

	TArray<FString> Lines;
	if (FFileHelper::LoadFileToStringArray(Lines, *GetPendingPath(Dir)))
	{
		for (FString& Line : Lines)
		{
			Line.TrimStartAndEndInline();
			if (!Line.IsEmpty() && !Line.StartsWith(TEXT("#")))
			{
				Pending.Add(FName(*Line));
			}
		}
	}
}

void FForcedReaudit::BeginFullRun(const TSet<FName>& Candidates)
{
	if (bFullPassOwed)
	{
		Pending = Candidates;
		bPendingChanged = true;
		return;
	}
	const int32 Before = Pending.Num();
	Pending = Pending.Intersect(Candidates);
	bPendingChanged |= Pending.Num() != Before;
}

void FForcedReaudit::Resolve(FName Package)
{
	if (Pending.Remove(Package) > 0)
	{
		bPendingChanged = true;
	}
}

bool FForcedReaudit::CompleteFullRun(bool bCancelled)
{
	if (!bFullPassOwed || bCancelled)
	{
		return false;
	}
	// The pending list first: a crash before the marker forces everything
	// again, which is safe; the other order could lose the pending list.
	if (!WritePending())
	{
		return false;
	}
	if (!AuditWrite::WriteAtomic(FString::Printf(TEXT("%d\n"), Revision), GetMarkerPath(Dir)))
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Could not write %s; the forced re-audit runs again next launch."), *GetMarkerPath(Dir));
		return false;
	}
	bFullPassOwed = false;
	return true;
}

bool FForcedReaudit::SavePendingIfChanged()
{
	if (bFullPassOwed || !bPendingChanged)
	{
		return false;
	}
	return WritePending();
}

bool FForcedReaudit::WritePending()
{
	const FString Path = GetPendingPath(Dir);
	if (Pending.IsEmpty())
	{
		IFileManager& FileManager = IFileManager::Get();
		if (FileManager.FileExists(*Path) && !FileManager.Delete(*Path, false, true, true))
		{
			return false;
		}
		bPendingChanged = false;
		return true;
	}

	TArray<FName> Sorted = Pending.Array();
	Sorted.Sort(FNameLexicalLess());
	TStringBuilder<4096> Content;
	Content << TEXT("# Fathom: assets the forced re-audit has not audited yet. Each is re-audited in full by a later run.\n");
	for (const FName Package : Sorted)
	{
		Content << Package << TEXT("\n");
	}
	if (!AuditWrite::WriteAtomic(Content.ToString(), Path))
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Could not write %s"), *Path);
		return false;
	}
	bPendingChanged = false;
	return true;
}
