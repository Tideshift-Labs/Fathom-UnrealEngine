#include "BlueprintAuditSubsystem.h"

#include "BlueprintAuditor.h"
#include "FathomUELinkModule.h"
#include "Async/Async.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/Blueprint.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "StructUtils/UserDefinedStruct.h"
#include "FathomControlRig.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Audit/AuditFileUtils.h"
#include "Audit/AuditLoadGuard.h"
#include "Audit/AuditPackageRead.h"
#include "Audit/AuditWrite.h"
#include "Audit/ExternalChangeQueue.h"
#include "Audit/ExternalChangeState.h"
#include "Audit/ForcedReaudit.h"
#include "Audit/MaterialAuditor.h"
#include "Audit/ReauditGate.h"
#include "Audit/ReloadOffer.h"
#include "Algo/AllOf.h"
#include "PackageTools.h"
#include "UObject/PackageReload.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Audit/StaleCheckClassifier.h"
#include "Audit/StaleCheckWorker.h"
#include "Blueprint/BlueprintSupport.h"
#include "UObject/Linker.h"
#include "UObject/LinkerLoad.h"
#include "UObject/UObjectGlobals.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceConstant.h"
#include "BehaviorTree/BehaviorTree.h"
#include "Audit/AuditExtensionRegistry.h"
#include "UObject/ObjectRedirector.h"
#include "UObject/ObjectSaveContext.h"
#include "Editor.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "Misc/App.h"
#include "Misc/CoreMisc.h"
#include "Misc/FeedbackContext.h"
#include "Misc/SlowTask.h"
#include "AssetCompilingManager.h"
#include "HAL/IConsoleManager.h"
#include "Framework/Application/SlateApplication.h"
#include "Misc/EngineVersionComparison.h"

namespace
{
	// IsInsideModalOrSlowTask's once-per-block log (game thread). A wait
	// that long is worth one line, since loads and the reload hold until it
	// ends. Reset by ResetModalBlockClock; suppressed during Fathom's own reload.
	double GModalBlockedSince = 0.0;
	bool bGModalBlockLogged = false;
	bool bGModalBlockLogSuppressed = false;

	TAutoConsoleVariable<float> CVarDebugMaxIdleWaitSeconds(
		TEXT("Fathom.Audit.Debug.MaxIdleWaitSeconds"),
		0.0f,
		TEXT("Debug: how long the audit waits for the editor to go idle before proceeding anyway. 0 uses the default (120s)."));

	TAutoConsoleVariable<float> CVarDebugForceNotIdlePeriod(
		TEXT("Fathom.Audit.Debug.ForceNotIdlePeriod"),
		0.0f,
		TEXT("Debug: alternate the audit's idle gate between \"not idle\" and \"idle\" every N seconds. 0 disables."));

	TAutoConsoleVariable<bool> CVarWatchExternalChanges(
		TEXT("Fathom.Audit.WatchExternalChanges"),
		true,
		TEXT("Re-audit assets that change on disk while the editor runs, such as after a source control sync. ")
		TEXT("0: asset registry events queue nothing and a removed asset's audit is deleted at once. ")
		TEXT("Fathom.Reaudit, the checks that protect resident assets and the reload notification still work, and deferred audits are still ")
		TEXT("re-checked once what blocked them is reloaded, saved, unloaded or clean again."));

	TAutoConsoleVariable<int32> CVarDebugWriteDelayMs(
		TEXT("Fathom.Audit.Debug.WriteDelayMs"),
		0,
		TEXT("Debug: sleep this many milliseconds at the start of every background audit write, before serializing."));

	/** Move gathered data into a write task. Serialize runs later, on a worker. */
	template <typename TData, typename TSerializer>
	FAuditWriteTask MakeTask(TData&& Data, TSerializer Serializer)
	{
		FAuditWriteTask Task;
		Task.PackageName = FName(*Data.PackageName);
		Task.OutputPath = Data.OutputPath;
		Task.Serialize = [MovedData = MoveTemp(Data), Serializer]() { return Serializer(MovedData); };
		return Task;
	}

	/**
	 * Gather an object on the game thread into a write task, or return empty if
	 * Fathom does not audit this kind of object. Shared by on-save and the
	 * startup re-audit so both classify objects the same way.
	 */
	TOptional<FAuditWriteTask> MakeWriteTaskForObject(UObject* Object)
	{
#if FATHOM_HAS_CONTROLRIG_BLUEPRINT
		if (const UControlRigBlueprint* CRBP = Cast<UControlRigBlueprint>(Object))
		{
			return MakeTask(FBlueprintAuditor::GatherControlRigData(CRBP),
				[](const FControlRigAuditData& D) { return FBlueprintAuditor::SerializeControlRigToMarkdown(D); });
		}
#endif
		if (const UBlueprint* BP = Cast<UBlueprint>(Object))
		{
			if (!FBlueprintAuditor::IsSupportedBlueprintClass(BP->GetClass()->GetClassPathName()))
			{
				return {};
			}
			return MakeTask(FBlueprintAuditor::GatherBlueprintData(BP),
				[](const FBlueprintAuditData& D) { return FBlueprintAuditor::SerializeToMarkdown(D); });
		}
		if (const UDataTable* DT = Cast<UDataTable>(Object))
		{
			return MakeTask(FBlueprintAuditor::GatherDataTableData(DT),
				[](const FDataTableAuditData& D) { return FBlueprintAuditor::SerializeDataTableToMarkdown(D); });
		}
		if (const UUserDefinedStruct* UDS = Cast<UUserDefinedStruct>(Object))
		{
			return MakeTask(FBlueprintAuditor::GatherUserDefinedStructData(UDS),
				[](const FUserDefinedStructAuditData& D) { return FBlueprintAuditor::SerializeUserDefinedStructToMarkdown(D); });
		}
		if (const UBehaviorTree* BT = Cast<UBehaviorTree>(Object))
		{
			return MakeTask(FBehaviorTreeAuditor::GatherData(BT),
				[](const FBehaviorTreeAuditData& D) { return FBehaviorTreeAuditor::SerializeToMarkdown(D); });
		}
		if (const UMaterialInterface* Mat = Cast<UMaterialInterface>(Object))
		{
			return MakeTask(FMaterialAuditor::GatherData(Mat),
				[](const FMaterialAuditData& D) { return FMaterialAuditor::SerializeToMarkdown(D); });
		}

		// Registered extension auditors first (e.g. StateTree, which inherits UDataAsset)
		for (const auto& Ext : FAuditExtensionRegistry::Get().GetExtensions())
		{
			if (Ext.TryAuditSavedObject)
			{
				TOptional<FAuditWriteTask> Task = Ext.TryAuditSavedObject(Object);
				if (Task.IsSet())
				{
					return Task;
				}
			}
		}

		// Then the generic DataAsset auditor
		if (const UDataAsset* DA = Cast<UDataAsset>(Object))
		{
			return MakeTask(FBlueprintAuditor::GatherDataAssetData(DA),
				[](const FDataAssetAuditData& D) { return FBlueprintAuditor::SerializeDataAssetToMarkdown(D); });
		}

		return {};
	}

	/**
	 * The audit for a package, of the object on-save and the stale re-audit
	 * both select, so the two always write the same content to the same file.
	 */
	TOptional<FAuditWriteTask> MakeWriteTaskForPackage(UPackage* Package, UObject*& OutAudited)
	{
		TOptional<FAuditWriteTask> Task;
		OutAudited = FStaleCheckClassifier::SelectAuditedObject(Package, [&Task](UObject* Object)
		{
			Task = MakeWriteTaskForObject(Object);
			return Task.IsSet();
		});
		return Task;
	}
}

void UBlueprintAuditSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	// The commandlet handles its own auditing. Skip on-save hooks, stale
	// check, and manifest write during commandlets, cook, and unattended
	// runs (UAT packaging) to avoid interfering with batch runs and to
	// keep packaging output clean.
	if (IsRunningCommandlet() || IsRunningCookCommandlet() || FApp::IsUnattended())
	{
		return;
	}

	WriteState = MakeShared<FAuditWriteState>();

	// Witnesses first: the snapshot and the subscription together see every
	// package resident from here on.
	ExternalChange = MakeShared<FExternalChangeState>(FExternalChangeState::GetCoreWitnessClasses());
	WalkCache = MakeShared<FReauditWalkCache>();
	ExternalChange->TakeSnapshot();
	FCoreUObjectDelegates::OnEndLoadPackage.AddUObject(this, &UBlueprintAuditSubsystem::OnEndLoadPackage);
	FAuditExtensionRegistry::Get().OnExtensionRegistered().AddUObject(this, &UBlueprintAuditSubsystem::OnAuditExtensionRegistered);

	UPackage::PackageSavedWithContextEvent.AddUObject(this, &UBlueprintAuditSubsystem::OnPackageSaved);

	// The external change trigger. The handlers only record; OnChangeTick acts.
	ChangeQueue = MakeShared<FExternalChangeQueue>();
	ChangeQueue->SetWatching(CVarWatchExternalChanges.GetValueOnGameThread());

	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	AssetRegistry.OnAssetRemoved().AddUObject(this, &UBlueprintAuditSubsystem::OnAssetRemoved);
	AssetRegistry.OnAssetRenamed().AddUObject(this, &UBlueprintAuditSubsystem::OnAssetRenamed);
	AssetRegistry.OnAssetsAdded().AddUObject(this, &UBlueprintAuditSubsystem::OnRegistryAssetsChanged);
	AssetRegistry.OnAssetsUpdatedOnDisk().AddUObject(this, &UBlueprintAuditSubsystem::OnRegistryAssetsChanged);

	// Resolutions of deferrals. Both hooks only record; OnChangeTick acts.
	FCoreUObjectDelegates::OnPackageReloaded.AddUObject(this, &UBlueprintAuditSubsystem::OnPackageReloaded);
	FCoreUObjectDelegates::GetPostGarbageCollect().AddUObject(this, &UBlueprintAuditSubsystem::OnPostGarbageCollect);
	UPackage::PackageDirtyStateChangedEvent.AddUObject(this, &UBlueprintAuditSubsystem::OnPackageDirtyStateChanged);

	// Audits from an older writer can be wrong with a matching hash (bug 8).
	ForcedReaudit = MakeShared<FForcedReaudit>();
	ForcedReaudit->Load(FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("Fathom")));
	if (ForcedReaudit->IsFullPassOwed())
	{
		UE_LOG(LogFathomUELink, Display,
			TEXT("Fathom: Re-auditing every asset once after an update (writer revision %d), including assets whose audits look fresh."),
			FForcedReaudit::WriterRevision);
	}
	else if (ForcedReaudit->IsPassIncomplete())
	{
		UE_LOG(LogFathomUELink, Display,
			TEXT("Fathom: Resuming the one-time re-audit after an update (writer revision %d): %d asset(s) left."),
			FForcedReaudit::WriterRevision, ForcedReaudit->NumPending());
	}

	StartRun(EStaleCheckRunKind::Startup);

	ChangeTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateUObject(this, &UBlueprintAuditSubsystem::OnChangeTick), ChangeTickSeconds);

	// The audit no longer blocks the editor, so there is no modal to cancel from.
	// This is the escape hatch for anyone who wants the remainder deferred to the
	// next launch instead of trickling through this session.
	CancelAuditCommand = IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("Fathom.CancelAudit"),
		TEXT("Stop the current Fathom audit and drop queued external changes (removals are kept). ")
		TEXT("Unprocessed assets are re-checked on the next editor launch, or by Fathom.Reaudit."),
		FConsoleCommandDelegate::CreateUObject(this, &UBlueprintAuditSubsystem::CancelStaleCheck));

	ReauditCommand = IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("Fathom.Reaudit"),
		TEXT("Re-check every audited asset against its file on disk, as at editor startup, and re-audit the changed ones. ")
		TEXT("Also retries assets set aside after repeated failures, and finishes an unfinished one-time re-audit after an update."),
		FConsoleCommandDelegate::CreateUObject(this, &UBlueprintAuditSubsystem::RequestReaudit));

	ShowReloadCommand = IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("Fathom.ShowReloadNotification"),
		TEXT("Show the notification offering to reload assets whose files changed on disk, after it was dismissed."),
		FConsoleCommandDelegate::CreateUObject(this, &UBlueprintAuditSubsystem::ShowReloadNotification));

	FAuditFileUtils::WriteAuditManifest();

	UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Subsystem initialized, watching for Blueprint saves."));
}

void UBlueprintAuditSubsystem::Deinitialize()
{
	// 1. Remove tickers (prevents new ticks)
	if (StaleCheckTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(StaleCheckTickerHandle);
		StaleCheckTickerHandle.Reset();
	}
	if (ChangeTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(ChangeTickerHandle);
		ChangeTickerHandle.Reset();
	}

	// Stop Phase 2 hashing at the next file instead of waiting for all of it.
	if (RunCancelFlag.IsValid())
	{
		*RunCancelFlag = true;
	}

	if (LoaderResetTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(LoaderResetTickerHandle);
		LoaderResetTickerHandle.Reset();
	}
	PendingLoaderResets.Reset();

	// 2. Remove event delegates (prevents new OnPackageSaved calls)
	UPackage::PackageSavedWithContextEvent.RemoveAll(this);
	FCoreUObjectDelegates::OnEndLoadPackage.RemoveAll(this);
	FCoreUObjectDelegates::OnPackageReloaded.RemoveAll(this);
	FCoreUObjectDelegates::GetPostGarbageCollect().RemoveAll(this);
	UPackage::PackageDirtyStateChangedEvent.RemoveAll(this);
	FAuditExtensionRegistry::Get().OnExtensionRegistered().RemoveAll(this);

	EndProgressNotification();
	CloseReloadNotification(/*bResolved*/ false);

	if (CancelAuditCommand != nullptr)
	{
		IConsoleManager::Get().UnregisterConsoleObject(CancelAuditCommand);
		CancelAuditCommand = nullptr;
	}
	if (ReauditCommand != nullptr)
	{
		IConsoleManager::Get().UnregisterConsoleObject(ReauditCommand);
		ReauditCommand = nullptr;
	}
	if (ShowReloadCommand != nullptr)
	{
		IConsoleManager::Get().UnregisterConsoleObject(ShowReloadCommand);
		ShowReloadCommand = nullptr;
	}

	if (FModuleManager::Get().IsModuleLoaded("AssetRegistry"))
	{
		IAssetRegistry& AssetRegistry = FModuleManager::GetModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
		AssetRegistry.OnAssetRemoved().RemoveAll(this);
		AssetRegistry.OnAssetRenamed().RemoveAll(this);
		AssetRegistry.OnAssetsAdded().RemoveAll(this);
		AssetRegistry.OnAssetsUpdatedOnDisk().RemoveAll(this);
	}

	// 3. Wait on all background futures with a 5-second total timeout
	const double WaitStart = FPlatformTime::Seconds();
	constexpr double TimeoutSec = 5.0;

	if (Phase2Future.IsValid())
	{
		const double Remaining = TimeoutSec - (FPlatformTime::Seconds() - WaitStart);
		if (Remaining > 0)
		{
			Phase2Future.WaitFor(FTimespan::FromSeconds(Remaining));
		}
	}

	for (TFuture<void>& F : PendingFutures)
	{
		if (F.IsValid())
		{
			const double Remaining = TimeoutSec - (FPlatformTime::Seconds() - WaitStart);
			if (Remaining > 0)
			{
				F.WaitFor(FTimespan::FromSeconds(Remaining));
			}
		}
	}

	const double WaitElapsed = FPlatformTime::Seconds() - WaitStart;
	if (WaitElapsed >= TimeoutSec)
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Shutdown timed out after %.1fs waiting for background tasks"), WaitElapsed);

		// Workers hold the write state, not the subsystem, so the ones still
		// running are safe to abandon. This makes them write nothing.
		if (WriteState.IsValid())
		{
			WriteState->bShuttingDown = true;
		}
	}

	PendingFutures.Empty();

	// Audits that landed since the last tick are no longer pending a forced re-audit.
	if (ForcedReaudit.IsValid())
	{
		if (WriteState.IsValid())
		{
			for (const FName Package : WriteState->TakeLanded())
			{
				ForcedReaudit->Resolve(Package);
			}
		}
		// Saved even mid-pass, so the next launch resumes with the remainder.
		ForcedReaudit->SavePendingIfDue(FPlatformTime::Seconds(), /*bForce*/ true);
	}

	// 4. Clear the crash breadcrumb. Reaching here means we shut down cleanly, so
	// nothing we loaded should be quarantined on the next launch.
	FAuditLoadGuard::ClearBreadcrumb();

	UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Subsystem deinitialized."));

	Super::Deinitialize();
}

void UBlueprintAuditSubsystem::OnPackageSaved(const FString& PackageFileName, UPackage* Package, FObjectPostSaveContext ObjectSaveContext)
{
	if (!Package)
	{
		return;
	}

	// Skip procedural/cook saves
	if (ObjectSaveContext.IsCooking() || ObjectSaveContext.IsProceduralSave())
	{
		return;
	}

	// Autosaves write to Saved/Autosaves, not the source file, so the source still
	// holds the last real save. Auditing here would stamp unsaved state with that
	// file's hash. Any other save that leaves the package's file untouched is
	// skipped for the same reason.
	if ((ObjectSaveContext.GetSaveFlags() & SAVE_FromAutosave) != 0 || !ObjectSaveContext.IsUpdatingLoadedPath())
	{
		return;
	}

	const bool bAuditable = FAuditFileUtils::IsAuditablePackage(Package->GetName());
	const bool bWitnessed = ExternalChange.IsValid() && ExternalChange->FindWitnessAsset(Package) != nullptr;

	// An async save may still be writing the file. The stats below must be the
	// saved file's, or the witness is wrong and the write is rejected as
	// changed. This waits for every pending async write, not just this
	// package's; editor saves rarely use it.
	if ((ObjectSaveContext.GetSaveFlags() & SAVE_Async) != 0 && (bAuditable || bWitnessed))
	{
		UPackage::WaitForAsyncFileWrites();
	}

	// The file now holds exactly the resident content, from any root: a saved
	// dependency is as trustworthy as a saved entry. Before the auditable
	// filter, since dependencies live anywhere.
	if (ExternalChange.IsValid())
	{
		if (bWitnessed)
		{
			ExternalChange->HandleLoadedPathSave(Package, PackageFileName);
		}
		// On-save audits it; a deferral would only be stale.
		ExternalChange->ClearDeferral(Package->GetFName());

		// Entries deferred on this package can now be verified against it,
		// watching or not, parked or not: a save resolves them.
		TSet<FName> Saved;
		Saved.Add(Package->GetFName());
		if (ChangeQueue.IsValid())
		{
			ChangeQueue->RequeueResolved(Saved, ExternalChange->GetDeferrals(), FPlatformTime::Seconds());
		}
		// Their reason is gone with the save, which also overwrote the synced
		// revision: nothing is left to reload for them. The requeue above
		// re-checks them, deferring again if something else blocks.
		ExternalChange->ClearDeferralsBlockedBy(Saved);
		ReloadDiskChecks.Remove(Package->GetFName());
	}

	if (!bAuditable)
	{
		return;
	}

	// An in-editor rename leaves a redirector at the old path. Its save is
	// when the old audit goes: the delete rule's redirector case.
	if (const UObject* Primary = Package->FindAssetInPackage(); Primary != nullptr && Primary->IsA<UObjectRedirector>())
	{
		if (FExternalChangeQueue::ShouldDeleteAudit(/*bSourceExists*/ true, EDiskPackageVerdict::Delete))
		{
			DeleteAuditForPackage(Package->GetFName(), TEXT("saved as a redirector"));
		}
		return;
	}

	// One audit per package. Nested objects (PCG subgraph instances, instanced
	// DataAssets) would otherwise each write to the same audit path, and
	// whichever finished last would win.
	UObject* Audited = nullptr;
	TOptional<FAuditWriteTask> Task = MakeWriteTaskForPackage(Package, Audited);
	if (!Task.IsSet())
	{
		return;
	}

	// A startup re-audit still queued for this package must not supersede this
	// write. See ProcessSingleStaleEntry.
	PackagesSavedDuringRun.Add(Package->GetFName());

	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Dispatching async audit for saved %s"), *Audited->GetPathName());
	DispatchWrite(MoveTemp(*Task), FString(), FPaths::ConvertRelativePathToFull(PackageFileName));
}

void UBlueprintAuditSubsystem::OnEndLoadPackage(const FEndLoadPackageContext& Context)
{
	if (ExternalChange.IsValid())
	{
		ExternalChange->HandleEndLoad(Context.LoadedPackages);
	}
}

void UBlueprintAuditSubsystem::OnAuditExtensionRegistered()
{
	// Before any later end-load of these classes could be taken for a first load.
	if (ExternalChange.IsValid())
	{
		ExternalChange->SnapshotLateExtensionClasses();
	}
}

void UBlueprintAuditSubsystem::OnRegistryAssetsChanged(TConstArrayView<FAssetData> Assets)
{
	bRegistryChangedSinceWalk.store(true, std::memory_order_relaxed);

	// The registry broadcasts on the game thread only (CanBroadcastEvents);
	// everything below is game-thread state.
	if (!ChangeQueue.IsValid() || !ensure(IsInGameThread()) || IsInitialRegistryScan())
	{
		return;
	}

	// Before any filtering: loads wait for the registry to go quiet, whatever
	// the event was about.
	const double Now = FPlatformTime::Seconds();
	ChangeQueue->NoteRegistryEvent(Now);
	ChangeQueue->SetWatching(CVarWatchExternalChanges.GetValueOnGameThread());
	if (!ChangeQueue->IsWatching())
	{
		return;
	}

	IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
	TSet<FName> Seen;
	TSet<FName> Queued;
	for (const FAssetData& Asset : Assets)
	{
		const FName Package = Asset.PackageName;
		Seen.Add(Package);

		// The load guard on a changed Blueprint, from any root: a broken one
		// taints the audited assets that hard-reference it, with no package
		// read (those leak in the engine). For a file the gatherer read, the
		// event's data is that read. For a resident package, and for
		// AssetCreated, it is the in-memory overlay instead, so a resident
		// Blueprint outside the audited roots synced to a version with no
		// generated class is not seeded; an audited one is, from the batch's
		// disk read. Taints are never removed in-session.
		FAuditLoadGuard::AddBrokenBlueprintSeed(AssetRegistry, Asset);
		if (Queued.Contains(Package))
		{
			continue;
		}
		// A parked package is un-parked by any event on it.
		if (ChangeQueue->IsParked(Package) || IsRelevantChange(Asset))
		{
			ChangeQueue->OnPackageChanged(Package, Now);
			Queued.Add(Package);
		}
	}

	// What these packages blocked may verify now, or defer on the new files.
	// One pass over the deferrals for the whole event.
	if (ExternalChange.IsValid())
	{
		ChangeQueue->RequeueBlockedBy(Seen, ExternalChange->GetDeferrals(), Now);
	}
}

bool UBlueprintAuditSubsystem::IsRelevantChange(const FAssetData& Asset) const
{
	const FString PackageName = Asset.PackageName.ToString();
	if (!FAuditFileUtils::IsAuditablePackage(PackageName))
	{
		// The handler already checked it for the load guard.
		return false;
	}
	if (Asset.FindTag(FBlueprintTags::GeneratedClassPath) || RunBlueprintClasses.Contains(Asset.AssetClassPath))
	{
		return true;
	}
	FStaleCheckEntry Unused;
	const EStaleCheckClassification Classification =
		FStaleCheckClassifier::TryMakeEntry(Asset, RunBlueprintClasses, RunDataAssetClasses, Unused);
	if (Classification == EStaleCheckClassification::Entry || Classification == EStaleCheckClassification::UnknownClass)
	{
		return true;
	}
	// Anything else (a redirector, a type on-save audits more widely) matters
	// only if it has an audit to refresh or delete.
	return IFileManager::Get().FileExists(*FAuditFileUtils::GetAuditOutputPath(PackageName));
}

bool UBlueprintAuditSubsystem::IsInitialRegistryScan()
{
	const IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
	return AssetRegistry == nullptr || AssetRegistry->IsLoadingAssets();
}

void UBlueprintAuditSubsystem::OnAssetRemoved(const FAssetData& AssetData)
{
	HandleRemovedPackage(AssetData.PackageName);
}

void UBlueprintAuditSubsystem::OnAssetRenamed(const FAssetData& AssetData, const FString& OldObjectPath)
{
	HandleRemovedPackage(FName(*FPackageName::ObjectPathToPackageName(OldObjectPath)));
}

void UBlueprintAuditSubsystem::HandleRemovedPackage(FName Package)
{
	bRegistryChangedSinceWalk.store(true, std::memory_order_relaxed);
	if (!ChangeQueue.IsValid() || !ensure(IsInGameThread()))
	{
		return;
	}

	const double Now = FPlatformTime::Seconds();
	ChangeQueue->SetWatching(CVarWatchExternalChanges.GetValueOnGameThread());
	const bool bScanning = IsInitialRegistryScan();
	if (!bScanning)
	{
		ChangeQueue->NoteRegistryEvent(Now);
	}
	// While scanning, the startup run and its sweep cover removals, unless
	// watching is off, which keeps the immediate delete it always had.
	if (bScanning && ChangeQueue->IsWatching())
	{
		return;
	}

	// No class test: the class of a Blueprint DataAsset can be gone with it.
	// An audit at the path is all that matters.
	const FString PackageName = Package.ToString();
	const bool bAuditExists = FAuditFileUtils::IsAuditablePackage(PackageName)
		&& IFileManager::Get().FileExists(*FAuditFileUtils::GetAuditOutputPath(PackageName));

	switch (ChangeQueue->OnPackageRemoved(Package, bAuditExists, Now))
	{
	case ERemovedAuditAction::DeleteNow:
		// Watching off. Unlike before PR5, the delete also supersedes a write
		// in flight for the package (DeleteAuditForPackage issues a new
		// generation), so that write cannot bring the audit back.
		DeleteAuditForPackage(Package, TEXT("removed"));
		break;
	case ERemovedAuditAction::Queue:
		UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: %s left the asset registry; its audit is checked in the next batch"), *PackageName);
		break;
	case ERemovedAuditAction::None:
		break;
	}

	if (ChangeQueue->IsWatching() && ExternalChange.IsValid())
	{
		ChangeQueue->RequeueBlockedBy(Package, ExternalChange->GetDeferrals(), Now);
	}
}

bool UBlueprintAuditSubsystem::OnChangeTick(float DeltaTime)
{
	// Reentrancy guard: if anything ticks the core ticker inside ReloadPackages
	// (a modal it raises, see IsInsideModalOrSlowTask), do nothing until it returns.
	if (!ChangeQueue.IsValid() || bReloadInProgress)
	{
		return true;
	}
	const double Now = FPlatformTime::Seconds();
	ChangeQueue->SetWatching(CVarWatchExternalChanges.GetValueOnGameThread());

	// Writes report back from workers: a landed one resets the package's
	// retries and settles its forced re-audit, a rejected one is another attempt.
	if (WriteState.IsValid())
	{
		for (const FName Package : WriteState->TakeLanded())
		{
			ChangeQueue->ClearRetries(Package);
			if (ForcedReaudit.IsValid())
			{
				ForcedReaudit->Resolve(Package);
			}
		}
		for (const FName Package : WriteState->TakeRequeue())
		{
			RequeueRetry(Package, TEXT("its audit write was rejected: the file changed, or the write failed"));
		}
	}
	// During runs too: the forced pass is a run, and its progress is saved as it goes.
	if (ForcedReaudit.IsValid())
	{
		ForcedReaudit->SavePendingIfDue(Now);
	}

	ProcessResolutions(Now);
	if (bReloadDismissRequested)
	{
		bReloadDismissRequested = false;
		// Dismiss after a Reload click still waiting (PIE, a modal) cancels it.
		bReloadRequested = false;
		ResetModalBlockClock();
		if (ShownReloadOffer.IsValid())
		{
			DismissedReloadPackages = TSet<FName>(ShownReloadOffer->Packages);
		}
		CloseReloadNotification(/*bResolved*/ false);
	}

	// The notification is left alone during a run; its deferrals are still moving.
	if (StaleCheckTickerHandle.IsValid() || StaleCheckPhase != EStaleCheckPhase::Idle)
	{
		return true;
	}

	if (bReauditRequested)
	{
		bReauditRequested = false;
		const int32 Parked = ChangeQueue->NumParked();
		ChangeQueue->ClearParked();
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Re-audit started%s"),
			Parked > 0 ? *FString::Printf(TEXT(", retrying %d set-aside asset(s)"), Parked) : TEXT(""));
		StartRun(EStaleCheckRunKind::Reaudit);
		return true;
	}

	if (TryProcessReloadRequest())
	{
		return true;
	}

	// Hashing starts after a quiet gap, or the cap; loads wait on their own rule.
	if (ChangeQueue->IsBatchDue(Now))
	{
		StartRun(EStaleCheckRunKind::Incremental);
		return true;
	}

	TryRunOwedSweep();
	WriteSkipReportIfChanged();
	RefreshReloadNotification(/*bForce*/ false);
	return true;
}

void UBlueprintAuditSubsystem::TryRunOwedSweep()
{
	if (!bSweepOwed)
	{
		return;
	}
	const double Now = FPlatformTime::Seconds();
	if (ChangeQueue.IsValid() && !ChangeQueue->CanRunOwedSweep(Now, SweepOwedSince, IsRegistryGathering()))
	{
		return;
	}
	UE_CLOG(ChangeQueue.IsValid() && !ChangeQueue->CanSweepNow(Now, IsRegistryGathering()), LogFathomUELink, Log,
		TEXT("Fathom: Running the orphan sweep after %.0f s without a quiet asset registry"), Now - SweepOwedSince);
	bSweepOwed = false;
	SweepOrphanedAuditFiles();
}

void UBlueprintAuditSubsystem::WriteSkipReportIfChanged()
{
	// Seeds from the registry handler land between runs; without this they
	// reach skipped.md only at the next run's Done.
	const uint32 SkipSetVersion = FAuditLoadGuard::GetSkipSetVersion();
	if (bSkipReportWritten && SkipSetVersion != WrittenSkipSetVersion)
	{
		FAuditLoadGuard::WriteSkipReport();
		FAuditFileUtils::WriteAuditManifest();
		WrittenSkipSetVersion = SkipSetVersion;
	}
}

bool UBlueprintAuditSubsystem::IsRegistryGathering()
{
	const IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
	if (AssetRegistry == nullptr)
	{
		return true;
	}
#if !UE_VERSION_OLDER_THAN(5, 6, 0)
	return AssetRegistry->IsGathering();
#else
	return AssetRegistry->IsLoadingAssets();
#endif
}

bool UBlueprintAuditSubsystem::TryProcessReloadRequest()
{
	if (!bReloadRequested)
	{
		return false;
	}
	if (!ExternalChange.IsValid() || !ChangeQueue.IsValid())
	{
		bReloadRequested = false;
		ResetModalBlockClock();
		return false;
	}
	// ReloadPackages loads and collects garbage: the load gate's conditions.
	// The request waits for them.
	FString NotSafeReason;
	if (!IsSafeToLoadAssetsNow(NotSafeReason))
	{
		return false;
	}
	bReloadRequested = false;
	ResetModalBlockClock();

	// Decided again now, with every candidate read: the offer may have
	// changed since it was shown, and a package dirtied since is never reloaded.
	const FReloadOffer Offer = ComputeReloadOffer(MAX_int64);
	TArray<UPackage*> ToReload;
	for (const FName Name : Offer.Packages)
	{
		UPackage* Package = FindPackage(nullptr, *Name.ToString());
		if (IsValid(Package) && !Package->IsDirty())
		{
			ToReload.Add(Package);
		}
	}
	if (ToReload.IsEmpty())
	{
		RefreshReloadNotification(/*bForce*/ true);
		return false;
	}

	UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Reloading %d asset(s) whose files changed on disk"), ToReload.Num());
	ReloadedByFathom.Reset();

	// Its loads join PR3b's reset set, like a run's.
	ExternalChange->BeginCapture();
	bReloadInProgress = true;
	bGModalBlockLogSuppressed = true;
	FText ReloadError;
	UPackageTools::ReloadPackages(ToReload, ReloadError, EReloadPackagesInteractionMode::Interactive);
	bReloadInProgress = false;
	bGModalBlockLogSuppressed = false;
	const FLoadCapture Capture = ExternalChange->EndCapture();
	// Replaced packages: never touched again.
	ToReload.Reset();
	// A click while the reload's progress dialog pumped Slate asked for this same reload.
	bReloadRequested = false;
	ResetModalBlockClock();

	PendingLoaderResets.Append(Capture.Packages);
	ReleaseRunLoaders();

	if (!ReloadError.IsEmpty())
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: %s"), *ReloadError.ToString());
		if (FSlateApplication::IsInitialized())
		{
			FNotificationInfo Info(ReloadError);
			Info.ExpireDuration = 8.0f;
			Info.bUseLargeFont = false;
			if (TSharedPtr<SNotificationItem> Item = FSlateNotificationManager::Get().AddNotification(Info))
			{
				Item->SetCompletionState(SNotificationItem::CS_Fail);
			}
		}
	}

	// Settled at the batch's PostBatchPostGC.
	TSet<FName> Reloaded = MoveTemp(ReloadedByFathom);
	ReloadedByFathom.Reset();
	const int32 Queued = ResolveReloadedPackages(Reloaded);
	UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Reloaded %d asset(s); re-checking %d audit(s)"), Reloaded.Num(), Queued);

	RefreshReloadNotification(/*bForce*/ true);
	return true;
}

void UBlueprintAuditSubsystem::OnPackageReloaded(EPackageReloadPhase Phase, FPackageReloadedEvent* Event)
{
	if (Phase == EPackageReloadPhase::PostPackageFixup)
	{
		// The event exists only when the new package loaded; it has the old name.
		if (Event != nullptr && Event->GetNewPackage() != nullptr)
		{
			ReloadedInBatch.Add(Event->GetNewPackage()->GetFName());
		}
	}
	else if (Phase == EPackageReloadPhase::PostBatchPostGC)
	{
		// The old packages are purged by now.
		(bReloadInProgress ? ReloadedByFathom : ReloadedSettled).Append(ReloadedInBatch);
		ReloadedInBatch.Reset();
	}
}

void UBlueprintAuditSubsystem::OnPostGarbageCollect()
{
	bGarbageCollected = true;
}

void UBlueprintAuditSubsystem::ProcessResolutions(double Now)
{
	if (!ExternalChange.IsValid() || !ChangeQueue.IsValid())
	{
		return;
	}

	// Reloaded by something else: the Content Browser, an in-editor source control operation.
	if (!ReloadedSettled.IsEmpty())
	{
		const TSet<FName> Reloaded = MoveTemp(ReloadedSettled);
		ReloadedSettled.Reset();
		ResolveReloadedPackages(Reloaded);
	}

	// Rare under RF_Standalone, but an unloaded blocking package's next load
	// reads its file, so what it blocked can be verified again.
	if (bGarbageCollected)
	{
		bGarbageCollected = false;
		TSet<FName> Gone;
		for (const TPair<FName, FDeferral>& Pair : ExternalChange->GetDeferrals())
		{
			const FName Blocking = Pair.Value.BlockingPackage.IsNone() ? Pair.Key : Pair.Value.BlockingPackage;
			if (!Gone.Contains(Blocking) && !IsValid(FindPackage(nullptr, *Blocking.ToString())))
			{
				Gone.Add(Blocking);
			}
		}
		if (!Gone.IsEmpty())
		{
			const int32 Requeued = ChangeQueue->RequeueResolved(Gone, ExternalChange->GetDeferrals(), Now);
			const TArray<FName> Cleared = ExternalChange->ClearDeferralsBlockedBy(Gone);
			for (const FName Package : Gone)
			{
				ReloadDiskChecks.Remove(Package);
			}
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: %d deferred audit(s) no longer blocked by a loaded package; %d queued for a re-check"),
				Cleared.Num(), Requeued);
		}
	}

	// A blocking package that went clean without a save (an undo, a revert):
	// the dependency-dirty deferrals it blocked may verify now. The deferrals
	// stay; the re-check replaces or clears them.
	if (!CleanedPackages.IsEmpty())
	{
		const TSet<FName> Cleaned = MoveTemp(CleanedPackages);
		CleanedPackages.Reset();
		// Only dependency-dirty deferrals: a changed or unverifiable one still
		// needs a reload, and a compile toggles dependents dirty and clean
		// again, which would otherwise requeue them for nothing.
		TMap<FName, FDeferral> DependencyDirty;
		for (const TPair<FName, FDeferral>& Pair : ExternalChange->GetDeferrals())
		{
			if (Pair.Value.Reason == EReauditDeferReason::DependencyDirty)
			{
				DependencyDirty.Add(Pair.Key, Pair.Value);
			}
		}
		const int32 Requeued = ChangeQueue->RequeueResolved(Cleaned, DependencyDirty, Now);
		UE_CLOG(Requeued > 0, LogFathomUELink, Verbose, TEXT("Fathom: %d deferred audit(s) queued for a re-check: a package they wait on has no unsaved changes now"),
			Requeued);
	}

	// Disk checks of packages that no longer block anything.
	if (!ReloadDiskChecks.IsEmpty())
	{
		TSet<FName> Blocking;
		for (const TPair<FName, FDeferral>& Pair : ExternalChange->GetDeferrals())
		{
			Blocking.Add(Pair.Value.BlockingPackage.IsNone() ? Pair.Key : Pair.Value.BlockingPackage);
		}
		for (auto It = ReloadDiskChecks.CreateIterator(); It; ++It)
		{
			if (!Blocking.Contains(It.Key()))
			{
				It.RemoveCurrent();
			}
		}
	}
}

void UBlueprintAuditSubsystem::OnPackageDirtyStateChanged(UPackage* Package)
{
	// Records only. Fired on whatever thread changed the flag; only the game
	// thread's changes are taken, which covers editor undo and revert.
	if (Package != nullptr && IsInGameThread() && !Package->IsDirty())
	{
		CleanedPackages.Add(Package->GetFName());
	}
}

int32 UBlueprintAuditSubsystem::ResolveReloadedPackages(const TSet<FName>& Reloaded)
{
	if (Reloaded.IsEmpty() || !ExternalChange.IsValid() || !ChangeQueue.IsValid())
	{
		return 0;
	}
	IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
	const UE::AssetRegistry::FDependencyQuery HardOnly(UE::AssetRegistry::EDependencyQuery::Hard);
	const TSet<FName> Recheck = ReloadOffer::PackagesToRecheck(Reloaded, ExternalChange->GetDeferrals(),
		[AssetRegistry, &HardOnly](FName Package, TArray<FName>& OutReferencers)
		{
			if (AssetRegistry != nullptr)
			{
				AssetRegistry->GetReferencers(Package, OutReferencers, UE::AssetRegistry::EDependencyCategory::Package, HardOnly);
			}
		},
		[](FName Package) { return FAuditFileUtils::IsAuditablePackage(Package.ToString()); });

	const int32 Queued = ChangeQueue->OnPackagesReloaded(Recheck, FPlatformTime::Seconds());
	// The resident copies match their files now; the deferrals are queued above.
	ExternalChange->ClearDeferralsBlockedBy(Reloaded);
	for (const FName Package : Reloaded)
	{
		ReloadDiskChecks.Remove(Package);
	}
	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: %d package(s) reloaded; %d queued for a re-check"), Reloaded.Num(), Queued);
	return Queued;
}

FReloadCandidateFacts UBlueprintAuditSubsystem::GetReloadCandidateFacts(FName Package) const
{
	FReloadCandidateFacts Facts;
	UPackage* const Found = FindPackage(nullptr, *Package.ToString());
	if (!IsValid(Found))
	{
		return Facts;
	}
	Facts.bResident = true;
	Facts.bDirty = Found->IsDirty();
	Facts.bReloadable = IsReloadablePackage(*Found);
	if (!Facts.bReloadable)
	{
		return Facts;
	}
	if (FAuditLoadGuard::IsUnloadable(Package.ToString()))
	{
		Facts.bLoadSafeOnDisk = false;
		return Facts;
	}
	if (const FAuditReloadDiskCheck* Cached = ReloadDiskChecks.Find(Package))
	{
		const FString Path = AuditIdentity::GetPackageFilePath(Found);
		const TOptional<FAuditFileStat> Stat = Path.IsEmpty() ? TOptional<FAuditFileStat>() : FAuditFileStat::Read(Path);
		if (Stat == Cached->Stat)
		{
			Facts.bLoadSafeOnDisk = Cached->bLoadSafe;
		}
	}
	return Facts;
}

bool UBlueprintAuditSubsystem::IsReloadablePackage(const UPackage& Package)
{
	// Project content only: engine and engine-plugin packages hold what
	// engine statics point at, and reloading them leaves those dangling.
	const FString Name = Package.GetName();
	if (!FAuditFileUtils::IsAuditablePackage(Name) || Package.HasAnyPackageFlags(PKG_CompiledIn) || Package.ContainsMap())
	{
		return false;
	}
	const FString Path = AuditIdentity::GetPackageFilePath(&Package);
	if (Path.IsEmpty() || !FAuditFileStat::Read(Path).IsSet())
	{
		return false;
	}
	// A rooted object is held by something outside the package's referencers,
	// which a reload cannot repoint. A world or level is a map, reloaded only
	// through the level editor, and an external (one file per actor) object
	// belongs to its level.
	bool bReloadable = true;
	ForEachObjectWithPackage(&Package, [&bReloadable](UObject* Object)
	{
		if (Object->IsRooted() || Object->IsA<UWorld>() || Object->IsA<ULevel>() || Object->IsPackageExternal())
		{
			bReloadable = false;
		}
		return bReloadable;
	});
	return bReloadable;
}

int64 UBlueprintAuditSubsystem::CheckReloadCandidateOnDisk(FName Package)
{
	FAuditReloadDiskCheck Check;
	UPackage* const Found = FindPackage(nullptr, *Package.ToString());
	const FString Path = IsValid(Found) ? AuditIdentity::GetPackageFilePath(Found) : FString();
	Check.Stat = Path.IsEmpty() ? TOptional<FAuditFileStat>() : FAuditFileStat::Read(Path);
	IAssetRegistry* const AssetRegistry = IAssetRegistry::Get();
	FString UnsafeImport;
	if (Check.Stat.IsSet() && AssetRegistry != nullptr)
	{
		// As a forced entry is read, without the hash, which nothing here
		// needs: the summary must be valid and the registry data present. A
		// file mid-write fails here and is read again once its stat moves.
		FAuditPackageReadOptions Options;
		Options.AssetRegistry = AssetRegistry;
		Options.PackageName = Package;
		Options.bSkipHash = true;
		const FAuditPackageReadResult Read = AuditPackageRead::ReadPackage(Path, Options);
		if (Read.Status == EAuditPackageReadStatus::Ok && Read.Disk.bHasPackageData && Read.Disk.Stat == *Check.Stat)
		{
			Check.bLoadSafe = Algo::AllOf(Read.Disk.Assets, [](const FAssetData& Asset)
			{
				return FAuditLoadGuard::IsLoadSafeBlueprintAsset(Asset);
			});
			// Fathom must not load it either.
			for (const FAssetData& Asset : Read.Disk.Assets)
			{
				FAuditLoadGuard::AddBrokenBlueprintSeed(*AssetRegistry, Asset);
			}
			// The reload loads what the file on disk imports, too.
			for (const FName Dependency : Read.Disk.Dependencies)
			{
				if (Check.bLoadSafe && FAuditLoadGuard::IsUnloadable(Dependency.ToString()))
				{
					Check.bLoadSafe = false;
					UnsafeImport = Dependency.ToString();
				}
			}
		}
	}
	UE_CLOG(!Check.bLoadSafe && UnsafeImport.IsEmpty(), LogFathomUELink, Log,
		TEXT("Fathom: Not offering to reload %s: its file on disk could not be read, or is not safe to load"), *Package.ToString());
	UE_CLOG(!UnsafeImport.IsEmpty(), LogFathomUELink, Log,
		TEXT("Fathom: Not offering to reload %s: its file on disk depends on %s, which is not safe to load"), *Package.ToString(), *UnsafeImport);
	const int64 Size = Check.Stat.IsSet() ? Check.Stat->Size : 0;
	ReloadDiskChecks.Add(Package, Check);
	return Size;
}

FReloadOffer UBlueprintAuditSubsystem::ComputeReloadOffer(int64 DiskReadByteBudget)
{
	const auto GetFacts = [this](FName Package) { return GetReloadCandidateFacts(Package); };
	FReloadOffer Offer = ReloadOffer::Compute(ExternalChange->GetDeferrals(), GetFacts);
	// Each candidate is read at most once per call: one whose stat moved
	// again stays unread, so it is not offered now, and a later refresh
	// retries it. At least one file per call, however large.
	TSet<FName> Read;
	bool bReadMore = true;
	while (bReadMore && !Offer.NeedsDiskRead.IsEmpty())
	{
		bReadMore = false;
		for (const FName Package : Offer.NeedsDiskRead)
		{
			if (Read.Contains(Package))
			{
				continue;
			}
			if (DiskReadByteBudget <= 0 && !Read.IsEmpty())
			{
				break;
			}
			DiskReadByteBudget -= FMath::Max<int64>(CheckReloadCandidateOnDisk(Package), 1);
			Read.Add(Package);
			bReadMore = true;
		}
		Offer = ReloadOffer::Compute(ExternalChange->GetDeferrals(), GetFacts);
	}
	return Offer;
}

void UBlueprintAuditSubsystem::ShowReloadNotification()
{
	DismissedReloadPackages.Reset();
	RefreshReloadNotification(/*bForce*/ true);
	UE_CLOG(!ReloadNotification.IsValid(), LogFathomUELink, Display, TEXT("Fathom: No asset needs a reload."));
}

void UBlueprintAuditSubsystem::RefreshReloadNotification(bool bForce)
{
	// Never without Slate. The subsystem does not run in commandlets or under
	// -unattended at all; this also covers -nullrhi.
	if (!ExternalChange.IsValid() || !FSlateApplication::IsInitialized())
	{
		return;
	}
	const double Now = FPlatformTime::Seconds();
	if (!bForce && Now - LastReloadNotificationRefresh < ReloadNotificationRefreshSeconds)
	{
		return;
	}
	LastReloadNotificationRefresh = Now;

	const FReloadOffer Offer = ComputeReloadOffer(ReloadDiskBytesPerRefresh);
	if (!Offer.NeedsDiskRead.IsEmpty())
	{
		// More to read: the next tick goes on, a few files at a time.
		LastReloadNotificationRefresh = 0.0;
	}
	if (!Offer.HasOffer())
	{
		DismissedReloadPackages.Reset();
		CloseReloadNotification(/*bResolved*/ true);
		return;
	}

	TSharedPtr<SNotificationItem> Item = ReloadNotification.Pin();
	if (!Item.IsValid() && Algo::AllOf(Offer.Packages, [this](FName Package) { return DismissedReloadPackages.Contains(Package); }))
	{
		// Dismissed: shown again only once another package needs a reload.
		return;
	}
	if (Item.IsValid() && ShownReloadOffer.IsValid() && *ShownReloadOffer == Offer)
	{
		return;
	}

	const FText Text = FText::Format(
		NSLOCTEXT("Fathom", "ReloadOfferText",
			"Fathom: {0} {0}|plural(one=asset is,other=assets are) loaded with content that changed on disk or cannot be verified."),
		Offer.Packages.Num());
	TArray<FText> Lines;
	Lines.Add(FText::Format(
		NSLOCTEXT("Fathom", "ReloadOfferWaiting", "{0} {0}|plural(one=audit stays,other=audits stay) out of date until reloaded."),
		Offer.NumWaitingOnOffered));
	if (Offer.NumWaitingOnDirty > 0)
	{
		Lines.Add(FText::Format(
			NSLOCTEXT("Fathom", "ReloadOfferDirty",
				"{0} more {0}|plural(one=waits,other=wait) on unsaved changes, which are never reloaded."),
			Offer.NumWaitingOnDirty));
	}
	if (!Offer.UnsafePackages.IsEmpty())
	{
		Lines.Add(FText::Format(
			NSLOCTEXT("Fathom", "ReloadOfferUnsafe",
				"{0} {0}|plural(one=asset is,other=assets are) not offered: the file on disk is not safe to load. See the Output Log."),
			Offer.UnsafePackages.Num()));
	}
	if (!Offer.NotReloadablePackages.IsEmpty())
	{
		Lines.Add(FText::Format(
			NSLOCTEXT("Fathom", "ReloadOfferNotReloadable",
				"{0} {0}|plural(one=asset is,other=assets are) not offered: maps, engine content and assets held by the engine are not reloaded in place. Restart the editor to load the change."),
			Offer.NotReloadablePackages.Num()));
	}
	const FText SubText = FText::Join(FText::FromString(TEXT("\n")), Lines);

	constexpr int32 MaxNamed = 5;
	TStringBuilder<512> Names;
	for (int32 Index = 0; Index < FMath::Min(Offer.Packages.Num(), MaxNamed); ++Index)
	{
		Names << TEXT("\n  ") << Offer.Packages[Index];
	}
	if (Offer.Packages.Num() > MaxNamed)
	{
		Names.Appendf(TEXT("\n  and %d more"), Offer.Packages.Num() - MaxNamed);
	}
	ReloadTooltip = FText::Format(
		NSLOCTEXT("Fathom", "ReloadTooltip",
			"Reload from disk, so Fathom can audit the revision on disk:{0}\n\n"
			"Open editors of these assets are closed first. Saving one of them instead overwrites the revision on disk with the loaded copy."),
		FText::FromString(Names.ToString()));

	if (Item.IsValid())
	{
		Item->SetText(Text);
		Item->SetSubText(SubText);
	}
	else
	{
		FNotificationInfo Info(Text);
		Info.SubText = SubText;
		Info.bFireAndForget = false;
		Info.ExpireDuration = 0.0f;
		Info.FadeOutDuration = 1.0f;
		Info.bUseLargeFont = false;
		Info.bUseThrobber = false;
		Info.bUseSuccessFailIcons = false;
		Info.WidthOverride = FOptionalSize(420.0f);
		// The buttons only set flags: OnChangeTick reloads, never the click,
		// since ReloadPackages pumps Slate through its slow tasks.
		Info.ButtonDetails.Add(FNotificationButtonInfo(
			NSLOCTEXT("Fathom", "ReloadButton", "Reload"),
			TAttribute<FText>::CreateWeakLambda(this, [this]() { return ReloadTooltip; }),
			FSimpleDelegate::CreateWeakLambda(this, [this]() { bReloadRequested = true; }),
			SNotificationItem::CS_Pending));
		Info.ButtonDetails.Add(FNotificationButtonInfo(
			NSLOCTEXT("Fathom", "DismissButton", "Dismiss"),
			NSLOCTEXT("Fathom", "DismissTooltip",
				"Hide this until another asset needs a reload, or until the Fathom.ShowReloadNotification console command. The audits stay out of date until the assets are reloaded or saved."),
			FSimpleDelegate::CreateWeakLambda(this, [this]() { bReloadDismissRequested = true; }),
			SNotificationItem::CS_Pending));
		Item = FSlateNotificationManager::Get().AddNotification(Info);
		if (!Item.IsValid())
		{
			return;
		}
		Item->SetCompletionState(SNotificationItem::CS_Pending);
		ReloadNotification = Item;
		DismissedReloadPackages.Reset();
	}
	ShownReloadOffer = MakeShared<FReloadOffer>(Offer);
}

void UBlueprintAuditSubsystem::CloseReloadNotification(bool bResolved)
{
	ShownReloadOffer.Reset();
	const TSharedPtr<SNotificationItem> Item = ReloadNotification.Pin();
	ReloadNotification.Reset();
	if (!Item.IsValid() || !FSlateApplication::IsInitialized())
	{
		return;
	}
	Item->SetCompletionState(bResolved ? SNotificationItem::CS_Success : SNotificationItem::CS_None);
	Item->Fadeout();
}

void UBlueprintAuditSubsystem::ApplyForcedReaudit(TArray<FStaleCheckEntry>& Entries, bool bFullRun)
{
	if (!ForcedReaudit.IsValid())
	{
		return;
	}
	if (bFullRun)
	{
		// Load-guard skips are candidates too: they stay pending until they load.
		TSet<FName> Candidates = RunLoadGuardSkipped;
		for (const FStaleCheckEntry& Entry : Entries)
		{
			Candidates.Add(FName(*Entry.PackageName));
		}
		// A pending package the list left out is dropped only when it is
		// gone: no source file, or no longer auditable. An unknown class or a
		// disabled plugin is a gap in this list, not a reason to forget it.
		ForcedReaudit->BeginFullRun(Candidates, [](FName Package)
		{
			const FString Name = Package.ToString();
			return !FAuditFileUtils::IsAuditablePackage(Name) || !FPackageName::DoesPackageExist(Name);
		});
		// Saved at once: from here a closed editor resumes the pass.
		ForcedReaudit->SavePendingIfDue(FPlatformTime::Seconds(), /*bForce*/ true);
	}
	int32 Forced = 0;
	for (FStaleCheckEntry& Entry : Entries)
	{
		if (ForcedReaudit->ShouldForce(FName(*Entry.PackageName)))
		{
			Entry.bForce = true;
			++Forced;
		}
	}
	if (Forced == 0)
	{
		return;
	}
	if (ForcedReaudit->IsPassIncomplete())
	{
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Forcing a re-audit of %d asset(s), once after an update"), Forced);
	}
	else
	{
		UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Re-auditing %d asset(s) the forced re-audit has not audited yet"), Forced);
	}
}

void UBlueprintAuditSubsystem::RequestReaudit()
{
	bReauditRequested = true;
	if (StaleCheckTickerHandle.IsValid())
	{
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Re-audit queued; it starts when the current audit finishes."));
	}
	else
	{
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Re-audit requested."));
	}
}

void UBlueprintAuditSubsystem::DeleteAuditIfSourceAbsent(FName Package)
{
	if (FExternalChangeQueue::ShouldDeleteAudit(StaleCheckWorker::SourceExists(Package.ToString())))
	{
		DeleteAuditForPackage(Package, TEXT("source absent"));
	}
}

void UBlueprintAuditSubsystem::DeleteAuditForPackage(FName Package, const TCHAR* Why)
{
	const FString PackageName = Package.ToString();
	if (ExternalChange.IsValid())
	{
		ExternalChange->ClearDeferral(Package);
	}
	if (ChangeQueue.IsValid())
	{
		ChangeQueue->Forget(Package);
	}
	if (ForcedReaudit.IsValid())
	{
		ForcedReaudit->Resolve(Package);
	}
	if (!FAuditFileUtils::IsAuditablePackage(PackageName))
	{
		return;
	}
	// A write still in flight must not bring the audit back, or create one.
	if (WriteState.IsValid())
	{
		WriteState->BeginGeneration(Package);
	}
	const FString AuditPath = FAuditFileUtils::GetAuditOutputPath(PackageName);
	if (!IFileManager::Get().FileExists(*AuditPath))
	{
		return;
	}
	FAuditFileUtils::DeleteAuditFile(AuditPath);
	if (StaleCheckPhase != EStaleCheckPhase::Idle)
	{
		++StaleDeletedCount;
	}
	UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Deleted the audit of %s (%s)"), *PackageName, Why);
	UE_LOG(LogFathomUELink, Verbose, TEXT("[reaudit] %s: deleted(%s)"), *PackageName, Why);
}

bool UBlueprintAuditSubsystem::StartRun(EStaleCheckRunKind Kind)
{
	if (StaleCheckTickerHandle.IsValid())
	{
		UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Not starting a stale check, one is already running"));
		return false;
	}

	// Incremental runs take their packages from the change queue.
	if (!ensure(Kind != EStaleCheckRunKind::Incremental || ChangeQueue.IsValid()))
	{
		return false;
	}

	RunKind = Kind;
	RunCancelFlag = MakeShared<std::atomic<bool>>(false);
	bRunCancelled = false;
	bRunListBuilt = false;
	ScannedCount = 0;
	// Reset here, not at BuildingList, so a run cancelled before its list
	// reports its own (empty) counts.
	StaleCheckStartTime = FPlatformTime::Seconds();
	StaleProcessIndex = 0;
	StaleReAuditedCount = 0;
	StaleFailedCount = 0;
	StaleSkippedCount = 0;
	StaleDeferredCount = 0;
	StaleRetryCount = 0;
	StaleDeletedCount = 0;
	RunSweepWorthyPackages.Reset();
	RunDeferredPackages.Reset();
	RunRetriedPackages.Reset();
	BenignRelinksAtRunStart = ExternalChange.IsValid() ? ExternalChange->GetNumBenignRelinks() : 0;
	bYieldingToCompilation = false;
	CompileYieldStartTime = 0.0;
	StaleCheckPhase = EStaleCheckPhase::WaitingForRegistry;
	StaleCheckTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateUObject(this, &UBlueprintAuditSubsystem::OnStaleCheckTick));
	return true;
}

bool UBlueprintAuditSubsystem::OnStaleCheckTick(float DeltaTime)
{
	switch (StaleCheckPhase)
	{
	case EStaleCheckPhase::WaitingForRegistry:
	{
		IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
		if (AssetRegistry.IsLoadingAssets())
		{
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Asset registry still loading, deferring stale check..."));
			return true; // keep ticking
		}

		StaleCheckPhase = EStaleCheckPhase::BuildingList;
		return true;
	}

	case EStaleCheckPhase::BuildingList:
	{
		StaleCheckStartTime = FPlatformTime::Seconds();
		ResetIdleGateForRun();
		if (ChangeQueue.IsValid())
		{
			ChangeQueue->BeginRunLoadWait();
		}
		PackagesSavedDuringRun.Reset();
		bRunListBuilt = true;

		// Summaries and registry dependencies cached by one run must not outlive it.
		if (WalkCache.IsValid())
		{
			WalkCache->Reset();
		}
		bOpenLoaderLocksFile = AuditIdentity::OpenLoaderLocksFile();
		// An optional module may have registered witness classes since the last end-load.
		if (ExternalChange.IsValid())
		{
			ExternalChange->SnapshotLateExtensionClasses();
		}

		IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();

		// Decide, before anything is loaded, which packages are fatal to touch.
		// The registry has finished scanning by this point.
		FAuditLoadGuard::Initialize(AssetRegistry);

		FStaleHashJob Job;
		if (RunKind == EStaleCheckRunKind::Incremental)
		{
			BuildIncrementalList(AssetRegistry, Job);
			ApplyForcedReaudit(Job.Entries, /*bFullRun*/ false);
			ScannedCount = Job.Entries.Num();
			UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Checking %d package(s) changed on disk"), ScannedCount);
		}
		else
		{
			// Initialize runs once per session, so a Blueprint synced since
			// with no generated class would otherwise be loaded and assert.
			if (RunKind == EStaleCheckRunKind::Reaudit)
			{
				FAuditLoadGuard::RescanBlueprintsAddOnly(AssetRegistry);
			}
			BuildStaleCheckList(AssetRegistry);
			ApplyForcedReaudit(StaleCheckEntries, /*bFullRun*/ true);
			Job.Entries = MoveTemp(StaleCheckEntries);
			StaleCheckEntries.Reset();
			ScannedCount = Job.Entries.Num();
			UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Stale check Phase 1 complete: %d assets to check"), ScannedCount);
		}

		// Dispatch Phase 2 to a background thread: hash comparison
		Phase2Future = Async(EAsyncExecution::ThreadPool,
			[Job = MoveTemp(Job), bCancel = RunCancelFlag.ToSharedRef(), Registry = &AssetRegistry]() mutable
			{
				return StaleCheckWorker::ComputeStaleEntries(MoveTemp(Job), MoveTemp(bCancel), Registry);
			});

		StaleCheckPhase = EStaleCheckPhase::BackgroundHash;
		return true;
	}

	case EStaleCheckPhase::BackgroundHash:
	{
		if (!Phase2Future.IsReady())
		{
			return true; // keep polling
		}

		FStaleHashResult HashResult = Phase2Future.Get();
		StaleEntries = MoveTemp(HashResult.StaleEntries);
		StaleProcessIndex = 0;
		AssetsSinceGC = 0;
		TickFrameCounter = 0;

		// A partial list must not be processed or swept as if it were complete.
		if (HashResult.bCancelled || bRunCancelled)
		{
			// Removals must still delete, cancelled or not; the batch is gone.
			for (const FName Package : HashResult.MissingPackages)
			{
				DeleteAuditIfSourceAbsent(Package);
			}
			UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Stale check cancelled while hashing"));
			bRunCancelled = true;
			StaleEntries.Reset();
			StaleCheckPhase = EStaleCheckPhase::Done;
			return true;
		}

		HandleHashSideResults(FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get(), HashResult);

		if (RunKind == EStaleCheckRunKind::Incremental)
		{
			UE_LOG(LogFathomUELink, Log, TEXT("Fathom: %d changed asset(s) to re-audit"), StaleEntries.Num());
		}
		else
		{
			UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Stale check Phase 2 complete: %d stale asset(s) to re-audit"), StaleEntries.Num());
		}

		if (StaleEntries.Num() == 0)
		{
			StaleCheckPhase = EStaleCheckPhase::Done;
			return true;
		}

		if (StaleEntries.Num() >= ProgressNotificationThreshold)
		{
			BeginProgressNotification(StaleEntries.Num());
		}

		StaleCheckPhase = EStaleCheckPhase::ProcessingStale;
		return true;
	}

	case EStaleCheckPhase::ProcessingStale:
	{
		// Nothing below this point may run while the engine has loads of its own
		// in flight. See IsSafeToLoadAssetsNow.
		if (!WaitForEditorIdle())
		{
			return true;
		}

		// Nor while the engine is still compiling assets. See ShouldYieldToAssetCompilation.
		if (ShouldYieldToAssetCompilation())
		{
			return true;
		}

		// Nor while files are still arriving: a sync in progress shows up as
		// registry events. Loading mid-sync after the cap is contained by the
		// stat brackets, the tail-tag check and ExpectedHash.
		if (ChangeQueue.IsValid())
		{
			const double Now = FPlatformTime::Seconds();
			const bool bWasBypassed = ChangeQueue->IsLoadWaitBypassed();
			if (!ChangeQueue->CanLoad(Now))
			{
				if (Now - LastQuietLogTime >= IdleLogIntervalSeconds)
				{
					LastQuietLogTime = Now;
					UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Deferring audit loads, the asset registry reported changes %.1fs ago."),
						ChangeQueue->SecondsSinceEvent(Now));
				}
				return true;
			}
			if (!bWasBypassed && ChangeQueue->IsLoadWaitBypassed())
			{
				UE_LOG(LogFathomUELink, Log, TEXT("Fathom: The asset registry has not been quiet for %.0fs; loading anyway."),
					FExternalChangeQueue::LoadQuietCapSeconds);
			}
		}

		// Pace one entry every Nth tick. LoadObject is the indivisible hitch unit;
		// spacing keeps each individual frame freeze short and gives the editor
		// breathing room between hitches. Returning to the ticker between entries
		// is also what lets the engine tick drain FAssetCompilingManager, so this
		// pacing is load-bearing, not just cosmetic.
		if (++TickFrameCounter < FramesPerStaleEntry)
		{
			return true;
		}
		TickFrameCounter = 0;

		ProcessSingleStaleEntry(StaleEntries[StaleProcessIndex]);
		++StaleProcessIndex;

		UpdateProgressNotification();
		MaybeCollectGarbage();

		if (StaleProcessIndex >= StaleEntries.Num())
		{
			StaleCheckPhase = EStaleCheckPhase::Done;
		}

		return true;
	}

	case EStaleCheckPhase::Done:
	{
		EndProgressNotification();

		// PR3b, once for the whole run, cancelled or not.
		ReleaseRunLoaders();

		const double Elapsed = FPlatformTime::Seconds() - StaleCheckStartTime;
		const int32 BenignRelinks = ExternalChange.IsValid() ? ExternalChange->GetNumBenignRelinks() - BenignRelinksAtRunStart : 0;
		const bool bFullRun = RunKind != EStaleCheckRunKind::Incremental;
		const bool bQuietIncremental = !bFullRun && StaleReAuditedCount + StaleDeletedCount + StaleDeferredCount == 0;
		const FString Summary = FString::Printf(
			TEXT("%d scanned, %d queued for re-audit, %d skipped, %d deferred, %d to retry, %d deleted, %d failed in %.2fs (%d benign relink(s))"),
			ScannedCount, StaleReAuditedCount, StaleSkippedCount, StaleDeferredCount, StaleRetryCount, StaleDeletedCount, StaleFailedCount,
			Elapsed, BenignRelinks);
		const TCHAR* RunName = RunKind == EStaleCheckRunKind::Startup ? TEXT("Stale check")
			: RunKind == EStaleCheckRunKind::Reaudit ? TEXT("Re-audit") : TEXT("External change re-audit");
		if (bQuietIncremental)
		{
			// A self-save, or a sync of nothing audited: not worth the Output Log.
			UE_LOG(LogFathomUELink, Log, TEXT("Fathom: %s complete: %s"), RunName, *Summary);
		}
		else
		{
			UE_LOG(LogFathomUELink, Display, TEXT("Fathom: %s complete: %s"), RunName, *Summary);
		}
		if (StaleDeferredCount > 0)
		{
			UE_LOG(LogFathomUELink, Display,
				TEXT("Fathom: %d audit(s) wait on loaded assets whose content changed on disk or cannot be verified. Reloading those assets (Fathom's notification offers it) re-audits them; saving them overwrites the revision on disk."),
				StaleDeferredCount);
		}
		const auto LogPackageList = [](const TCHAR* What, const TArray<FName>& Packages)
		{
			constexpr int32 MaxListed = 10;
			if (Packages.IsEmpty())
			{
				return;
			}
			TStringBuilder<512> List;
			for (int32 Index = 0; Index < FMath::Min(Packages.Num(), MaxListed); ++Index)
			{
				List << (Index > 0 ? TEXT(", ") : TEXT("")) << Packages[Index];
			}
			if (Packages.Num() > MaxListed)
			{
				List.Appendf(TEXT(" and %d more"), Packages.Num() - MaxListed);
			}
			UE_LOG(LogFathomUELink, Log, TEXT("Fathom: %s: %s"), What, List.ToString());
		};
		LogPackageList(TEXT("Deferred"), RunDeferredPackages);
		LogPackageList(TEXT("Left to retry"), RunRetriedPackages);

		// A cancelled run's list was partial, so it owes no sweep. A small
		// incremental batch is not worth a walk of every audit. The sweep
		// itself waits for a quiet registry: see TryRunOwedSweep.
		if (!bRunCancelled && (bFullRun || RunSweepWorthyPackages.Num() >= IncrementalSweepThreshold))
		{
			if (!bSweepOwed)
			{
				SweepOwedSince = FPlatformTime::Seconds();
			}
			bSweepOwed = true;
			TryRunOwedSweep();
			UE_CLOG(bSweepOwed, LogFathomUELink, Log, TEXT("Fathom: Orphan sweep postponed until the asset registry is quiet (at most %.0f s)"),
				FExternalChangeQueue::SweepOwedCapSeconds);
		}
		if (!bRunCancelled && bFullRun)
		{
			AuditWrite::SweepStaleTempFiles(
				FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("Fathom")), FTimespan::FromMinutes(10.0));
		}

		// Tell the user what was left out, and why. A silently absent audit file
		// is indistinguishable from a Fathom bug. An incremental run rewrites
		// both only when the skip set changed.
		// A run cancelled before its list never initialized the load guard,
		// and would write an empty report over the last one.
		const uint32 SkipSetVersion = FAuditLoadGuard::GetSkipSetVersion();
		if (bRunListBuilt && (bFullRun || SkipSetVersion != WrittenSkipSetVersion))
		{
			FAuditLoadGuard::WriteSkipReport();
			FAuditFileUtils::WriteAuditManifest();
			WrittenSkipSetVersion = SkipSetVersion;
			bSkipReportWritten = true;
		}

		// The forced re-audit is done once a full run gets through it
		// uncancelled; what it left stays pending for later runs.
		if (ForcedReaudit.IsValid())
		{
			const bool bWasIncomplete = ForcedReaudit->IsPassIncomplete();
			if (bFullRun && bRunListBuilt && ForcedReaudit->CompleteFullRun(bRunCancelled, FPlatformTime::Seconds()))
			{
				UE_LOG(LogFathomUELink, Display, TEXT("Fathom: The forced re-audit after the update is complete; %d asset(s) are left for later runs."),
					ForcedReaudit->NumPending());
			}
			else if (bFullRun && bWasIncomplete && bRunCancelled)
			{
				UE_LOG(LogFathomUELink, Display, TEXT("Fathom: The forced re-audit was cancelled; the next full audit resumes it with the assets it had left."));
			}
			ForcedReaudit->SavePendingIfDue(FPlatformTime::Seconds(), /*bForce*/ true);
		}

		// Clean up state
		StaleCheckEntries.Empty();
		StaleEntries.Empty();
		StaleCheckPhase = EStaleCheckPhase::Idle;
		ResetModalBlockClock();
		StaleCheckTickerHandle.Reset();
		return false; // unregister ticker
	}

	default:
		// Unregistering here must also free StartRun for the next run.
		StaleCheckPhase = EStaleCheckPhase::Idle;
		StaleCheckTickerHandle.Reset();
		return false;
	}
}

bool UBlueprintAuditSubsystem::IsPlayInEditorActive()
{
	return GEditor != nullptr && GEditor->PlayWorld != nullptr;
}

void UBlueprintAuditSubsystem::ResetModalBlockClock()
{
	GModalBlockedSince = 0.0;
	bGModalBlockLogged = false;
}

bool UBlueprintAuditSubsystem::IsInsideModalOrSlowTask(FString* OutReason)
{
	// Some engine code ticks the core ticker from inside a modal or a long
	// operation: the source control submit dialog's widget tick
	// (SSourceControlSubmit.cpp), material baking (MaterialBakingModule.cpp)
	// and HLOD builds (HierarchicalLOD.cpp). OnChangeTick and the run's
	// ticker then run nested in that frame, mid-operation.
	FString Reason;
	if (FSlateApplication::IsInitialized() && FSlateApplication::Get().GetActiveModalWindow().IsValid())
	{
		Reason = TEXT("a modal window is open");
	}
	else if (GWarn != nullptr && !GWarn->GetScopeStack().IsEmpty())
	{
		const FSlowTask* Top = GWarn->GetScopeStack().Last();
		Reason = Top != nullptr && !Top->DefaultMessage.IsEmpty()
			? FString::Printf(TEXT("a slow task is running (\"%s\")"), *Top->DefaultMessage.ToString())
			: FString(TEXT("a slow task is running"));
	}

	if (Reason.IsEmpty())
	{
		GModalBlockedSince = 0.0;
		bGModalBlockLogged = false;
		return false;
	}
	const double Now = FPlatformTime::Seconds();
	if (GModalBlockedSince == 0.0)
	{
		GModalBlockedSince = Now;
	}
	else if (!bGModalBlockLogged && !bGModalBlockLogSuppressed && Now - GModalBlockedSince >= ModalOrSlowTaskLogSeconds)
	{
		bGModalBlockLogged = true;
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Audit loads and reloads have waited %.0f s: %s. They resume once it closes."),
			Now - GModalBlockedSince, *Reason);
	}
	if (OutReason != nullptr)
	{
		*OutReason = MoveTemp(Reason);
	}
	return true;
}

bool UBlueprintAuditSubsystem::IsSafeToLoadAssetsNow(FString& OutReason)
{
	const float ForceNotIdlePeriod = CVarDebugForceNotIdlePeriod.GetValueOnGameThread();
	if (ForceNotIdlePeriod > 0.0f && FMath::Fmod(FPlatformTime::Seconds(), 2.0 * ForceNotIdlePeriod) < ForceNotIdlePeriod)
	{
		OutReason = TEXT("Fathom.Audit.Debug.ForceNotIdlePeriod is set");
		return false;
	}

	if (IsPlayInEditorActive())
	{
		OutReason = TEXT("a PIE session is running");
		return false;
	}

	if (IsInsideModalOrSlowTask(&OutReason))
	{
		return false;
	}

	if (IsAsyncLoading())
	{
		OutReason = TEXT("async loading is in flight");
		return false;
	}

	if (UE::GetIsEditorLoadingPackage())
	{
		OutReason = TEXT("the editor is loading a package");
		return false;
	}

	if (IsGarbageCollecting())
	{
		OutReason = TEXT("garbage collection is running");
		return false;
	}

	OutReason.Reset();
	return true;
}

bool UBlueprintAuditSubsystem::WaitForEditorIdle()
{
	const double Now = FPlatformTime::Seconds();

	// Never bypassed: PIE always ends, and so does a modal or slow task, from
	// whose nested tick a load is exactly what the gate exists to prevent.
	// The bypass covers only async loading, editor package loads and GC.
	FString BlockReason;
	if (IsPlayInEditorActive())
	{
		BlockReason = TEXT("a PIE session is running");
	}
	if (!BlockReason.IsEmpty() || IsInsideModalOrSlowTask(&BlockReason))
	{
		EditorIdleSince = 0.0;
		IdleWaitStartTime = Now;
		if (Now - LastIdleLogTime >= IdleLogIntervalSeconds)
		{
			LastIdleLogTime = Now;
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Deferring audit loads, %s."), *BlockReason);
		}
		return false;
	}

	if (bIdleGateBypassed)
	{
		return true;
	}

	if (IdleWaitStartTime == 0.0)
	{
		IdleWaitStartTime = Now;
	}

	FString Reason;
	if (!IsSafeToLoadAssetsNow(Reason))
	{
		EditorIdleSince = 0.0;

		// PIE, modals and slow tasks returned above without burning the
		// give-up budget. What is left (async loading, an editor package
		// load, GC) can wedge, so the budget bypasses only those.
		if (Now - IdleWaitStartTime >= GetMaxIdleWaitSeconds())
		{
			bIdleGateBypassed = true;
			UE_LOG(LogFathomUELink, Warning,
				TEXT("Fathom: The editor has not gone idle after %.0fs (%s). Proceeding with the audit anyway. ")
				TEXT("If this crashes, the asset is named in Saved/Fathom/quarantine.txt and skipped next launch."),
				GetMaxIdleWaitSeconds(), *Reason);
			return true;
		}

		if (Now - LastIdleLogTime >= IdleLogIntervalSeconds)
		{
			LastIdleLogTime = Now;
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Deferring audit loads, %s."), *Reason);
		}
		return false;
	}

	if (EditorIdleSince == 0.0)
	{
		EditorIdleSince = Now;
	}

	if (Now - EditorIdleSince < IdleSettleSeconds)
	{
		return false;
	}

	// The give-up budget covers one continuous wait, not the whole run. Without
	// this reset every short wait between entries added to the same total, and a
	// long run bypassed the gate for good once that total passed the cap.
	IdleWaitStartTime = 0.0;
	return true;
}

void UBlueprintAuditSubsystem::ResetIdleGateForRun()
{
	IdleWaitStartTime = 0.0;
	EditorIdleSince = 0.0;
	LastIdleLogTime = 0.0;
	bIdleGateBypassed = false;
}

double UBlueprintAuditSubsystem::GetMaxIdleWaitSeconds()
{
	const float Override = CVarDebugMaxIdleWaitSeconds.GetValueOnGameThread();
	return Override > 0.0f ? static_cast<double>(Override) : DefaultMaxIdleWaitSeconds;
}

void UBlueprintAuditSubsystem::BuildStaleCheckList(IAssetRegistry& AssetRegistry)
{
	StaleCheckEntries.Reset();
	RunLoadGuardSkipped.Reset();

	// Kept for the run: Phase 3 classifies each stale entry again from its disk data.
	RunBlueprintClasses.Reset();
	RunDataAssetClasses.Reset();
	FStaleCheckClassifier::GetClassSets(AssetRegistry, RunBlueprintClasses, RunDataAssetClasses);
	const TSet<FTopLevelAssetPath>& BlueprintClasses = RunBlueprintClasses;
	const TSet<FTopLevelAssetPath>& DataAssetClasses = RunDataAssetClasses;

	// The candidates are the same per-type queries the list has always used, in
	// the same order; the classifier makes every decision.
	TArray<FAssetData> Candidates;
	const auto AddByClass = [&AssetRegistry, &Candidates](const UClass* Class, bool bSearchSubClasses)
	{
		TArray<FAssetData> ClassAssets;
		AssetRegistry.GetAssetsByClass(Class->GetClassPathName(), ClassAssets, bSearchSubClasses);
		Candidates.Append(MoveTemp(ClassAssets));
	};
	AddByClass(UBlueprint::StaticClass(), true);
	AddByClass(UDataTable::StaticClass(), false);
	AddByClass(UDataAsset::StaticClass(), true);
	AddByClass(UUserDefinedStruct::StaticClass(), false);
	AddByClass(UMaterial::StaticClass(), false);
	AddByClass(UMaterialInstanceConstant::StaticClass(), false);
	AddByClass(UBehaviorTree::StaticClass(), false);

	for (const FAuditExtensionRegistry::FExtension& Ext : FAuditExtensionRegistry::Get().GetExtensions())
	{
		if (Ext.GatherStaleCheckCandidates)
		{
			Ext.GatherStaleCheckCandidates(AssetRegistry, Candidates);
		}
	}

	// An extension type can also be a DataAsset, so the same asset can be a
	// candidate twice. Only a shortcut: DedupeByPackage collapses duplicates anyway.
	TSet<FSoftObjectPath> Seen;
	Seen.Reserve(Candidates.Num());
	for (const FAssetData& Asset : Candidates)
	{
		bool bAlreadySeen = false;
		Seen.Add(Asset.GetSoftObjectPath(), &bAlreadySeen);
		if (bAlreadySeen)
		{
			continue;
		}

		FStaleCheckEntry Entry;
		if (FStaleCheckClassifier::TryMakeEntry(Asset, BlueprintClasses, DataAssetClasses, Entry) == EStaleCheckClassification::Entry)
		{
			StaleCheckEntries.Add(MoveTemp(Entry));
		}
	}

	const int32 DuplicateCount = FStaleCheckClassifier::DedupeByPackage(StaleCheckEntries);
	if (DuplicateCount > 0)
	{
		UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: %d asset(s) share a package with another; one audit per package"), DuplicateCount);
	}

	// Filter once, after extensions have contributed, so every auditor is
	// covered whether or not it checked for itself.
	FilterUnloadableStaleEntries();
}

void UBlueprintAuditSubsystem::FilterUnloadableStaleEntries()
{
	const int32 BeforeCount = StaleCheckEntries.Num();
	if (BeforeCount == 0)
	{
		return;
	}

	StaleCheckEntries.RemoveAll([this](const FStaleCheckEntry& Entry)
	{
		if (!FAuditLoadGuard::IsUnloadable(Entry.PackageName))
		{
			return false;
		}
		RunLoadGuardSkipped.Add(FName(*Entry.PackageName));
		return true;
	});

	const int32 RemovedCount = BeforeCount - StaleCheckEntries.Num();
	if (RemovedCount > 0)
	{
		// Log the blast radius explicitly: one broken asset can taint a large
		// share of a project, and losing that much coverage should be visible.
		UE_LOG(LogFathomUELink, Warning,
			TEXT("Fathom: Excluding %d of %d asset(s) (%.1f%%) from the audit because they cannot be safely loaded. ")
			TEXT("See Saved/Fathom/skipped.md."),
			RemovedCount, BeforeCount, 100.0f * RemovedCount / BeforeCount);
	}
}

void UBlueprintAuditSubsystem::ProcessSingleStaleEntry(const FStaleCheckEntry& StaleEntry)
{
	// A copy: the load swaps in the asset as read from disk.
	FStaleCheckEntry Entry = StaleEntry;
	const FString PackageName = Entry.PackageName;
	const FName PackageFName(*PackageName);

	// Cover the gather passes too, not just the load. A crash anywhere in here
	// repeats on every editor launch, and the quarantine is what breaks the loop.
	const FScopedAuditBreadcrumb Breadcrumb(PackageName);

	// Saved since Phase 2 hashed it: on-save has audited, or is auditing, the
	// new file. Dispatching here would supersede that write with one that then
	// fails its hash check, leaving nothing written.
	if (PackagesSavedDuringRun.Contains(FName(*PackageName)))
	{
		UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Skipping re-audit of %s, it was saved during the run"), *PackageName);
		++StaleSkippedCount;
		return;
	}

	// Unsaved edits: loading returns the in-memory object, whose content does
	// not match the file the serializer hashes. The next save audits it.
	if (const UPackage* Existing = FindPackage(nullptr, *PackageName); Existing != nullptr && Existing->IsDirty())
	{
		UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Skipping re-audit of %s, it has unsaved changes. Saving it audits it."), *PackageName);
		++StaleSkippedCount;
		return;
	}

	if (!ensure(ExternalChange.IsValid() && WalkCache.IsValid()))
	{
		return;
	}

	const auto SkipForLoadGuard = [this, &PackageName](FName Blocking)
	{
		UE_LOG(LogFathomUELink, Log, TEXT("Fathom: Skipping re-audit of %s, it cannot be safely loaded%s. See Saved/Fathom/skipped.md."),
			*PackageName, Blocking.IsNone() ? TEXT("") : *FString::Printf(TEXT(" (it hard-references %s)"), *Blocking.ToString()));
		UE_LOG(LogFathomUELink, Verbose, TEXT("[reaudit] %s: skipped(load-guard)"), *PackageName);
		++StaleSkippedCount;
	};

	// What the file holds now decides what to load: the registry's asset can
	// be out of date, or under the name the file was saved with.
	if (Entry.Disk.IsValid() && Entry.Disk->bHasPackageData && Entry.Disk->Summary.bValid)
	{
		FStaleCheckEntry DiskEntry;
		const EDiskPackageVerdict Verdict = FStaleCheckClassifier::ClassifyDiskPackage(Entry.Disk->Assets,
			/*bSourceExists*/ true, RunBlueprintClasses, RunDataAssetClasses, DiskEntry);
		// The delete rule: only a redirector (or an absent source) deletes.
		if (FExternalChangeQueue::ShouldDeleteAudit(/*bSourceExists*/ true, Verdict))
		{
			DeleteAuditForPackage(PackageFName, TEXT("now a redirector"));
			return;
		}
		switch (Verdict)
		{
		case EDiskPackageVerdict::Load:
		case EDiskPackageVerdict::Delete:
			break;
		case EDiskPackageVerdict::NotAudited:
			// Never a delete: on-save audits a wider set than the stale check
			// classifies. Nothing to load either.
			++StaleSkippedCount;
			if (ChangeQueue.IsValid())
			{
				ChangeQueue->ClearRetries(PackageFName);
			}
			// Nothing to audit, so nothing owed.
			if (ForcedReaudit.IsValid())
			{
				ForcedReaudit->Resolve(PackageFName);
			}
			UE_LOG(LogFathomUELink, Verbose, TEXT("[reaudit] %s: skipped(not-audited)"), *PackageName);
			return;
		case EDiskPackageVerdict::Retry:
			NoteRetry(PackageFName, TEXT("its file on disk has no assets, or a class not known yet"));
			return;
		}
		Entry.SetAsset(DiskEntry.Asset);
		Entry.AssetType = DiskEntry.AssetType;
	}

	// Steps 1-4: the read, the entry's identity if it is resident, and the
	// dependency walk.
	if (bRegistryChangedSinceWalk.exchange(false, std::memory_order_relaxed))
	{
		WalkCache->InvalidateRegistry();
	}
	FReauditGateInputs GateInputs(*ExternalChange, IAssetRegistry::GetChecked(), *WalkCache);
	GateInputs.bOpenLoaderLocksFile = bOpenLoaderLocksFile;
	const FReauditGateResult Gate = ReauditGate::CheckBeforeLoad(Entry, GateInputs);
	switch (Gate.Outcome)
	{
	case EReauditGateOutcome::Retry:
		NoteRetry(PackageFName, Gate.RetryReason);
		return;
	case EReauditGateOutcome::SkippedLoadGuard:
		SkipForLoadGuard(Gate.SkippedPackage);
		return;
	case EReauditGateOutcome::Deferred:
		// Bug 4: auditing here would stamp the resident content with the new
		// file's hash. It stays stale until the package is reloaded or saved.
		ExternalChange->RecordDeferral(PackageFName, Gate.Deferral);
		++StaleDeferredCount;
		RunDeferredPackages.Add(PackageFName);
		UE_LOG(LogFathomUELink, Verbose, TEXT("[reaudit] %s: deferred(%s, %s)"),
			*PackageName, LexToString(Gate.Deferral.Reason), *Gate.Deferral.BlockingPackage.ToString());
		return;
	case EReauditGateOutcome::Proceed:
		break;
	}

	// 5. The one load site for every entry, extensions included: they gather
	// through TryAuditSavedObject. Bracketed by stats, and with the end-loads
	// it causes captured.
	const TOptional<FAuditFileStat> PreStat = FAuditFileStat::Read(Entry.SourcePath);
	if (PreStat != Entry.Stat)
	{
		NoteRetry(PackageFName, TEXT("its file changed before the load"));
		return;
	}
	bool bSkipped = false;
	ExternalChange->BeginCapture();
	UObject* const Loaded = FAuditLoadGuard::TryLoadAuditableAsset(Entry.Asset, &bSkipped);
	const FLoadCapture Capture = ExternalChange->EndCapture();
	const TOptional<FAuditFileStat> PostStat = FAuditFileStat::Read(Entry.SourcePath);

	// PR3b: whatever happens below, the files this load opened are released
	// with the rest of the run's.
	PendingLoaderResets.Append(Capture.Packages);

	if (bSkipped)
	{
		SkipForLoadGuard(NAME_None);
		return;
	}
	if (!Loaded)
	{
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: Failed to load %s for re-audit"), *PackageName);
		NoteRetry(PackageFName, TEXT("its load failed"));
		return;
	}

	// A file that moved during its own load leaves memory unverifiable: the
	// witness the load recorded may describe another revision.
	UPackage* const LoadedPackage = Loaded->GetPackage();
	const bool bLoadedNow = Capture.Packages.Contains(TWeakObjectPtr<UPackage>(LoadedPackage));
	const FWitnessLookup LoadedRecord = ExternalChange->FindRecord(LoadedPackage);
	const bool bWitnessMatchesFile = LoadedRecord.Record != nullptr && LoadedRecord.Record->Stat == *PreStat;
	if (PostStat != PreStat || (bLoadedNow && !bWitnessMatchesFile))
	{
		if (bLoadedNow)
		{
			ExternalChange->MarkRelinked(LoadedPackage);
		}
		NoteRetry(PackageFName, TEXT("its file changed during the load"));
		return;
	}

	// 6. End-loads fire inside the load's flush, so a dependency the load
	// relinked or that changed meanwhile is visible now.
	FString RevalidateReason;
	if (!ReauditGate::RevalidateAfterLoad(Gate, Capture, *ExternalChange, RevalidateReason))
	{
		NoteRetry(PackageFName, RevalidateReason);
		return;
	}

	// 7. The object on-save would pick, which need not be the entry's asset.
	UObject* Audited = nullptr;
	TOptional<FAuditWriteTask> Task = MakeWriteTaskForPackage(LoadedPackage, Audited);
	if (!Task.IsSet())
	{
		++StaleFailedCount;
		UE_LOG(LogFathomUELink, Warning, TEXT("Fathom: No auditor for stale asset %s (type %d)"),
			*Entry.Asset.GetObjectPathString(), static_cast<int32>(Entry.AssetType));
		// No later run can audit it either; forcing it every launch would only re-read it.
		if (ForcedReaudit.IsValid())
		{
			ForcedReaudit->Resolve(PackageFName);
		}
		return;
	}
	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Re-auditing %s"), *Audited->GetPathName());

	// The audit is only valid for the file Phase 2 hashed. If the file has
	// changed since, its stat or the serializer's Hash: line no longer matches
	// and the write is dropped; a later run picks the asset up again.
	// Retries reset once the write lands (OnChangeTick), not here: a write
	// that keeps failing must still park.
	DispatchWrite(MoveTemp(*Task), Entry.CurrentHash, Entry.SourcePath, PreStat);
	++StaleReAuditedCount;
	ExternalChange->ClearDeferral(PackageFName);
	UE_LOG(LogFathomUELink, Verbose, TEXT("[reaudit] %s: audited"), *PackageName);
}

void UBlueprintAuditSubsystem::NoteRetry(FName Package, const FString& Reason)
{
	++StaleRetryCount;
	RunRetriedPackages.Add(Package);
	RequeueRetry(Package, Reason);
}

void UBlueprintAuditSubsystem::RequeueRetry(FName Package, const FString& Reason)
{
	if (!ChangeQueue.IsValid())
	{
		return;
	}
	const FRetryOutcome Outcome = ChangeQueue->NoteRetry(Package, FPlatformTime::Seconds());
	if (Outcome.bAlreadyParked)
	{
		UE_LOG(LogFathomUELink, Verbose, TEXT("[reaudit] %s: parked(%s)"), *Package.ToString(), *Reason);
		return;
	}
	if (Outcome.bParked)
	{
		UE_LOG(LogFathomUELink, Log,
			TEXT("Fathom: Setting aside the re-audit of %s after %d attempts: %s. A change to the file, or Fathom.Reaudit, tries again."),
			*Package.ToString(), Outcome.Attempt, *Reason);
		UE_LOG(LogFathomUELink, Verbose, TEXT("[reaudit] %s: parked(%s)"), *Package.ToString(), *Reason);
		return;
	}
	UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Re-audit of %s left for the next batch: %s"), *Package.ToString(), *Reason);
	UE_LOG(LogFathomUELink, Verbose, TEXT("[reaudit] %s: retry(%d)"), *Package.ToString(), Outcome.Attempt);
}

void UBlueprintAuditSubsystem::BuildIncrementalList(IAssetRegistry& AssetRegistry, FStaleHashJob& OutJob)
{
	// A sync can add Blueprint classes, so every batch gets fresh sets.
	RunBlueprintClasses.Reset();
	RunDataAssetClasses.Reset();
	FStaleCheckClassifier::GetClassSets(AssetRegistry, RunBlueprintClasses, RunDataAssetClasses);

	const FExternalChangeBatch Batch = ChangeQueue->TakeBatch();
	FIncrementalPlan Plan = StaleCheckWorker::PlanIncrementalBatch(Batch,
		[](const FString& PackageName) { return FAuditFileUtils::IsAuditablePackage(PackageName); });
	RunSweepWorthyPackages = MoveTemp(Plan.SweepWorthy);

	for (const FName Package : Plan.SourceAbsent)
	{
		if (FExternalChangeQueue::ShouldDeleteAudit(/*bSourceExists*/ false))
		{
			DeleteAuditForPackage(Package, TEXT("source absent"));
		}
	}
	for (const FName Package : Plan.MapOnly)
	{
		UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Not re-auditing %s: maps are audited on save only"), *Package.ToString());
	}
	OutJob.Entries = MoveTemp(Plan.Entries);
}

void UBlueprintAuditSubsystem::HandleHashSideResults(IAssetRegistry& AssetRegistry, const FStaleHashResult& Result)
{
	RunSweepWorthyPackages.Append(Result.MissingPackages);
	for (const FName Package : Result.MissingPackages)
	{
		DeleteAuditIfSourceAbsent(Package);
	}
	for (const FName Package : Result.FailedReads)
	{
		NoteRetry(Package, TEXT("its file could not be read"));
	}

	// The load guard on what changed files hold now. Initialize saw only the
	// registry's tags at the time; a synced Blueprint with no generated class
	// would assert on load. Taints are never removed in-session.
	for (const FStaleCheckEntry& Entry : StaleEntries)
	{
		if (Entry.Disk.IsValid())
		{
			for (const FAssetData& Asset : Entry.Disk->Assets)
			{
				FAuditLoadGuard::AddBrokenBlueprintSeed(AssetRegistry, Asset);
			}
		}
	}
}

void UBlueprintAuditSubsystem::ReleaseRunLoaders()
{
	if (TryResetPendingLoaders() || LoaderResetTickerHandle.IsValid())
	{
		return;
	}
	LoaderResetTickerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this](float)
	{
		if (!TryResetPendingLoaders())
		{
			return true;
		}
		LoaderResetTickerHandle.Reset();
		return false;
	}));
}

bool UBlueprintAuditSubsystem::TryResetPendingLoaders()
{
	if (PendingLoaderResets.IsEmpty())
	{
		return true;
	}
	// The load gate's conditions: ResetLoaders flushes async loading for the
	// linkers it detaches (Linker.cpp), and the core ticker also pumps inside
	// modals, mid-load, mid-GC or during PIE. Waiting a tick is cheaper.
	FString NotSafeReason;
	if (!IsSafeToLoadAssetsNow(NotSafeReason))
	{
		return false;
	}

	// The allowlist: ResetLoaders loads all bulk data before detaching, so only
	// witnessed types, which carry none worth mentioning, are released. Checked
	// now, not at capture, since a package can be unloaded or reset meanwhile.
	TArray<UObject*> ToReset;
	ToReset.Reserve(PendingLoaderResets.Num());
	for (const TWeakObjectPtr<UPackage>& Weak : PendingLoaderResets)
	{
		UPackage* const Package = Weak.Get();
		if (Package != nullptr && ExternalChange.IsValid() && ExternalChange->QualifiesForLoaderReset(Package))
		{
			ToReset.Add(Package);
		}
	}
	PendingLoaderResets.Reset();

	if (!ToReset.IsEmpty())
	{
		ResetLoaders(ToReset);
		UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Released the file handles of %d package(s) the re-audit loaded"), ToReset.Num());
	}
	return true;
}

bool UBlueprintAuditSubsystem::ShouldYieldToAssetCompilation()
{
	const int32 Remaining = FAssetCompilingManager::Get().GetNumRemainingAssets();

	// Hysteresis: cross the high mark to start yielding, fall to the low mark to
	// resume. Resuming the moment the count dips would oscillate around the
	// threshold and re-trigger the notification churn this gap exists to avoid.
	const int32 Threshold = bYieldingToCompilation ? CompileResumeThreshold : CompileBacklogThreshold;
	if (Remaining <= Threshold)
	{
		bYieldingToCompilation = false;
		CompileYieldStartTime = 0.0;
		return false;
	}

	const double Now = FPlatformTime::Seconds();
	if (!bYieldingToCompilation)
	{
		bYieldingToCompilation = true;
		CompileYieldStartTime = Now;
	}

	// Not a permanent bypass: once the backlog drains to the low mark the timer
	// resets and compilation gets right of way again.
	if (Now - CompileYieldStartTime >= MaxCompileYieldSeconds)
	{
		return false;
	}

	if (Now - LastCompileLogTime >= IdleLogIntervalSeconds)
	{
		LastCompileLogTime = Now;
		UE_LOG(LogFathomUELink, Verbose,
			TEXT("Fathom: Yielding to asset compilation, %d asset(s) queued."), Remaining);
	}
	return true;
}

void UBlueprintAuditSubsystem::MaybeCollectGarbage()
{
	if (++AssetsSinceGC < GCInterval)
	{
		return;
	}

	// One entry every FramesPerStaleEntry ticks means GCInterval entries is only a
	// few seconds. Without the time gate this would full-GC every few seconds for
	// the whole run, which is intolerable now that the user can keep working.
	const double Now = FPlatformTime::Seconds();
	if (LastGCTime != 0.0 && (Now - LastGCTime) < MinSecondsBetweenGC)
	{
		return;
	}

	if (IsGarbageCollecting())
	{
		return;
	}

	// Drain finished compilation before collecting. FSkinnedAssetCompilingManager
	// hooks PreGarbageCollect and calls FinishAllCompilation, which blocks the game
	// thread on whatever is still queued; going in with a drained queue keeps that
	// block short. Verified identical in UE 5.5 through 5.8.
	FAssetCompilingManager::Get().ProcessAsyncTasks();

	// PR3b at the GC boundary too, so a long run does not hold its files to
	// the end. Left for Done while the editor is not idle.
	TryResetPendingLoaders();
	// Bound how long a cached closure can lag the registry, whatever its events.
	if (WalkCache.IsValid())
	{
		WalkCache->InvalidateRegistry();
	}

	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

	AssetsSinceGC = 0;
	LastGCTime = FPlatformTime::Seconds();
}

void UBlueprintAuditSubsystem::BeginProgressNotification(int32 TotalWork)
{
	if (bProgressNotificationActive || TotalWork <= 0 || !FSlateApplication::IsInitialized())
	{
		return;
	}

	AuditProgressHandle = FSlateNotificationManager::Get().StartProgressNotification(
		NSLOCTEXT("Fathom", "ReAuditingAssets", "Fathom: re-auditing assets"),
		TotalWork);
	bProgressNotificationActive = true;
}

void UBlueprintAuditSubsystem::UpdateProgressNotification()
{
	if (!bProgressNotificationActive)
	{
		return;
	}

	FSlateNotificationManager::Get().UpdateProgressNotification(AuditProgressHandle, StaleProcessIndex);
}

void UBlueprintAuditSubsystem::EndProgressNotification()
{
	if (!bProgressNotificationActive)
	{
		return;
	}

	bProgressNotificationActive = false;

	if (FSlateApplication::IsInitialized())
	{
		FSlateNotificationManager::Get().CancelProgressNotification(AuditProgressHandle);
	}
	AuditProgressHandle.Reset();
}

void UBlueprintAuditSubsystem::CancelStaleCheck()
{
	// Pending changes go, removals stay: an audit whose source is gone must
	// still be deleted. Deferrals stay too; they describe resident content.
	const int32 DroppedChanges = ChangeQueue.IsValid() ? ChangeQueue->ClearChangedKeepRemovals() : 0;
	const bool bDroppedReaudit = bReauditRequested;
	bReauditRequested = false;
	// An owed sweep goes too; the next full run owes it again.
	bSweepOwed = false;
	ResetModalBlockClock();

	const bool bRunActive = StaleCheckTickerHandle.IsValid()
		&& StaleCheckPhase != EStaleCheckPhase::Idle && StaleCheckPhase != EStaleCheckPhase::Done;
	if (!bRunActive)
	{
		if (DroppedChanges > 0 || bDroppedReaudit)
		{
			UE_LOG(LogFathomUELink, Display, TEXT("Fathom: No audit in progress; dropped %d queued change(s)%s."),
				DroppedChanges, bDroppedReaudit ? TEXT(" and the requested re-audit") : TEXT(""));
		}
		else
		{
			UE_LOG(LogFathomUELink, Display, TEXT("Fathom: No audit in progress to cancel."));
		}
		return;
	}

	UE_LOG(LogFathomUELink, Warning,
		TEXT("Fathom: Audit cancelled%s; dropped %d queued change(s). Remaining assets are re-checked on the next editor launch, or by Fathom.Reaudit."),
		StaleCheckPhase == EStaleCheckPhase::ProcessingStale ? *FString::Printf(TEXT(" at %d/%d"), StaleProcessIndex, StaleEntries.Num()) : TEXT(""),
		DroppedChanges);

	// The hash worker stops at its next file and returns a partial list,
	// which BackgroundHash sends to Done. Otherwise jump to Done rather than
	// tearing the ticker down here: Done writes the skip report and manifest
	// but sweeps nothing, and everything already written stays valid because
	// staleness is derived per asset from the stored hash.
	bRunCancelled = true;
	if (RunCancelFlag.IsValid())
	{
		*RunCancelFlag = true;
	}
	if (StaleCheckPhase != EStaleCheckPhase::BackgroundHash)
	{
		StaleProcessIndex = StaleEntries.Num();
		StaleCheckPhase = EStaleCheckPhase::Done;
	}
}

void UBlueprintAuditSubsystem::DispatchWrite(FAuditWriteTask&& Task, const FString& ExpectedHash, const FString& StatSourcePath,
	const TOptional<FAuditFileStat>& ExpectedStat)
{
	if (!Task.Serialize || !WriteState.IsValid())
	{
		return;
	}
	// The generation is keyed by package; unnamed tasks would supersede each other.
	if (!ensureMsgf(!Task.PackageName.IsNone(), TEXT("Fathom: audit task for %s has no package name"), *Task.OutputPath))
	{
		return;
	}

	FAuditWriteContext Context(WriteState.ToSharedRef());
	Context.Package = Task.PackageName;
	Context.Generation = WriteState->BeginGeneration(Task.PackageName);
	Context.ExpectedHash = ExpectedHash;
	if (!StatSourcePath.IsEmpty())
	{
		Context.SourcePath = StatSourcePath;
		Context.Stat = ExpectedStat.IsSet() ? ExpectedStat : FAuditFileStat::Read(StatSourcePath);
		if (!Context.Stat.IsSet())
		{
			UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Could not stat %s, writing its audit unverified"), *StatSourcePath);
		}
	}

	CleanupCompletedFutures();

	// Captures no pointer to the subsystem, so a worker that outlives
	// Deinitialize is harmless.
	TFuture<void> Future = Async(EAsyncExecution::ThreadPool,
		[MovedTask = MoveTemp(Task), Context = MoveTemp(Context)]()
		{
			const int32 DelayMs = CVarDebugWriteDelayMs.GetValueOnAnyThread();
			if (DelayMs > 0)
			{
				FPlatformProcess::Sleep(DelayMs / 1000.0f);
			}

			// Cheap early outs before serializing; WriteVerified checks both
			// again under its lock.
			if (Context.State->bShuttingDown)
			{
				return;
			}
			if (!Context.State->IsLatestGeneration(Context.Package, Context.Generation))
			{
				UE_LOG(LogFathomUELink, Verbose, TEXT("Fathom: Not writing %s: superseded by a newer audit"), *MovedTask.OutputPath);
				return;
			}

			AuditWrite::WriteVerified(MovedTask.Serialize(), MovedTask.OutputPath, Context);
		});

	PendingFutures.Add(MoveTemp(Future));
}

void UBlueprintAuditSubsystem::CleanupCompletedFutures()
{
	PendingFutures.RemoveAll([](const TFuture<void>& F)
	{
		return F.IsReady();
	});

	// Async(EAsyncExecution::ThreadPool) dispatches to GThreadPool, which in the
	// editor is a wrapper over the same GLargeThreadPool that asset compilation
	// uses (LaunchEngineLoop.cpp), and it goes in at Normal priority while
	// compilation is demoted to Low. Uncapped, a bulk re-audit floods that pool and
	// starves the very compilation the audit is waiting on. Verified 5.5 to 5.8.
	//
	// Blocking the game thread on the oldest write is acceptable: these are
	// serialize-plus-write tasks measured in milliseconds, and the cap is only
	// reached when writes are already falling behind. The exception is a write
	// whose audit file another process holds open, which can back off for up to
	// about a second (see AuditWrite.cpp).
	while (PendingFutures.Num() >= MaxInFlightWrites)
	{
		if (PendingFutures[0].IsValid())
		{
			PendingFutures[0].Wait();
		}
		PendingFutures.RemoveAt(0);

		PendingFutures.RemoveAll([](const TFuture<void>& F)
		{
			return F.IsReady();
		});
	}
}

void UBlueprintAuditSubsystem::SweepOrphanedAuditFilesInDir(const FString& BaseDir)
{
	TArray<FString> AuditFiles;
	IFileManager::Get().FindFilesRecursive(AuditFiles, *BaseDir, TEXT("*.md"), true, false);

	if (AuditFiles.IsEmpty())
	{
		return;
	}

	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();

	int32 SweptCount = 0;
	int32 RequeuedCount = 0;
	for (const FString& AuditFile : AuditFiles)
	{
		FString RelPath = AuditFile;
		if (!RelPath.StartsWith(BaseDir))
		{
			continue;
		}
		RelPath.RightChopInline(BaseDir.Len());

		if (RelPath.StartsWith(TEXT("/")) || RelPath.StartsWith(TEXT("\\")))
		{
			RelPath.RightChopInline(1);
		}

		if (RelPath.EndsWith(TEXT(".md")))
		{
			RelPath.LeftChopInline(3);
		}

		RelPath.ReplaceInline(TEXT("\\"), TEXT("/"));

		const FString PackageName = FAuditFileUtils::PackageNameFromRelativeAuditPath(RelPath);
		if (PackageName.IsEmpty())
		{
			continue;
		}

		// Audit policy may have changed since this file was written (e.g. external
		// actors/objects are no longer auditable): that drops it whether or not
		// the asset exists. Otherwise the source file decides: the registry can
		// miss a removal (the old side of a folder move), and can lag a file
		// that exists, which a batch then checks. A package pending or parked
		// is the queue's.
		const FName PackageFName(*PackageName);
		const bool bAuditable = FAuditFileUtils::IsAuditablePackage(PackageName);
		const bool bHeld = ChangeQueue.IsValid() && ChangeQueue->IsHeldFromSweep(PackageFName);
		bool bRegistryHasAssets = false;
		if (bAuditable && !bHeld)
		{
			TArray<FAssetData> Assets;
			AssetRegistry.GetAssetsByPackageName(PackageFName, Assets, true);
			bRegistryHasAssets = !Assets.IsEmpty();
		}
		switch (FExternalChangeQueue::DecideSweep(bAuditable, bHeld, bRegistryHasAssets,
			[&PackageName]() { return StaleCheckWorker::SourceExists(PackageName); }))
		{
		case ESweepAction::Keep:
			break;
		case ESweepAction::Delete:
			FBlueprintAuditor::DeleteAuditFile(AuditFile);
			++SweptCount;
			break;
		case ESweepAction::Requeue:
			if (ChangeQueue.IsValid() && ChangeQueue->OnPackageChanged(PackageFName, FPlatformTime::Seconds()))
			{
				++RequeuedCount;
			}
			break;
		}
	}

	if (SweptCount > 0)
	{
		UE_LOG(LogFathomUELink, Display, TEXT("Fathom: Swept %d orphaned audit file(s) from %s"), SweptCount, *BaseDir);
	}
	UE_CLOG(RequeuedCount > 0, LogFathomUELink, Log,
		TEXT("Fathom: %d audited package(s) exist on disk but not in the asset registry yet; queued for a re-check"), RequeuedCount);
}

void UBlueprintAuditSubsystem::SweepOrphanedAuditFiles()
{
	SweepOrphanedAuditFilesInDir(FBlueprintAuditor::GetAuditBaseDir());
}
