#pragma once

#include "CoreMinimal.h"
#include "AssetRegistry/AssetData.h"
#include "Async/Future.h"
#include "Containers/Ticker.h"
#include "EditorSubsystem.h"
#include "Framework/Notifications/NotificationManager.h"
#include "BlueprintAuditor.h"
#include "Audit/AuditExtensionRegistry.h"
#include "Audit/AuditFileStat.h"

#include <atomic>

#include "BlueprintAuditSubsystem.generated.h"

class FExternalChangeQueue;
class FExternalChangeState;
class FForcedReaudit;
class FPackageReloadedEvent;
class IAssetRegistry;
class IConsoleObject;
class SNotificationItem;
class UPackage;
enum class EPackageReloadPhase : uint8;
struct FAuditWriteState;
struct FDiskPackageInfo;
struct FEndLoadPackageContext;
struct FReauditWalkCache;
struct FReloadCandidateFacts;
struct FReloadOffer;
struct FStaleHashJob;

/** State machine phases for the startup stale check. */
enum class EStaleCheckPhase : uint8
{
	Idle,
	WaitingForRegistry,
	BuildingList,
	BackgroundHash,
	ProcessingStale,
	Done
};

/** What started a stale-check run. Every run starts through StartRun. */
enum class EStaleCheckRunKind : uint8
{
	/** The full check after editor startup. */
	Startup,

	/** A full check requested in session. */
	Reaudit,

	/** A check of packages changed on disk in session, taken from the external change queue. */
	Incremental
};

/** The type of asset being audited. */
enum class EAuditAssetType : uint8
{
	Blueprint,
	DataTable,
	DataAsset,
	UserDefinedStruct,
	ControlRig,
	Material,
	BehaviorTree,
	StateTree,
	PCG
};

/** Per-entry data collected in Phase 1, consumed in Phase 2/3. */
struct FStaleCheckEntry
{
	/**
	 * The registry asset to load, by its own object path. Building the path from
	 * the package's short name fails for a file renamed outside the editor.
	 */
	FAssetData Asset;

	FString PackageName;
	FString SourcePath;
	FString AuditPath;
	EAuditAssetType AssetType = EAuditAssetType::Blueprint;

	/** Set by Phase 2: the source hash this entry was found stale against. */
	FString CurrentHash;

	/** Set by Phase 2 when its read succeeded and the file held still: the stat CurrentHash belongs to. */
	TOptional<FAuditFileStat> Stat;

	/**
	 * Set by Phase 2 alongside Stat: the package as read from disk, which the
	 * re-audit gate needs. Read for stale and forced entries only, never for a
	 * fresh one. Shared and immutable.
	 */
	TSharedPtr<const FDiskPackageInfo> Disk;

	/** Re-audit even when the stored hash matches, with the full read and the gate: the forced re-audit. */
	bool bForce = false;

	/** An entry for a registry asset, with its package, source and audit paths filled in. */
	static FATHOMUELINK_API FStaleCheckEntry FromAsset(const FAssetData& InAsset, EAuditAssetType InAssetType);

	/** Point the entry at another asset, such as the same package's data read from disk, and refresh the paths. */
	FATHOMUELINK_API void SetAsset(const FAssetData& InAsset);
};

/** Phase 2's result. A cancelled hash returns a partial list, which must never be treated as complete. */
struct FStaleHashResult
{
	TArray<FStaleCheckEntry> StaleEntries;
	bool bCancelled = false;

	/** Packages whose source file was gone when read. */
	TArray<FName> MissingPackages;

	/** Packages whose file could not be read or hashed: retried. */
	TArray<FName> FailedReads;
};

/** A blocking package's file, read for the reload notification: is every asset in it safe to load. */
struct FAuditReloadDiskCheck
{
	/** The stat the check belongs to; unset if the file could not be statted. */
	TOptional<FAuditFileStat> Stat;
	bool bLoadSafe = false;
};

/**
 * Editor subsystem that automatically audits Blueprint assets on save.
 * Hooks into UPackage::PackageSavedWithContextEvent and writes a per-file
 * Markdown audit to Saved/Fathom/Audit/Blueprints/, mirroring the Content directory layout.
 *
 * On startup, runs a three-phase stale check that offloads hashing and I/O
 * to background threads and chunks game-thread work across ticks to avoid
 * freezing the editor UI.
 */
UCLASS()
class FATHOMUELINK_API UBlueprintAuditSubsystem : public UEditorSubsystem
{
	GENERATED_BODY()

public:
	//~ UEditorSubsystem interface
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

private:
	void OnPackageSaved(const FString& PackageFileName, UPackage* Package, FObjectPostSaveContext ObjectSaveContext);

	/** Record load witnesses. Broadcast on the game thread, inside load flushes. */
	void OnEndLoadPackage(const FEndLoadPackageContext& Context);

	/** An optional module registered an extension: snapshot its witness classes' resident packages now. */
	void OnAuditExtensionRegistered();

	/**
	 * Registry assets added or updated on disk: restart the quiet gap, requeue
	 * deferrals they block, and queue the packages worth re-auditing (any that
	 * might be audited, and any Blueprint, for the load guard). The registry
	 * broadcasts on the game thread only.
	 */
	void OnRegistryAssetsChanged(TConstArrayView<FAssetData> Assets);

	/** An asset was removed. See HandleRemovedPackage. */
	void OnAssetRemoved(const FAssetData& AssetData);

	/** An asset was renamed in the editor. Its old path is handled as removed. */
	void OnAssetRenamed(const FAssetData& AssetData, const FString& OldObjectPath);

	/**
	 * A package left the registry. Never deletes directly and never tests the
	 * class (a Blueprint DataAsset's class may be gone too): if an audit exists
	 * at the path, the next batch deletes it when the source is absent and
	 * classifies the file otherwise, since a delete then create shows up as
	 * Removed then Added. With Fathom.Audit.WatchExternalChanges 0 the audit is
	 * deleted at once, as before.
	 */
	void HandleRemovedPackage(FName Package);

	/**
	 * Should a changed registry asset be queued: it may get an audit (an entry,
	 * or a class the sets do not know yet), it is a Blueprint (the load guard
	 * checks those anywhere), or an audit already exists for its package.
	 */
	bool IsRelevantChange(const FAssetData& Asset) const;

	/** True during the registry's initial scan. Its events are not changes: the startup run covers every file. */
	static bool IsInitialRegistryScan();

	/**
	 * The permanent 0.5 s ticker. Drains landed and rejected writes, then,
	 * with no run in progress: a Fathom.Reaudit request, then a reload request
	 * (the notification's, later), then a due batch of external changes.
	 */
	bool OnChangeTick(float DeltaTime);

	/**
	 * The notification's Reload, run from OnChangeTick with no run in
	 * progress and the editor idle: UPackageTools::ReloadPackages on the
	 * offer as it stands now, its loads joining PR3b's reset, then the
	 * reloaded packages, their dependents and the deferrals they blocked
	 * queued for a re-check. Never from the button itself: ReloadPackages
	 * pumps Slate through its slow tasks, so the click would re-enter.
	 * Returns true if it reloaded anything.
	 */
	bool TryProcessReloadRequest();

	/** A package reload, by anything. Records only: PostPackageFixup names, settled at PostBatchPostGC. */
	void OnPackageReloaded(EPackageReloadPhase Phase, FPackageReloadedEvent* Event);

	/** Records only: OnChangeTick then re-checks the deferrals whose blocking package was unloaded. */
	void OnPostGarbageCollect();

	/** Records only: a package that went clean (an undo, a revert) may unblock deferrals; OnChangeTick re-checks them. */
	void OnPackageDirtyStateChanged(UPackage* Package);

	/** OnChangeTick: act on what the reload, GC and dirty-state hooks recorded. */
	void ProcessResolutions(double Now);

	/**
	 * Reloaded packages now match their files: re-check them, their
	 * dependents and the deferrals they blocked, even when not watching
	 * (see FExternalChangeQueue::OnPackagesReloaded), and clear those
	 * deferrals. Returns how many packages were queued.
	 */
	int32 ResolveReloadedPackages(const TSet<FName>& Reloaded);

	/** The notification's view of one blocking package, with its disk check if it is cached for the file's current stat. */
	FReloadCandidateFacts GetReloadCandidateFacts(FName Package) const;

	/** Safe to reload in place. See FReloadCandidateFacts::bReloadable. */
	static bool IsReloadablePackage(const UPackage& Package);

	/**
	 * Read the blocking package's file (summary and registry data, no hash)
	 * and cache whether every asset in it, and every package it imports, is
	 * safe to load, keyed by the stat. A Blueprint that is not also seeds the
	 * load guard. Game thread; the read leaks in the engine once per
	 * (package, stat). Returns the file's size, the read's cost estimate.
	 */
	int64 CheckReloadCandidateOnDisk(FName Package);

	/** ReloadOffer::Compute on the deferrals, reading unread candidates first until DiskReadByteBudget bytes of files (at least one). */
	FReloadOffer ComputeReloadOffer(int64 DiskReadByteBudget);

	/** Fathom.ShowReloadNotification: show the reload notification again after Dismiss. */
	void ShowReloadNotification();

	/**
	 * Show, update in place, or dismiss the reload notification. At most once
	 * per ReloadNotificationRefreshSeconds unless bForce, and only when the
	 * text would change. Never without Slate.
	 */
	void RefreshReloadNotification(bool bForce);

	/** Fade the reload notification out and forget it. */
	void CloseReloadNotification(bool bResolved);

	/** Mark full runs' entries, and incremental ones, for the forced re-audit. A full run first updates the pending set from its list. */
	void ApplyForcedReaudit(TArray<FStaleCheckEntry>& Entries, bool bFullRun);

	/** Fathom.Reaudit: re-check every audited asset in a full run, un-parking everything first. */
	void RequestReaudit();

	/** The packages of an incremental run, from the change queue. Deletes audits whose source is gone. */
	void BuildIncrementalList(IAssetRegistry& AssetRegistry, FStaleHashJob& OutJob);

	/** Phase 2 results that are not stale entries: missing sources, failed reads, and the load guard's disk check. */
	void HandleHashSideResults(IAssetRegistry& AssetRegistry, const FStaleHashResult& Result);

	/** Delete the package's audit, if there is one, once its source is confirmed absent on disk. */
	void DeleteAuditIfSourceAbsent(FName Package);

	/** Delete the package's audit and forget its deferral, retries and any write in flight. Why is logged. */
	void DeleteAuditForPackage(FName Package, const TCHAR* Why);

	/**
	 * Start a stale-check run and register its ticker. The only place a run
	 * starts. Returns false if a run is already in progress.
	 */
	bool StartRun(EStaleCheckRunKind Kind);

	/** Ticker callback: drives the stale check state machine. */
	bool OnStaleCheckTick(float DeltaTime);

	/**
	 * Phase 1: classify the registry's candidate assets into StaleCheckEntries,
	 * one per package, then drop packages that cannot be safely loaded.
	 */
	void BuildStaleCheckList(IAssetRegistry& AssetRegistry);

	/**
	 * Drop every stale entry whose package cannot be safely loaded, after the
	 * extension auditors have contributed theirs. Filtering centrally means a new
	 * extension inherits the protection instead of having to remember it.
	 */
	void FilterUnloadableStaleEntries();

	/**
	 * Re-audit a single stale entry on the game thread: the re-audit gate, then
	 * LoadObject + Gather + dispatch background serialize/write. The packages
	 * it loads join the run's PR3b loader reset. Always called one entry per ticker callback so the engine
	 * tick keeps running between entries.
	 */
	void ProcessSingleStaleEntry(const FStaleCheckEntry& Entry);

	/** A retry in the current run: counted for the run's summary, then RequeueRetry. */
	void NoteRetry(FName Package, const FString& Reason);

	/** Requeue the package for the next batch, or park it after FExternalChangeQueue::MaxAttempts. Logs either way. */
	void RequeueRetry(FName Package, const FString& Reason);

	/**
	 * PR3b: release the file handles of witnessed packages the run's loads
	 * pulled in, as the engine does before source control operations. Once per
	 * run (and at GC boundaries), not per entry: a later entry importing a reset
	 * package relinks it, which costs a reload of its summary and reopens the
	 * file anyway. Done now if IsSafeToLoadAssetsNow holds (ResetLoaders would
	 * flush async loading); otherwise on a later tick.
	 */
	void ReleaseRunLoaders();

	/** Reset the pending packages that still qualify. False, keeping them, while IsSafeToLoadAssetsNow does not hold. */
	bool TryResetPendingLoaders();

	/**
	 * Status-bar progress notification for long runs. Deliberately not an
	 * FScopedSlowTask: a slow task holds the game thread, which starves
	 * FAssetCompilingManager::ProcessAsyncTasks and deadlocks the audit against the
	 * engine's own async asset compilation. See docs/learnings/audit-compile-deadlock.md.
	 */
	void BeginProgressNotification(int32 TotalWork);
	void UpdateProgressNotification();
	void EndProgressNotification();

	/**
	 * Back off while the engine has a large compile backlog, with hysteresis.
	 *
	 * Deliberately a backlog threshold and not "any compilation at all". Every
	 * asset we load queues a little compilation of its own, so waiting for a fully
	 * empty queue serialises load against compile end to end: the audit takes hours
	 * instead of minutes, and it drives one 0 -> N -> 0 cycle per asset through
	 * FAsyncCompilationNotification, each of which leaks a permanent completed row
	 * in the status bar drawer (Update(0) drops the handle without calling
	 * CancelProgressNotification, and SStatusBar only prunes on cancel).
	 *
	 * The point of this gate is to stay out of the way of a genuine compile storm,
	 * typically at editor startup, not to police our own trickle.
	 *
	 * Kept separate from WaitForEditorIdle because compiling is not a safety
	 * hazard, so it must not burn (or be short-circuited by) the hard-safety
	 * give-up budget, and it is never permanently bypassed.
	 */
	bool ShouldYieldToAssetCompilation();

	/** Count- and time-gated GC, draining the compile queue first. */
	void MaybeCollectGarbage();

	/**
	 * Fathom.CancelAudit: stop the current run (hashing stops at the next
	 * file, processing at the next entry), drop pending changes except
	 * removals, and any Fathom.Reaudit request. Deferrals stay. The cancelled
	 * run writes the skip report and manifest but sweeps nothing.
	 */
	void CancelStaleCheck();

	/** True while a PIE session is running. */
	static bool IsPlayInEditorActive();

	/**
	 * True when the editor is quiescent enough to issue a synchronous asset load.
	 *
	 * Loading an asset while the engine has loads of its own in flight can pull a
	 * Blueprint through PostLoad before its generated class export exists, which
	 * lands on check(nullptr != GeneratedClass) in UBlueprint::PostLoad. The asset
	 * is fine on disk, so no registry-tag check can predict it: the failure depends
	 * on what else is loading right now. OutReason is set when this returns false.
	 */
	static bool IsSafeToLoadAssetsNow(FString& OutReason);

	/**
	 * A modal window is open or a slow task is running (GWarn's scope stack).
	 * Normal ticks never see either: only a nested core-ticker tick, which
	 * some engine modals and long operations pump, does. Part of
	 * IsSafeToLoadAssetsNow; OutReason, when given, is set if this returns true.
	 * Once a block has lasted ModalOrSlowTaskLogSeconds, logs one Display line
	 * naming the top slow task's DefaultMessage or the open modal, not again
	 * until the block clears or ResetModalBlockClock; never during Fathom's own reload.
	 */
	static bool IsInsideModalOrSlowTask(FString* OutReason = nullptr);

	/** Restart IsInsideModalOrSlowTask's block clock: a run ended or was cancelled, or a reload request was cleared. */
	static void ResetModalBlockClock();

	/**
	 * Ticker-driven gate in front of every load phase. Returns true only once
	 * IsSafeToLoadAssetsNow has held continuously for IdleSettleSeconds, so we do
	 * not start loading in a brief gap between two of the engine's own loads.
	 * PIE, modals and slow tasks are checked first: they reset the give-up
	 * budget and are never bypassed. Otherwise (async loading, an editor
	 * package load, GC) it gives up after GetMaxIdleWaitSeconds of one
	 * continuous wait and proceeds anyway; that bypass then holds until the
	 * next run.
	 */
	bool WaitForEditorIdle();

	/** Re-arm the idle gate. Called at the start of every run. */
	void ResetIdleGateForRun();

	/** DefaultMaxIdleWaitSeconds, or the Fathom.Audit.Debug.MaxIdleWaitSeconds override. */
	static double GetMaxIdleWaitSeconds();

	/** Walk the audit directory and delete orphaned audit files. See SweepOrphanedAuditFilesInDir. */
	void SweepOrphanedAuditFiles();

	/**
	 * Run an owed sweep if FExternalChangeQueue::CanRunOwedSweep holds;
	 * otherwise leave it owed for a later idle tick.
	 */
	void TryRunOwedSweep();

	/** Rewrite the skip report and manifest if the skip set moved since the last write, for seeds added outside a run. */
	void WriteSkipReportIfChanged();

	/** The registry is scanning: IsGathering on 5.6+ (additional mounts included), IsLoadingAssets on 5.5. */
	static bool IsRegistryGathering();

	/**
	 * Walk a single audit directory and delete files whose package is no
	 * longer auditable or has no source file on disk; a file that exists with
	 * no registry assets is requeued for a batch instead. Packages pending or
	 * parked are skipped (FExternalChangeQueue::DecideSweep). The source
	 * check catches what the registry missed, such as the old side of a
	 * folder move.
	 */
	void SweepOrphanedAuditFilesInDir(const FString& BaseDir);

	/**
	 * Serialize and write on a worker, through the verified write: a newer
	 * dispatch for the same package supersedes this one, a non-empty
	 * ExpectedHash must match the serialized Hash: line, and with a non-empty
	 * StatSourcePath that file must still have ExpectedStat or, if that is
	 * unset, its stat at dispatch. Shared by OnPackageSaved and stale check Phase 3.
	 */
	void DispatchWrite(FAuditWriteTask&& Task, const FString& ExpectedHash, const FString& StatSourcePath,
		const TOptional<FAuditFileStat>& ExpectedStat = {});

	/**
	 * Remove completed futures from PendingFutures, and block until the in-flight
	 * count is under MaxInFlightWrites. The cap keeps audit writes from saturating
	 * the thread pool that asset compilation shares.
	 */
	void CleanupCompletedFutures();

	// --- Ticker ---
	FTSTicker::FDelegateHandle StaleCheckTickerHandle;

	// --- Stale check state machine ---
	EStaleCheckPhase StaleCheckPhase = EStaleCheckPhase::Idle;
	EStaleCheckRunKind RunKind = EStaleCheckRunKind::Startup;

	/** Set to stop the current run's Phase 2 hashing at the next file. Fresh per run. */
	TSharedPtr<std::atomic<bool>> RunCancelFlag;

	/** Phase 2 stopped early. Done then skips the sweeps, which assume a complete run. */
	bool bRunCancelled = false;

	/** The run reached BuildingList: the load guard is initialized and the list is real. */
	bool bRunListBuilt = false;

	/** Phase 1's list. Moved to the Phase 2 worker; ScannedCount keeps its size for the summary. */
	TArray<FStaleCheckEntry> StaleCheckEntries;
	int32 ScannedCount = 0;
	TArray<FStaleCheckEntry> StaleEntries;
	int32 StaleProcessIndex = 0;
	int32 StaleReAuditedCount = 0;
	int32 StaleFailedCount = 0;

	/** Stale entries left for an on-save audit (saved during the run, or unsaved changes), or skipped by the load guard. */
	int32 StaleSkippedCount = 0;

	/** Stale entries the re-audit gate deferred: resident content it could not match to the file. */
	int32 StaleDeferredCount = 0;

	/** Stale entries left for a later run because a read, a load or a file was not settled. */
	int32 StaleRetryCount = 0;

	/** Audits deleted by the run: source absent, or now a redirector. */
	int32 StaleDeletedCount = 0;

	/**
	 * An incremental run's packages that can leave orphans, once each:
	 * removals, absent or missing sources, and new files with no audit (the
	 * new side of a folder move). Enough of them owe a sweep; a Save All of
	 * changed assets does not.
	 */
	TSet<FName> RunSweepWorthyPackages;

	/** A run's Done asked for the orphan sweep; it runs once the registry is quiet. See TryRunOwedSweep. */
	bool bSweepOwed = false;

	/** When the sweep became owed, for FExternalChangeQueue::SweepOwedCapSeconds. */
	double SweepOwedSince = 0.0;

	/** The skip report and manifest were written once, so the load guard is initialized and idle rewrites are safe. */
	bool bSkipReportWritten = false;

	/** The run's deferred and retried packages, for the summary. */
	TArray<FName> RunDeferredPackages;
	TArray<FName> RunRetriedPackages;

	/** FExternalChangeState::GetNumBenignRelinks when the run started. */
	int32 BenignRelinksAtRunStart = 0;
	int32 AssetsSinceGC = 0;
	int32 TickFrameCounter = 0;
	double StaleCheckStartTime = 0.0;

	// --- Idle gate ---
	/** When IsSafeToLoadAssetsNow last became true, or 0 while it is false. */
	double EditorIdleSince = 0.0;

	/** When we started waiting for the editor to settle, or 0 before the first wait. */
	double IdleWaitStartTime = 0.0;

	/** Throttles the "waiting for the editor" log line. */
	double LastIdleLogTime = 0.0;

	/** Set once we give up waiting. Loads then proceed unconditionally until the next run. */
	bool bIdleGateBypassed = false;

	// --- Asset compilation politeness gate ---
	/** When we started yielding to asset compilation, or 0 while not yielding. */
	double CompileYieldStartTime = 0.0;

	/** Throttles the "yielding to asset compilation" log line. */
	double LastCompileLogTime = 0.0;

	/** Hysteresis latch: true between crossing the high mark and falling to the low mark. */
	bool bYieldingToCompilation = false;

	// --- Progress notification ---
	FProgressNotificationHandle AuditProgressHandle;
	bool bProgressNotificationActive = false;

	// --- Garbage collection pacing ---
	/** When the last audit-driven GC ran, or 0 before the first one. */
	double LastGCTime = 0.0;

	/** Registered by Initialize, unregistered by Deinitialize. */
	IConsoleObject* CancelAuditCommand = nullptr;
	IConsoleObject* ReauditCommand = nullptr;
	IConsoleObject* ShowReloadCommand = nullptr;

	// --- External change trigger ---
	/** Pending changes, the registry event clock, retries and parking. See FExternalChangeQueue. */
	TSharedPtr<FExternalChangeQueue> ChangeQueue;

	/** OnChangeTick's handle. Registered for the subsystem's lifetime. */
	FTSTicker::FDelegateHandle ChangeTickerHandle;

	/** Fathom.Reaudit was run; OnChangeTick starts the run once no other is in progress. */
	bool bReauditRequested = false;

	/** Set by the notification's Reload button; OnChangeTick runs it once no run is in progress and the editor is idle. */
	bool bReloadRequested = false;

	/** Set by the notification's Dismiss button; OnChangeTick closes it. */
	bool bReloadDismissRequested = false;

	/**
	 * Inside TryProcessReloadRequest's ReloadPackages: reload events are Fathom's, and
	 * OnChangeTick does nothing. A guard only: slow tasks do not pump the core
	 * ticker, but a modal raised meanwhile could (see IsInsideModalOrSlowTask).
	 */
	bool bReloadInProgress = false;

	/** Packages reloaded in the current reload batch (PostPackageFixup), not settled yet. */
	TSet<FName> ReloadedInBatch;

	/** Packages reloaded by anything but Fathom, settled (PostBatchPostGC), for OnChangeTick. */
	TSet<FName> ReloadedSettled;

	/** Packages Fathom's own Reload reloaded, settled. */
	TSet<FName> ReloadedByFathom;

	/** Packages that went clean since OnChangeTick last looked: deferrals they blocked are re-checked. */
	TSet<FName> CleanedPackages;

	/** A garbage collection ran since OnChangeTick last looked: a blocking package may be gone. */
	bool bGarbageCollected = false;

	/** The reload notification, while shown. */
	TWeakPtr<SNotificationItem> ReloadNotification;

	/** What the notification shows, to update only on a change. */
	TSharedPtr<FReloadOffer> ShownReloadOffer;

	/** The offer's packages when the user dismissed it: shown again only for a package outside it. */
	TSet<FName> DismissedReloadPackages;

	/** The Reload button's tooltip, which names the packages. */
	FText ReloadTooltip;

	double LastReloadNotificationRefresh = 0.0;

	/** Blocking packages' files read for the notification. See CheckReloadCandidateOnDisk. */
	TMap<FName, FAuditReloadDiskCheck> ReloadDiskChecks;

	/** The forced re-audit's marker and pending list. See FForcedReaudit. */
	TSharedPtr<FForcedReaudit> ForcedReaudit;

	/** Full runs: packages the load guard took out of the list, which the forced re-audit keeps pending. */
	TSet<FName> RunLoadGuardSkipped;

	/** FAuditLoadGuard::GetSkipSetVersion when the skip report and manifest were last written. */
	uint32 WrittenSkipSetVersion = 0;

	/** Throttles the "waiting for the registry to go quiet" log line. */
	double LastQuietLogTime = 0.0;

	/** Phase 2: background future that computes hashes and returns stale entries. */
	TFuture<FStaleHashResult> Phase2Future;

	// --- Background write tracking ---
	TArray<TFuture<void>> PendingFutures;

	/** Shared with in-flight write workers. See FAuditWriteState. */
	TSharedPtr<FAuditWriteState> WriteState;

	/** Packages saved since the current run's list was built. Their on-save audit wins. */
	TSet<FName> PackagesSavedDuringRun;

	// --- External change re-audit ---
	/** Load witnesses, the pre-init snapshot, deferrals and retry counts. See FExternalChangeState. */
	TSharedPtr<FExternalChangeState> ExternalChange;

	/** The dependency walk's cache, reset per run. */
	TSharedPtr<FReauditWalkCache> WalkCache;

	/** Set by registry events, consumed on the game thread before each walk. */
	std::atomic<bool> bRegistryChangedSinceWalk{ false };

	/** Clause (c)'s environment, evaluated once per run. */
	bool bOpenLoaderLocksFile = false;

	/**
	 * The run's class sets, for classifying stale entries from their disk data.
	 * Recomputed for every run, incremental batches included, since a sync can
	 * add Blueprint classes. Between runs, the registry handlers use the last ones.
	 */
	TSet<FTopLevelAssetPath> RunBlueprintClasses;
	TSet<FTopLevelAssetPath> RunDataAssetClasses;

	/** PR3b: witnessed packages the run's loads pulled in, waiting for their loaders to be reset. */
	TSet<TWeakObjectPtr<UPackage>> PendingLoaderResets;
	FTSTicker::FDelegateHandle LoaderResetTickerHandle;

	// --- Constants ---
	/**
	 * Process one stale entry every Nth ticker callback.
	 * LoadObject<UBlueprint> is the indivisible hitch unit (~100-500ms per heavy BP);
	 * spacing rather than batching keeps individual frame freezes short and gives
	 * the editor breathing room between hitches.
	 *
	 * Returning to the ticker between entries is also what lets the engine tick run
	 * FAssetCompilingManager::ProcessAsyncTasks, so this is a correctness
	 * requirement and not only a smoothness one.
	 */
	static constexpr int32 FramesPerStaleEntry = 3;

	/**
	 * If the stale count meets or exceeds this, show a status-bar progress
	 * notification. Below it the run is short enough that a notification is more
	 * distracting than informative.
	 */
	static constexpr int32 ProgressNotificationThreshold = 25;

	/** An incremental batch of at least this many packages runs the orphan sweep at Done, as a full run does. */
	static constexpr int32 IncrementalSweepThreshold = 25;

	/** OnChangeTick's period. */
	static constexpr float ChangeTickSeconds = 0.5f;

	/** The reload notification is recomputed at most this often. */
	static constexpr double ReloadNotificationRefreshSeconds = 2.0;

	/** IsInsideModalOrSlowTask logs once when it has blocked this long. */
	static constexpr double ModalOrSlowTaskLogSeconds = 180.0;

	/** Bytes of blocking packages' files read per notification refresh (at least one file), so a large sync does not hitch one frame. */
	static constexpr int64 ReloadDiskBytesPerRefresh = 32 * 1024 * 1024;

	/**
	 * GC is count- AND time-gated. The count alone was fine when the bulk re-audit
	 * held the game thread and nothing else could run, but one entry every
	 * FramesPerStaleEntry ticks means 50 entries is only a couple of seconds of
	 * wall clock, and a full GC that often makes the editor unusable to work in.
	 */
	static constexpr int32 GCInterval = 50;
	static constexpr double MinSecondsBetweenGC = 30.0;

	/**
	 * Maximum background serialize/write tasks in flight at once. These run on
	 * GThreadPool, which the editor backs with the same GLargeThreadPool workers
	 * asset compilation uses, so an uncapped bulk re-audit starves compilation.
	 */
	static constexpr int32 MaxInFlightWrites = 8;

	/**
	 * How long IsSafeToLoadAssetsNow must hold continuously before we start
	 * loading. The engine's startup loads come in bursts with short gaps; a
	 * settle window keeps us out of those gaps.
	 */
	static constexpr double IdleSettleSeconds = 5.0;

	/**
	 * How long to wait for the editor to settle before proceeding anyway. Some
	 * projects (World Partition-heavy ones especially) may never go fully idle,
	 * and never auditing at all is worse than the residual risk: the breadcrumb
	 * quarantine in FAuditLoadGuard makes a crash cost one launch, not a loop.
	 * A running PIE session is exempt from this cap and is always waited out.
	 */
	static constexpr double DefaultMaxIdleWaitSeconds = 120.0;

	/** Minimum gap between "waiting for the editor" log lines. */
	static constexpr double IdleLogIntervalSeconds = 15.0;

	/**
	 * How long to yield to asset compilation before auditing alongside it anyway.
	 *
	 * Unlike DefaultMaxIdleWaitSeconds this is not a permanent bypass: the gate is
	 * re-evaluated every tick, so a project that compiles continuously still makes
	 * audit progress, and a project that goes quiet gets the full yield again. The
	 * cap only exists so a never-quiet project still finishes.
	 */
	static constexpr double MaxCompileYieldSeconds = 60.0;

	/**
	 * Start yielding once the engine's compile backlog exceeds this, and resume
	 * only once it falls back to CompileResumeThreshold.
	 *
	 * The gap is what keeps the audit overlapped with compilation instead of
	 * alternating with it. Waiting for a fully empty queue (a threshold of 0) is
	 * what made the first version of this gate take hours and spam the status bar
	 * drawer with one completed row per asset. See ShouldYieldToAssetCompilation.
	 */
	static constexpr int32 CompileBacklogThreshold = 64;
	static constexpr int32 CompileResumeThreshold = 16;
};
