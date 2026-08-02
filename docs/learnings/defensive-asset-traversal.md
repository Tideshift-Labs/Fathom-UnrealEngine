# Defensive Asset Traversal: Surviving Broken References in Audits

Auditors walk user content, and user content gets corrupted: assets deleted out from under references, partially-loaded packages, editor crashes mid-save. Every "this pointer is always valid" assumption in engine data eventually meets an asset where it is not. This doc catalogs the crash classes found (one from a real user crash report) and the guards now in place.

## Crash class 1: Null entries in graph link arrays

A real user hit an access violation in `BlueprintGraphAuditor.cpp`: `UEdGraphPin::LinkedTo` contained a null entry. Corrupted or partially-loaded graphs can hold:

- null entries in `Pin->LinkedTo`
- orphaned pins whose owning node is gone (`GetOwningNode()` is `check(OwningNode)` in `EdGraphPin.h`, so this is a fatal assert, not just an AV)
- null entries in `Graph->Nodes` and `Node->Pins`
- null graphs in `UBlueprint::UbergraphPages` / `FunctionGraphs` / `MacroGraphs`

**Guards**: skip null links/pins/nodes/graphs everywhere; use `GetOwningNodeUnchecked()` (returns null instead of asserting) and skip null owners. The same pattern applies to RigVM: `URigVMPin::GetLinkedTargetPins()` results and `URigVMNode::GetPins()` entries are null-checked in `ControlRigAuditor.cpp`.

## Crash class 2: Properties with broken type metadata

When the asset backing a property's type is deleted (a Blueprint class behind a `TSubclassOf`, a user-defined enum or struct), the `FProperty` survives with a nulled type pointer. The engine then crashes in three places that auditors call constantly:

| Property | Nulled field | Crash site |
|----------|-------------|------------|
| `FClassProperty` | `MetaClass` | `check(MetaClass)` in `GetCPPType` (`PropertyClass.cpp`) |
| `FSoftClassProperty` | `MetaClass` | `check(MetaClass)` in `GetCPPType` (`PropertySoftClassPtr.cpp`) |
| `FObjectProperty` | `PropertyClass` | `check(PropertyClass)` in `GetCPPType` |
| `FEnumProperty` | `Enum` | `check(Enum)` in `GetCPPType` |
| `FInterfaceProperty` | `InterfaceClass` | `checkSlow` + unguarded deref in `GetCPPType` |
| `FStructProperty` | `Struct` | unguarded deref in `GetCPPType`, `ExportTextItem`, and `Identical` |

`Identical` matters as much as the export calls: every CDO-diff loop calls `Prop->Identical(ValuePtr, DefaultPtr)` before formatting anything, so the crash happens before any value-formatting guard can help.

**Guards**: `FathomAuditHelpers::HasBrokenTypeMetadata(Prop)` recursively checks these fields (including container inner properties and struct fields; struct recursion terminates because a struct cannot contain itself at the C++ type level). Every property gather loop skips broken properties before calling `Identical` or formatting. `FathomAuditHelpers::GetSafeCPPType` returns `Unknown` instead of asserting; `FormatScalarProperty` returns `(unavailable)`.

One subtlety: `DataTableAuditor` rows emit a `(unavailable)` placeholder rather than skipping, because row values are positionally aligned with the numbered column legend.

## Crash class 3: Cycles in "tree" structures

Recursive walkers over parent/child object references (BehaviorTree composites, BlackboardData parent chains, StateTree state hierarchies, knot/reroute chains) assume acyclic data. Corruption can produce cycles, which turn the walk into infinite recursion and a stack-overflow crash.

**Guards**: thread a `TSet<const T*>& Visited` through each recursive walker using the `Visited.Add(Ptr, &bAlreadyVisited)` idiom (single hash lookup). The Blueprint knot trace and ControlRig reroute trace already had this; BehaviorTree, Blackboard, and StateTree walks now do too.

## Crash class 4: Property chains resolved against the wrong container

Found via a real editor crash on startup auditing PCG graphs (Electric Dreams sample). Some engine systems cache `FProperty` chains that do **not** belong to the object you hold. PCG's `FPCGSettingsOverridableParam::Properties` is the example: for subgraph nodes the chain points into the referenced subgraph's user-parameter property bag, and for Blueprint elements into the Blueprint class, not into the `UPCGSettings` object. Walking such a chain with `ContainerPtrToValuePtr` against the wrong container reads garbage memory; the resulting fake `UObject*` then crashes inside `ExportText` (`GetExportPath` dereferencing a garbage class pointer). Nothing is null and no type metadata is broken, so crash classes 1 and 2 guards do not catch it.

**Guards**: before walking a cached property chain, verify ownership: `Container->GetClass()->IsChildOf(Chain[0]->GetOwnerStruct())`. Skip (or resolve against the correct owner) when it fails. See `GatherSettingsValues` in `PCGGraphAuditor.cpp`.

A related case in the same family: engine accessors that recurse through reference chains without a cycle guard (`UPCGGraphInstance::GetGraph()` walks instance-of-instance chains). Editing code prevents cycles, but corrupted assets can still contain them, and the stack overflow then happens inside engine code where our visited-set guards cannot reach. Replicate the walk locally with a visited set instead of calling the engine accessor (`ResolveConcreteGraph` in `PCGGraphAuditor.cpp`).

## Crash class 5: Assets that are fatal to load at all

Found via a real user crash on UE 5.6: a marketplace demo pawn Blueprint was saved with `GeneratedClass = None` while its `ParentClass` was still a valid actor class. `UBlueprint::PostLoad` therefore takes the "actor-based Blueprint with no SimpleConstructionScript" branch and hits `check(nullptr != GeneratedClass)` (`Blueprint.cpp`). The asset registry block in the package literally stores `GeneratedClass ... None`, so the corruption is visible before the load.

This class is different in kind from 1 through 4. Those crash *inside* an auditor, where a null check or a visited set fixes them. This one crashes inside `LoadObject`: the call does not return null, the process dies. **No guard inside the auditors can catch it. Only a pre-load check can.**

Second property: hard referencers die the same way. A hard package dependency is loaded together with its referencer, so auditing an unrelated asset that hard-references the broken Blueprint asserts in exactly the same place. Checking only the asset being audited is not sufficient.

**Guards** (all in `FAuditLoadGuard`, `Audit/AuditLoadGuard.h`):

1. `IsLoadSafeBlueprintAsset(const FAssetData&)` returns false when the `FBlueprintTags::GeneratedClassPath` tag reads `None` or is empty. A *missing* tag is treated as loadable, so pre-4.20 content is not skipped wholesale.
2. `Initialize(IAssetRegistry&)` seeds the unloadable set from Blueprints that fail that check, then walks `GetReferencers` transitively with `EDependencyCategory::Package` + `EDependencyQuery::Hard`. Soft references are deliberately not followed: they resolve lazily and never crash a load.
3. `TryLoadAuditableAsset` is the single choke point for every audit load. It refuses unloadable packages and writes a breadcrumb file around the load, so a *future* fatal-load class quarantines itself after one crash instead of putting the user in a crash loop. The stale check restarts from the same list on every launch, which is what turns one bad asset into an unbootable editor without this.
4. `UBlueprintAuditSubsystem::FilterUnloadableStaleEntries` runs once in the `BuildingList` phase, after the extension auditors have contributed. Filtering centrally rather than per-auditor is what keeps a new extension from reintroducing the crash.

The on-save path needs none of this: the object is already loaded there.

Blast radius is worth watching. One broken Blueprint taints its entire transitive hard-referencer set, and a large tainted fraction means the audit quietly lost a lot of coverage. The seed assets are logged by name and the skipped percentage is logged explicitly; both land in `Saved/Fathom/skipped.md` and in `audit-manifest.json` so the loss is visible rather than looking like a Fathom bug.

One tradeoff to know about: a hard kill of the editor mid-load (task manager, power loss) leaves a breadcrumb behind and quarantines a healthy asset. The cost is one missing audit file, it is reported in the skip report, and deleting the line from `Saved/Fathom/quarantine.txt` undoes it. That is the right side of the trade against an unbootable editor.

### What is *not* in this class

`ParentClass = None` on a Blueprint does **not** reach this assert. `SupportsConstructionScript` calls `IsActorBased`, which is `Blueprint && Blueprint->ParentClass && ParentClass->IsChildOf(AActor)` (`BlueprintEditorUtils.cpp`); a null `ParentClass` makes it return false, so the `check` branch is never entered. Such assets are flagged `Suspect` and still audited. Promoting them to unloadable would drop them *and their entire transitive hard-referencer closure* for no safety benefit, which is a real coverage loss.

## Crash class 6: Loading a healthy asset at the wrong moment

Found via a second real user crash on the same project after crash class 5 was fixed. Same assert, same line, but the log showed no `has no generated class` warning anywhere: the pre-load tag check found nothing wrong, because nothing *was* wrong on disk.

The stale-check state machine waited only for `IAssetRegistry::IsLoadingAssets()` to go false. The asset registry finished scanning while the editor was still streaming its startup map. The first `LoadObject` of Phase 3 landed in that window, forced `FlushAsyncLoading`, and pulled a Blueprint through `PostLoad` before its generated-class export had been created by the in-flight load, landing on the same `check(nullptr != GeneratedClass)`.

**Static inspection can never rule this out.** The failure depends on run-time state, what else happens to be loading right now, not on anything recorded in the asset. Crash class 5's guard and this one are complements, not alternatives.

**Guards**:

1. `UBlueprintAuditSubsystem::IsSafeToLoadAssetsNow` requires all of: no PIE session (`GEditor->PlayWorld`), `!IsAsyncLoading()`, `!UE::GetIsEditorLoadingPackage()`, `!IsGarbageCollecting()`.
2. `WaitForEditorIdle` requires that to hold *continuously* for `IdleSettleSeconds` (5s). A single-sample check would pass in the brief gap between two of the engine's own loads, which is exactly the window that kills you. It gives up after `MaxIdleWaitSeconds` (120s) and proceeds anyway: some projects (World Partition-heavy ones especially) may never go fully idle, and never auditing is worse than the residual risk, which the crash class 5 quarantine makes recoverable. PIE is exempt from the cap, since a session always ends and auditing during one would hitch it badly.
3. The gate is re-evaluated per entry, not once per run. `ProcessingStale` processes a single entry per ticker callback and calls `WaitForEditorIdle` at the top of every one, so an editor that stops being idle part-way through simply stops advancing and resumes from `StaleProcessIndex` once it settles. The earlier synchronous `FScopedSlowTask` version needed an explicit re-check inside its own loop for the same reason; the tick-driven path gets it for free. See `docs/learnings/audit-compile-deadlock.md` for why that path was replaced.

Phases 1 and 2 (registry scan, background hashing) are deliberately *not* gated: they issue no loads, so gating them would only delay the audit.

Note the ordering in `ProcessingStale`: `WaitForEditorIdle` is a hard-safety gate with a give-up budget, `ShouldYieldToAssetCompilation` is a politeness gate with none. Keep them separate. Folding compilation into `IsSafeToLoadAssetsNow` would let a long compile storm burn the safety budget and then permanently bypass the safety gate.

## Rules of thumb for new auditors

1. Never range-for over an engine pointer array (`Nodes`, `Pins`, `LinkedTo`, `Children`) without a null skip on the element.
2. Prefer `*Unchecked()` accessor variants where they exist; the checked ones are fatal asserts.
3. Call `HasBrokenTypeMetadata` before `Identical` / `ExportTextItem` / `GetCPPType` on any property that came from user content.
4. Any recursive walk over object references needs a visited set, even if the structure is "always" a tree. This includes engine accessors that recurse internally; replicate them locally if they have no guard.
5. Skipping quietly is fine for diff-style sections; emit a placeholder where output is positional (numbered columns, table rows) or referenced elsewhere (parameter names used by override pins).
6. A cached `FProperty` chain is only as trustworthy as its owner. Verify `GetOwnerStruct()` against the container's class before any `ContainerPtrToValuePtr` walk; valid-looking chains can belong to a different object entirely.
7. Never call `LoadObject` / `FAssetData::GetAsset` directly from an auditor. Route it through `FAuditLoadGuard::TryLoadAuditableAsset` so the pre-load checks and the crash breadcrumb apply. Some assets cannot be made safe after the load starts.
8. Never issue a synchronous load from a startup path without gating on `IsSafeToLoadAssetsNow`. A perfectly healthy asset can crash the editor purely because of when you loaded it.
9. Wrap anything that can crash *per asset*, not just the load, in `FScopedAuditBreadcrumb`. A crash in a gather pass loops on every launch exactly like a crash in `LoadObject`.
