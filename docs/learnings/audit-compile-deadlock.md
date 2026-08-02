# Audit deadlock against UE async asset compilation

Field symptom: the startup re-audit modal pinned at roughly 600/4500 for 30+ minutes,
with a nested engine line reading `Waiting for skinned asset to be ready 0/1 (SK_Mannequin_Arms)`.
The editor's own asset-compilation progress bar in the bottom right was also frozen, and
resumed the instant the audit was cancelled.

This was a deadlock, not slowness. A single skeletal mesh DDC build takes seconds, and the
compile bar resuming on cancel proves the work was ready to run and merely undrained.

## The chain

1. `RunStaleProcessingWithProgressDialog` ran every stale entry in one synchronous
   game-thread loop. `FScopedSlowTask::EnterProgressFrame` pumps Slate only.
   `FAssetCompilingManager::ProcessAsyncTasks()` is driven from the engine and world tick
   (`UnrealEngine.cpp`, `World.cpp`), so for the whole run nothing finalized compilation
   while every `LoadObject` queued more of it.

2. The in-loop `CollectGarbage` every `GCInterval` entries fires the PreGC delegate:

   ```cpp
   void FSkinnedAssetCompilingManager::OnPreGarbageCollect()
   {
       FinishAllCompilation();
   }
   ```

   That is an unbounded game-thread block on the accumulated backlog, and it is the call
   that prints `Waiting for {AssetType} to be ready {Done}/{Total} ({ObjectName}) ...`
   (`AsyncCompilationHelpers.cpp`) as a nested slow task, which is why it rendered inside
   the audit modal.

3. That wait cannot make progress from inside a blocked tick. The wait loop pumps only
   `GShaderCompilingManager->ProcessAsyncResults`, never `ProcessAsyncTasks` or
   `SchedulePendingCompilations`. A skinned asset parked in
   `SkinnedAssetsWithPendingDependencies` still has an idle `AsyncTask`, and the rescue
   call is a no-op on one:

   ```cpp
   // AsyncWork.h
   bool Reschedule(...) { if (QueuedPool) { ... } return false; }
   ```

   The only thing that starts it is `SchedulePendingCompilations()`, reached from
   `PostCompilation`, which `FinishCompilation` only reaches after the wait returns.

4. Aggravator: audit writes use `Async(EAsyncExecution::ThreadPool)`, which is
   `GThreadPool`, a wrapper over the same `GLargeThreadPool` asset compilation uses
   (`LaunchEngineLoop.cpp`). Compilation is demoted to `EQueuedWorkPriority::Low`
   (`AssetCompilingManager.cpp`, `FSkinnedAssetCompilingManager::GetBasePriority`) while
   audit writes go in at Normal, and the in-flight count was uncapped.

## Cross-version verification

Every link above is byte-identical in UE 5.5, 5.6, 5.7 and 5.8, so the fix needs no
`UE_VERSION` guards.

| Fact | 5.5 | 5.6 | 5.7 | 5.8 |
|---|---|---|---|---|
| `OnPreGarbageCollect` -> `FinishAllCompilation` (`SkinnedAssetCompiler.cpp`) | 512 | 517 | 693 | 695 |
| `FinishCompilation` pumps shader results only (`AsyncCompilationHelpers.cpp`) | 215 | yes | 221 | 222 |
| `GThreadPool` wraps `GLargeThreadPool` (`LaunchEngineLoop.cpp`) | 2784 | yes | 2592 | 2630 |
| `GetNumRemainingAssets()` `ENGINE_API` (`AssetCompilingManager.h`) | 66 | 66 | 66 | 64 |
| `ProcessAsyncTasks(bool)` `ENGINE_API` (`AssetCompilingManager.h`) | 91 | 99 | 99 | 97 |
| `StartProgressNotification` `SLATE_API` (`NotificationManager.h`) | 112 | 112 | 112 | 112 |

Only skinned assets register a PreGC finish-all hook. `StaticMeshCompiler.cpp` and
`TextureCompiler.cpp` register none, which is why the symptom always named a skinned asset.

## Fix

- The synchronous `FScopedSlowTask` path is gone. There is one tick-driven path, so the
  engine tick keeps running and drains compilation between entries.
- Progress is a status-bar progress notification. `NotificationManager.h` states the rule
  directly: "These notifications should be used for background work not blocking work.
  Use SlowTask for blocking work." A tick-driven audit is background work.
- `ShouldYieldToAssetCompilation` backs off when `GetNumRemainingAssets()` exceeds
  `CompileBacklogThreshold`, resuming at `CompileResumeThreshold`. Kept separate from
  `WaitForEditorIdle` on purpose: compiling is not a safety hazard, so it must not burn or
  be short-circuited by the hard-safety give-up budget, and it is never permanently
  bypassed. See the threshold section below for why it is not simply `> 0`.
- GC is count- and time-gated (`MinSecondsBetweenGC`) and drains via `ProcessAsyncTasks()`
  first. The count alone was fine when the bulk loop held the game thread; at one entry per
  three ticks it would otherwise full-GC every few seconds while the user is working.
- Background writes are capped at `MaxInFlightWrites`.

## Why the compile gate is a threshold, not "any compilation at all"

The first version of the gate yielded while `GetNumRemainingAssets() > 0`. That is wrong,
and it fails in two visible ways.

Every asset the audit loads queues a little compilation of its own. Waiting for a fully
empty queue therefore serialises load against compile end to end: load one asset, wait for
its textures and meshes to build, load the next. There is no overlap left, and a large
project goes from minutes to hours.

It also spams the status bar drawer with dozens of completed "Preparing Textures (0)" rows.
Each compiling manager owns an `FAsyncCompilationNotification`, and on reaching zero jobs
it marks the notification complete and then drops the handle:

```cpp
// AsyncCompilationHelpers.cpp, FAsyncCompilationNotification::Update
if (NumJobs == 0)
{
    if (NotificationHandle.IsValid())
    {
        FSlateNotificationManager::Get().UpdateProgressNotification(NotificationHandle, StartNumJobs, StartNumJobs, GetProgressMessage());
    }
    StartNumJobs = 0;
    NotificationHandle = FProgressNotificationHandle();   // dropped, never cancelled
}
```

`SStatusBar` only removes a row in `CancelProgressNotification`; `UpdateProgressStatus`
never prunes completed entries. So every 0 -> N -> 0 cycle leaks a permanent completed row
for the rest of the session. Yielding at `> 0` drives one such cycle per audited asset, per
compiling manager.

The gate exists to stay out of the way of a genuine compile storm, typically at editor
startup, not to police the trickle the audit itself generates. Hence a high mark to start
yielding and a lower mark to resume, so the audit stays overlapped with compilation and the
count of cycles stays in the handful.

## Rejected alternatives

- `UEngine::ForceGarbageCollection` instead of the inline `CollectGarbage`. Its doc says GC
  runs "at the next opportunity", which is `ConditionalCollectGarbage` from `UWorld::Tick`.
  In an editor session with no PIE that may never fire.
- Gating only at audit start rather than every tick. The audit generates compile work as it
  loads, so a clean start does not prevent the backlog. The gate has to be continuous.
- Keeping the modal for very large batches. That is the deadlock.
