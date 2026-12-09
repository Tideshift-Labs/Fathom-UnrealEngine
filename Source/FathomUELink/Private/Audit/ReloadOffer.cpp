#include "Audit/ReloadOffer.h"

FReloadOffer ReloadOffer::Compute(const TMap<FName, FDeferral>& Deferrals, TFunctionRef<FReloadCandidateFacts(FName)> GetFacts)
{
	FReloadOffer Offer;
	TMap<FName, FReloadCandidateFacts> Facts;
	TSet<FName> Offered;
	TSet<FName> Dirty;
	TSet<FName> Unsafe;
	TSet<FName> NotReloadable;
	TSet<FName> Unread;
	TSet<FName> Gone;

	for (const TPair<FName, FDeferral>& Pair : Deferrals)
	{
		// A deferral on itself names the entry as its blocking package.
		const FName Blocking = Pair.Value.BlockingPackage.IsNone() ? Pair.Key : Pair.Value.BlockingPackage;
		const FReloadCandidateFacts* Found = Facts.Find(Blocking);
		if (Found == nullptr)
		{
			Found = &Facts.Add(Blocking, GetFacts(Blocking));
		}

		if (!Found->bResident)
		{
			Gone.Add(Blocking);
			continue;
		}
		if (Found->bDirty || Pair.Value.Reason == EReauditDeferReason::DependencyDirty)
		{
			// A dependency-dirty deferral whose package is clean again (an
			// undo) still waits on what the user does next; it is not offered.
			++Offer.NumWaitingOnDirty;
			if (Found->bDirty)
			{
				Dirty.Add(Blocking);
			}
			continue;
		}
		if (!Found->bReloadable)
		{
			NotReloadable.Add(Blocking);
			continue;
		}
		if (!Found->bLoadSafeOnDisk.IsSet())
		{
			Unread.Add(Blocking);
			continue;
		}
		if (!*Found->bLoadSafeOnDisk)
		{
			Unsafe.Add(Blocking);
			continue;
		}
		Offered.Add(Blocking);
		++Offer.NumWaitingOnOffered;
	}

	const auto Sorted = [](const TSet<FName>& Set)
	{
		TArray<FName> Array = Set.Array();
		Array.Sort(FNameLexicalLess());
		return Array;
	};
	Offer.Packages = Sorted(Offered);
	Offer.NumDirtyPackages = Dirty.Num();
	Offer.UnsafePackages = Sorted(Unsafe);
	Offer.NotReloadablePackages = Sorted(NotReloadable);
	Offer.NeedsDiskRead = Sorted(Unread);
	Offer.GoneBlocking = Sorted(Gone);
	return Offer;
}

TSet<FName> ReloadOffer::PackagesToRecheck(const TSet<FName>& Reloaded, const TMap<FName, FDeferral>& Deferrals,
	TFunctionRef<void(FName, TArray<FName>&)> GetHardReferencers, TFunctionRef<bool(FName)> IsAuditable)
{
	TSet<FName> Candidates;
	TArray<FName> Referencers;
	for (const FName Package : Reloaded)
	{
		Candidates.Add(Package);
		Referencers.Reset();
		GetHardReferencers(Package, Referencers);
		Candidates.Append(Referencers);
	}
	for (const TPair<FName, FDeferral>& Pair : Deferrals)
	{
		const FName Blocking = Pair.Value.BlockingPackage.IsNone() ? Pair.Key : Pair.Value.BlockingPackage;
		if (Reloaded.Contains(Blocking))
		{
			Candidates.Add(Pair.Key);
		}
	}

	TSet<FName> Result;
	for (const FName Package : Candidates)
	{
		if (!Package.IsNone() && IsAuditable(Package))
		{
			Result.Add(Package);
		}
	}
	return Result;
}
