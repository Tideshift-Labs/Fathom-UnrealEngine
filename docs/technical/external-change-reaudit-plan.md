# External Change Re-Audit: Implementation Plan

Status: revision 8 of the proposal, implemented through PR5 stage C2; departures are in the "As implemented" notes. Plugin references use function names. Engine references are UE 5.7 line numbers unless a version is named.

## Goal / Non-goals

**Goal.** While the editor runs, detect auditable assets changed or created on disk by an external tool, and re-audit them in the background through the existing gated, paced, quarantine-protected pipeline. Provider-agnostic. Never write an audit whose content does not match its hash.

**Non-goals.**

- Source control hooks.
- Reloading without the user asking.
- Audit format or Rider changes. Rider hard-codes schema v16 (`BlueprintAuditService.cs:22`), so a bump is not free.
- `v<N-1>` cleanup.
- Commandlet, cook, and unattended runs.
- **Cross-asset staleness of unchanged files.** A class-only change leaves an unchanged DataAsset's audit outdated with a matching hash. This is the second-worst outcome, and the tests call it out.

## Background

- **The hash is computed separately from the gather.** Every serializer computes `Hash:` on a worker from the file on disk, not from the bytes the gathered object came from. Any gap produces **old content with a new hash**, which looks fresh everywhere.
- **Assets stay resident.** `RF_Standalone` keeps loaded assets in memory (`GarbageCollection.h:28`), and `LoadObject` returns the resident object.
- **Nothing reloads externally changed packages.** Reloads come only from explicit actions (in-editor source control, Content Browser Reload, `PackageTools.ReloadPackage`), all through `UPackageTools::ReloadPackages(const TArray<UPackage*>&, ...)` (`PackageTools.cpp:835`).
- **Editor loaders keep files open.** The zen loader is the default editor loader on 5.5-5.8 (`AsyncPackageLoader.cpp:226-233`). It creates a `FLinkerLoad` per package (`AsyncLoading2.cpp:6877`; `OpenReadPackage`, `LinkerLoad.cpp:1364`), and `DetachLinker` does not close the loader (`:6895-6910`).
  - Windows `OpenRead` shares `FILE_SHARE_READ` plus `FILE_SHARE_DELETE` only when `file.allowdeleteopenfiles` is set (`WindowsPlatformFile.cpp:1441-1446`). That cvar exists on 5.7 and 5.8, is absent on 5.5 and 5.6, and is off by default.
  - So an attached loader blocks external writes.
  - The engine calls `ResetLoaders` on every loaded package before source control operations, whether or not it is open in an editor (`SourceControlHelpers.cpp:1131-1148`).
- **Rider.**
  - `GET /blueprint-audit` returns 409 for the whole listing if any entry is stale (`BlueprintAuditService.cs:137`).
  - Source-missing or unreadable audits become Error entries in a 200 response (`:584-614`).
  - `/blueprint-info` serves stale content with a banner.
  - The commandlet runs only on the boot check or `/refresh`.
  - Users without Rider have no fallback.

## Existing bugs found

| # | Bug | PR | Needs |
|---|---|---|---|
| 1 | The idle gate latches its bypass for the session after 120 s of cumulative stale-check time. | 2 | none |
| 2 | Quick double save: the second save is dropped while the first write is in flight; the first worker hashes the second file. | 3 | none |
| 3 | Autosave (`SAVE_FromAutosave`, `EditorServer.cpp:4662`) audits unsaved state. | 1 | none |
| 4 | Resident content stamped with a fresh hash (every run kind). | 5 | 3, 4 |
| 5 | Externally renamed or moved assets fail to load (`TryLoadAuditableAsset(const FString&)` builds `Pkg.ShortName`). | 4 | none |
| 6 | Write lambdas capture `this` and can outlive `Deinitialize`. | 3 | none |
| 7 | In-place writes (`FileHelper.cpp:672`) let readers see truncated audits. | 3 | none |
| 8 | Audits already corrupted by bugs 2-4, 14 never self-correct. | 5 | 3 |
| 9 | `OnAssetRemoved` deletes the audit even when the file reappears (`AssetRegistry.cpp:9149-9160`). | 5 | 4 |
| 10 | `OnAssetRemoved`/`OnAssetRenamed` miss Blueprint-defined DataAsset classes (`AssetData.h:474-478`). | 5 | 4 |
| 11 | **File locks (likely).** The startup audit loads stale assets and their hard dependencies; attached loaders may block external syncs on those files for the session. Confirmed from source; the live behaviour is a Step 0 check. | 3b | ships with 5 |
| 12 | Fathom's hashing (`ComputeFileHash` via `FMD5Hash::HashFile`) opens files share-read-only and blocks unlinks during syncs. | 3 | none |
| 13 | The commandlet has the same load-then-hash gap. | 6 | 3 |
| 14 | `OnPackageSaved` audits every object in the package (`ForEachObjectWithPackage`), including nested instanced objects such as PCG subgraph instances (`PCGSubgraph.h:145-146`) and instanced DataAssets. These write to the package's audit path (`PCGGraphAuditor.cpp:539-541`), so whichever finishes last wins; `InFlightPackages` masks this only some of the time. | 3 | none |
| 15 | **Rider side (cross-repo).** `BlueprintAuditService.cs:685-691` re-hashes every audited `.uasset` with `File.OpenRead` (`FileShare.Read`) on each GET, which blocks unlinks. Audit reads with `File.ReadAllText` (`:584`) likewise block Fathom's replace-move. Fix both: open with `FileShare.ReadWrite \| FileShare.Delete`. | Rider | none |

Bugs 1, 2, 3, 5, 6, 7, 12 and 14 ship regardless of the feature.

## Engine hooks

### Trigger

- Subscribe to `OnAssetsAdded` and `OnAssetsUpdatedOnDisk` (5.5 `IAssetRegistry.h:778`, `:802`; 5.7 `:926`, `:950`), plus the existing Removed and Renamed handlers. They broadcast on the game thread (`AssetRegistry.cpp:10613-10637`).
- `FCA_Modified` emits `UpdatedOnDisk` for every asset found (`:8598-8601`, `:8723`, `:9162-9169`).
- Delete then create gives `Removed` then `Added`, or a collapsed `Modified` (`:8476-8501`).
- New directories are gathered (`:8710-8713`).
- Events are dropped while `IsLoadingAssets()` (definition at `:5021-5024`).
- Step 0 measures the gaps:
  - `Added` on an existing path emits `Updated` only when tags change (`:8284-8290`);
  - watcher overflow rescans with old mtimes (`:8821-8828`);
  - the old side of a folder move (`:8108-8127`).

### Disk data

Registry data for resident packages is overlaid with memory (`:9090-9094`, `:7624-7631`). Fathom reads files itself with `IAssetRegistry::LoadPackageRegistryData(FArchive&, FLoadPackageRegistryData&)`, with `bGetDependencies = true` (5.5 `IAssetRegistry.h:928`, 5.6 `:1096`, 5.7 `:1103`, 5.8 `:1231`).

- **Name.** The reader takes the summary's saved package name (`PackageReader.cpp:273-276`). Fathom rebuilds each `FAssetData` under the long package name derived from the file path, keeping the asset name, class and tags. The saved `AssetClassPath` is not relocated (`PackageReader.cpp:1838`).
- **Dependencies** are unflagged (a safe superset). For renamed packages, unresolvable entries are ignored and registry hard dependencies are added. Import remapping on load only happens with `Package.Relocation` (default 0, `PackageRelocation.cpp:18-22`, `:36-45`; never for same-folder renames, `:30-34`). The "renamed" log line is Verbose.
- **Read failure.** An empty `Data` means a failed read: it fails on missing, invalid or newer custom versions and on licensee mismatch (`PackageReader.cpp:208-257`). A valid package with no assets therefore retries and then parks, which is harmless.
- **Threading.** The call is const and uses a local reader, the same code the gatherer runs off-thread. Fathom fetches `IAssetRegistry*` on the game thread. Fallback: run it on the game thread, paced.

### Identity of a resident package

- **`SavedHash`, 5.6+ non-legacy.** A hash of header plus exports (`SavePackage2.cpp:3211-3250`). It is stamped on linker creation (`LinkerLoad.cpp:1853`) and on loaded-path saves (`SavePackage2.cpp:3610-3619`). Low-risk exceptions: text-format saves, the header patcher, EditorDomain.
- **5.5, and legacy files on 5.6+** (`Summary.GetFileVersionUE() < PACKAGE_SAVED_HASH`, `Core/Public/UObject/ObjectVersion.h:97`; the symbol is absent on 5.5). The value is the legacy GUID, which changes per save unless `SAVE_KeepGUID` (5.5 `SavePackage2.cpp:1207-1218`) and also changes on 5.5 autosaves.

**Witness.** `OnEndLoadPackage` (5.5 `UObjectGlobals.h:3158`, 5.7 `:3339`, 5.8 `:3386`; ALT2 broadcast at `AsyncLoading2.cpp:11509`) records a `FLoadWitness` for every loaded package whose primary asset class (`FindAssetInPackage()`) is in the **witness class set**, from **any** root, engine content included. The witness class set is the auditable classes plus `UBlueprint`, `UUserDefinedStruct`, `UUserDefinedEnum`, `UMaterialInterface`, `UMaterialFunctionInterface`, `UBlackboardData`, `UDataTable`, and each extension's `WitnessClasses` (StateTree: `UStateTree`; PCG: `UPCGGraphInterface`):

```
TWeakObjectPtr<UPackage> Package;
FAuditFileStat Stat;
FIoHash SavedHash;
FLinkerLoad* Linker;   // identity only, never dereferenced
bool bRelinked;
```

- **Cost.** `FindAssetInPackage` and an `IsA` test per loaded package, plus a stat per match. A few thousand matches at map load is roughly 100 ms.
- **Fathom's own loads.** The target is statted before and after the load. A dependency first loaded inside that call takes its pre-stat from the dependency-walk cache if it has one. If the post-stat differs, the witness is marked `bRelinked` (not dropped). A dependency with no pre-stat falls under the witness-window residual.
- **`OnPackageSaved`** with `IsUpdatingLoadedPath()` creates or refreshes the witness and clears `bRelinked`, including for snapshot packages. This happens before `OnPackageSaved`'s `IsAuditablePackage` early return.
- **Pre-init snapshot.** `Initialize` snapshots the resident packages in the witness class set (`TObjectIterator<UPackage>`), keyed by `UPackage*`, recording the live `SavedHash`, the stat, and `FindExistingLinkerForPackage`. "Pre-init" means membership in this set. `SetHasBeenEndLoaded` is not used: it is set before the broadcast (`AsyncLoading2.cpp:11505-11510`).
- **First end-load.** A post-init end-load for a package with no witness that is not in the snapshot creates a fresh witness.

**Relink.** ALT2 re-creates a linker for any imported package without one (`AsyncLoading2.cpp:6650-6656`, `:6867`) and re-stamps `SavedHash` without reserializing loaded exports. The end-load then fires again for the same `UPackage*` (`:10042`, `:11509`). This happens after any `ResetLoaders` (Fathom's, source control's, the Content Browser's) the next time something imports the package.

When an end-load arrives for a `UPackage*` that already has a witness:

- **Same `SavedHash` and same stat:** a benign relink. Keep the witness and update its recorded `Linker`.
- **Different:** set `bRelinked`. A relinked package is unverifiable.

An end-load for a snapshot package that has no post-init witness sets `bRelinked` on its snapshot entry and creates no fresh witness.

Because the witness is never refreshed by a differing relink, clauses (a) and (b), which compare recorded values, fail correctly. Only (c) needed protection, so (c) accepts only if the current linker is the one recorded.

**Open loader (clause c).** Accept when all hold:

- Windows;
- `FLinkerLoad::FindExistingLinkerForPackage(Pkg)` (5.5 `LinkerLoad.h:780`, 5.7 `:783`) equals the recorded linker (from the witness, or from the snapshot) and `HasLoader()`;
- the recorded `SavedHash` equals `Pkg->GetSavedHash()`. That value is re-stamped on every linker creation (`LinkerLoad.cpp:1853`), so this defends against linker pointer reuse and against linkers created without an end-load (`EditorServer.cpp:5528`, `:5579`);
- `file.allowdeleteopenfiles` is absent or off (checked at runtime);
- EditorDomain is disabled (`[EditorDomain] EditorDomainEnabled`, `BaseEditor.ini:519`).

**Pre-init residents and (c).** The snapshot records the linker, so (c) applies to them. This is sound because a loader attached since before `Initialize`, holding a share-read handle, means the file has not changed since that loader opened it, and the exports came from that loader.

Residuals:

- a `ResetLoaders`, an external change, and a relink all happening during editor startup before `Initialize`;
- toggling `file.allowdeleteopenfiles` at runtime after share-delete opens.

### Version table

| API | 5.5 | 5.6 | 5.7 | 5.8 |
|---|---|---|---|---|
| `UPackage::GetSavedHash()` | `Package.h:814` (non-const) | `:919` | `:1051` | `:1049` |
| `OnEndLoadPackage` | `UObjectGlobals.h:3158` | `:3266` | `:3339` | `:3386` |
| `LoadPackageRegistryData(FArchive&, ...)` | `IAssetRegistry.h:928` | `:1096` | `:1103` | `:1231` |
| `FindExistingLinkerForPackage`, `HasLoader` | `LinkerLoad.h:780`, `:270` | yes | `:783`, `:271` | yes |
| `ResetLoaders(array)` | `TArrayView`, `Linker.h:712` | yes | `TConstArrayView`, `:694` | yes |
| `IPlatformFile::OpenRead(const TCHAR*, EOpenReadFlags)` | `GenericPlatformFile.h:505` | yes | `:518` | yes |
| `FArchiveFileReaderGeneric` (exported ctor) | yes | yes | `HAL/FileManagerGeneric.h:229` | yes |
| `file.allowdeleteopenfiles` | absent | absent | `WindowsPlatformFile.cpp:37` | `:37` |
| `PACKAGE_SAVED_HASH` | absent | yes | `ObjectVersion.h:97` | yes |

- `PACKAGE_SAVED_HASH` use is guarded with `#if !UE_VERSION_OLDER_THAN(5, 6, 0)`. `UE_VERSION_NEWER_THAN_OR_EQUAL` is never used.
- `ResetLoaders` is called with a `TArray<UObject*>`, which binds to both array-view overloads.

## Design

### PR1: autosave filter

`OnPackageSaved` returns early on `GetSaveFlags() & SAVE_FromAutosave`. It also returns early on `!IsUpdatingLoadedPath()`, which is redundant for autosaves (`SavePackageUtilities.cpp:639`, `:650`) but covers other save-elsewhere paths.

### PR2: idle gate

- Also reset `IdleWaitStartTime` when `WaitForEditorIdle` returns true after the settle. The existing PIE reset stays. The bypass latches for the rest of the run.
- `ResetIdleGateForRun()` clears `IdleWaitStartTime`, `EditorIdleSince`, `bIdleGateBypassed` and `LastIdleLogTime`. It is called on entering `BuildingList`.
- Debug cvars:
  - `Fathom.Audit.Debug.MaxIdleWaitSeconds` (float, 0 means 120);
  - `Fathom.Audit.Debug.ForceNotIdlePeriod` (float, 0 means off): alternates "not idle" and "idle" every N seconds.

### PR3: write path, shared reads, one audit per package

**Reads (bug 12).** `FAuditFileUtils::OpenSharedReader(Path)`:

- calls `IPlatformFile::GetPlatformPhysical().OpenRead(Path, EOpenReadFlags::AllowWrite | EOpenReadFlags::AllowDelete)`. Wrappers do not override the flags overload, and the base rejects `AllowDelete` (`GenericPlatformFile.cpp:497-502`);
- on error, falls back to `OpenRead(Path, true)` and logs the fallback once;
- wraps the handle in `FArchiveFileReaderGeneric`.

`ComputeFileHash`, the worker read and dependency summary reads all go through it. Serializers keep their own hash: that second hash is what `ExpectedHash` checks.

**One audit per package (bug 14).**

- `OnPackageSaved` audits only `Package->FindAssetInPackage()`. If that returns null, it audits the first `IsAsset()` object that classifies as auditable and logs the others at Verbose. It dispatches once per package.
- `InFlightPackages` and its checks are deleted.

**Write.**

- `FAuditWriteTask` becomes `{FName PackageName; FString OutputPath; TFunction<FString()> Serialize}`.
- The dispatcher runs `Serialize()` on a worker, then calls the private `AuditWrite::WriteVerified(Content, Path, const FAuditWriteContext&)`.
- **Context:** `{TSharedRef<FAuditWriteState>, uint32 Generation, FName Package, TOptional<FAuditFileStat> Stat, FString ExpectedHash}`.
- **`FAuditWriteState`:** one lock, `TMap<FName, uint32> LatestGeneration`, `TArray<FName> Requeue` (filled from PR5, drained by PR5's `OnChangeTick`; unused before), `std::atomic<bool> bShuttingDown` (set only after `Deinitialize`'s 5 s wait times out).
- **`FAuditFileStat`:** `{int64 Size; FDateTime ModificationTime}` at native resolution (100 ns on NTFS). Creation time is excluded: NTFS tunneling can restore it on replace. The Windows file ID is not included in v1. A same-size, same-mtime replace is caught by MD5 and `ExpectedHash` for entries; for witnesses it is a documented residual.
- **Public/private split.** `FAuditWriteState`, `FAuditWriteContext` and `FAuditFileStat` stay Private. The public `BlueprintAuditSubsystem.h`, which PCG includes, forward-declares `struct FAuditWriteState` and a private `struct FExternalChangeState` (witnesses, deferrals, pending sets) and holds both through `TSharedPtr`, which tolerates incomplete types.

**`WriteVerified`:**

1. Write `<path>.<pid>.<counter>.tmp` outside the lock.
2. Lock. Bail if shutting down or the generation is stale.
3. If `ExpectedHash` is non-empty, it must equal `ReadStoredAuditHash(Content)`. The function takes the string; a file overload wraps it.
4. If `Stat` is set, it must equal the current stat. This is the authority for on-save writes and an early-out for re-audits.
5. Move, then unlock.
6. Delete the tmp file on any bail.
7. From PR5, requeue on a hash or stat mismatch or a failed move. A stale-generation rejection is never requeued.

**Move.**

- Windows: `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)`, with `Windows/WindowsHWrapper.h` between `AllowWindowsPlatformTypes.h` and `HideWindowsPlatformTypes.h`.
- Elsewhere: `IPlatformFile::MoveFile`.
- `IFileManager::Move` is not atomic (`FileManagerGeneric.cpp:299-323`).
- On `ERROR_SHARING_VIOLATION` or `ERROR_ACCESS_DENIED`: unlock, sleep 50 ms, re-lock, re-check the generation; up to 3 tries.

**Callers without a context** (commandlet, manifest, skip report) get atomic, unverified writes.

**Contexts.**

- On-save: a new generation plus the post-save stat.
- Startup re-audits: a generation plus `ExpectedHash` from `FStaleCheckEntry::CurrentHash` (added in this PR), filled by Phase 2.

**Cleanup and debug.**

- Startup `Done` deletes `*.md.*.tmp` and `*.json.*.tmp` under `Saved/Fathom` older than 10 minutes.
- `Fathom.Audit.Debug.WriteDelayMs` sleeps at worker start, before `Serialize`.
- ExpectedHash ABA is theoretical and noted only.
- **PR3 alone.** An on-save write and a startup re-audit of the same package can collide. The newer generation wins; if its check fails, the audit stays stale until next launch, because there is no requeue before PR5.

**As implemented (PR3).** Departures from the design above, from two review rounds:

- A startup entry whose package was saved since `BuildingList` (`PackagesSavedDuringRun`) is skipped, so it cannot supersede the on-save write. This closes the collision above.
- A startup entry whose package is resident and dirty before the load is skipped. A dirty check after the load is left to Step 0, because Blueprints dirtied by loading would then never re-audit.
- The on-save stat uses the save event's `PackageFileName` (so `.umap` works), and `SAVE_Async` saves wait for their file first.
- `FAuditWriteState` has two locks: `GenerationLock` (the map, taken by the game thread) and `WriteLock` (final checks plus the replace, workers only). The `ExpectedHash` check runs before any temp file is written.
- On Windows the stat is the raw NTFS last-write time (`GetFileAttributesExW`); `IFileManager::GetStatData` rounds to seconds. `MoveFileExW` gets UE's `\\?\` long-path normalization.
- The replace is a POSIX-semantics rename (`SetFileInformationByHandle(FileRenameInfoEx, REPLACE_IF_EXISTS | POSIX_SEMANTICS)`), with `MoveFileExW` as the fallback where the file system does not support it. `MoveFileExW` fails with access denied while any handle is open on the destination, even one that allows share-delete, so on its own it would wait out the retries whenever a share-delete reader (Rider after bug 15) holds the audit. The `Fathom.Audit.SharedRead` test caught this.
- Replace retries back off for about 1 s in total; a read-only destination fails at once.
- `Requeue` is not added until PR5 needs it.
- Known and accepted until PR5: a clean resident package whose file changed on disk is still audited from memory with the new hash (bug 4).

### PR3b: release Fathom's file locks (bug 11; merged after PR4, lands with PR5)

**Reset set.** Packages that appear in `OnEndLoadPackage` contexts during Fathom's own loads (the single load site in `ProcessSingleStaleEntry`, extensions included) or during `OnChangeTick`'s `ReloadPackages` for the notification, relinked ones included, that also:

- have a linker now (`FindExistingLinkerForPackage`);
- are `IsFullyLoaded()`;
- have a primary asset class in the **witness class set** (the allowlist).

This mirrors the engine's own source control path (`SourceControlHelpers.cpp:1131-1148`), which resets loaded packages regardless of open editors; `ResetLoaders` detaches linkers without unloading objects. No "resident before the call" tracking is needed.

**Why an allowlist, not a bulk-data denylist.** `ResetLoaders` loads all bulk data before detaching (`LinkerManager.cpp:162`; the batched path is `:232`, `ParallelFor`), and `BulkDataLoaders` is private (`LinkerLoad.h:299-300`). A denylist misses plugin types (Groom, GeometryCollection, GeometryCache, NNE, `USparseVolumeTexture`, `UVectorFieldStatic`, `MapBuildData`). The allowlist types carry no large payloads. A per-linker bulk signal (package trailer, `BulkDataStartOffset`) is unverified and not used.

**Call.** One `ResetLoaders(TArray<UObject*>)` per run, not per entry (see "As implemented" under the gate: per-entry resets cascade through relinks). Re-check `IsAsyncLoading()` immediately before calling. If loading is in flight, keep the set (as weak pointers) and retry next tick, to avoid the flush in `Linker.cpp:821-839`.

**Residual.** Bug 11 stays open for non-allowlisted classes (textures, meshes, sounds, animations), which are what syncs replace most. The user sees the source control tool fail to update those files ("can't clobber", "unable to unlink") until the editor closes or an in-editor source control operation resets loaders. Step 0 counts them. Pass criterion: no editor handle on allowlisted files Fathom loaded. Non-allowlisted handles are reported, not failed.

**Recommendation: ship PR3b with PR5.** Unlocking turns a loud failure (the sync cannot write a locked file) into a quiet one (the editor holds a stale resident copy). Only PR5's gate and notification handle the quiet case.

### PR4: refactor plus `StartRun`

- **`StartRun(EStaleCheckRunKind)`** (`Startup`, `Reaudit`, `Incremental`) is the only place that starts a run; it registers the ticker. `Initialize` calls `StartRun(Startup)`.
- **Classifier.** `FStaleCheckClassifier::TryMakeEntry(const FAssetData&, const TSet<FTopLevelAssetPath>& BlueprintClasses, const TSet<FTopLevelAssetPath>& DataAssetClasses, FStaleCheckEntry&)` lives in `Private/Audit/StaleCheckClassifier.h`; tests include it. Order:
  1. native non-DataAsset types;
  2. extensions (if any extension's `IsHandledAsset` is true, stop there);
  3. DataAsset fallback.
- **Extension members:**
  - `TFunction<bool(const FAssetData&, FStaleCheckEntry&)> MakeStaleCheckEntry`, which owns the `/Game/` filter so startup and incremental runs agree;
  - `TArray<UClass*> WitnessClasses`.

  `BuildStaleCheckList` is rebuilt on top of `MakeStaleCheckEntry`.
- **`FStaleCheckEntry`** gains `FAssetData Asset` and `bool bForce` (the latter is used from PR5). All loads go through `TryLoadAuditableAsset(const FAssetData&)` (bug 5).
- `ComputeStaleEntries` becomes a free function and checks an atomic cancel flag per file.
- Entries are deduped by package; this may change the Phase 1 count.

**As implemented (PR4).** Departures from the design above, from one review round:

- Extensions no longer append entries. Their `BuildStaleCheckList` became `GatherStaleCheckCandidates(IAssetRegistry&, TArray<FAssetData>&)`, which only lists candidates; every candidate then goes through the classifier. Core cannot find extension assets itself: `UPCGGraphInterface` derives from `UObject`, not `UDataAsset`.
- `ReAuditStaleEntry` is removed from the extension API. `ProcessSingleStaleEntry` is the one load site for every entry: `TryLoadAuditableAsset(Entry.Asset, &bSkipped)`, where a load-guard skip counts as skipped, not failed. It then gathers through `MakeWriteTaskForObject`, which reaches extensions through `TryAuditSavedObject`. PR5's stat bracket, end-load capture and post-load re-validation, and PR3b's reset, wrap this one call.
- `TryMakeEntry` returns `EStaleCheckClassification`:
  - `Entry`;
  - `NotAudited`: a known class that no stale-check auditor takes;
  - `UnknownClass`: not in the run's class sets, and either unresolvable or resolving to a Blueprint or DataAsset subclass the sets have not caught up with;
  - `Filtered`: an audited type excluded by the content-root filter, or an asset an extension claims but declines.
- An entry whose `Asset` is invalid or whose package differs from `PackageName` is dropped with an `ensure`. This guards against a misbehaving extension.
- Classifier step 2: the first extension whose `MakeStaleCheckEntry` accepts the asset wins; otherwise any extension whose `IsHandledAsset` is true stops the DataAsset fallback.
- Steps 1 and 3 use `IsAuditablePackage` (`/Game/` plus project plugins), as before. The extensions' `MakeStaleCheckEntry` keep their stricter `/Game/`-only filter and their exact-class match.
- Non-Blueprint native types match the exact class, as the old non-recursive queries did. So `UCompositeDataTable` alone in a package still gets no startup entry, although on-save audits it. This inconsistency predates PR4 and is kept.
- On-save and the stale re-audit share one selection, `FStaleCheckClassifier::SelectAuditedObject`: the main asset, then the first auditable top-level asset, then a Blueprint at any depth (a map's level script). After loading an entry, the re-audit audits the object this selects in the loaded package, not necessarily the entry's asset. Both paths therefore write the same content to the same file.
- The class sets come from `GetDerivedClassNames` (`FStaleCheckClassifier::GetClassSets`), the same expansion that recursive `GetAssetsByClass` uses. Candidates come from the same per-type queries, in the same order.
- Dedupe keeps the first-seen position. Ranking: `IsUAsset`, then `IsTopLevelAsset`, then first seen. A dropped entry's `bForce` carries over to the kept one.
- `FStaleCheckEntry::FromAsset` and `SetAsset` (both exported) fill the package, source and audit paths. `SetAsset` is for PR5's swap to the disk `FAssetData`.
- `WitnessClasses` must be native classes; `RegisterExtension` drops a null or Blueprint class with an `ensure`.
- `StartRun(Incremental)` is rejected with an `ensure` until PR5 gives it an entry source. `Reaudit` runs the same flow as `Startup`, but nothing calls it yet. The ticker's unexpected-phase branch also resets the handle, so it cannot block `StartRun`.
- Phase 1's list is moved into the hash worker; `ScannedCount` keeps its size for the summary.
- `ComputeStaleEntries` returns `FStaleHashResult{StaleEntries, bCancelled}`. On a cancel, `BackgroundHash` goes straight to `Done`, which skips both sweeps; the skip report and manifest are still written. Only `Deinitialize` sets the flag. `Fathom.CancelAudit` is unchanged: it acts only during `ProcessingStale` and still sweeps.
- `TryLoadAuditableAsset(const FString&)` remains, for the commandlet's single-asset `-AssetPath` mode (out of scope). The subsystem and extensions load only by `FAssetData`.
- The load-guard "Excluding N of M" percentage is now based on the deduped count.

**Carried into PR5 from the PR4 review.**

- **Narrow the delete rule.** `NotAudited` alone must not delete an audit, because on-save audits a wider set than startup classification:
  - it matches by `Cast`, not exact class (a `UCompositeDataTable`);
  - it audits extension types outside `/Game/` through `IsAuditablePackage`;
  - it audits a map's level script Blueprint;
  - a Blueprint DataAsset's class can arrive in the same sync as the asset.

  Delete only for "redirector or source absent", or account for each of these cases. `UnknownClass` retries.
- **Recompute `GetClassSets` per incremental batch.** A sync can add Blueprint classes.
- **`LoadPackageRegistryData` leaks (from the stage A review).** `UE::AssetRegistry::Utils::ReadAssetFile` copies the heap `FAssetData` it reads into `InOutData.Data`, then calls `AssetDataList.Reset()` before its delete loop, so every successful call leaks one `FAssetData` per asset, plus the tag map it shares. The same on 5.5-5.8 (5.7 `AssetRegistry.cpp:6620-6661`). The leak-free route, `FPackageReader` with `FAssetDataGatherer::ReadAssetFile`, is in `AssetRegistry/Internal`, which a project build cannot include (`ue-version-compatibility.md`). So stage C reads package data only for changed, forced or renamed files, never as a whole-project sweep, and `Fathom.Reaudit` must not force a package data read of every entry.
- **Disk dependencies are unflagged.** `FDiskPackageInfo::Dependencies` comes from `DataDependencies`, which carries no dependency properties: soft references and editor-only imports are included. Stage B's walk must treat them as a superset, for instance by intersecting with registry `EDependencyQuery::Hard` where the registry knows the package, rather than as the hard closure.
- **`ReadSummaryFromFile` returns no stat.** Stage B's `(package, stat)`-keyed summary cache must stat before and after the call itself.
- **Re-run the load-guard Layer 1 scan, add-only, on `Reaudit`.** `FAuditLoadGuard::Initialize` is a no-op after its first call, so a newly synced Blueprint with no generated class would otherwise be loaded and assert. Incremental batches already plan `AddUnloadableSeed`.

### PR5: the feature

PR5 ships together with PR3b, as one PR or several that are never released separately.

#### Dependency rule

The walk checks **every resident package in the entry's hard-dependency closure that is in the witness class set**. It does not rely on a per-auditor list of classes read across packages, because such reads also happen at load time, outside the auditors. Examples:

- `UPCGGraphInstance` `PostLoad` copies the parent graph's parameter layout and values (`PCGGraph.cpp:2332-2341`, `:2905-2930`), which `GatherInstanceData` prints.
- `UCompositeDataTable::Serialize` preloads its parent tables (`CompositeDataTable.cpp:206-232`).

Known reads that the witness class set therefore must cover:

- super-class and parent CDOs (`BlueprintGraphAuditor.cpp:515`, `:952-956`);
- row structs (`DataTableAuditor.cpp:19-48`);
- material parents and functions (`MaterialAuditor.cpp:96-104`, `:303`);
- Blackboards (`BehaviorTreeAuditor.cpp:351-375`, `:392-397`).

The walk recurses through all hard dependencies, the same closure the load-guard check needs. Its cost is the closure size per entry, cached per batch.

#### Worker read (all run kinds)

1. Stat.
2. MD5 through the shared reader.
3. **If the hash mismatches or `bForce` is set:**
   - read the summary into `FAuditPackageSummary{FPackageFileVersion FileVersionUE; FIoHash SavedHash; bool bValid}`. Valid means: the tag matches, `!IsFileVersionTooNew()`, `TotalHeaderSize <= size`, `PayloadTocOffset <= size` when greater than 0, and the last 4 bytes equal `PACKAGE_FILE_TAG` (the trailer footer, `PackageTrailer.h:562`).
   - if valid, `Seek(0)` and call `LoadPackageRegistryData` on the same reader.
4. Stat again.

The result is stored in `FDiskPackageInfo{TArray<FAssetData> Assets; TArray<FName> Dependencies; FAuditPackageSummary Summary; FAuditFileStat Stat; bool bRenamed}` (`Private/Audit/AuditPackageRead.h`).

**Classification** from disk `FAssetData`:

- a redirector, or the source file absent: delete the audit (not `NotAudited` alone; see "Carried into PR5" under PR4);
- an unknown class (a Blueprint class not yet in the registry, or a class path that moved): retry;
- otherwise load by the disk object path.

**As implemented (PR5 stage A).** Reading package data from disk only; no witnesses, gate, triggers or retries yet.

- **API** (`Private/Audit/AuditPackageRead.h`): `AuditPackageRead::ReadPackage(Path, FAuditPackageReadOptions{AssetRegistry, PackageName, TOptional<FString> ExpectedHash, bForce, Cancel})` returns `FAuditPackageReadResult{Status, Hash, FDiskPackageInfo Disk}`.
  - `Status`: `Ok`, `Missing`, `ReadFailed`, `Changed`, `InvalidSummary`, `Cancelled`, `NoAssets`, `InvalidPath`. `NeedsRetry()` is true for `ReadFailed`, `Changed`, `InvalidSummary` and `NoAssets`.
  - `Cancel` is the run's cancel flag, checked between the hash and the package data read, so a worker abandoned by `Deinitialize` never calls into the registry.
  - The package data read runs only with a registry, and only on `bForce` or a hash that differs from a set `ExpectedHash`. An unset `ExpectedHash` means no comparison, so a missing audit must be passed as an empty string, not left unset.
  - `FDiskPackageInfo` adds `bHasPackageData` (the summary read ran) to the planned fields. `Stat` is the stat before the read; it is the file's current stat only when the status is `Ok`.
  - Package data reads leak inside the engine; see "Carried into PR5".
  - `ReadSummary(FArchive&)` and `ReadSummaryFromFile` are exposed for stage B's dependency summaries. `RelocateAssets` is exposed for tests.
- **One pass.** `FAuditFileUtils::ComputeArchiveHash(FArchive&)` hashes an open reader; `ComputeFileHash` wraps it. The read hashes, reads the summary, `Seek(0)`s and reads the registry data on one `OpenSharedReader` handle, closes it, then stats again. `OpenSharedReader` now opens with `FILEREAD_Silent`: a short or truncated file sets `IsError` and the caller logs, instead of an engine `Error` per read.
- **Summary validity.** Beyond the planned checks: the read must not set `IsError`, the file must be at least 32 bytes (below that the engine warns before reading), the summary must be versioned (`IsFileVersionValid`), not too old, and the licensee version not newer. On 5.6+ the engine resets the versions to zero when they are too new (5.7 `PackageFileSummary.cpp:165-174`), so `IsFileVersionTooNew` is false afterwards and the too-old test catches it; 5.5 keeps the versions, and the explicit `IsFileVersionTooNew` test catches it there. Every binary save ends with the tag: after the exports when there is no trailer (`SavePackage2.cpp:3787`), and as the footer's last field otherwise. The size and tail tag are checked before the summary is deserialized, so a cut-off file never drives its allocations; a file with both tags intact and garbage between is read exactly as the engine's own loaders read it.
- **`SavedHash` per version.** `FPackageFileSummary::GetSavedHash` exists on 5.5-5.8, and `EAuditSavedHashKind` says what it holds:
  - 5.5: always `LegacyGuid`, the summary GUID widened to an `FIoHash` (5.5 `PackageFileSummary.cpp:454-462`). `UPackage::GetSavedHash` widens the package GUID the same way (5.5 `Package.cpp:384-396`), so equality with a resident package is meaningful for clause (b); it does not prove content.
  - 5.6+: `ContentHash` when `FileVersionUE >= PACKAGE_SAVED_HASH`; otherwise `LegacyGuid`, read from the legacy GUID field into the hash (5.7 `PackageFileSummary.cpp:337-352`). The `PACKAGE_SAVED_HASH` test is under `#if !UE_VERSION_OLDER_THAN(5, 6, 0)`.
  - `HasContentHash()` is the clause (a) precondition.
- **Thread safety (5.7 source).** `UAssetRegistryImpl::LoadPackageRegistryData(FArchive&, ...)` is const, takes no `InterfaceLock`, builds a local `FPackageReader` over the caller's archive (`AssetRegistry.cpp:6599-6606`) and runs `FAssetDataGatherer::ReadAssetFile`, the static function the gatherer runs from its worker threads (`AssetDataGatherer.cpp:4698`, `:5941`). It touches no UObjects. It identifies the package by the summary's saved name (`PackageReader.cpp:273-276`). The body is the same on 5.5, 5.6 and 5.8. The registry pointer is taken on the game thread at `BuildingList`; the registry module outlives editor subsystems. `TryConvertFilenameToLongPackageName` and `TryConvertLongPackageNameToFilename` take the mount-point read lock.
- **Rename.** Each asset is renamed only when its package name differs from the path's (case-insensitive, as `FName` compares): `PackageName`, `PackagePath`, the outer path of a non-top-level asset, and the deprecated `ObjectPath` (still filled by the engine on 5.5-5.8, under `WITH_EDITORONLY_DATA`); name, class, tags and flags are kept. Tag values are not relocated: `GeneratedClass`, `ParentClass` and other path tags still name the saved package. For a renamed package, dependencies that are not script packages and resolve to no `.uasset` or `.umap` on disk are dropped. Logged at Verbose.
- **Disk verdict.** `FStaleCheckClassifier::ClassifyDiskPackage(DiskAssets, bSourceExists, ...)` returns `EDiskPackageVerdict`: `Delete` (source absent, or the package's primary asset is a redirector), `Retry` (no assets, the primary asset's class unknown, or only unknown classes among the rest), `Load` (the entry `DedupeByPackage` keeps), or `NotAudited` (no audit expected; never a delete, the caller decides). An unknown primary always retries, since the audit is normally written for it. An entry beats an unknown secondary asset, since any asset loads the package and the re-audit selects the audited object after the load. The primary asset uses `DedupeByPackage`'s ranking. Game thread, like `TryMakeEntry`.
- **Phase 2 wiring.** `ComputeStaleEntries` now calls `ReadPackage` with the registry, the entry's package name and its `bForce`, and no `ExpectedHash`, so unforced entries are hashed and statted only: the summary and registry read is left to forced entries and stage C. A stale entry gets `FStaleCheckEntry::Stat` (`TOptional<FAuditFileStat>`, inline) when the read was `Ok`, and `FStaleCheckEntry::Disk` (`TSharedPtr<const FDiskPackageInfo>`, forward-declared in the public header) only when the package data was read as well. For the inline stat, `FAuditFileStat` moved to `Public/Audit/AuditFileStat.h`, a departure from PR3's "stays Private"; `FAuditFileStat::Read` stays internal. A file that changed during the read is still re-audited as before, guarded by `ExpectedHash`, with no disk data. Forced entries are now always stale; no run sets `bForce` yet. Startup behaviour is otherwise unchanged apart from two stats per file.
- **Test seam.** `FAuditPackageReadOptions::TestHookBeforeFinalStat`, under `WITH_DEV_AUTOMATION_TESTS`, runs before the second stat so the `Changed` path is testable.
- **Tests.** `Fathom.Audit.PackageSummary` (a package saved by `UPackage::SavePackage` under `/Temp/`, then truncated, cut in the header, given a bad tag, zeroed between tags, randomized after a valid start tag, or too small), `Fathom.Audit.PackageRead` (forced and hash-only reads, a renamed copy, a non-top-level asset's outer path and `ObjectPath`, a stat change, cancel, truncated and missing files, a package with no assets, an unmounted path), `Fathom.Audit.DiskVerdict`.
- **Left for stage B.** Registry hard dependencies for renamed packages, and `ReadSummaryFromFile` for dependency summaries on the game thread.

#### Gate (every run kind)

The gate runs after the idle and compile gates and pacing. Loads start only once **no registry event of any kind** (before handler filtering) has arrived for 3 s, or once the run has waited 300 s for that gap (anti-starvation).

Loading mid-sync after the cap is a documented residual. The stat brackets, the tail-tag check, `ExpectedHash`, and PR3b's reset contain it.

1. **Retry** if the read failed, the summary is invalid, or the stat changed.
2. **Resident** means `FindPackage` returns a package with the asset object or a linker.
3. **Entry identity.** Accepted if the package is not dirty, not relinked, and any of these holds:
   - (a) 5.6+, non-legacy, and the witness (or pre-init snapshot) `SavedHash` is non-zero and equals disk;
   - (b) a post-init witness whose stat equals the current stat and whose `SavedHash` equals both the in-memory and disk values;
   - (c) the open-loader clause.

   Otherwise defer with reason `changed` (disk proves a difference) or `unverifiable`.
4. **Dependency walk.** Closure traversal and `(package, stat)`-keyed summary reads are cached per batch. Identity verdicts are **not** cached across entries. Start from the disk dependencies, then follow registry `EDependencyQuery::Hard` transitively.
   - **Load guard:** any package in `FAuditLoadGuard`'s unloadable set means skip (`skipped(load-guard)`). This catches a new hard reference to an existing unloadable package; `Initialize`'s closure and `ShouldSkipLoad` check only the package itself.
   - **Identity:** check every resident closure package in the witness class set.
     - (b) for a dependency is stat-only: witness stat equals current stat, and witness `SavedHash` equals in-memory.
     - (c) needs no read.
     - (a) reads the dependency's summary through `OpenSharedReader` on the game thread, cached by `(package, stat)`.
     - A read failure is a retry, not a deferral.
     - A failing dependency defers with `BlockingPackage = dep`.
     - A dirty dependency defers with `dependency-dirty`, surfaced and never offered for reload. Step 0 counts it; if Blueprints dirtied on load make it common, it relaxes to the last witness, ignoring the dirty flag.
5. **Load.** Before the call, `Entry.Asset` is replaced by the disk `FAssetData` (renamed). The subsystem wraps the single load site in `ProcessSingleStaleEntry` (core and extension entries alike) with the stat bracket and end-load capture. A stat change or a failed load is a retry.
6. **Re-validate after load, before the gather.** End-load callbacks fire inside the load's flush (`AsyncLoading2.cpp:12039`, `:10225`). If any package in the walked closure became `bRelinked`, gained a new witness, or changed stat during the load, retry.
7. **Gather and dispatch** with `ExpectedHash` and `Stat`. PR3b then resets.

Each decision is logged at Verbose: `[reaudit] <pkg>: audited|deferred(changed|unverifiable|dependency-dirty, <blocking>)|skipped(load-guard)|retry(<n>)|parked(<reason>)`.

| Engine / content | Post-init load | Pre-init resident, loader attached | Pre-init, no loader | Relinked with a different hash or stat |
|---|---|---|---|---|
| 5.6+ non-legacy | (a) or (b) | (a) | (a) | deferred |
| 5.6+ legacy, 5.5 | (b) | (c) on Windows | deferred | deferred |

**As implemented (PR5 stage B + PR3b).** Witnesses, identity, the gate on the startup run, and PR3b's loader reset. Still for stage C: registry triggers, `OnChangeTick` and incremental runs, requeue and parking, `Fathom.Reaudit`, cancel semantics, the notification and its reload (including the reload part of PR3b's reset set), forced re-audit, `WatchExternalChanges`, clearing deferrals blocked by a saved package, and deleting audits on a disk verdict.

- **Files.** `Private/Audit/ExternalChangeState.h/.cpp`: `FLoadWitness`, `FDeferral`, `FIdentityFacts`, `AuditIdentity` (the clauses, `OpenLoaderLocksFile`, `GetPackageFilePath`) and `FExternalChangeState` (witness rules, snapshot, deferrals, retry counts, end-load capture, PR3b's allowlist). `Private/Audit/ReauditGate.h/.cpp`: `FReauditWalkCache`, `ReauditGate::CheckBeforeLoad`, `BuildClosure`, `RevalidateAfterLoad`. The subsystem holds both through `TSharedPtr`, forward-declared in the public header. Pending sets are stage C.
- **Witness class set.** `GetCoreWitnessClasses`: `UBlueprint`, `UDataAsset`, `UDataTable`, `UUserDefinedStruct`, `UMaterialInterface`, `UBehaviorTree` (the audited classes; Control Rig and StateTree fall under the first two), plus `UUserDefinedEnum`, `UMaterialFunctionInterface`, `UBlackboardData`. Extension `WitnessClasses` are read on every test rather than copied at `Initialize`: the optional modules load from `OnModulesChanged` once their plugin's module appears, which can be after `Initialize`. Their resident packages are then snapshotted late: `FAuditExtensionRegistry` counts registrations and broadcasts `OnExtensionRegistered`, from which `SnapshotLateExtensionClasses` records resident, end-loaded packages of classes not covered before, as snapshot records. It also runs before each end-load batch and each run's `BuildingList` as a fallback; a batch package of a newly covered class is snapshotted with the rest, so its end-load marks it relinked rather than making a fresh witness. The window between `Initialize` and the registration joins the pre-init residual. Membership is `IsChildOf` on the class of `FindAssetInPackage()`; a garbage package or asset is not resident.
- **Records.** Witnesses and the snapshot are keyed by package name and hold the `UPackage` weakly. A record whose `UPackage` is gone or garbage is ignored, so a package reloaded under the same name starts fresh. A stat that cannot be read is stored as size -1 and never matches: a relink without a stat is never benign, and (b) never holds. A snapshot package's end-load marks it relinked unconditionally, as specified, even with matching hash and stat, since nothing recorded says which file its exports came from. Snapshot records hold no stat (nothing compares one), and the snapshot skips packages with `!GetHasBeenEndLoaded()` (5.5-5.8): created in memory or still loading, their first end-load makes a fresh witness instead. On 5.5, a package created and saved before `Initialize` is not flagged end-loaded, so it is left out of the snapshot and, with no record, defers as `unverifiable` until it is saved. A relinked witness stays relinked through later matching end-loads until a save; benign relinks of clean witnesses are counted for the run summary.
- **`OnEndLoadPackage`.** Same declaration on 5.5-5.8 (`FCoreUObjectDelegates`, under `WITH_EDITOR`), broadcast on the game thread from `ConditionalProcessEditorCallbacks`, which ALT2 runs at the end of a flush once the sync load context is popped (5.7 `AsyncLoading2.cpp:12039`, `:10225`; it returns early, deferring, while routing PostLoad or inside a sync load). So a load called from a ticker has delivered its end-loads when it returns.
- **`OnPackageSaved`.** After the autosave and loaded-path filters and before `IsAuditablePackage`, it refreshes the witness of any witness-class package (stat of the saved file, in-memory hash, current linker) and clears the package's own deferral, since on-save audits it. The `SAVE_Async` wait moved up so the witness stat is the saved file's, and now applies to auditable or witnessed packages. `IsUpdatingLoadedPath` only needs a mounted target and `ResetLoadersForSave` keeps a linker whose path differs, so the refreshed witness records the linker only if its package path is the saved file; otherwise none, and (c) cannot hold until the next end-load. 5.5 stamps a new GUID on every save, autosaves included, so after an autosave (b) and (c) fail on 5.5 until the next real save.
- **Clauses.** As specified, plus: (a) and (b) need a non-zero recorded hash, and a package with no record is `unverifiable`. `Evaluate` returns `changed` first whenever a read summary proves it, before any clause, (c) included: disk evidence beats a clause's premise. Then `bRelinked`, then (c), (b), and (a) once the summary is read. `changed` means a valid disk summary whose saved hash differs from the non-zero recorded one, whatever kind each is: a different legacy GUID still means another save. A relinked package whose summary still matches is `unverifiable`. (a) does not check that the record itself is a content hash; a widened GUID equal to a content hash is not a practical case. (b) for a dependency also needs a post-init witness: a snapshot stat dates from `Initialize`, not from the load.
- **(c)'s environment.** `OpenLoaderLocksFile`: `PLATFORM_WINDOWS`; `file.allowdeleteopenfiles` looked up through `IConsoleManager` and off when present (absent on 5.5 and 5.6); `IsEditorDomainEnabled() < EEditorDomainEnabled::PackageResourceManager` (`UObject/PackageResourceManager.h`, 5.5-5.8). Evaluated once per run at `BuildingList`, so a toggle applies from the next run. (c) also needs the current linker's `GetPackagePath()` (5.5-5.8) to be the file being judged, so a linker on another path of the same package vouches for nothing. Confirmed on 5.7 by `Fathom.Audit.Gate`, as hard expectations on Windows: after a load the package keeps a linker with an open loader, and a copy over its file fails until `ResetLoaders`.
- **Disk data for startup.** Phase 2 passes the stored audit hash as `ExpectedHash`, so every stale entry (a changed file, or one with no audit) gets the summary and registry read on the worker, and no fresh entry does. Cost: one more parse per stale file while its bytes are in the OS cache, plus the engine leak of one `FAssetData` set per stale file. On a first run with no audits that is every entry, roughly 1-2 KB per asset with tags: tens of MB for tens of thousands of assets, once per session. Reading on the game thread just before the load would leak the same and add the parse to the hitch.
- **Gate wiring**, in `ProcessSingleStaleEntry`:
  1. the saved-during-run and dirty-entry skips, unchanged from PR3;
  2. `ClassifyDiskPackage` on the disk assets with the run's class sets, now kept as members; anything but `Load` is a retry in stage B;
  3. `SetAsset` to the disk asset;
  4. `CheckBeforeLoad`: a retry if there is no stat, no package data, an invalid summary, or a stat that differs from Phase 2's; then the resident entry's identity; then the walk;
  5. the load, bracketed by stats and an end-load capture. If the file moved during the load, or the witness this load recorded has another stat, the target is marked relinked and the entry retried;
  6. `RevalidateAfterLoad`;
  7. the gather, and `DispatchWrite` with `ExpectedHash` and the pre-load stat (new `ExpectedStat` parameter) instead of a stat taken at dispatch;
  8. the load's captured packages join the run's PR3b set.
- **Resident entry.** `FindPackage` finds a valid (not garbage) package with the entry's asset loaded, a linker, or a valid primary asset. The last is an addition: if the file's asset has another name, the gather would still select the resident primary asset.
- **Walk.** `BuildClosure` starts from the disk dependencies, keeping each one the registry either does not know as an edge of the entry or knows as hard: known soft or other non-hard edges are dropped. A renamed package adds the registry's hard dependencies. Then registry hard dependencies are followed transitively; each package's transitive closure is cached, since entries share most of theirs. Cached dependencies and closures are dropped at each GC boundary and before the next walk after a registry `OnAssetsAdded` or `OnAssetsUpdatedOnDisk` (a thread-safe flag; the real handlers are stage C). Summaries stay, keyed by stat. Script packages are skipped. The load guard runs over the whole closure first (skipped while the guard lists no package), then identity for every closure package that is resident with a witness-class primary asset (a resident package without one is not checked; garbage is not resident). A resident dependency whose file is gone is `changed`; one with no file path at all (an unmounted root, so memory-only) is `unverifiable`, since no retry can produce a file to compare; one that otherwise cannot be statted, or whose summary read fails, is a retry. Residual: an edge the registry still records as soft that the new file made hard is dropped; at startup that needs a change between the registry scan and the entry.
- **Summary cache.** `FReauditWalkCache::GetSummary` stats before and after `ReadSummaryFromFile`, and both must equal the caller's current stat. Only valid summaries are cached, keyed by package and stat. Reset at each run's `BuildingList`.
- **Re-validation.** Each package verified before the load (the entry if resident, and each checked dependency) must still be the same `UPackage`, with a record of the same kind that is not relinked and, where it was statted, the same stat. A benign relink during the load (a dependency whose loader PR3b reset, imported again) keeps its witness and passes; `Fathom.Audit.BenignRelink` checks this on a real ALT2 relink. Any resident package with a live record that the load relinked to a file that may differ fails it too, walked or not (`FLoadCapture::RelinkedResidents`): the load resolved imports through its unverified exports. Packages first loaded by the call have no pre-stat: the only pre-stats are this walk's, all of resident packages, so they fall under the witness-window residual.
- **Retries** are counted per package in the state and logged as `retry(<n>)`; the entry is left for the next run. A successful audit clears the count and the deferral. A failed load is now a retry (still logged as a warning), not a failure.
- **Logs.** `[reaudit] <pkg>: audited|deferred(<reason>, <blocking>)|skipped(load-guard)|retry(<n>)` at Verbose, without the `Fathom:` prefix; the retry reason goes on its own Verbose line. The run summary adds deferred and retry counts and the run's benign relinks, with a Display line when anything was deferred (that their audits stay stale for now and a save refreshes them; the reload offer is stage C). At Log level it lists the deferred and the retried packages, the first 10 of each and "and N more".
- **PR3b.** Each load's capture holds witness-class packages only, which is the allowlist. They join a run-level set (weak pointers, deduplicated), also on retry paths, since the load opened the files either way. The set is reset once when the run reaches `Done`, cancelled or not, and at each `MaybeCollectGarbage` collection. Not per entry: a later entry importing a reset package relinks it (benign, but a summary reload each time, and the file is reopened anyway), which cascades across entries that share dependencies. `ResetLoaders(TArray<UObject*>)` runs at once when `IsSafeToLoadAssetsNow` holds (no PIE, async loading, editor package load or GC: the core ticker also pumps inside modals); at `Done` a core ticker otherwise retries on later ticks, at a GC boundary the set waits. Linker, `IsFullyLoaded`, class and record are re-checked at reset time through weak pointers: only clean post-init witnesses with a known stat are reset, so the relink of their next import is benign. Snapshot records, relinked records and unknown stats are left attached, so later runs do not loop through reset, relink and retry. The capture includes any package whose end-load the engine delivered inside Fathom's flush, as the reset set's definition allows. Files therefore stay locked until the run ends or the next GC boundary.
- **Startup behaviour changes.** A stale entry whose Phase 2 read changed mid-read, had an invalid summary, or found no assets is now left for the next launch instead of loaded under `ExpectedHash`; the outcome was the same, a rejected write. A resident entry that fails identity, or an entry with a resident witness-class dependency that fails identity or is dirty, is deferred instead of audited (bug 4). The common case, a non-resident changed file whose resident dependencies verify, is audited as before. Writes also carry the pre-load stat.
- **Cost.** End-load: `FindAssetInPackage`, about ten `IsChildOf`, and one `GetFileAttributesExW` per witnessed package. Snapshot: the same, once per resident package at `Initialize`. Walk per entry: closure size in map lookups and `FindPackage` calls, with registry dependencies cached per run. Per resident witnessed dependency: one stat before and one after the load, and a summary read only when (b) and (c) fail, once per (package, stat) per run.
- **No new cvar.** Tests drive the gate directly; the load guard is a predicate in `FReauditGateInputs`.
- **Tests.** `Fathom.Audit.Witness`, `Fathom.Audit.Identity`, `Fathom.Audit.Gate`, `Fathom.Audit.BenignRelink` and `Fathom.Audit.WalkCache`; see the test table.
- **Release.** Stage B must not be released without stage C. PR3b unlocks files without the notification, which turns a loud failure (a sync that cannot write a locked file) into a quiet one (a stale resident copy).
- **Open.**
  - Off Windows, (c) never holds, so a dependency is accepted by (b) (stat only) or (a). (b) stays exposed to the witness window: a change between the file's read and the end-load's stat goes unseen. Only 5.6+ non-legacy content hashes, through (a), close it there.
  - Snapshot and relink liveness: every snapshot package's end-load, and every relink to a file that may differ, makes the package `unverifiable` until it is saved. With source control operations resetting all loaders, this may cause extra `unverifiable` deferrals until a save. Step 0 should measure how many.
  - `dependency-dirty` at startup if loading Blueprints dirties them: one dirtied Blueprint defers every later entry that hard-depends on it. Step 0 counts it.
  - Engine packages saved before `PACKAGE_SAVED_HASH` whose loaders something reset (an in-editor source control operation resets all of them) are `unverifiable` dependencies until relinked. Step 0 should count deferrals blocked by engine content.

#### Retry and parking

- Every retry source (read failure, stat change, unknown class, failed load, write `Requeue`) re-adds the package to the next batch.
- After 5 attempts it is parked and logged at `Log`.
- The counter resets on a successful audit and on a new registry event.
- A parked package is un-parked by `UpdatedOnDisk`, `Added`, `Removed`, or `Fathom.Reaudit`.

#### Trigger and batch

- **Handlers** run on the game thread only and append to pending sets that `OnChangeTick` drains. They keep auditable packages and any Blueprint package. A registry event for package X also requeues every deferral whose `BlockingPackage == X`.
- **`OnAssetRemoved` and `OnAssetRenamed`** never delete directly and never test the class. They queue the old path when an audit exists there. At batch time:
  - source absent: delete the audit;
  - source present: classify normally (a redirector means delete).

  With `Fathom.Audit.WatchExternalChanges 0`, today's immediate delete applies.
- **`OnChangeTick`** (0.5 s, permanent) handles, when the state machine is `Idle`: a `Reaudit` request, then a reload request, then pending changes after a 3 s quiet gap or a 120 s cap (for hashing; loads use the gate's rule). It then calls `StartRun(Incremental)`.
- **Load guard.** Each batch runs `IsLoadSafeBlueprintAsset` on changed Blueprints' disk data and seeds failures through `AddUnloadableSeed` (the existing closure). Taints are never removed in-session.
- **Incremental `Done`:** no GC. The skip report and manifest are written only if the skip set changed. Batches of 25 or more run `SweepOrphanedAuditFilesInDir`, whose predicate becomes "registry has no assets **or** source file absent". Startup and `Reaudit` use the same predicate.

**As implemented (PR5 stage C1).** The trigger, incremental runs, retries and parking, removals and the delete rule, `Fathom.Reaudit`, cancel, and `Fathom.Audit.WatchExternalChanges`. Still for stage C2: the notification and its Reload (with the dependents requeued after it and the reload part of PR3b's reset set), and the forced re-audit (`writer-revision.txt`, `forced-reaudit-pending.txt`).

- **Files.** `Private/Audit/ExternalChangeQueue.h/.cpp`: `FExternalChangeQueue`, the pending sets, the registry event clock, retry counts and parking, with time passed in. It took over the retry counts that stage B kept in `FExternalChangeState`. `Private/Audit/StaleCheckWorker.h/.cpp`: Phase 2's `ComputeStaleEntries`, moved out of the subsystem and taking an `FStaleHashJob{Entries}`, plus `PlanIncrementalBatch`, `MakePackageEntry` and `SourceExists`. `FStaleHashResult` gains `MissingPackages` and `FailedReads`.
- **Handlers.** The stage B subscriptions to `OnAssetsAdded` and `OnAssetsUpdatedOnDisk` became the trigger (one handler for both; same `TConstArrayView<FAssetData>` signature on 5.5-5.8). They still set the walk's invalidation flag first. The registry broadcasts on the game thread only (`CanBroadcastEvents`, 5.7 `AssetRegistry.cpp:10614`). Every asset in an event goes through `FAuditLoadGuard::AddBrokenBlueprintSeed` first, from any root, with no package read of its own (those leak in the engine). For a file the gatherer read, the event's `FAssetData` is that read. For a resident package, and for `AssetCreated`, it is the in-memory overlay instead. The residual: a resident Blueprint outside the audited roots, synced to a version with no generated class, is not seeded (an audited one is, from the batch's disk read). Seeds landed between runs reach `skipped.md` without a run: `OnChangeTick` rewrites the skip report and manifest at idle when `GetSkipSetVersion` moved, once a run has written them (so the load guard is initialized). An auditable package is then kept if it is a Blueprint (a `GeneratedClass` tag, or a class in the last class sets), `TryMakeEntry` gives `Entry` or `UnknownClass`, or an audit already exists for it. A parked package is kept whatever it is. Every package in an event, kept or not, requeues the deferrals it blocks.
- **The initial scan.** The registry emits `Added` for every asset it gathers at startup (5.7 `AssetRegistry.cpp:8157`), and for the premade registry. While `IsLoadingAssets()` holds, the handlers ignore events entirely, for the queue and the clock alike: the startup run begins only after the scan and covers every file, and its loads start at least `IdleSettleSeconds` (5 s) after it, so they are not delayed. With watching off, a removal during the scan still deletes at once, as before.
- **The clock.** `Added`, `UpdatedOnDisk`, `Removed` and `Renamed` all restart it, before any filtering and with watching off too. `OnAssetsUpdated` (in-memory tag updates) is not subscribed: Fathom's own loads cause those (`PushProcessLoadedAssetsBatch`), and they would hold its loads forever.
- **Batches.** `OnChangeTick` (`FTSTicker`, 0.5 s, for the subsystem's lifetime) first drains the write state's landed and rejected writes, then, with no run in progress: a `Fathom.Reaudit` request, the reload seam (`TryProcessReloadRequest`, a no-op until C2), then a due batch: 3 s since the last registry event and the last requeue, or 120 s since the first pending change. The batch is taken at `BuildingList`, so changes during `WaitingForRegistry` join it. `PlanIncrementalBatch` resolves each changed or removed package once: no `.uasset` and no `.umap` means the source is absent and the audit is deleted; an auditable `.uasset` becomes an entry with no asset yet; an auditable package that is only a `.umap` is left to on-save, as the startup list does; a package outside the audited roots is left out. "Source absent" includes a package under no mounted root (an unmounted plugin). `FExternalChangeQueue::ShouldDeleteAudit` decides the batch's deletes, the hash's missing sources, a save as a redirector, and the sweep's source check. Two deletes bypass it: a removal with watching off (the registry's word, as before PR5) and the sweep's drop of a package that is no longer auditable (policy, not existence).
- **Incremental Phase 2.** The same worker as the full runs: `ExpectedHash` is the stored audit hash, empty if the audit is missing, so an unchanged file (a self-save included) is hashed and nothing more, and package data is read only for changed files and missing audits. The class sets are recomputed per batch. Then, for every run kind: a missing source deletes the audit after a game-thread check of both extensions; a read failure is a retry; and every stale entry's disk data goes through `IsLoadSafeBlueprintAsset` too, seeding failures through `FAuditLoadGuard::AddBrokenBlueprintSeed` (the shared closure, `AddUnloadableSeed`). The entry then takes the stage B path: `ClassifyDiskPackage` on the disk assets, `SetAsset`, the gate.
- **Delete rule.** Only "source absent" (the batch plan, or `Missing` from the worker) or `EDiskPackageVerdict::Delete` (a redirector on disk) deletes, in every run kind. `NotAudited` is counted as skipped and keeps the audit; `Retry` (no assets, unknown class) is a retry. A deletion also clears the package's deferral and retry state and issues a new write generation, so a write in flight cannot bring the audit back.
- **Removed and Renamed.** Both go through `HandleRemovedPackage(OldPackage)`, with no class test (bug 10): if an audit exists at the old path it is queued as a removal, and the batch plans it like a change, so a file that came back (bug 9) is classified, and a redirector deletes. In-editor renames leave the old package dirty with a redirector, so the gate's dirty skip leaves it; `OnPackageSaved` deletes the audit when a package whose primary asset is a redirector is saved (the delete rule's redirector case), and the batch deletes it if the redirector is already on disk. With watching off, the audit is deleted at once, still without a class test. That is wider than before PR5, which deleted only for the audited classes: any registry removal of an asset in an audited package that has an audit now deletes it, including one the registry drops from a re-gathered package whose file remains. A source check is not used there, because an in-editor delete raises the event before the file is removed.
- **Retries.** Every retry source goes through `FExternalChangeQueue::NoteRetry`: a gate retry, an unknown class on disk, a failed load, a read failure in Phase 2, and the write state's new `Requeue` (an `ExpectedHash` or stat mismatch, a temp file that could not be written, a replace that failed; never a write whose generation is no longer the latest, checked at the rejection). Attempts 1-4 requeue the package and push the next batch a quiet gap out; the 5th parks it, logged at `Log` and as `[reaudit] <pkg>: parked(<reason>)`. A retry of a parked package (a write requeue that lands late) counts nothing and logs only the Verbose line. Counts reset when an event names the package, and when its write lands: the write state also records landed writes, since clearing at dispatch would let a write that keeps failing loop forever. Startup and `Fathom.Reaudit` retries requeue too, into incremental batches. With watching off, retries still requeue: they finish work a run started.
- **Deferrals.** An event naming package X, or a save of X, requeues every deferral whose `BlockingPackage` is X, parked packages excepted (one pass over the deferrals per event batch); the deferral itself stays until the re-audit resolves it. With watching off, nothing is requeued, and a removal deletes the audit at once through `DeleteAuditForPackage`, which issues a new write generation: unlike before PR5, a write in flight for the package is superseded and cannot bring the audit back.
- **Load quiet rule.** In `ProcessingStale`, after the idle and compile gates: `FExternalChangeQueue::CanLoad`, 3 s since the last registry event or 300 s of one continuous wait, which then holds for the rest of the run. It applies to every run kind and with watching off.
- **Done.** No GC (mid-run GC pacing is unchanged). The skip report and manifest are written by every full run, and by an incremental run only when `FAuditLoadGuard::GetSkipSetVersion` (new) moved since the last write. Full runs, and incremental batches with 25 or more packages that can leave orphans (removals, absent or missing sources, and new files with no audit, each counted once), owe the sweep; a Save All of changed assets does not. Its rule, `FExternalChangeQueue::DecideSweep`: a package pending or parked is kept; one no longer auditable, or with no source file, is deleted; one whose file exists but has no registry assets is requeued (`OnPackageChanged`), so the batch's delete rule decides; anything else is kept. That makes the sweep safe mid-sync on every version: the registry can lag the disk in ways no API reports (`IsGathering` and `IsLoadingAssets` do not cover the directory watcher's own async gather, and a locked or partial file in the gatherer's blocked list broadcasts nothing). As a courtesy to a sync, the sweep still waits for `CanSweepNow` (nothing pending, 3 s since the last registry event, the registry not gathering: `IsGathering` on 5.6+, `IsLoadingAssets` on 5.5, where `IsGathering` is not on `IAssetRegistry`); `bSweepOwed` carries it to a later idle tick of `OnChangeTick`, logged at `Log`. After 10 minutes owed it runs anyway (`SweepOwedCapSeconds`), so a busy editor cannot starve it. `Fathom.CancelAudit` drops an owed sweep; the next full run owes it again. The source check is a stat per audit file still in the registry, on the game thread. The temp file sweep stays with full runs. PR3b's reset runs at every `Done`. A quiet incremental run (nothing audited, deleted or deferred) logs its summary at `Log`.
- **`Fathom.Reaudit`.** Sets a flag; `OnChangeTick` un-parks everything (`ClearParked`) and starts a `Reaudit` run, which re-runs Layer 1 add-only (`FAuditLoadGuard::RescanBlueprintsAddOnly`) before `BuildStaleCheckList`, and sweeps at `Done`. It does not set `bForce`, so it reads package data only for stale entries. Pending changes stay queued and run after it, mostly hashing to "unchanged".
- **`Fathom.CancelAudit`.** Now acts in every phase and run kind: it sets the run's cancel flag (the hash worker stops at the next file and the run goes to `Done` from `BackgroundHash`; other phases jump to `Done`), drops pending changes but keeps pending removals, drops a pending `Fathom.Reaudit`, and keeps deferrals. A cancelled run writes the skip report and manifest (unless it was cancelled before `BuildingList`, when the load guard may not be initialized and an empty report would replace the last one) and sweeps nothing. Sources found missing by a cancelled hash still have their audits deleted. Run counters are reset in `StartRun`, so a run cancelled early reports its own counts. Before, it acted only during `ProcessingStale` and still swept. Unprocessed packages of a cancelled incremental batch are dropped; the next launch or `Fathom.Reaudit` finds them.
- **`Fathom.Audit.WatchExternalChanges`** (bool, default 1), read on every event and tick: at 0, events only move the clock, nothing is queued and no deferral is requeued on an event, a removal deletes at once; `Fathom.Reaudit`, the gate, the quiet rule and run retries work as before. Since C2, reloads and resolved deferrals (blocker saved, reloaded, unloaded, or clean again for `dependency-dirty`) still requeue.
- **Load guard.** `AddUnloadableSeed(Registry, Package, Reason, Detail)`, `AddBrokenBlueprintSeed`, `RescanBlueprintsAddOnly` and `GetSkipSetVersion`. `Initialize`'s closure walk is the shared `TaintHardReferencers`. Nothing is ever removed in-session.
- **Deinitialize** removes `OnChangeTick` and unregisters `Fathom.Reaudit` as well as the earlier tickers, events and `Fathom.CancelAudit`.
- **Tests.** `Fathom.Audit.ChangeQueue`: the quiet gap, the 120 s cap, the load rule with its 300 s cap and per-run re-arm, retries waiting a gap, parking after 5, un-parking by change, removal and `ClearParked`, requeueing the deferrals a package blocks (not parked ones), removal queueing, cancel keeping removals, the delete rule per verdict, `DecideSweep` (held wins and is never statted; a file on disk with no registry assets is requeued, never deleted), held covering pending changes, removals and parked packages, `CanSweepNow` and the owed-sweep cap, a retry of a parked package, `AddBrokenBlueprintSeed` on an `FAssetData` whose `GeneratedClass` is `None` (seeded once, the skip set version moves once), and watching off. `Fathom.Audit.IncrementalBatch`: on packages saved under `/Temp/`, a batch is planned, a self-save hashes as unchanged, a file replaced by another revision is stale with relocated disk data and is `NotAudited` (kept), a redirector's verdict deletes, a package outside the audited roots is left out, the sweep-worthy set (new files, a removal, a removed and absent package counted once), a missing audit reads the file, a removal whose file is back is planned as a change, an absent one is `SourceAbsent`, and a file gone before the hash is reported missing. The subsystem does not initialize under `-unattended`, so no test drives `OnChangeTick` or a write end to end; the gate and the write are covered by the stage B and PR3 tests.
- **Open.**
  - A save emits a registry event too, so a self-save queues a batch that only hashes; while a run is loading, a save also holds its loads for 3 s.
  - The sweep's source check costs a stat per audit file still in the registry, on the game thread, at full-run `Done` and after large batches.
  - An asset renamed in the editor whose redirector is never saved keeps its old audit until the old file goes or the redirector is saved.
  - An asset whose class is in a C++ module that is not loaded classifies as `UnknownClass`, so a change to it retries and parks (5 attempts) where the startup list drops it.
  - The handler stats the audit path for every changed asset in an audited root that is not an audit candidate (a texture, say): one stat per asset on the game thread during a large sync.
  - Requeued write rejections and run retries are noted between runs too, so `OnChangeTick` can start incremental runs with watching off; they stop at parking.

#### Resolution and notification

Hooks only record on the game thread:

- `OnPackageReloaded` (`PostPackageFixup` names, requeued at `PostBatchPostGC`);
- `OnPackageSaved` (clears deferrals blocked by that package);
- `GetPostGarbageCollect` (rare under `RF_Standalone`);
- registry events (above);
- `OnEndLoadPackage` (witnesses).

The deferral map is `TMap<FName, FDeferral{Reason, BlockingPackage}>`.

**Notification.** One `SNotificationItem`, held by a member `TWeakPtr`, updated in place, dismissed when empty and on `Deinitialize`.

- Text: "Fathom: N assets are loaded with content that changed on disk or cannot be verified. Reload"; `dependency-dirty` counts are listed separately.
- It offers the distinct non-dirty blocking packages with reason `changed` or `unverifiable` (reloading a clean package is safe) whose disk `FAssetData` passes `IsLoadSafeBlueprintAsset`.
- The button uses `CreateWeakLambda` and only sets a flag. `OnChangeTick` then calls `UPackageTools::ReloadPackages(Set, Err, Interactive)` and requeues the set's dependents. A direct call would be re-entrant through `LoadObject`'s slow-task Slate pump (`UObjectGlobals.cpp:2408-2413`).
- The tooltip warns that saving overwrites the synced revision.

The witness, the gate and the notification stay active with `WatchExternalChanges` at 0.

#### `Fathom.Reaudit`, cancel, forced re-audit, Step 0

- **`Fathom.Reaudit`** sets a flag. The run goes from `BuildingList` with the sweep, and clears parked state.
- **Cancel** sets an atomic flag that the hash worker checks per file. It clears pending changes except removes, and keeps deferrals. A cancelled run writes the skip report and manifest, but no sweep and no marker.
- **Forced re-audit (bug 8).**
  - A missing or old `Saved/Fathom/writer-revision.txt` (constant `WriterRevision`) sets `bForce` on all startup entries. Forced entries get the full read and gate.
  - The marker is written when that pass reaches `Done` uncancelled.
  - Every entry not audited (deferred, load-guard skipped, parked, failed load, requeued) goes to `Saved/Fathom/forced-reaudit-pending.txt`. Later runs force only those and remove each once audited. Load-guard skips stay until no longer skipped.
- **Step 0:**
  - **Handle check:** `handle.exe` after the startup audit, with and without PR3b, by class.
  - **Relink:** source control `ResetLoaders`, change the file, open a referencer; expect `deferred(unverifiable)`.
  - **Benign relink:** the same without a change; expect witness kept, no deferral.
  - **Rename:** external rename into another folder.
  - **Deferral ratio** by reason.
  - **Gap probes** (`LogAssetRegistry` Verbose plus Process Monitor) during `git checkout`, `[IO.File]::Replace`, a folder move, and Perforce or Plastic if available.

**As implemented (PR5 stage C2).** The resolution hooks, the notification and its Reload (with PR3b's reload reset), and the forced re-audit. This completes PR5. Updated after review round 1 (nested ticks, a resumable forced pass, reloadable packages only, and the minors).

- **Files.** `Private/Audit/ReloadOffer.h/.cpp`: `FReloadCandidateFacts`, `FReloadOffer`, `ReloadOffer::Compute` (the offer, pure) and `ReloadOffer::PackagesToRecheck` (what a reload requeues, pure). `Private/Audit/ForcedReaudit.h/.cpp`: `FForcedReaudit`, the marker and the pending list with the directory and the time passed in. `FExternalChangeState::ClearDeferralsBlockedBy`, `FExternalChangeQueue::OnPackagesReloaded` and `FExternalChangeQueue::RequeueResolved` are new, and `FAuditPackageReadOptions::bSkipHash`. No `Build.cs` change: `Slate`, `SlateCore` and `UnrealEd` (for `UPackageTools`) were already dependencies.
- **Hooks**, all recording only, on the game thread:
  - `FCoreUObjectDelegates::OnPackageReloaded` (`EPackageReloadPhase`, `FPackageReloadedEvent*`; same declaration and phases on 5.5-5.8, `PackageReload.h`; `GetOldPackage`/`GetNewPackage` are `FORCEINLINE` on 5.5 and 5.6 and `UE_FORCEINLINE_HINT` on 5.7 and 5.8). `PostPackageFixup` records `GetNewPackage()->GetFName()`: the event exists only when the new package loaded (`GeneratePackageReloadEvent`, 5.7 `PackageReload.cpp:501-505`), and the new package carries the old name, the old one having been renamed to `*_DEADPACKAGE` (`:467`). `PostBatchPostGC` (broadcast with a null event after the batch's purge GC, `:822`) moves the batch's names to a settled set: Fathom's own while its Reload runs, otherwise another tool's (Content Browser Reload, an in-editor source control operation). `OnChangeTick` resolves them: `PackagesToRecheck` (the reloaded packages, their direct registry hard referencers, and every deferral they blocked, kept if `IsAuditablePackage`) goes to `OnPackagesReloaded`, which un-parks, resets retries and queues; then the deferrals they blocked are cleared, since the resident copies now match their files. The reloaded package's next end-load makes a fresh witness: the old record holds the renamed `UPackage`, which `FindLive` ignores.
  - `OnPackageSaved`, beyond stage B's own-deferral clear, requeues (`RequeueResolved`) and clears every deferral the saved package blocked: the save removed the reason, and overwrote the synced revision, so nothing is left to reload for them. The requeue re-checks them, deferring again if something else blocks.
  - `FCoreUObjectDelegates::GetPostGarbageCollect()` (5.5-5.8) sets a flag; `OnChangeTick` then requeues (`RequeueResolved`) and clears every deferral whose blocking package is no longer resident (`FindPackage` not valid): its next load reads the disk. It fires on every GC, the reload's purge GC and Fathom's own included; the check is one `FindPackage` per distinct blocking package.
  - `UPackage::PackageDirtyStateChangedEvent` (static `FOnPackageDirtyStateChanged`, 5.5-5.8 `Package.h`; broadcast from `SetDirtyFlag` on a change only, in the editor, not for script, PIE or transient packages) records game-thread packages that went clean. `OnChangeTick` requeues (`RequeueResolved`) only the `dependency-dirty` deferrals they blocked, without clearing them: an undo or revert may make them verifiable, and the re-check clears or replaces them. A `changed` or `unverifiable` deferral still needs a reload, and a Blueprint compile toggles its dependents dirty and clean again, which would requeue them for nothing. A save also fires it; the duplicate requeue is a set insert.
  - `ReloadDiskChecks` entries for packages that no longer block any deferral are pruned each tick.
- **Watching off.** `Fathom.Audit.WatchExternalChanges 0` leaves the witness, the gate and the notification active. Resolutions requeue regardless of watching, consistent with C1's retry rule: a reload (Fathom's or another tool's), a save, an unload and a package going clean resolve resident state, not a change on disk, so they finish what a run started. `RequeueResolved` and `OnPackagesReloaded` also un-park and reset retries, so a parked deferral gets its chance once its blocker resolves. Only registry events (`RequeueBlockedBy`, `OnPackageChanged`) stay off.
- **The offer** (`ReloadOffer::Compute`, given each distinct blocking package's facts once): a deferral whose blocking package is not resident is resolved (`GoneBlocking`) and counted nowhere; a dirty blocking package, or a `dependency-dirty` deferral, counts towards `NumWaitingOnDirty` and is never offered (a `dependency-dirty` deferral whose package is clean again, after an undo, still is not); a clean package that cannot be reloaded in place is listed under `NotReloadablePackages`; a clean `changed` or `unverifiable` one is offered once its file is known to be safe to load, listed under `UnsafePackages` if it is not, and under `NeedsDiskRead` until it is read. The offer is the distinct offered packages, sorted, plus the deferred audits waiting on them.
- **Reloadable in place** (`IsReloadablePackage`, `FReloadCandidateFacts::bReloadable`). Reloading engine content leaves engine statics dangling (default materials and the like are rooted and held by raw pointers), so only project content is offered: `IsAuditablePackage` (under `/Game` or a project plugin's mount, not an external actor or object package), a file on disk, not `PKG_CompiledIn`, not `ContainsMap()`, and no object in the package (`ForEachObjectWithPackage`) that is rooted, a `UWorld` or `ULevel`, or external (`IsPackageExternal`). The rest is not offered and shown as a count ("held by the engine"); a restart picks the change up. Blueprints loaded during the initial engine load, for example through C++ `ConstructorHelpers`, are rooted, so they are never offered: restart the editor instead.
- **Disk check.** `CheckReloadCandidateOnDisk` reads the blocking package's file without the hash (`ReadPackage` with `bSkipHash` and the registry: summary and registry data), and caches, by the file's stat, whether every asset passes `IsLoadSafeBlueprintAsset` and no package the file imports is `IsUnloadable` (the reload loads those too); a package the load guard lists is never safe. A read that fails or a file that moves counts as unsafe until the stat changes. A broken Blueprint found there also seeds the load guard. The read leaks in the engine (see "Carried into PR5"), once per (package, stat), only for blocking packages. Each refresh reads files up to `ReloadDiskBytesPerRefresh` (32 MiB by file size, at least one file), so a large sync spreads the reads over ticks; the click reads whatever is left, without hashing. Each call reads a candidate at most once: one whose stat moved again stays unread, is not offered (or reloaded) this time, and a later refresh retries it.
- **The notification.** One `SNotificationItem`, held by a `TWeakPtr`, following the editor's own persistent notifications (`FPerformanceMonitor`): `bFireAndForget` off, `ExpireDuration` 0, `CS_Pending`, buttons visible in `CS_Pending`, `SetText`/`SetSubText` in place (5.5-5.8, `SNotificationList.h`). Text: "Fathom: N assets are loaded with content that changed on disk or cannot be verified." (singular form for one), with sub-text lines for the audits waiting on them, those waiting on unsaved changes ("never reloaded"), packages not offered as unsafe, and packages not offered as not reloadable in place. Buttons: **Reload**, whose tooltip names up to 5 packages, says their open editors are closed first (`UAssetEditorSubsystem::HandlePackageReloaded` closes them at `PrePackageFixup`), and warns that saving one instead overwrites the revision on disk with the loaded copy; and **Dismiss**, which hides it until a package outside the dismissed offer needs a reload (the item has no close button of its own) and cancels a Reload click still waiting. `Fathom.ShowReloadNotification` brings it back. Both buttons are `FSimpleDelegate::CreateWeakLambda(this, ...)` and only set a flag; the tooltip is a `TAttribute<FText>::CreateWeakLambda`.
- **Debounce.** `OnChangeTick` refreshes it only with no run in progress (during a run the deferrals are still moving and the item is left as it is), at most every 2 s, and touches the item only when the offer differs from the one shown (`FReloadOffer::operator==`, which ignores the read and resolved lists). It is created once and closed (faded, `CS_Success`) when the offer is empty, and on `Deinitialize` (`CS_None`). Every Slate call checks `FSlateApplication::IsInitialized`; the subsystem itself never initializes in a commandlet, a cook or under `-unattended`.
- **Nested ticks.** Some engine code ticks the core ticker from inside a modal or a long operation: the source control submit dialog's widget tick (5.7 `SSourceControlSubmit.cpp:769`), material baking (`MaterialBakingModule.cpp:716`) and HLOD builds (`HierarchicalLOD.cpp:899`). `OnChangeTick` and the run's ticker then run nested, mid-operation. `IsSafeToLoadAssetsNow` therefore also waits while `FSlateApplication::Get().GetActiveModalWindow()` is valid or `GWarn->GetScopeStack()` is not empty (an active slow task; `FSlowTaskStack` is a `TArray<FSlowTask*>`; both 5.5-5.8), through `IsInsideModalOrSlowTask`. That covers the run's loads, PR3b's resets and the Reload alike. `WaitForEditorIdle` checks PIE, modals and slow tasks before its bypass: they never count towards the give-up budget and are never bypassed, which covers only async loading, editor package loads and GC. A wait over `ModalOrSlowTaskLogSeconds` (180 s) logs once at Display with the top slow task's `DefaultMessage`, or that a modal window is open. Slow tasks themselves do not pump the core ticker. Those waits log the throttled Verbose "Deferring audit loads" line with their reason, and the block clock restarts when a run ends or is cancelled and when a reload request is cleared; the long-wait line is skipped during Fathom's own reload. A run waits for the whole PIE session; incremental batches, the owed sweep and the completion of the forced pass resume when it ends. `ReplaceAuditFile` fails at once, without retries, when the destination is a directory.
- **Reload.** `TryProcessReloadRequest`, from `OnChangeTick` with no run in progress, once `IsSafeToLoadAssetsNow` holds (the request waits otherwise: PIE, a modal or slow task, async loading, an editor package load, GC). It recomputes the offer with every candidate read, drops any package dirtied since, and calls `UPackageTools::ReloadPackages(const TArray<UPackage*>&, FText&, EReloadPackagesInteractionMode::Interactive)` (the non-deprecated overload on 5.5-5.8; the `bool bInteractive` one is deprecated since 4.21). The call is wrapped in an end-load capture, and its witnessed packages join PR3b's reset set (`ReleaseRunLoaders`; `QualifiesForLoaderReset` keeps only clean post-init witnesses, which the reloaded packages are). `bReloadInProgress` is a reentrancy guard: `OnChangeTick` returns at once while it is set, in case a modal raised during the reload pumps the core ticker, and a click during the reload is dropped. The error text, if any, is logged as a warning and shown as a `CS_Fail` toast (not a modal dialog, which would pump Slate from inside `OnChangeTick`). Then the settled names go through `ResolveReloadedPackages`.
- **Forced re-audit (bug 8).** `FForcedReaudit::WriterRevision` is 1. No install has the marker yet, so every existing install gets exactly one forced pass, which self-corrects audits that bugs 2-4 and 14 left with old content under a new hash; a fresh install pays the same pass, which its first run would mostly do anyway. A marker that is missing, unparsable or older owes the pass; a newer one (a downgrade) does not.
  - Until the pass starts, every full run (`Startup`, and `Reaudit` if the startup run was cancelled before its list) and every incremental entry is forced. `ApplyForcedReaudit` runs right after the list is built; a full run first calls `BeginFullRun` with its candidates, the entries plus the packages `FilterUnloadableStaleEntries` took out (`RunLoadGuardSkipped`), which all become pending. From then on only pending packages are forced.
  - **Progress.** From `BeginFullRun` the pending list is saved with an `@in-progress N` line: at once, then every 60 s, on time only since the sorted write of a large list is game-thread work (`OnChangeTick`, during runs too), at a cancelled `Done`, and at `Deinitialize`, which first drains the landed writes. At the next launch, a marker older than the revision with a pending list in progress for the current revision resumes: only the listed packages are forced. A pending list without that line, or for another revision, is ignored and the full pass is owed.
  - `Resolve` takes a package off the list when an audit of it lands (`FAuditWriteState::TakeLanded`, on-save writes included: both are verified writes of content that matches the file), when the disk verdict is `NotAudited` or no auditor takes it (nothing to audit, so nothing owed), and when its audit is deleted. Deferred, dirty-skipped, load-guard-skipped, parked, failed and requeued entries stay.
  - At `Done`, a full run that is not cancelled completes the pass: the pending list is written first, still in progress, then the marker (`writer-revision.txt`, the revision), both through `AuditWrite::WriteAtomic`. A crash between the two resumes the pass from the list; with a current marker the in-progress line is ignored, and the next save drops it. A cancelled pass writes no marker and resumes at the next full run.
  - Afterwards, at each launch the pending list is read back and only those packages are forced. A full run drops a pending package it does not cover only when it is gone (`IsAuditablePackage` false, or `FPackageName::DoesPackageExist` false), not for a transient gap in the list (an unknown class, a disabled plugin); a load-guard skip is still a candidate, so it stays pending until it loads. After the pass, the list is rewritten (or deleted when empty) whenever it changed. A failed write warns once and is retried every 30 s. `SweepStaleTempFiles` now also sweeps `*.txt.*.tmp`.
  - **Cost and choice.** A forced entry takes the full worker read: hash, summary and registry data, then the gate, as a changed file does. The registry read leaks one `FAssetData` set per file in the engine (see "Carried into PR5"), so the forced pass leaks as a first run with no audits does: roughly 1-2 KB per asset, tens of MB for tens of thousands of assets, once per writer-revision bump; later launches read only the pending packages. The lighter alternative, forced entries hashed and loaded without the registry read, was rejected: the gate needs the disk summary for clauses (a) and (b) and for `changed`, and the disk dependencies to start the walk, and the registry's own data for a resident package is overlaid with memory. Skipping the read would make the gate unsound exactly where the pass matters, on resident assets with matching hashes.
- **Logs.** The startup run logs at Display that the pass is owed, or resumed with N left, and how many entries it forces, and at `Done` that it completed with N left, or that it was cancelled. Later forced entries log at Log. The run summary's deferral line points at the notification. Each reload logs at Display what it reloaded and how many audits it queued. A package not offered because of its file, or an import, logs at Log.
- **Console.** `Fathom.ShowReloadNotification` re-shows a dismissed notification (or logs that nothing needs a reload). `Fathom.Reaudit`'s help says it also finishes an unfinished forced pass.
- **Tests** (after review round 2 the forced test also covers time-only in-progress saves, a cancel mid-pass resuming, and a failed marker write staying resumable). `Fathom.Audit.ReloadOffer`: the offer on synthetic deferrals and facts (a self-deferral and a shared dependency each offered once, sorted, guarded by a count check; `dependency-dirty` and dirtied-since counted apart and never offered, including a dependency-dirty package clean again; unsafe, not reloadable and unread packages not offered; a package gone reported as resolved; facts fetched once per blocking package; offer equality), `IsLoadSafeBlueprintAsset` on a Blueprint whose generated class reads `None`, `PackagesToRecheck` (reloaded, referencers, blocked deferrals, the auditable filter, each once), `OnPackagesReloaded` (queues with watching off, un-parks and resets retries), `RequeueResolved` (watching off, self-deferrals, un-parks; `RequeueBlockedBy` still off), and `ClearDeferralsBlockedBy`. `Fathom.Audit.ForcedReaudit` on a scratch directory: no marker owes the pass, nothing is saved before it starts, the start is saved in progress, saves wait for the period, completion writes the pending list then the marker, the next load forces only the pending ones, an interrupted pass resumes with only the remainder and completes, an older pending list (in progress or not) is ignored when the pass is owed, uncovered packages are kept unless gone, an empty list deletes the file, older and newer revisions, a cancel, and an unparsable marker. `Fathom.Audit.PackageRead`: a read with `bSkipHash` has package data and no hash. The notification's Slate side, `ReloadPackages`, `IsReloadablePackage`, the disk-check cache and the hooks are not driven by tests: the subsystem does not initialize under `-unattended`, and the cache is subsystem state keyed by a live package's file.
- **Open.**
  - The reload re-checks only direct hard referencers of the reloaded packages. Deeper referencers are re-checked only if they were deferred on a reloaded package; an unchanged one keeps its audit (the cross-asset non-goal).
  - A pending package that can never be audited for a reason the list does not see (a dirty skip that is never saved, a deferral never resolved) is forced again at each launch: one full read each, until it resolves.
  - The dirty-state hook takes only game-thread broadcasts.

#### CVars

| Name | Type | Default | PR |
|---|---|---|---|
| `Fathom.Audit.WatchExternalChanges` | bool | true | 5 |
| `Fathom.Audit.Debug.MaxIdleWaitSeconds` | float | 0 | 2 |
| `Fathom.Audit.Debug.ForceNotIdlePeriod` | float | 0 | 2 |
| `Fathom.Audit.Debug.WriteDelayMs` | int | 0 | 3 |

### PR6 (optional, after Step 0)

- **Diff load** (`DiffUtils::LoadPackageForDiff`, 5.7 `DiffUtils.h:369`). Needs package-name overrides in gathers and GC verification.
- **Release of `RF_Standalone`**, default off. Known problems: attribution; skipped `UnloadPackages` cleanup (`PackageTools.cpp:471-597`); undo needs `PackageDirtyStateChangedEvent`; opened assets are not helped.
- **Raw watcher**, if Step 0 shows gaps.
- **Commandlet pre-load MD5** (bug 13).

## Files to change

| File | PR | Change |
|---|---|---|
| `Private/BlueprintAuditSubsystem.cpp`, `Public/BlueprintAuditSubsystem.h` | 1-5 | Autosave filter; idle gate and cvars; one-asset dispatch and removal of `InFlightPackages`; `WriteVerified` dispatch; PR3b reset; `StartRun`; worker read; gate; witness and relink; handlers; batch; retries; deferrals; notification; `Fathom.Reaudit`; forced re-audit (`WriterRevision`, both files). The header forward-declares `FAuditWriteState` and `FExternalChangeState` (held by `TSharedPtr`). `FStaleCheckEntry` gains `CurrentHash` (PR3), `Asset` and `bForce` (PR4). `Deinitialize` removes `OnChangeTick`, both registry events, `GetPostGarbageCollect`, `OnPackageReloaded`, `OnEndLoadPackage`, `Fathom.Reaudit`, and expires the notification. |
| `Private/Audit/AuditWrite.h/.cpp` (new) | 3 | `FAuditWriteState`, `FAuditWriteContext`, `FAuditFileStat`, `WriteVerified`, atomic move, tmp sweep. |
| `Private/Audit/StaleCheckClassifier.h/.cpp` (new) | 4 | `FStaleCheckClassifier`. |
| `Private/Audit/AuditPackageRead.h/.cpp` (new) | 5 | `FAuditPackageSummary`, `FDiskPackageInfo`, read pipeline, rename handling. |
| `Private/Audit/ExternalChangeState.h/.cpp` (new) | 5 | Witnesses, identity clauses, deferrals, retry counts; pending sets in stage C. |
| `Private/Audit/ReauditGate.h/.cpp` (new) | 5 | Dependency walk and its cache, the gate before the load, re-validation after it. |
| `Private/Audit/ExternalChangeQueue.h/.cpp` (new) | 5 (C1) | Pending sets, registry event clock, retries and parking. |
| `Private/Audit/StaleCheckWorker.h/.cpp` (new) | 5 (C1) | Phase 2 worker, incremental batch planning. |
| `Private/Audit/ReloadOffer.h/.cpp` (new) | 5 (C2) | The notification's offer and the requeue after a reload, as pure functions. |
| `Private/Audit/ForcedReaudit.h/.cpp` (new) | 5 (C2) | `WriterRevision`, the marker and the pending list. |
| `Public/Audit/AuditFileUtils.h`, `Private/Audit/AuditFileUtils.cpp` | 3 | `OpenSharedReader`, shared `ComputeFileHash`, `ReadStoredAuditHash(Content)`, atomic `WriteAuditFile`. |
| `Public/Audit/AuditExtensionRegistry.h` | 3, 4 | `FAuditWriteTask{FName, OutputPath, Serialize}`; `MakeStaleCheckEntry`; `WitnessClasses`. |
| `Public/Audit/AuditLoadGuard.h`, `Private/Audit/AuditLoadGuard.cpp` | 5 | `AddUnloadableSeed`, shared closure, skip-set change counter. |
| StateTree and PCG module `.cpp` | 3, 4 | `Serialize` tasks with `FName(*Str)`; `MakeStaleCheckEntry` with the `/Game/` filter; cross-package classes; load by `FAssetData`. |
| `Private/Tests/` | 3-5 | Automation tests below. |
| Docs, `Fathom/CHANGELOG.md` | each | Per PR. Bug 15 is filed on the Rider repo. |

## Edge cases

| Case | Behaviour |
|---|---|
| Non-resident asset changed | Audited from disk. |
| Resident, loader attached (Windows) | The external write fails at the lock. |
| Resident changed or unverifiable, clean | Deferred and offered for reload. |
| Relinked after a reset, unchanged | Witness kept; audited. |
| Relinked after a reset, changed | `unverifiable`; offered for reload. |
| Dirty resident or dirty dependency | Deferred, not offered; saving overwrites the synced revision. |
| Dependency read mid-write | Retry, not deferral. |
| Dependency reverted later | Its registry event requeues the blocked entries. |
| Self-save | Hash matches, no load. |
| File rewritten mid-run | Stat or `ExpectedHash` mismatch, then retry. |
| Interrupted copy | Tail tag fails, retry, parked, un-parked by the next event. |
| External rename or move | Disk data rebuilt under the real name; the old audit removed. |
| Unknown class on disk | Retry; never deleted. |
| Folder move | New side via `Added`; the old side via the sweep. |
| New hard reference to an unloadable package | `skipped(load-guard)` before the load. |
| Repaired Blueprint | Stays tainted until restart. |
| Nested instanced objects on save | Ignored; one audit per package. |
| Non-allowlisted dependencies loaded by Fathom | Stay locked (residual of bug 11). |
| Registry watcher disabled | No events; `Fathom.Reaudit` hashes known files and classifies from disk; new files are invisible. |
| Rider reading during a write | Never a missing or partial file. |
| Hard kill mid-write | At most an old `.tmp`, swept after 10 minutes. |

## Verification plan

### Builds

From the repo root:

```powershell
foreach ($e in 'D:\Epic\Engines\UE_5.5','D:\Epic\Engines\UE_5.6','C:\Epic\Engines\UE_5.7','D:\Epic\Engines\UE_5.8') {
  & "$e\Engine\Build\BatchFiles\RunUAT.bat" BuildPlugin -Plugin="$PWD\FathomUELink.uplugin" `
    -Package="C:\fbp\$(Split-Path $e -Leaf)" -TargetPlatforms=Win64 -Rocket
}
```

- Run one at a time, with a short `-Package` path and no `-NoHostPlatform`.
- Also build a real project with the plugin junctioned (`ue-version-compatibility.md:132`).
- Automation: `UnrealEditor-Cmd <proj> -ExecCmds="Automation RunTests Fathom" -TestExit="Automation Test Queue Empty" -unattended -nullrhi -ReportExportPath=<dir>` (`ue-version-compatibility.md:128`).

### Automation tests

| Test | PR | Asserts |
|---|---|---|
| `Fathom.Audit.Write.Generation` | 3 | An older generation never overwrites a newer one and is not requeued. |
| `Fathom.Audit.Write.ExpectedHash` | 3 | A mismatching `Hash:` is not written and the tmp file is deleted. |
| `Fathom.Audit.Write.Atomic` | 3 | Replace over an existing file; the destination is always complete. |
| `Fathom.Audit.StoredHash` | 3 | Parses `Hash:` from a string and handles it missing. |
| `Fathom.Audit.SharedRead` (`#if PLATFORM_WINDOWS`) | 3 | A file held by `OpenSharedReader` can be deleted and renamed over. |
| `Fathom.Audit.Classifier` | 4 | Native and derived classes, the extension stop, the DataAsset fallback, the `/Game/` filter. |
| `Fathom.Audit.PackageSummary` | 5 | Valid, truncated-tail, and garbage files. |
| `Fathom.Audit.PackageRead` | 5 | Registry data from a saved file; a renamed copy is relocated; a stat change is `Changed`. |
| `Fathom.Audit.DiskVerdict` | 5 | Delete only for an absent source or a redirector; unknown classes retry; dedupe's pick loads. |
| `Fathom.Audit.Witness` | 5 | Witness class set (a late extension included); first end-load, benign (counted) and differing relinks, saves, snapshot end-loads and saves, unknown stats, dead packages; capture, with the residents it relinked; the snapshot skipping packages never end-loaded; late extension classes snapshotted once; deferrals. |
| `Fathom.Audit.Identity` | 5 | Each clause and `Evaluate` on synthetic facts, the engine/content table, (c) needing the linker to read the judged file, a disk hash that differs beating (c) and (b), `file.allowdeleteopenfiles`. |
| `Fathom.Audit.Gate` | 5 | On packages saved under `/Temp/` and loaded back: a witness from a real end-load; (c) on a real loader, the linker matching only its own file, a save elsewhere recording no linker, and (Windows, hard) the open loader blocking an overwrite; unchanged entry proceeds and re-validates; a relinked resident fails re-validation, walked or not; relinked entry `unverifiable`; load guard over the closure; `dependency-dirty`; a dependency with no file path `unverifiable`; a garbage dependency ignored; a relinked dependency's summary read once per stat; after `ResetLoaders` and a replaced file, `changed` for the entry and its dependent; a moved file retries. |
| `Fathom.Audit.WalkCache` | 5 | Summaries keyed by stat, stat mismatch fails, invalid summaries not cached, reset. |
| `Fathom.Audit.ChangeQueue` | 5 | The quiet gap and 120 s cap, the load rule and its 300 s cap, retries waiting a gap, parking after 5 and un-parking, deferrals requeued by their blocking package, removal queueing, cancel keeping removals, the delete rule, `WatchExternalChanges` 0. |
| `Fathom.Audit.IncrementalBatch` | 5 | A batch planned and hashed on saved packages: self-save unchanged, replaced file stale with relocated disk data and kept (`NotAudited`), redirector deletes, non-auditable package left out, missing audit read, removal with the file back planned as a change, absent source, file gone before the hash. |
| `Fathom.Audit.BenignRelink` | 5 | A real ALT2 relink: A imports B, `ResetLoaders(B)`, C imports B. B's end-load fires inside the capture as a counted benign relink, its witness stays clean, and re-validation passes. |
| `Fathom.Audit.ReloadOffer` | 5 | The offer: distinct clean `changed`/`unverifiable` blocking packages that are safe on disk, deduped and sorted; dirty and `dependency-dirty` counted apart; unsafe, unread and gone packages not offered. The requeue after a reload, `OnPackagesReloaded` with watching off, `ClearDeferralsBlockedBy`. |
| `Fathom.Audit.ForcedReaudit` | 5 | Marker absent, current, older, newer and unparsable; pending list written on completion, read back, resolved, pruned, deleted when empty; load-guard skips persist; saves in progress on time only and never before the pass starts; an interrupted or cancelled pass resumes from the saved list; a failed marker write leaves the pass incomplete and resumable. |

### Manual

**Fixtures.** rev1, rev2 and rev3 of a DataAsset (string property), a Blueprint (variable default), a Blueprint DataAsset class, and a BehaviorTree with a Blackboard.

**Content tests (C)** assert that the body has the on-disk marker, that `Hash:` equals `(Get-FileHash -Algorithm MD5 <uasset>).Hash.ToLower()`, and that the `[reaudit]` line matches. Run with `-LogCmds="LogFathomUELink Verbose"`.

**Overwriting a resident asset** on Windows: use a package whose loader PR3b released, or 5.7+ with `file.allowdeleteopenfiles=1` in `[ConsoleVariables]` (clause (c) off). In-editor source control sync is not usable here because it reloads.

| # | PR | Test |
|---|---|---|
| 1 | 1 | Dirty asset, wait for an autosave: no audit write. |
| 2 | 2 | `ForceNotIdlePeriod 8`, `MaxIdleWaitSeconds 10`: progresses with no bypass. `ForceNotIdlePeriod 1000`: bypass after 10 s; restart the editor and confirm it is re-armed. After PR5, also in-session: after the bypass, `Fathom.Reaudit`, and the gate waits again. |
| 3 | 3 | C. `WriteDelayMs 2000`, save twice quickly: final audit equals the final file. |
| 4 | 3 | C. `WriteDelayMs`, a `File.ReadAllText` loop during writes: never missing or partial; converges to the final file. |
| 5 | 3 | Hand-seed a `.tmp` dated 11 minutes ago and one dated now: startup sweeps only the old one. |
| 6 | 3 | `git checkout` touching unloaded assets during Phase 2 hashing: no "unable to unlink" from Fathom's reads. |
| 7 | 3 | C. Save a PCG graph with subgraph instances, and a DataAsset with an instanced DataAsset subobject: one audit, the top-level asset's. |
| 8 | 3b | After the startup audit, `handle.exe` shows no handle on allowlisted files Fathom loaded; non-allowlisted handles are reported. |
| 9 | 4 | C. Rename a `.uasset` file externally (new name, same folder) and restart: the new package is audited (bug 5). |
| 10 | 5 | C. Precondition: fresh at startup, never loaded. Copy rev2 over: audited rev2. |
| 11 | 5 | C. Resident asset (PR3b-released or cvar route), overwrite, `Fathom.Reaudit`: deferred; Reload: audited rev2. |
| 12 | 5 | C. Legacy content (authored in 5.5, copied unsaved to 5.7): delete an unchanged resident asset's audit file, `Fathom.Reaudit`: audited via (b) or (c). On 5.5, `ResavePackages -KeepPackageGUIDOnSave` (5.5 `ContentCommandlets.cpp:972`) on a resident asset with no loader: deferred. |
| 13 | 5 | C. Relink: source control revert of a dependency (`ResetLoaders`), change it externally, open a referencer, re-audit the referencer: `deferred(unverifiable)`. The same without a change: audited. |
| 14 | 5 | C. External rename into another folder while running: audited under the new name, old audit removed. |
| 15 | 5 | C. Registry watcher disabled (`AssetRegistry.DisableDirectoryWatcher=1`, 5.6+, restart): `Fathom.Reaudit` audits a modified known file with the correct class. |
| 16 | 5 | C. `WriteDelayMs`, two external writes during a run: final rev3; never rev1 content with a rev2 hash. |
| 17 | 5 | C. `[IO.File]::Replace` and `git checkout` on unloaded and resident assets; Perforce or Plastic if available. |
| 18 | 5 | C. Change the Blueprint class and the DataAsset: the DataAsset is deferred under the class, then audited after Reload. Class-only change: outdated DataAsset audit with a matching hash (non-goal). Same for the BehaviorTree with a changed Blackboard. |
| 19 | 5 | C. Add a hard reference to an already quarantined package: `skipped(load-guard)` before the load. |
| 20 | 5 | C. Truncated `.uasset`: retries, parked; completing the copy un-parks and audits it. |
| 21 | 5 | C. Removed then Added: audit persists. Redirector rename: old audit deleted. Folder move: old side swept by `Fathom.Reaudit`. External delete of a DataAsset whose class is a Blueprint: audit removed (bug 10). |
| 22 | 5 | Forced re-audit: delete the marker with one changed resident asset. The marker is written after the pass; only that asset is pending; the next restart forces only it. |
| 23 | 5 | Branch switch: `stat unit` and `LogStall` show no frame above the startup per-entry hitch; no load before the quiet gap; `Fathom.CancelAudit` works mid-hash and mid-processing. |
| 24 | 5 | C. Rider: 200 with the rev2 marker after Reload; 409 while deferred; `/blueprint-info` banner. |
| 25 | 5 | `WatchExternalChanges 0`: no event handling, immediate removal delete, `Fathom.Reaudit` works, and the gate still defers. |
| 26 | 5 | C. Reload with an asset editor open on an offered asset: the editor closes, the reload completes, the audit is requeued, nothing crashes. |
| 27 | 5 | C. Reload of a Blueprint placed in the current level: the placed instances are reinstanced, the level stays loaded, and the level itself is never offered. |
| 28 | 5 | C. Click Reload during PIE, then Dismiss before PIE ends: nothing reloads; `Fathom.ShowReloadNotification` brings the notification back. |
| 29 | 5 | C. Open Submit Content (source control) while a Reload is pending: nothing loads or reloads while the dialog is open; the reload runs after it closes. |
| 30 | 5 | Forced re-audit: delete the marker, quit mid-pass, relaunch: the log says the pass resumes with N left, and only those are forced; the marker is written when it completes. |
| 31 | 5 | C. A Mac or Linux editor, and a session with the editor domain enabled: the offer, the disk check and Reload behave as on Windows. |
| 32 | 5 | C. Engine or engine-plugin content changed on disk while resident, and a changed map: counted as not reloadable, never offered. |

**Final state after stage C2.** Every row from 13 to 32 still needs a live editor end to end, because the subsystem does not initialize under `-unattended`. Automation covers only their parts:

| # | Live only | Covered by automation |
|---|---|---|
| 13 | The source control revert, the external change and the re-audit's `deferred(unverifiable)`. | Relinked records, `unverifiable` and re-validation (`Gate`, `BenignRelink`). |
| 14 | Event order during the rename, and the old audit's removal. | Relocated disk data, a removal planned as a change, an absent source (`PackageRead`, `IncrementalBatch`). |
| 15 | All of it (needs a restart with the watcher off). | `DecideSweep`, classification from disk (`ChangeQueue`, `DiskVerdict`). |
| 16 | All of it. | `ExpectedHash`, stat and generation rejections (`Write.*`). |
| 17 | All of it, per tool. | None beyond the units. |
| 18 | The deferral under the class, the notification, Reload, and the re-audit after it. | The offer, the requeue after a reload, the deferral clear (`ReloadOffer`). |
| 19 | The `skipped(load-guard)` line in a session. | The load guard over the closure (`Gate`). |
| 20 | The un-park and audit after the copy completes. | Tail-tag validity, retries and parking (`PackageSummary`, `ChangeQueue`). |
| 21 | All four cases in a session. | Removal queueing, the delete rule, the sweep (`ChangeQueue`, `IncrementalBatch`). |
| 22 | The pass at startup, the marker after it, and the next restart forcing only the pending asset. | The marker and pending list bookkeeping, resume, cancel (`ForcedReaudit`). |
| 23 | All of it (frame times and cancel mid-run). | None. |
| 24 | All of it (Rider). | None. |
| 25 | The notification still offering Reload, and resolutions still requeueing. | Queueing with watching off, reloads and resolved blockers with watching off (`ChangeQueue`, `ReloadOffer`). |
| 26-29 | All of it (asset editors, reinstancing, PIE, the submit dialog). | The offer and its dirty and reloadable filters (`ReloadOffer`). |
| 30 | The resume in a session. | Interrupted pass resumes with the remainder, saves by period and count (`ForcedReaudit`). |
| 31 | All of it. | None. |
| 32 | `IsReloadablePackage` on live packages. | The not-reloadable branch of the offer (`ReloadOffer`). |

## Pushback and open questions

- **Rejected: a bulk-data class denylist.** Replaced by an allowlist; the reasons are under PR3b.
- **Not done: serializers reusing the worker MD5.** Their hash is what `ExpectedHash` verifies.
- **Open:**
  - extensions moving to `IsAuditablePackage`;
  - deferrals in the manifest, Rider skipping its commandlet while the editor is up, and bug 15 (all cross-repo);
  - load-guard rebuild on `Fathom.Reaudit`;
  - whether `dependency-dirty` relaxes after Step 0.

## Risks

- **Old content with a new hash.** Guarded by the identity clauses with witness and relink rules, the dependency walk, stat and summary checks, and `ExpectedHash` under the lock. Remaining assumptions: the witness window (a change during another system's load), renamed-package dependencies, and clause (c)'s Step 0 confirmation.
- **Locks.** Residual for non-allowlisted classes; measured in Step 0.
- **Deferral ratio.** The notification answers it; Step 0 measures it.
- **Game-thread cost.** End-load class tests and stats, dependency walks and summaries, batched `ResetLoaders`, and `LoadObject` under the existing gates.
