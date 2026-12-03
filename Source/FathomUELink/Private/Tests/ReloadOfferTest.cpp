#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AssetRegistry/AssetData.h"
#include "Audit/AuditLoadGuard.h"
#include "Audit/ExternalChangeQueue.h"
#include "Audit/ExternalChangeState.h"
#include "Audit/ForcedReaudit.h"
#include "Audit/ReloadOffer.h"
#include "Blueprint/BlueprintSupport.h"
#include "Engine/Blueprint.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"

// The reload notification's offer and the requeue after a reload, as pure
// functions over deferrals and synthetic package facts, and the forced
// re-audit's marker and pending list on a scratch directory. The subsystem
// does not initialize under -unattended, so no Slate is involved.

namespace
{
	FDeferral MakeDeferral(EReauditDeferReason Reason, FName Blocking)
	{
		FDeferral Deferral;
		Deferral.Reason = Reason;
		Deferral.BlockingPackage = Blocking;
		return Deferral;
	}

	FReloadCandidateFacts Facts(bool bResident, bool bDirty, TOptional<bool> bLoadSafe)
	{
		FReloadCandidateFacts Result;
		Result.bResident = bResident;
		Result.bDirty = bDirty;
		Result.bLoadSafeOnDisk = bLoadSafe;
		return Result;
	}

	FString MakeScratchDir()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::AutomationTransientDir() / TEXT("FathomForcedReaudit") / FGuid::NewGuid().ToString());
	}

	TArray<FString> ReadPendingLines(const FString& Dir)
	{
		TArray<FString> Lines;
		FFileHelper::LoadFileToStringArray(Lines, *FForcedReaudit::GetPendingPath(Dir));
		Lines.RemoveAll([](const FString& Line) { return Line.IsEmpty() || Line.StartsWith(TEXT("#")); });
		Lines.Sort();
		return Lines;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditReloadOfferTest, "Fathom.Audit.ReloadOffer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditReloadOfferTest::RunTest(const FString& Parameters)
{
	// Entries (deferred audits) and the packages blocking them.
	const FName EntryA(TEXT("/Game/T/EntryA"));
	const FName EntryB(TEXT("/Game/T/EntryB"));
	const FName EntryC(TEXT("/Game/T/EntryC"));
	const FName EntryE(TEXT("/Game/T/EntryE"));
	const FName EntryG(TEXT("/Game/T/EntryG"));
	const FName EntryH(TEXT("/Game/T/EntryH"));
	const FName EntryJ(TEXT("/Game/T/EntryJ"));
	const FName EntryL(TEXT("/Game/T/EntryL"));
	const FName DepD(TEXT("/Game/T/DepD"));
	const FName DepF(TEXT("/Game/T/DepF"));
	const FName DepI(TEXT("/Game/T/DepI"));
	const FName DepK(TEXT("/Game/T/DepK"));
	const FName DepM(TEXT("/Game/T/DepM"));

	TMap<FName, FDeferral> Deferrals;
	// A changed resident entry blocks itself.
	Deferrals.Add(EntryA, MakeDeferral(EReauditDeferReason::Changed, EntryA));
	// Two entries on one dependency: offered once.
	Deferrals.Add(EntryB, MakeDeferral(EReauditDeferReason::Unverifiable, DepD));
	Deferrals.Add(EntryC, MakeDeferral(EReauditDeferReason::Changed, DepD));
	// Dependency-dirty, and a changed one whose blocking package was dirtied since.
	Deferrals.Add(EntryE, MakeDeferral(EReauditDeferReason::DependencyDirty, DepF));
	Deferrals.Add(EntryG, MakeDeferral(EReauditDeferReason::Changed, DepF));
	// Unsafe to load from disk.
	Deferrals.Add(EntryH, MakeDeferral(EReauditDeferReason::Changed, DepI));
	// Its blocking package is no longer resident.
	Deferrals.Add(EntryJ, MakeDeferral(EReauditDeferReason::Unverifiable, DepK));
	// Not read from disk yet.
	Deferrals.Add(EntryL, MakeDeferral(EReauditDeferReason::Unverifiable, DepM));

	TMap<FName, FReloadCandidateFacts> AllFacts;
	AllFacts.Add(EntryA, Facts(true, false, true));
	AllFacts.Add(DepD, Facts(true, false, true));
	AllFacts.Add(DepF, Facts(true, true, true));
	AllFacts.Add(DepI, Facts(true, false, false));
	AllFacts.Add(DepK, Facts(false, false, true));
	AllFacts.Add(DepM, Facts(true, false, TOptional<bool>()));

	TMap<FName, int32> Calls;
	const auto GetFacts = [&AllFacts, &Calls](FName Package)
	{
		++Calls.FindOrAdd(Package);
		const FReloadCandidateFacts* Found = AllFacts.Find(Package);
		return Found != nullptr ? *Found : FReloadCandidateFacts();
	};

	{
		const FReloadOffer Offer = ReloadOffer::Compute(Deferrals, GetFacts);
		TestEqual(TEXT("Distinct clean, load-safe, resident blocking packages are offered"), Offer.Packages.Num(), 2);
		TestTrue(TEXT("The changed entry itself is offered"), Offer.Packages.Contains(EntryA));
		TestTrue(TEXT("A dependency blocking two entries is offered once"), Offer.Packages.Contains(DepD));
		TestTrue(TEXT("Offered packages are sorted"), Offer.Packages[0] == DepD);
		TestEqual(TEXT("Audits waiting on offered packages are counted"), Offer.NumWaitingOnOffered, 3);
		TestEqual(TEXT("Dependency-dirty and dirtied-since audits are counted separately"), Offer.NumWaitingOnDirty, 2);
		TestEqual(TEXT("The dirty package is counted once"), Offer.NumDirtyPackages, 1);
		TestFalse(TEXT("A dirty package is never offered"), Offer.Packages.Contains(DepF));
		TestTrue(TEXT("A package unsafe on disk is listed apart"), Offer.UnsafePackages == TArray<FName>{ DepI });
		TestFalse(TEXT("A package unsafe on disk is never offered"), Offer.Packages.Contains(DepI));
		TestTrue(TEXT("A package gone from memory is reported as resolved"), Offer.GoneBlocking == TArray<FName>{ DepK });
		TestTrue(TEXT("An unread package asks for a disk read"), Offer.NeedsDiskRead == TArray<FName>{ DepM });
		TestFalse(TEXT("An unread package is not offered yet"), Offer.Packages.Contains(DepM));
		TestEqual(TEXT("Facts are fetched once per blocking package"), Calls.FindRef(DepD), 1);
		TestEqual(TEXT("Facts for a shared dirty package are fetched once"), Calls.FindRef(DepF), 1);

		// Once read and safe, it joins the offer; the offers then differ.
		AllFacts.Add(DepM, Facts(true, false, true));
		const FReloadOffer After = ReloadOffer::Compute(Deferrals, GetFacts);
		TestTrue(TEXT("A package read as safe is offered"), After.Packages.Contains(DepM));
		TestTrue(TEXT("A changed offer compares unequal"), After != Offer);
		TestTrue(TEXT("The same offer compares equal"), After == ReloadOffer::Compute(Deferrals, GetFacts));
	}

	// A dependency-dirty deferral whose package is clean again (an undo) is still not offered.
	{
		TMap<FName, FDeferral> One;
		One.Add(EntryE, MakeDeferral(EReauditDeferReason::DependencyDirty, DepD));
		const FReloadOffer Offer = ReloadOffer::Compute(One, GetFacts);
		TestFalse(TEXT("Dependency-dirty never offers"), Offer.HasOffer());
		TestEqual(TEXT("It is counted with the dirty ones"), Offer.NumWaitingOnDirty, 1);
		TestEqual(TEXT("No dirty package now"), Offer.NumDirtyPackages, 0);
	}

	// No deferrals, no offer.
	TestFalse(TEXT("Nothing deferred offers nothing"), ReloadOffer::Compute(TMap<FName, FDeferral>(), GetFacts).HasOffer());

	// The disk filter itself: a Blueprint whose generated class reads None is not load-safe.
	{
		FAssetDataTagMap BrokenTags;
		BrokenTags.Add(FBlueprintTags::GeneratedClassPath, TEXT("None"));
		const FAssetData Broken(DepI, FName(TEXT("/Game/T")), FName(TEXT("DepI")),
			FTopLevelAssetPath(TEXT("/Script/Engine"), TEXT("Blueprint")), BrokenTags);
		TestFalse(TEXT("A Blueprint with no generated class fails IsLoadSafeBlueprintAsset"), FAuditLoadGuard::IsLoadSafeBlueprintAsset(Broken));
		const FAssetData Plain(DepD, FName(TEXT("/Game/T")), FName(TEXT("DepD")),
			FTopLevelAssetPath(TEXT("/Script/Engine"), TEXT("DataTable")), FAssetDataTagMap());
		TestTrue(TEXT("An asset without the tag passes"), FAuditLoadGuard::IsLoadSafeBlueprintAsset(Plain));
	}

	// After a reload: the reloaded packages, their hard referencers and what they blocked.
	{
		const FName Referencer(TEXT("/Game/T/Referencer"));
		const FName EngineReferencer(TEXT("/Engine/T/Referencer"));
		TSet<FName> Reloaded;
		Reloaded.Add(DepD);
		Reloaded.Add(EntryA);
		const TSet<FName> Recheck = ReloadOffer::PackagesToRecheck(Reloaded, Deferrals,
			[&](FName Package, TArray<FName>& Out)
			{
				if (Package == DepD)
				{
					Out.Add(Referencer);
					Out.Add(EngineReferencer);
					Out.Add(EntryB);
				}
			},
			[](FName Package) { return Package.ToString().StartsWith(TEXT("/Game/")); });
		TestTrue(TEXT("A reloaded package is re-checked"), Recheck.Contains(DepD));
		TestTrue(TEXT("A reloaded entry is re-checked"), Recheck.Contains(EntryA));
		TestTrue(TEXT("A hard referencer is re-checked"), Recheck.Contains(Referencer));
		TestTrue(TEXT("Deferred entries it blocked are re-checked"), Recheck.Contains(EntryB) && Recheck.Contains(EntryC));
		TestFalse(TEXT("Packages that are not audited are left out"), Recheck.Contains(EngineReferencer));
		TestFalse(TEXT("Deferrals blocked by something else are left alone"), Recheck.Contains(EntryE) || Recheck.Contains(EntryH));
		TestEqual(TEXT("Each once"), Recheck.Num(), 5);
	}

	// The queue: Fathom's own reload queues even when not watching; others' do not.
	{
		TSet<FName> Packages;
		Packages.Add(EntryB);
		Packages.Add(EntryC);

		FExternalChangeQueue Queue;
		Queue.SetWatching(false);
		TestEqual(TEXT("Not watching: another tool's reload queues nothing"), Queue.OnPackagesReloaded(Packages, 1.0, false), 0);
		TestFalse(TEXT("Nothing pending"), Queue.HasPending());
		TestEqual(TEXT("Not watching: Fathom's Reload still queues"), Queue.OnPackagesReloaded(Packages, 1.0, true), 2);
		TestTrue(TEXT("Queued as changes"), Queue.IsChangePending(EntryB) && Queue.IsChangePending(EntryC));

		FExternalChangeQueue Watching;
		for (int32 Attempt = 0; Attempt < FExternalChangeQueue::MaxAttempts; ++Attempt)
		{
			Watching.NoteRetry(EntryB, 1.0);
		}
		TestTrue(TEXT("Parked after the attempts"), Watching.IsParked(EntryB));
		TestEqual(TEXT("Watching: any reload queues"), Watching.OnPackagesReloaded(Packages, 2.0, false), 2);
		TestFalse(TEXT("A reload un-parks"), Watching.IsParked(EntryB));
		TestEqual(TEXT("A reload resets retries"), Watching.GetRetryCount(EntryB), 0);
	}

	// Clearing the deferrals a saved, reloaded or unloaded package blocked.
	{
		FExternalChangeState State(TArray<const UClass*>{ UBlueprint::StaticClass() }, /*bIncludeExtensionClasses*/ false);
		for (const TPair<FName, FDeferral>& Pair : Deferrals)
		{
			State.RecordDeferral(Pair.Key, Pair.Value);
		}
		TSet<FName> Blocking;
		Blocking.Add(DepD);
		Blocking.Add(EntryA);
		TArray<FName> Cleared = State.ClearDeferralsBlockedBy(Blocking);
		Cleared.Sort(FNameLexicalLess());
		TestTrue(TEXT("Every deferral the packages blocked is cleared, a self-deferral included"),
			Cleared == TArray<FName>{ EntryA, EntryB, EntryC });
		TestNull(TEXT("Cleared"), State.FindDeferral(EntryB));
		TestNotNull(TEXT("Others stay"), State.FindDeferral(EntryE));
		TestEqual(TEXT("Five left"), State.GetDeferrals().Num(), 5);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditForcedReauditTest, "Fathom.Audit.ForcedReaudit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditForcedReauditTest::RunTest(const FString& Parameters)
{
	const FName A(TEXT("/Game/T/ForcedA"));
	const FName B(TEXT("/Game/T/ForcedB"));
	const FName C(TEXT("/Game/T/ForcedC"));
	const FName D(TEXT("/Game/T/ForcedD"));
	IFileManager& FileManager = IFileManager::Get();

	// No marker: the full pass is owed and forces everything.
	const FString Dir = MakeScratchDir();
	{
		FForcedReaudit Forced;
		Forced.Load(Dir, 1);
		TestTrue(TEXT("A missing marker owes the full pass"), Forced.IsFullPassOwed());
		TestTrue(TEXT("Any package is forced"), Forced.ShouldForce(D));

		TSet<FName> Candidates;
		Candidates.Add(A);
		Candidates.Add(B);
		Candidates.Add(C);
		Forced.BeginFullRun(Candidates);
		TestEqual(TEXT("Every candidate is pending"), Forced.NumPending(), 3);
		TestFalse(TEXT("Nothing is saved while the pass is owed"), Forced.SavePendingIfChanged());
		TestFalse(TEXT("No pending file yet"), FileManager.FileExists(*FForcedReaudit::GetPendingPath(Dir)));

		// A is audited; B was deferred; C is a load-guard skip, never audited.
		Forced.Resolve(A);
		TestTrue(TEXT("The pass completes uncancelled"), Forced.CompleteFullRun(/*bCancelled*/ false));
		TestFalse(TEXT("No longer owed"), Forced.IsFullPassOwed());
		TestTrue(TEXT("The marker is written"), FileManager.FileExists(*FForcedReaudit::GetMarkerPath(Dir)));
		FString Marker;
		FFileHelper::LoadFileToString(Marker, *FForcedReaudit::GetMarkerPath(Dir));
		TestEqual(TEXT("The marker holds the revision"), Marker.TrimStartAndEnd(), FString(TEXT("1")));
		TestTrue(TEXT("What was not audited is pending on disk"), ReadPendingLines(Dir) == TArray<FString>{ B.ToString(), C.ToString() });
		TestFalse(TEXT("A second completion writes nothing"), Forced.CompleteFullRun(false));
	}

	// A later launch forces only the pending ones.
	{
		FForcedReaudit Forced;
		Forced.Load(Dir, 1);
		TestFalse(TEXT("A current marker owes nothing"), Forced.IsFullPassOwed());
		TestTrue(TEXT("Pending B is forced"), Forced.ShouldForce(B));
		TestTrue(TEXT("Pending C is forced"), Forced.ShouldForce(C));
		TestFalse(TEXT("Audited A is not"), Forced.ShouldForce(A));

		// C is still a load-guard skip, so still a candidate; B is audited this time.
		TSet<FName> Candidates;
		Candidates.Add(A);
		Candidates.Add(B);
		Candidates.Add(C);
		Candidates.Add(D);
		Forced.BeginFullRun(Candidates);
		TestFalse(TEXT("A run that is not owed adds nothing"), Forced.IsPending(D));
		Forced.Resolve(B);
		TestTrue(TEXT("The change is saved"), Forced.SavePendingIfChanged());
		TestFalse(TEXT("Nothing changed, nothing saved"), Forced.SavePendingIfChanged());
		TestTrue(TEXT("The load-guard skip stays pending"), ReadPendingLines(Dir) == TArray<FString>{ C.ToString() });
	}

	// A package no full run covers any more (deleted, no longer audited) is dropped; empty deletes the file.
	{
		FForcedReaudit Forced;
		Forced.Load(Dir, 1);
		Forced.BeginFullRun(TSet<FName>{ A });
		TestEqual(TEXT("Uncovered packages are dropped"), Forced.NumPending(), 0);
		TestTrue(TEXT("Saved"), Forced.SavePendingIfChanged());
		TestFalse(TEXT("An empty list deletes the file"), FileManager.FileExists(*FForcedReaudit::GetPendingPath(Dir)));
	}

	// A newer writer revision owes the pass again; a newer marker (a downgrade) does not.
	{
		FForcedReaudit Forced;
		Forced.Load(Dir, 2);
		TestTrue(TEXT("An older marker owes the pass"), Forced.IsFullPassOwed());
		FForcedReaudit Older;
		Older.Load(Dir, 0);
		TestFalse(TEXT("A newer marker owes nothing"), Older.IsFullPassOwed());
	}

	// Cancel: no marker, no pending file, still owed.
	{
		const FString CancelDir = MakeScratchDir();
		FForcedReaudit Forced;
		Forced.Load(CancelDir, 1);
		Forced.BeginFullRun(TSet<FName>{ A, B });
		TestFalse(TEXT("A cancelled pass does not complete"), Forced.CompleteFullRun(/*bCancelled*/ true));
		TestTrue(TEXT("Still owed"), Forced.IsFullPassOwed());
		TestFalse(TEXT("No marker after a cancel"), FileManager.FileExists(*FForcedReaudit::GetMarkerPath(CancelDir)));
		TestFalse(TEXT("No pending file after a cancel"), FileManager.FileExists(*FForcedReaudit::GetPendingPath(CancelDir)));
		FForcedReaudit Next;
		Next.Load(CancelDir, 1);
		TestTrue(TEXT("The next launch owes the pass again"), Next.IsFullPassOwed());
		FileManager.DeleteDirectory(*CancelDir, false, true);
	}

	// A marker that is not a number owes the pass.
	{
		const FString BadDir = MakeScratchDir();
		FFileHelper::SaveStringToFile(TEXT("garbage"), *FForcedReaudit::GetMarkerPath(BadDir));
		FForcedReaudit Forced;
		Forced.Load(BadDir, 1);
		TestTrue(TEXT("An unreadable marker owes the pass"), Forced.IsFullPassOwed());
		FileManager.DeleteDirectory(*BadDir, false, true);
	}

	FileManager.DeleteDirectory(*Dir, false, true);
	return true;
}

#endif
