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

	FReloadCandidateFacts Facts(bool bResident, bool bDirty, TOptional<bool> bLoadSafe, bool bReloadable = true)
	{
		FReloadCandidateFacts Result;
		Result.bResident = bResident;
		Result.bDirty = bDirty;
		Result.bReloadable = bReloadable;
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
		Lines.RemoveAll([](const FString& Line) { return Line.IsEmpty() || Line.StartsWith(TEXT("#")) || Line.StartsWith(TEXT("@")); });
		Lines.Sort();
		return Lines;
	}

	bool PendingSaysInProgress(const FString& Dir)
	{
		FString Text;
		FFileHelper::LoadFileToString(Text, *FForcedReaudit::GetPendingPath(Dir));
		return Text.Contains(TEXT("@in-progress "));
	}

	const auto NeverGone = [](FName) { return false; };
	const auto AlwaysGone = [](FName) { return true; };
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
	const FName EntryN(TEXT("/Game/T/EntryN"));
	const FName EngineO(TEXT("/Engine/T/EngineO"));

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
	// Not reloadable in place (engine content, a map, a rooted object).
	Deferrals.Add(EntryN, MakeDeferral(EReauditDeferReason::Unverifiable, EngineO));

	TMap<FName, FReloadCandidateFacts> AllFacts;
	AllFacts.Add(EntryA, Facts(true, false, true));
	AllFacts.Add(DepD, Facts(true, false, true));
	AllFacts.Add(DepF, Facts(true, true, true));
	AllFacts.Add(DepI, Facts(true, false, false));
	AllFacts.Add(DepK, Facts(false, false, true));
	AllFacts.Add(DepM, Facts(true, false, TOptional<bool>()));
	AllFacts.Add(EngineO, Facts(true, false, true, /*bReloadable*/ false));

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
		if (TestEqual(TEXT("Two offered, so the order can be checked"), Offer.Packages.Num(), 2))
		{
			TestTrue(TEXT("Offered packages are sorted"), Offer.Packages[0] == DepD && Offer.Packages[1] == EntryA);
		}
		TestTrue(TEXT("A package that cannot be reloaded in place is listed apart"), Offer.NotReloadablePackages == TArray<FName>{ EngineO });
		TestFalse(TEXT("A package that cannot be reloaded in place is never offered"), Offer.Packages.Contains(EngineO));
		TestEqual(TEXT("Not offered: the unsafe one and the one that cannot be reloaded"), Offer.NumNotOffered(), 2);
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

	// The queue: a reload queues even when not watching, as a retry does, and un-parks.
	{
		TSet<FName> Packages;
		Packages.Add(EntryB);
		Packages.Add(EntryC);

		FExternalChangeQueue Queue;
		Queue.SetWatching(false);
		for (int32 Attempt = 0; Attempt < FExternalChangeQueue::MaxAttempts; ++Attempt)
		{
			Queue.NoteRetry(EntryB, 1.0);
		}
		TestTrue(TEXT("Parked after the attempts"), Queue.IsParked(EntryB));
		TestEqual(TEXT("Not watching: a reload still queues"), Queue.OnPackagesReloaded(Packages, 2.0), 2);
		TestTrue(TEXT("Queued as changes"), Queue.IsChangePending(EntryB) && Queue.IsChangePending(EntryC));
		TestFalse(TEXT("A reload un-parks"), Queue.IsParked(EntryB));
		TestEqual(TEXT("A reload resets retries"), Queue.GetRetryCount(EntryB), 0);
	}

	// A resolved blocking package (saved, unloaded, clean again) requeues what it blocked, watching or not, parked or not.
	{
		FExternalChangeQueue Queue;
		Queue.SetWatching(false);
		for (int32 Attempt = 0; Attempt < FExternalChangeQueue::MaxAttempts; ++Attempt)
		{
			Queue.NoteRetry(EntryC, 1.0);
		}
		TSet<FName> Resolved;
		Resolved.Add(DepD);
		Resolved.Add(EntryA);
		TestEqual(TEXT("RequeueBlockedBy does nothing when not watching"), Queue.RequeueBlockedBy(Resolved, Deferrals, 2.0), 0);
		TestEqual(TEXT("RequeueResolved queues every deferral they blocked, a self-deferral included"),
			Queue.RequeueResolved(Resolved, Deferrals, 2.0), 3);
		TestTrue(TEXT("Queued"), Queue.IsChangePending(EntryA) && Queue.IsChangePending(EntryB) && Queue.IsChangePending(EntryC));
		TestFalse(TEXT("Un-parked"), Queue.IsParked(EntryC));
		TestFalse(TEXT("Others are left alone"), Queue.IsChangePending(EntryE) || Queue.IsChangePending(EntryN));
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
		TestEqual(TEXT("Six left"), State.GetDeferrals().Num(), 6);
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
	const TSet<FName> ABC{ A, B, C };

	// No marker: the full pass is owed and forces everything.
	const FString Dir = MakeScratchDir();
	{
		FForcedReaudit Forced;
		Forced.Load(Dir, 1);
		TestTrue(TEXT("A missing marker owes the full pass"), Forced.IsFullPassOwed());
		TestTrue(TEXT("The pass is incomplete"), Forced.IsPassIncomplete());
		TestTrue(TEXT("Any package is forced"), Forced.ShouldForce(D));
		TestFalse(TEXT("Nothing is saved before the pass starts"), Forced.SavePendingIfDue(0.0, /*bForce*/ true));

		Forced.BeginFullRun(ABC, NeverGone);
		TestEqual(TEXT("Every candidate is pending"), Forced.NumPending(), 3);
		TestFalse(TEXT("Once started, only pending packages are forced"), Forced.ShouldForce(D));
		TestTrue(TEXT("The start is saved at once"), Forced.SavePendingIfDue(0.0, /*bForce*/ true));
		TestTrue(TEXT("Saved as in progress"), PendingSaysInProgress(Dir));

		// A is audited; B was deferred; C is a load-guard skip, never audited.
		Forced.Resolve(A);
		TestFalse(TEXT("In progress, a change waits for the period"), Forced.SavePendingIfDue(1.0));
		TestTrue(TEXT("The pass completes uncancelled"), Forced.CompleteFullRun(/*bCancelled*/ false, 2.0));
		TestFalse(TEXT("No longer incomplete"), Forced.IsPassIncomplete());
		TestTrue(TEXT("The marker is written"), FileManager.FileExists(*FForcedReaudit::GetMarkerPath(Dir)));
		FString Marker;
		FFileHelper::LoadFileToString(Marker, *FForcedReaudit::GetMarkerPath(Dir));
		TestEqual(TEXT("The marker holds the revision"), Marker.TrimStartAndEnd(), FString(TEXT("1")));
		TestTrue(TEXT("What was not audited is pending on disk"), ReadPendingLines(Dir) == TArray<FString>{ B.ToString(), C.ToString() });
		TestTrue(TEXT("Still in progress on disk until the next save, so a crash before the marker resumes"), PendingSaysInProgress(Dir));
		TestTrue(TEXT("The next save drops the in-progress line"), Forced.SavePendingIfDue(2.5));
		TestFalse(TEXT("No longer in progress on disk"), PendingSaysInProgress(Dir));
		TestFalse(TEXT("A second completion writes nothing"), Forced.CompleteFullRun(false, 3.0));
	}

	// A later launch forces only the pending ones.
	{
		FForcedReaudit Forced;
		Forced.Load(Dir, 1);
		TestFalse(TEXT("A current marker owes nothing"), Forced.IsPassIncomplete());
		TestTrue(TEXT("Pending B is forced"), Forced.ShouldForce(B));
		TestTrue(TEXT("Pending C is forced"), Forced.ShouldForce(C));
		TestFalse(TEXT("Audited A is not"), Forced.ShouldForce(A));

		// C is still a load-guard skip, so still a candidate; B is audited this time.
		TSet<FName> Candidates = ABC;
		Candidates.Add(D);
		Forced.BeginFullRun(Candidates, NeverGone);
		TestFalse(TEXT("A run after the pass adds nothing"), Forced.IsPending(D));
		Forced.Resolve(B);
		TestTrue(TEXT("After the pass, a change is saved at once"), Forced.SavePendingIfDue(10.0));
		TestFalse(TEXT("Nothing changed, nothing saved"), Forced.SavePendingIfDue(11.0));
		TestTrue(TEXT("The load-guard skip stays pending"), ReadPendingLines(Dir) == TArray<FString>{ C.ToString() });
	}

	// A pending package the list leaves out stays unless it is gone (a transient gap such as an unknown class).
	{
		FForcedReaudit Forced;
		Forced.Load(Dir, 1);
		Forced.BeginFullRun(TSet<FName>{ A }, NeverGone);
		TestEqual(TEXT("Left out but not gone: kept"), Forced.NumPending(), 1);
		Forced.BeginFullRun(TSet<FName>{ A }, AlwaysGone);
		TestEqual(TEXT("Left out and gone: dropped"), Forced.NumPending(), 0);
		TestTrue(TEXT("Saved"), Forced.SavePendingIfDue(0.0));
		TestFalse(TEXT("An empty list deletes the file"), FileManager.FileExists(*FForcedReaudit::GetPendingPath(Dir)));
	}

	// A newer writer revision owes the pass again; a newer marker (a downgrade) does not.
	{
		FForcedReaudit Forced;
		Forced.Load(Dir, 2);
		TestTrue(TEXT("An older marker owes the pass"), Forced.IsFullPassOwed());
		FForcedReaudit Older;
		Older.Load(Dir, 0);
		TestFalse(TEXT("A newer marker owes nothing"), Older.IsPassIncomplete());
	}

	// Interrupted mid-pass (the editor closed): the next launch forces only the remainder.
	{
		const FString ResumeDir = MakeScratchDir();
		{
			FForcedReaudit Forced;
			Forced.Load(ResumeDir, 1);
			Forced.BeginFullRun(ABC, NeverGone);
			Forced.SavePendingIfDue(0.0, /*bForce*/ true);
			Forced.Resolve(A);
			TestTrue(TEXT("Progress is saved after the period"), Forced.SavePendingIfDue(FForcedReaudit::InProgressSaveSeconds + 1.0));
			Forced.Resolve(B);
			// Shutdown saves whatever changed.
			TestTrue(TEXT("Shutdown saves"), Forced.SavePendingIfDue(FForcedReaudit::InProgressSaveSeconds + 2.0, /*bForce*/ true));
			TestFalse(TEXT("No marker mid-pass"), FileManager.FileExists(*FForcedReaudit::GetMarkerPath(ResumeDir)));
		}
		{
			FForcedReaudit Forced;
			Forced.Load(ResumeDir, 1);
			TestTrue(TEXT("Resumed: still incomplete"), Forced.IsPassIncomplete());
			TestFalse(TEXT("Resumed: not everything is forced"), Forced.IsFullPassOwed());
			TestFalse(TEXT("Resumed: audited ones are not forced"), Forced.ShouldForce(A) || Forced.ShouldForce(B) || Forced.ShouldForce(D));
			TestTrue(TEXT("Resumed: the remainder is forced"), Forced.ShouldForce(C));
			Forced.BeginFullRun(ABC, NeverGone);
			TestEqual(TEXT("Resuming adds nothing"), Forced.NumPending(), 1);
			Forced.Resolve(C);
			TestTrue(TEXT("The resumed pass completes"), Forced.CompleteFullRun(false, 0.0));
			Forced.SavePendingIfDue(0.5, /*bForce*/ true);
			TestFalse(TEXT("Nothing left: no pending file"), FileManager.FileExists(*FForcedReaudit::GetPendingPath(ResumeDir)));
		}
		{
			FForcedReaudit Forced;
			Forced.Load(ResumeDir, 1);
			TestFalse(TEXT("Complete after the resume"), Forced.IsPassIncomplete());
		}
		FileManager.DeleteDirectory(*ResumeDir, false, true);
	}

	// Before the pass starts, nothing is saved: an older revision's list on disk is left as it is.
	{
		const FString OwedDir = MakeScratchDir();
		const FString OldList = FString::Printf(TEXT("@in-progress 0\n%s\n"), *B.ToString());
		FFileHelper::SaveStringToFile(OldList, *FForcedReaudit::GetPendingPath(OwedDir));
		FForcedReaudit Forced;
		Forced.Load(OwedDir, 1);
		Forced.Resolve(B);
		TestFalse(TEXT("Not started: a forced save writes nothing"), Forced.SavePendingIfDue(0.0, /*bForce*/ true));
		FString OnDisk;
		FFileHelper::LoadFileToString(OnDisk, *FForcedReaudit::GetPendingPath(OwedDir));
		TestEqual(TEXT("The old list is untouched"), OnDisk, OldList);
		FileManager.DeleteDirectory(*OwedDir, false, true);
	}

	// In progress, saves wait for the period however many resolve.
	{
		const FString TimeDir = MakeScratchDir();
		FForcedReaudit Forced;
		Forced.Load(TimeDir, 1);
		Forced.BeginFullRun(ABC, NeverGone);
		Forced.SavePendingIfDue(0.0, /*bForce*/ true);
		Forced.Resolve(A);
		Forced.Resolve(B);
		TestFalse(TEXT("Within the period: not saved"), Forced.SavePendingIfDue(FForcedReaudit::InProgressSaveSeconds - 1.0));
		TestEqual(TEXT("Still three on disk"), ReadPendingLines(TimeDir).Num(), 3);
		TestTrue(TEXT("After the period: saved"), Forced.SavePendingIfDue(FForcedReaudit::InProgressSaveSeconds));
		TestEqual(TEXT("One on disk"), ReadPendingLines(TimeDir).Num(), 1);
		FileManager.DeleteDirectory(*TimeDir, false, true);
	}

	// Cancelled mid-pass: Done saves the list, and the next launch resumes from it.
	{
		const FString CancelDir = MakeScratchDir();
		{
			FForcedReaudit Forced;
			Forced.Load(CancelDir, 1);
			Forced.BeginFullRun(ABC, NeverGone);
			Forced.SavePendingIfDue(0.0, /*bForce*/ true);
			Forced.Resolve(A);
			TestFalse(TEXT("A cancelled pass does not complete"), Forced.CompleteFullRun(/*bCancelled*/ true, 1.0));
			TestTrue(TEXT("Still incomplete"), Forced.IsPassIncomplete());
			TestTrue(TEXT("Done saves the progress"), Forced.SavePendingIfDue(1.0, /*bForce*/ true));
			TestFalse(TEXT("No marker after a cancel"), FileManager.FileExists(*FForcedReaudit::GetMarkerPath(CancelDir)));
		}
		FForcedReaudit Next;
		Next.Load(CancelDir, 1);
		TestTrue(TEXT("Resumed after a cancel"), Next.IsPassIncomplete() && !Next.IsFullPassOwed());
		TestTrue(TEXT("Only the remainder is forced"), !Next.ShouldForce(A) && Next.ShouldForce(B) && Next.ShouldForce(C));
		FileManager.DeleteDirectory(*CancelDir, false, true);
	}

	// The pending list is written but the marker is not: the pass stays incomplete and resumes.
	{
		const FString FailDir = MakeScratchDir();
		// A directory where the marker goes makes its replace fail.
		FileManager.MakeDirectory(*FForcedReaudit::GetMarkerPath(FailDir), true);
		AddExpectedMessagePlain(TEXT("Failed to replace"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);
		AddExpectedMessagePlain(TEXT("the forced re-audit finishes at a later launch"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		{
			FForcedReaudit Forced;
			Forced.Load(FailDir, 1);
			Forced.BeginFullRun(ABC, NeverGone);
			Forced.Resolve(A);
			TestFalse(TEXT("The marker write fails"), Forced.CompleteFullRun(/*bCancelled*/ false, 0.0));
			TestTrue(TEXT("Still incomplete"), Forced.IsPassIncomplete());
			TestTrue(TEXT("The list on disk is in progress"), PendingSaysInProgress(FailDir));
		}
		FForcedReaudit Next;
		Next.Load(FailDir, 1);
		TestTrue(TEXT("The next launch resumes"), Next.IsPassIncomplete() && !Next.IsFullPassOwed());
		TestTrue(TEXT("With the remainder"), !Next.ShouldForce(A) && Next.ShouldForce(B) && Next.ShouldForce(C));
		FileManager.DeleteDirectory(*FailDir, false, true);
	}

	// A pending list from an older revision's pass is ignored when the pass is owed.
	{
		const FString OldDir = MakeScratchDir();
		FFileHelper::SaveStringToFile(TEXT("1\n"), *FForcedReaudit::GetMarkerPath(OldDir));
		FFileHelper::SaveStringToFile(FString::Printf(TEXT("# header\n@in-progress 1\n%s\n"), *B.ToString()), *FForcedReaudit::GetPendingPath(OldDir));
		FForcedReaudit Forced;
		Forced.Load(OldDir, 2);
		TestTrue(TEXT("An old in-progress list does not resume a newer pass"), Forced.IsFullPassOwed());
		TestEqual(TEXT("Nothing pending from the old list"), Forced.NumPending(), 0);
		TestTrue(TEXT("Everything is forced"), Forced.ShouldForce(D));

		// Nor does a completed pass's list without the in-progress line.
		FFileHelper::SaveStringToFile(FString::Printf(TEXT("%s\n"), *B.ToString()), *FForcedReaudit::GetPendingPath(OldDir));
		FForcedReaudit Again;
		Again.Load(OldDir, 2);
		TestTrue(TEXT("An old list owes the full pass"), Again.IsFullPassOwed());
		TestEqual(TEXT("Nothing pending from it"), Again.NumPending(), 0);
		FileManager.DeleteDirectory(*OldDir, false, true);
	}

	// Cancel before the start is saved: no marker, still owed.
	{
		const FString CancelDir = MakeScratchDir();
		FForcedReaudit Forced;
		Forced.Load(CancelDir, 1);
		TestFalse(TEXT("A cancelled pass does not complete"), Forced.CompleteFullRun(/*bCancelled*/ true, 0.0));
		TestTrue(TEXT("Still owed"), Forced.IsFullPassOwed());
		TestFalse(TEXT("No marker after a cancel"), FileManager.FileExists(*FForcedReaudit::GetMarkerPath(CancelDir)));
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
