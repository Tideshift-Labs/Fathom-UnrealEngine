#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AssetRegistry/IAssetRegistry.h"
#include "Audit/AuditFileUtils.h"
#include "Audit/AuditLoadGuard.h"
#include "Audit/AuditPackageRead.h"
#include "Audit/ExternalChangeQueue.h"
#include "Audit/StaleCheckClassifier.h"
#include "Audit/StaleCheckWorker.h"
#include "BlueprintAuditSubsystem.h"
#include "Curves/CurveFloat.h"
#include "Engine/Blueprint.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "UObject/ObjectRedirector.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

// The external change trigger: the queue's timing, retries, parking and
// removal rules with time passed in, then an incremental batch planned and
// hashed on real package files, as an incremental run does before its gate.
// The subsystem itself does not initialize under -unattended, so the units
// are driven directly.

namespace
{
	const FName PkgA(TEXT("/Game/FathomTest/QueueA"));
	const FName PkgB(TEXT("/Game/FathomTest/QueueB"));
	const FName PkgC(TEXT("/Game/FathomTest/QueueC"));

	/** Save a curve as Dir/Name.uasset, release it, and return its package name, or None. */
	FName SaveCurvePackage(const FString& Dir, const TCHAR* Name, float Value, UObject** OutCurve = nullptr)
	{
		const FString File = Dir / FString(Name) + FPackageName::GetAssetPackageExtension();
		FString PackageName;
		if (!FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
		{
			return NAME_None;
		}
		UPackage* Package = CreatePackage(*PackageName);
		UCurveFloat* Curve = NewObject<UCurveFloat>(Package, Name, RF_Public | RF_Standalone);
		Curve->FloatCurve.AddKey(0.0f, Value);

		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Standalone;
		Args.bSlowTask = false;
		Args.Error = GWarn;
		const bool bSaved = UPackage::SavePackage(Package, Curve, *File, Args);
		if (OutCurve != nullptr)
		{
			// The caller still needs it, for a redirector; released by the caller.
			*OutCurve = Curve;
		}
		else
		{
			Curve->ClearFlags(RF_Standalone | RF_Public);
			Curve->MarkAsGarbage();
			Package->MarkAsGarbage();
		}
		return bSaved ? FName(*PackageName) : NAME_None;
	}

	FName SaveRedirectorPackage(const FString& Dir, const TCHAR* Name, UObject* Target)
	{
		const FString File = Dir / FString(Name) + FPackageName::GetAssetPackageExtension();
		FString PackageName;
		if (!FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
		{
			return NAME_None;
		}
		UPackage* Package = CreatePackage(*PackageName);
		UObjectRedirector* Redirector = NewObject<UObjectRedirector>(Package, Name, RF_Public | RF_Standalone);
		Redirector->DestinationObject = Target;

		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Standalone;
		Args.bSlowTask = false;
		Args.Error = GWarn;
		const bool bSaved = UPackage::SavePackage(Package, Redirector, *File, Args);
		Redirector->ClearFlags(RF_Standalone | RF_Public);
		Redirector->MarkAsGarbage();
		Package->MarkAsGarbage();
		return bSaved ? FName(*PackageName) : NAME_None;
	}

	void ReleaseObject(UObject* Object)
	{
		if (Object != nullptr)
		{
			Object->ClearFlags(RF_Standalone | RF_Public);
			Object->MarkAsGarbage();
			Object->GetPackage()->MarkAsGarbage();
		}
	}

	FString FileFor(FName Package)
	{
		FString Path;
		FPackageName::TryConvertLongPackageNameToFilename(Package.ToString(), Path, FPackageName::GetAssetPackageExtension());
		return FPaths::ConvertRelativePathToFull(Path);
	}

	FStaleHashResult Hash(TArray<FStaleCheckEntry> Entries)
	{
		FStaleHashJob Job;
		Job.Entries = MoveTemp(Entries);
		return StaleCheckWorker::ComputeStaleEntries(MoveTemp(Job), MakeShared<std::atomic<bool>>(false), &IAssetRegistry::GetChecked());
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditChangeQueueTest, "Fathom.Audit.ChangeQueue",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditChangeQueueTest::RunTest(const FString& Parameters)
{
	constexpr double Gap = FExternalChangeQueue::QuietGapSeconds;

	// The quiet gap: a batch waits for the registry to be quiet.
	{
		FExternalChangeQueue Queue;
		TestFalse(TEXT("Nothing pending is never due"), Queue.IsBatchDue(1000.0));
		Queue.NoteRegistryEvent(10.0);
		TestTrue(TEXT("A change is queued"), Queue.OnPackageChanged(PkgA, 10.0));
		TestFalse(TEXT("Not due inside the quiet gap"), Queue.IsBatchDue(10.0 + Gap - 0.1));
		Queue.NoteRegistryEvent(12.0);
		TestFalse(TEXT("Any later event restarts the gap"), Queue.IsBatchDue(10.0 + Gap + 0.1));
		TestTrue(TEXT("Due once the registry is quiet for the gap"), Queue.IsBatchDue(12.0 + Gap));

		const FExternalChangeBatch Batch = Queue.TakeBatch();
		TestEqual(TEXT("The batch holds the change"), Batch.Changed.Num(), 1);
		TestFalse(TEXT("Taking the batch empties the queue"), Queue.HasPending());
	}

	// The 120 s cap: a registry that never goes quiet still gets its batch.
	{
		FExternalChangeQueue Queue;
		Queue.NoteRegistryEvent(0.0);
		Queue.OnPackageChanged(PkgA, 0.0);
		bool bDueBeforeCap = false;
		for (double Now = 1.0; Now < FExternalChangeQueue::BatchCapSeconds; Now += 1.0)
		{
			Queue.NoteRegistryEvent(Now);
			bDueBeforeCap = bDueBeforeCap || Queue.IsBatchDue(Now);
		}
		TestFalse(TEXT("Events every second hold the batch"), bDueBeforeCap);
		Queue.NoteRegistryEvent(FExternalChangeQueue::BatchCapSeconds);
		TestTrue(TEXT("The cap starts it anyway"), Queue.IsBatchDue(FExternalChangeQueue::BatchCapSeconds));
	}

	// The load rule: 3 s without an event, or 300 s of waiting, then latched for the run.
	{
		FExternalChangeQueue Queue;
		Queue.BeginRunLoadWait();
		TestTrue(TEXT("No event ever: loads may start"), Queue.CanLoad(5.0));
		Queue.NoteRegistryEvent(100.0);
		TestFalse(TEXT("Not within the gap of an event"), Queue.CanLoad(101.0));
		TestTrue(TEXT("After the gap"), Queue.CanLoad(100.0 + Gap));

		// A quiet gap restarts the wait: the cap counts one continuous wait.
		Queue.NoteRegistryEvent(200.0);
		TestFalse(TEXT("Waiting again"), Queue.CanLoad(200.5));
		bool bLoadedBeforeCap = false;
		double Now = 201.0;
		for (; Now < 200.5 + FExternalChangeQueue::LoadQuietCapSeconds; Now += 1.0)
		{
			Queue.NoteRegistryEvent(Now);
			bLoadedBeforeCap = bLoadedBeforeCap || Queue.CanLoad(Now);
		}
		TestFalse(TEXT("Constant events hold loads"), bLoadedBeforeCap);
		Queue.NoteRegistryEvent(Now);
		TestTrue(TEXT("The 300 s cap lets loads go"), Queue.CanLoad(Now));
		TestTrue(TEXT("And says so"), Queue.IsLoadWaitBypassed());
		Queue.NoteRegistryEvent(Now + 1.0);
		TestTrue(TEXT("The bypass holds for the run"), Queue.CanLoad(Now + 1.0));
		Queue.BeginRunLoadWait();
		TestFalse(TEXT("A new run waits again"), Queue.CanLoad(Now + 1.0));
	}

	// Retries and parking.
	{
		FExternalChangeQueue Queue;
		for (int32 Attempt = 1; Attempt < FExternalChangeQueue::MaxAttempts; ++Attempt)
		{
			const FRetryOutcome Outcome = Queue.NoteRetry(PkgA, 50.0);
			TestEqual(TEXT("Attempts count up"), Outcome.Attempt, Attempt);
			TestFalse(TEXT("Not parked before the last attempt"), Outcome.bParked);
			TestTrue(TEXT("A retry requeues"), Queue.IsChangePending(PkgA));
		}
		TestFalse(TEXT("A retry waits a quiet gap, not the next tick"), Queue.IsBatchDue(50.0 + Gap - 0.1));
		TestTrue(TEXT("Then it is due"), Queue.IsBatchDue(50.0 + Gap));

		const FRetryOutcome Last = Queue.NoteRetry(PkgA, 60.0);
		TestTrue(TEXT("Parked on the fifth attempt"), Last.bParked && Last.Attempt == FExternalChangeQueue::MaxAttempts);
		TestTrue(TEXT("Parked"), Queue.IsParked(PkgA));
		TestFalse(TEXT("A parked package leaves the batch"), Queue.IsChangePending(PkgA));
		Queue.NoteRegistryEvent(500.0);
		Queue.OnPackageChanged(PkgB, 500.0);
		TestFalse(TEXT("Parking the last pending package forgets when pending began, so the cap does not fire early"),
			Queue.IsBatchDue(500.0 + Gap - 0.1));
		Queue.TakeBatch();

		TestTrue(TEXT("An event un-parks"), Queue.OnPackageChanged(PkgA, 61.0));
		TestFalse(TEXT("Not parked after the event"), Queue.IsParked(PkgA));
		TestEqual(TEXT("An event resets the count"), Queue.GetRetryCount(PkgA), 0);

		for (int32 Attempt = 0; Attempt < FExternalChangeQueue::MaxAttempts; ++Attempt)
		{
			Queue.NoteRetry(PkgA, 70.0);
		}
		TestTrue(TEXT("Parked again"), Queue.IsParked(PkgA));
		const FRetryOutcome Again = Queue.NoteRetry(PkgA, 70.5);
		TestTrue(TEXT("A retry of a parked package reports it, once"), Again.bAlreadyParked && Again.Attempt == FExternalChangeQueue::MaxAttempts);
		TestFalse(TEXT("And does not requeue it"), Queue.IsChangePending(PkgA));
		Queue.OnPackageRemoved(PkgA, /*bAuditExists*/ false, 71.0);
		TestFalse(TEXT("A removal un-parks"), Queue.IsParked(PkgA));

		for (int32 Attempt = 0; Attempt < FExternalChangeQueue::MaxAttempts; ++Attempt)
		{
			Queue.NoteRetry(PkgB, 80.0);
		}
		TestTrue(TEXT("B parked"), Queue.IsParked(PkgB));
		Queue.ClearParked();
		TestFalse(TEXT("Fathom.Reaudit un-parks"), Queue.IsParked(PkgB));
		TestEqual(TEXT("And resets the count"), Queue.GetRetryCount(PkgB), 0);

		Queue.NoteRetry(PkgC, 90.0);
		Queue.ClearRetries(PkgC);
		TestEqual(TEXT("A landed write resets the count"), Queue.GetRetryCount(PkgC), 0);
	}

	// Deferrals blocked by a package are requeued by its event, parked ones excepted.
	{
		FExternalChangeQueue Queue;
		TMap<FName, FDeferral> Deferrals;
		Deferrals.Add(PkgA, FDeferral{ EReauditDeferReason::Changed, PkgC });
		Deferrals.Add(PkgB, FDeferral{ EReauditDeferReason::Unverifiable, PkgC });
		Deferrals.Add(PkgC, FDeferral{ EReauditDeferReason::Changed, PkgC });
		const FName Other(TEXT("/Game/FathomTest/QueueOther"));
		Deferrals.Add(Other, FDeferral{ EReauditDeferReason::Changed, PkgA });

		for (int32 Attempt = 0; Attempt < FExternalChangeQueue::MaxAttempts; ++Attempt)
		{
			Queue.NoteRetry(PkgB, 1.0);
		}
		TestEqual(TEXT("Every unparked deferral blocked by C is requeued"), Queue.RequeueBlockedBy(PkgC, Deferrals, 2.0), 2);
		TestTrue(TEXT("A"), Queue.IsChangePending(PkgA));
		TestTrue(TEXT("C itself"), Queue.IsChangePending(PkgC));
		TestFalse(TEXT("Not the parked B"), Queue.IsChangePending(PkgB));
		TestFalse(TEXT("Not one blocked by another package"), Queue.IsChangePending(Other));

		FExternalChangeQueue SetQueue;
		TSet<FName> Blocking;
		Blocking.Add(PkgA);
		Blocking.Add(PkgC);
		TestEqual(TEXT("One pass requeues what any of a set of packages blocks"), SetQueue.RequeueBlockedBy(Blocking, Deferrals, 3.0), 4);
	}

	// Removal and rename: queued only where an audit exists, never by class.
	{
		FExternalChangeQueue Queue;
		TestTrue(TEXT("An audit at the old path queues the removal"),
			Queue.OnPackageRemoved(PkgA, /*bAuditExists*/ true, 1.0) == ERemovedAuditAction::Queue);
		TestTrue(TEXT("No audit: nothing to do"), Queue.OnPackageRemoved(PkgB, /*bAuditExists*/ false, 1.0) == ERemovedAuditAction::None);
		TestTrue(TEXT("Removal pending"), Queue.IsRemovalPending(PkgA));
		TestFalse(TEXT("Nothing pending without an audit"), Queue.IsRemovalPending(PkgB));

		// Delete then create: Removed then Added. The batch sees both and decides by the file.
		Queue.OnPackageChanged(PkgA, 1.5);
		Queue.OnPackageChanged(PkgC, 1.5);
		TestEqual(TEXT("Cancel drops the changes"), Queue.ClearChangedKeepRemovals(), 2);
		TestTrue(TEXT("But keeps the removals"), Queue.IsRemovalPending(PkgA));
		TestTrue(TEXT("Which are still due"), Queue.IsBatchDue(10.0));
		const FExternalChangeBatch Batch = Queue.TakeBatch();
		TestEqual(TEXT("One removal"), Batch.Removed.Num(), 1);
		TestEqual(TEXT("No changes"), Batch.Changed.Num(), 0);

		// The delete rule.
		TestTrue(TEXT("Source absent deletes"), FExternalChangeQueue::ShouldDeleteAudit(false, EDiskPackageVerdict::Load));
		TestTrue(TEXT("A redirector deletes"), FExternalChangeQueue::ShouldDeleteAudit(true, EDiskPackageVerdict::Delete));
		TestFalse(TEXT("NotAudited never deletes"), FExternalChangeQueue::ShouldDeleteAudit(true, EDiskPackageVerdict::NotAudited));
		TestFalse(TEXT("An unknown class never deletes"), FExternalChangeQueue::ShouldDeleteAudit(true, EDiskPackageVerdict::Retry));
		TestFalse(TEXT("A loadable package never deletes"), FExternalChangeQueue::ShouldDeleteAudit(true, EDiskPackageVerdict::Load));
		TestTrue(TEXT("Unclassified, absent deletes"), FExternalChangeQueue::ShouldDeleteAudit(false));
		TestFalse(TEXT("Unclassified, present keeps"), FExternalChangeQueue::ShouldDeleteAudit(true));
	}

	// The orphan sweep: its predicate, and when it may run.
	{
		int32 SourceChecks = 0;
		const auto Exists = [&SourceChecks]() { ++SourceChecks; return true; };
		const auto Absent = [&SourceChecks]() { ++SourceChecks; return false; };
		using FQ = FExternalChangeQueue;
		TestTrue(TEXT("Not auditable: swept"), FQ::DecideSweep(false, false, true, Exists) == ESweepAction::Delete);
		TestTrue(TEXT("Source gone: swept"), FQ::DecideSweep(true, false, true, Absent) == ESweepAction::Delete);
		TestTrue(TEXT("Source gone, no registry assets: swept"), FQ::DecideSweep(true, false, false, Absent) == ESweepAction::Delete);
		TestTrue(TEXT("On disk but not in the registry: requeued, never deleted"), FQ::DecideSweep(true, false, false, Exists) == ESweepAction::Requeue);
		TestTrue(TEXT("Registered and on disk: kept"), FQ::DecideSweep(true, false, true, Exists) == ESweepAction::Keep);
		SourceChecks = 0;
		TestTrue(TEXT("Held: kept, whatever else holds"), FQ::DecideSweep(true, true, false, Absent) == ESweepAction::Keep);
		TestTrue(TEXT("Held even if not auditable"), FQ::DecideSweep(false, true, false, Absent) == ESweepAction::Keep);
		TestEqual(TEXT("A held package is never statted"), SourceChecks, 0);

		// Held: pending changes and removals, and parked packages.
		{
			FExternalChangeQueue Held;
			Held.SetWatching(true);
			TestFalse(TEXT("Nothing held at first"), Held.IsHeldFromSweep(PkgA));
			Held.OnPackageChanged(PkgA, 1.0);
			TestTrue(TEXT("A pending change is held"), Held.IsHeldFromSweep(PkgA));
			Held.TakeBatch();
			Held.OnPackageRemoved(PkgA, /*bAuditExists*/ true, 2.0);
			TestTrue(TEXT("A pending removal is held"), Held.IsHeldFromSweep(PkgA));
			Held.TakeBatch();
			for (int32 Attempt = 0; Attempt < FQ::MaxAttempts; ++Attempt)
			{
				Held.NoteRetry(PkgA, 3.0 + Attempt);
				Held.TakeBatch();
			}
			TestTrue(TEXT("Parked"), Held.IsParked(PkgA) && !Held.HasPending());
			TestTrue(TEXT("A parked package is held"), Held.IsHeldFromSweep(PkgA));
		}

		// A sync's events hold the sweep as a courtesy; DecideSweep keeps it
		// safe when the registry lags in ways these checks cannot see.
		FExternalChangeQueue Queue;
		TestTrue(TEXT("A quiet, idle registry may be swept"), Queue.CanSweepNow(100.0, /*bRegistryGathering*/ false));
		TestFalse(TEXT("Not while the registry gathers"), Queue.CanSweepNow(100.0, /*bRegistryGathering*/ true));
		Queue.NoteRegistryEvent(200.0);
		TestFalse(TEXT("Not within a gap of an event"), Queue.CanSweepNow(200.0 + Gap - 0.1, false));
		Queue.OnPackageRemoved(PkgA, /*bAuditExists*/ true, 200.0);
		TestFalse(TEXT("Not while a change is pending, however quiet"), Queue.CanSweepNow(1000.0, false));
		Queue.TakeBatch();
		TestTrue(TEXT("Once drained and quiet"), Queue.CanSweepNow(200.0 + Gap, false));

		// The cap: a sweep owed long enough runs anyway.
		Queue.NoteRegistryEvent(300.0);
		TestFalse(TEXT("An owed sweep waits on a busy registry"), Queue.CanRunOwedSweep(300.5, 300.0, true));
		TestTrue(TEXT("Until it has been owed for the cap"), Queue.CanRunOwedSweep(300.0 + FQ::SweepOwedCapSeconds, 300.0, true));
	}

	// The load guard from an event's FAssetData: a Blueprint with no generated
	// class is seeded once, without a package read.
	{
		IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
		const FString Name = FString::Printf(TEXT("SeedTest_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
		const FName Package(*(TEXT("/Temp/FathomTest/") + Name));
		FAssetDataTagMap BrokenTags;
		BrokenTags.Add(FBlueprintTags::GeneratedClassPath, TEXT("None"));
		const FAssetData Broken(Package, FName(TEXT("/Temp/FathomTest")), FName(*Name),
			FTopLevelAssetPath(TEXT("/Script/Engine"), TEXT("Blueprint")), BrokenTags);
		FAssetDataTagMap GoodTags;
		GoodTags.Add(FBlueprintTags::GeneratedClassPath, TEXT("/Temp/FathomTest/Good.Good_C"));
		const FAssetData Good(FName(TEXT("/Temp/FathomTest/Good")), FName(TEXT("/Temp/FathomTest")), FName(TEXT("Good")),
			FTopLevelAssetPath(TEXT("/Script/Engine"), TEXT("Blueprint")), GoodTags);

		AddExpectedMessagePlain(TEXT("has no generated class"), ELogVerbosity::Error);
		AddExpectedMessagePlain(TEXT("cannot be safely loaded"), ELogVerbosity::Warning);
		const uint32 VersionBefore = FAuditLoadGuard::GetSkipSetVersion();
		TestFalse(TEXT("A Blueprint with a generated class is not seeded"), FAuditLoadGuard::AddBrokenBlueprintSeed(AssetRegistry, Good));
		TestTrue(TEXT("GeneratedClass None is seeded"), FAuditLoadGuard::AddBrokenBlueprintSeed(AssetRegistry, Broken));
		TestTrue(TEXT("And is unloadable"), FAuditLoadGuard::IsUnloadable(Package.ToString()));
		TestTrue(TEXT("The skip set moved"), FAuditLoadGuard::GetSkipSetVersion() != VersionBefore);
		const uint32 VersionAfter = FAuditLoadGuard::GetSkipSetVersion();
		TestFalse(TEXT("Seeded once"), FAuditLoadGuard::AddBrokenBlueprintSeed(AssetRegistry, Broken));
		TestEqual(TEXT("A repeat leaves the skip set alone"), FAuditLoadGuard::GetSkipSetVersion(), VersionAfter);
	}

	// Fathom.Audit.WatchExternalChanges 0.
	{
		FExternalChangeQueue Queue;
		Queue.SetWatching(false);
		Queue.NoteRegistryEvent(100.0);
		TestFalse(TEXT("Off: a change is not queued"), Queue.OnPackageChanged(PkgA, 100.0));
		TestTrue(TEXT("Off: a removal with an audit deletes at once"),
			Queue.OnPackageRemoved(PkgA, /*bAuditExists*/ true, 100.0) == ERemovedAuditAction::DeleteNow);
		TestTrue(TEXT("Off: a removal without one does nothing"),
			Queue.OnPackageRemoved(PkgB, /*bAuditExists*/ false, 100.0) == ERemovedAuditAction::None);
		TMap<FName, FDeferral> Deferrals;
		Deferrals.Add(PkgA, FDeferral{ EReauditDeferReason::Changed, PkgC });
		TestEqual(TEXT("Off: no deferral is requeued"), Queue.RequeueBlockedBy(PkgC, Deferrals, 100.0), 0);
		TestFalse(TEXT("Off: nothing pending"), Queue.HasPending());
		Queue.BeginRunLoadWait();
		TestFalse(TEXT("Off: loads still wait for a quiet registry"), Queue.CanLoad(101.0));
		const FRetryOutcome Retry = Queue.NoteRetry(PkgC, 101.0);
		TestTrue(TEXT("Off: a run's retry still requeues"), !Retry.bParked && Queue.IsChangePending(PkgC));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFathomAuditIncrementalBatchTest, "Fathom.Audit.IncrementalBatch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFathomAuditIncrementalBatchTest::RunTest(const FString& Parameters)
{
	const FString Dir = FPaths::ConvertRelativePathToFull(FPaths::AutomationTransientDir() / TEXT("FathomIncremental") / FGuid::NewGuid().ToString());
	const FString AuditDir = Dir / TEXT("Audits");
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };

	// Two revisions of a curve, a redirector, and a package outside the
	// audited set. Revision 2 is saved under another name and copied over
	// revision 1, as a sync would replace the file.
	UObject* Target = nullptr;
	const FName Changed = SaveCurvePackage(Dir, TEXT("IncChanged"), 1.0f);
	const FName Revision2 = SaveCurvePackage(Dir, TEXT("IncRevision2"), 2.0f);
	const FName TargetPkg = SaveCurvePackage(Dir, TEXT("IncTarget"), 3.0f, &Target);
	const FName Redirector = SaveRedirectorPackage(Dir, TEXT("IncRedirector"), Target);
	ReleaseObject(Target);
	if (!TestTrue(TEXT("Packages saved"), !Changed.IsNone() && !Revision2.IsNone() && !TargetPkg.IsNone() && !Redirector.IsNone()))
	{
		return false;
	}

	const auto IsAuditable = [TargetPkg](const FString& PackageName) { return FName(*PackageName) != TargetPkg; };
	const auto AuditPathFor = [&AuditDir](FName Package) { return AuditDir / FPackageName::GetShortName(Package) + TEXT(".md"); };
	const auto WriteAudit = [&](FName Package, const FString& Hash)
	{
		FFileHelper::SaveStringToFile(FString::Printf(TEXT("# Test audit\nHash: %s\n"), *Hash), *AuditPathFor(Package));
	};
	const auto PlanFrom = [&](const FExternalChangeBatch& Batch)
	{
		FIncrementalPlan Plan = StaleCheckWorker::PlanIncrementalBatch(Batch, IsAuditable);
		for (FStaleCheckEntry& Entry : Plan.Entries)
		{
			Entry.AuditPath = AuditPathFor(FName(*Entry.PackageName));
		}
		return Plan;
	};

	TSet<FTopLevelAssetPath> BlueprintClasses;
	TSet<FTopLevelAssetPath> DataAssetClasses;
	FStaleCheckClassifier::GetClassSets(IAssetRegistry::GetChecked(), BlueprintClasses, DataAssetClasses);
	const auto VerdictOf = [&](const FStaleCheckEntry& Entry)
	{
		FStaleCheckEntry Unused;
		return FStaleCheckClassifier::ClassifyDiskPackage(Entry.Disk->Assets, true, BlueprintClasses, DataAssetClasses, Unused);
	};

	// The events: the changed curve, the redirector, and the package outside.
	FExternalChangeQueue Queue;
	Queue.OnPackageChanged(Changed, 0.0);
	Queue.OnPackageChanged(Redirector, 0.0);
	Queue.OnPackageChanged(TargetPkg, 0.0);
	FIncrementalPlan Plan = PlanFrom(Queue.TakeBatch());
	TestEqual(TEXT("Two auditable entries; the package outside the audited roots is left out"), Plan.Entries.Num(), 2);
	TestTrue(TEXT("Nothing absent"), Plan.SourceAbsent.IsEmpty());
	TestEqual(TEXT("Neither has an audit yet"), Plan.NumWithoutAudit, 2);
	TestEqual(TEXT("New files are sweep-worthy"), Plan.SweepWorthy.Num(), 2);
	const FStaleCheckEntry* ChangedEntry = Plan.Entries.FindByPredicate([&](const FStaleCheckEntry& E) { return E.PackageName == Changed.ToString(); });
	if (!TestNotNull(TEXT("The changed package is planned"), ChangedEntry))
	{
		return false;
	}
	TestEqual(TEXT("At its file"), ChangedEntry->SourcePath, FileFor(Changed));

	// Self-save: the audit's hash matches the file, so it is hashed and nothing more.
	WriteAudit(Changed, FAuditFileUtils::ComputeFileHash(FileFor(Changed)));
	WriteAudit(Redirector, TEXT("0123456789abcdef0123456789abcdef"));
	{
		const FStaleHashResult Result = Hash({ *ChangedEntry });
		TestTrue(TEXT("An unchanged file is not stale"), Result.StaleEntries.IsEmpty());
		TestTrue(TEXT("And not missing"), Result.MissingPackages.IsEmpty() && Result.FailedReads.IsEmpty());
	}

	// A sync replaces the file: stale, with the disk data the gate classifies.
	IFileManager::Get().Copy(*FileFor(Changed), *FileFor(Revision2));
	{
		const FStaleHashResult Result = Hash(Plan.Entries);
		const FStaleCheckEntry* Stale = Result.StaleEntries.FindByPredicate([&](const FStaleCheckEntry& E) { return E.PackageName == Changed.ToString(); });
		if (TestNotNull(TEXT("The replaced file is stale"), Stale) && TestTrue(TEXT("With disk data"), Stale->Disk.IsValid() && Stale->Disk->bHasPackageData))
		{
			TestTrue(TEXT("Read under its own name"), Stale->Disk->bRenamed && !Stale->Disk->Assets.IsEmpty()
				&& Stale->Disk->Assets[0].PackageName == Changed);
			TestTrue(TEXT("Its stat is known"), Stale->Stat.IsSet());
			const EDiskPackageVerdict Verdict = VerdictOf(*Stale);
			TestTrue(TEXT("A class no auditor takes is not audited"), Verdict == EDiskPackageVerdict::NotAudited);
			TestFalse(TEXT("And its audit is kept"), FExternalChangeQueue::ShouldDeleteAudit(true, Verdict));
		}

		const FStaleCheckEntry* Redirected = Result.StaleEntries.FindByPredicate([&](const FStaleCheckEntry& E) { return E.PackageName == Redirector.ToString(); });
		if (TestNotNull(TEXT("The redirector's audit is stale"), Redirected) && TestTrue(TEXT("With disk data"), Redirected->Disk.IsValid()))
		{
			const EDiskPackageVerdict Verdict = VerdictOf(*Redirected);
			TestTrue(TEXT("A redirector on disk deletes"), Verdict == EDiskPackageVerdict::Delete
				&& FExternalChangeQueue::ShouldDeleteAudit(true, Verdict));
		}

	}

	// No audit: an empty expected hash always differs, so the file is read.
	IFileManager::Get().Delete(*AuditPathFor(Changed));
	{
		const FStaleHashResult Result = Hash({ *ChangedEntry });
		TestTrue(TEXT("A missing audit makes the package stale with disk data"),
			Result.StaleEntries.Num() == 1 && Result.StaleEntries[0].Disk.IsValid() && Result.StaleEntries[0].Disk->bHasPackageData);
	}

	// Removed while the file is still there (delete then create): planned like a change.
	WriteAudit(Changed, TEXT("0123456789abcdef0123456789abcdef"));
	TestTrue(TEXT("The removal is queued"), Queue.OnPackageRemoved(Changed, true, 10.0) == ERemovedAuditAction::Queue);
	Plan = PlanFrom(Queue.TakeBatch());
	TestTrue(TEXT("A removed package whose file is back is re-checked"),
		Plan.Entries.Num() == 1 && Plan.SourceAbsent.IsEmpty());
	TestTrue(TEXT("A removal is sweep-worthy"), Plan.SweepWorthy.Num() == 1 && Plan.SweepWorthy.Contains(Changed));

	// Removed for real: absent, so the audit goes. A file gone between the plan
	// and the hash is reported missing.
	const TArray<FStaleCheckEntry> Stale = Plan.Entries;
	IFileManager::Get().Delete(*FileFor(Changed));
	Queue.OnPackageRemoved(Changed, true, 20.0);
	Plan = PlanFrom(Queue.TakeBatch());
	TestTrue(TEXT("The source is absent"), Plan.SourceAbsent.Contains(Changed) && Plan.Entries.IsEmpty());
	TestEqual(TEXT("Removed and absent counts once"), Plan.SweepWorthy.Num(), 1);
	TestFalse(TEXT("SourceExists agrees"), StaleCheckWorker::SourceExists(Changed.ToString()));
	{
		const FStaleHashResult Result = Hash(Stale);
		TestTrue(TEXT("A file gone mid-batch is reported missing"), Result.MissingPackages.Contains(Changed) && Result.StaleEntries.IsEmpty());
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
