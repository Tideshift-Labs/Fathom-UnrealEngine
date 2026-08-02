#pragma once

#include "CoreMinimal.h"
#include "Async/Future.h"
#include "Containers/Ticker.h"
#include "EditorSubsystem.h"
#include "Framework/Notifications/NotificationManager.h"
#include "BlueprintAuditor.h"
#include "Audit/AuditExtensionRegistry.h"
#include "BlueprintAuditSubsystem.generated.h"

class IConsoleObject;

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
	FString PackageName;
	FString SourcePath;
	FString AuditPath;
	EAuditAssetType AssetType = EAuditAssetType::Blueprint;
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

	/** Delete the audit file when a Blueprint asset is removed from the project. */
	void OnAssetRemoved(const FAssetData& AssetData);

	/** Delete the old-path audit file when a Blueprint asset is renamed or moved. */
	void OnAssetRenamed(const FAssetData& AssetData, const FString& OldObjectPath);

	/** Ticker callback: drives the stale check state machine. */
	bool OnStaleCheckTick(float DeltaTime);

	/**
	 * Drop every stale entry whose package cannot be safely loaded, after the
	 * extension auditors have contributed theirs. Filtering centrally means a new
	 * extension inherits the protection instead of having to remember it.
	 */
	void FilterUnloadableStaleEntries();

	/**
	 * Re-audit a single stale entry on the game thread: LoadObject + Gather + dispatch
	 * background serialize/write. Always called one entry per ticker callback so the
	 * engine tick keeps running between entries.
	 */
	void ProcessSingleStaleEntry(const FStaleCheckEntry& Entry);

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
	 * True while the engine has asset compilation outstanding.
	 *
	 * Auditing through a compile backlog is what deadlocked the old synchronous
	 * path, and it is slow even when it does not: every LoadObject we issue queues
	 * more compilation, and our background writes contend for the same
	 * GLargeThreadPool workers. Yielding until the queue drains is both safer and
	 * faster overall.
	 */
	static bool IsAssetCompilationBusy(FString& OutReason);

	/**
	 * Politeness gate, evaluated every tick and never permanently bypassed.
	 * Separate from WaitForEditorIdle because compiling is not a safety hazard, so
	 * it must not burn (or be short-circuited by) the hard-safety give-up budget.
	 */
	bool ShouldYieldToAssetCompilation();

	/** Count- and time-gated GC, draining the compile queue first. */
	void MaybeCollectGarbage();

	/** Abandon the remaining stale entries. Anything unprocessed is re-checked next launch. */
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
	 * Ticker-driven gate in front of every load phase. Returns true only once
	 * IsSafeToLoadAssetsNow has held continuously for IdleSettleSeconds, so we do
	 * not start loading in a brief gap between two of the engine's own loads.
	 * Gives up after MaxIdleWaitSeconds and proceeds anyway.
	 */
	bool WaitForEditorIdle();

	/** Walk the audit directory and delete audit files whose source .uasset no longer exists. */
	void SweepOrphanedAuditFiles();

	/** Walk a single audit directory and delete files whose source .uasset no longer exists. */
	void SweepOrphanedAuditFilesInDir(const FString& BaseDir);

	/**
	 * Dispatch serialization + file write to a background thread.
	 * Shared by OnPackageSaved and stale check Phase 3.
	 * Takes ownership of Data by move.
	 */
	void DispatchBackgroundWrite(FBlueprintAuditData&& Data);
	void DispatchBackgroundWrite(FDataTableAuditData&& Data);
	void DispatchBackgroundWrite(FDataAssetAuditData&& Data);
	void DispatchBackgroundWrite(FUserDefinedStructAuditData&& Data);
	void DispatchBackgroundWrite(FControlRigAuditData&& Data);
	void DispatchBackgroundWrite(FMaterialAuditData&& Data);
	void DispatchBackgroundWrite(FBehaviorTreeAuditData&& Data);

	/** Dispatch a generic write task from an extension auditor. */
	void DispatchBackgroundWriteTask(FAuditWriteTask&& Task);

	/**
	 * Remove completed futures from PendingFutures, and block until the in-flight
	 * count is under MaxInFlightWrites. The cap keeps audit writes from saturating
	 * the thread pool that asset compilation shares.
	 */
	void CleanupCompletedFutures();

	// --- Ticker ---
	FTSTicker::FDelegateHandle StaleCheckTickerHandle;

	// --- Stale check state machine ---
	EStaleCheckPhase StaleCheckPhase = EStaleCheckPhase::WaitingForRegistry;
	TArray<FStaleCheckEntry> StaleCheckEntries;
	TArray<FStaleCheckEntry> StaleEntries;
	int32 StaleProcessIndex = 0;
	int32 StaleReAuditedCount = 0;
	int32 StaleFailedCount = 0;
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

	/** Set once we give up waiting. From then on loads proceed unconditionally. */
	bool bIdleGateBypassed = false;

	// --- Asset compilation politeness gate ---
	/** When we started yielding to asset compilation, or 0 while it is not busy. */
	double CompileYieldStartTime = 0.0;

	/** Throttles the "yielding to asset compilation" log line. */
	double LastCompileLogTime = 0.0;

	// --- Progress notification ---
	FProgressNotificationHandle AuditProgressHandle;
	bool bProgressNotificationActive = false;

	// --- Garbage collection pacing ---
	/** When the last audit-driven GC ran, or 0 before the first one. */
	double LastGCTime = 0.0;

	/** Registered by Initialize, unregistered by Deinitialize. */
	IConsoleObject* CancelAuditCommand = nullptr;

	/** Phase 2: background future that computes hashes and returns stale entries. */
	TFuture<TArray<FStaleCheckEntry>> Phase2Future;

	// --- Background write tracking ---
	TArray<TFuture<void>> PendingFutures;

	// --- In-flight dedup ---
	FCriticalSection InFlightLock;
	TSet<FString> InFlightPackages;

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
	static constexpr double MaxIdleWaitSeconds = 120.0;

	/** Minimum gap between "waiting for the editor" log lines. */
	static constexpr double IdleLogIntervalSeconds = 15.0;

	/**
	 * How long to yield to asset compilation before auditing alongside it anyway.
	 *
	 * Unlike MaxIdleWaitSeconds this is not a permanent bypass: the gate is
	 * re-evaluated every tick, so a project that compiles continuously still makes
	 * audit progress, and a project that goes quiet gets the full yield again. The
	 * cap only exists so a never-quiet project still finishes.
	 */
	static constexpr double MaxCompileYieldSeconds = 60.0;
};
