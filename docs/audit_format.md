# Blueprint Audit Markdown Format

The audit output is Markdown, optimized for LLM consumption (more token-efficient than JSON). Sections with no data are omitted entirely.

## Full Example

````markdown
# WBP_MainMenu
Path: /Game/UI/WBP_MainMenu.WBP_MainMenu
Parent: /Script/CommonUI.CommonActivatableWidget
Type: Normal
SourcePath: Content/UI/WBP_MainMenu.uasset
Hash: fe020519d8ca4cf5b2e8690bd0bfabca

## Variables
| Name | Type | Category | Editable | Replicated | Default |
|------|------|----------|----------|------------|---------|
| PlayerName | String | Default | Yes | No | "Player" |
| bShowCredits | bool | Default | Yes | No |  |

## Property Overrides
- bAutoActivate = True

## Interfaces
- IMenuInterface

## Components
| Name | Class |
|------|-------|
| RootComponent | SceneComponent |

## Timelines
| Name | Length | Loop | AutoPlay | Float | Vector | Color | Event |
|------|--------|------|----------|-------|--------|-------|-------|
| FadeTimeline | 2.00 | No | No | 1 | 0 | 0 | 0 |

## Widget Tree
- CanvasPanel_0 (CanvasPanel)
  - Button_Start (Button) [var]
  - Text_Title (TextBlock)
  - WBP_TemplateLayout (WBP_TemplateLayout_C)
    - VerticalBox_Content (VerticalBox) [slot:ContentSlot]

## EventGraph
| Id | Type | Name | Details |
|----|------|------|---------|
| 0 | Event | Event BeginPlay | |
| 1 | CallFunction | IsValid | KismetSystemLibrary, pure |
| 2 | Branch | Branch | |
| 3 | CallFunction | PlayAnimation | UserWidget, not-native |
| 4 | VariableGet | PlayerName | pure |
| 5 | VariableSet | bIsActive | bIsActive=false |

Exec: 0->2, 2-[True]->3, 2-[False]->5
Data: 4.PlayerName->1.Object, 1.ReturnValue->2.Condition

## Function: GetFormattedName(Prefix: String) -> ReturnValue: String
| Id | Type | Name | Details |
|----|------|------|---------|
| 0 | FunctionEntry | GetFormattedName | |
| 1 | CallFunction | Concat_StrStr | KismetStringLibrary, pure |
| 2 | VariableGet | PlayerName | pure |
| 3 | FunctionResult | Return | |

Exec: 0->3
Data: 0.Prefix->1.A, 2.PlayerName->1.B, 1.ReturnValue->3.ReturnValue
````

## Format Details

**Header lines**: Name (H1 heading), Path, Parent, Type, SourcePath, Hash. Used for staleness detection and quick identification. `SourcePath` is the on-disk `.uasset` path relative to the project directory (or absolute if the asset lives outside the project), and is used by the consumer to compute the current MD5 for staleness comparison. Older audits without `SourcePath` fall back to deriving the path from the package name, which only handles `/Game/` content.

**Auditable content roots**: `/Game/` (project content) and the mount points of project-type plugins (`EPluginType::Project`). Engine, Enterprise, External, and Mod plugins are skipped, as are level packages under `__ExternalActors__/` or `__ExternalObjects__/`.

**Output directory layout** under `Saved/Fathom/Audit/v<N>/`:
- `/Game/Foo/Bar` writes to `<base>/Foo/Bar.md`
- `/MyPlugin/Foo/Bar` writes to `<base>/_Plugins/MyPlugin/Foo/Bar.md`

**Variables** list the Blueprint's own member variables. `Default` is the value on the generated class default object, shown only when it differs from a freshly initialized value of the type (zero, empty, or a struct's own defaults); it is blank otherwise, for every variable when the Blueprint failed to compile, and for a variable added since the last compile. `Editable` is the eye icon: instance editable, not just editable on the class defaults. Values are one line: numbers (the shortest form that reads back exactly, e.g. `0.25`, `1e-07`; exponent form from `1e+16` for doubles and `1e+09` for floats), `True`/`False`, enum display names (source text, not localized), vectors as `(X, Y, Z)`, rotators as `(Pitch, Yaw, Roll)` and quaternions as `(X, Y, Z, W)`, object and class references as full object paths (an instanced subobject owned by the defaults as `ClassName (instanced)`), strings and text in quotes with quotes, backslashes and line breaks escaped (text uses its source string, not the localized one), instanced structs as `InnerType(Field=Value, ...)`, other structs as `(Field=Value, ...)` listing only the fields that differ from the struct's defaults (transient and deprecated fields, such as a tag container's derived parent tags, are skipped, and a value that differs only in those is left blank; a property bag lists all its fields), arrays and sets as `[a, b]`, maps as `{k: v}`. Values over 120 characters are cut and end in `...`. Inherited variables changed in this Blueprint are under Property Overrides instead.

**Node tables** use `| Id | Type | Name | Details |` columns. The Details column contains target class, flags (pure, latent, not-native), and hardcoded default input values.

**Anim graph nodes** (AnimBlueprint nodes deriving from `UAnimGraphNode_Base`, including vendor nodes) add more to the Details column, in this order:
- Bound pins (property access, the pin "bind" dropdown): `Pin <- bind Member.Path`, with optional qualifiers `(function)`, `(promoted from <type>)`, `(only when active)`, `(context: <name>)`. A bound pin's default value is not listed.
- Unconnected pin defaults: `Pin=Value`. A pin listed this way is exposed but neither bound nor wired, so the node uses this value. This covers every node type (macro instances, flow control, Select, ...). An empty literal compiles as the type's zero, so bool, integer and float pins show `false`, `0` or `0.0` for it (e.g. DoOnce `Start Closed=false`). Other pins with an empty literal (objects, structs, enums, strings) are not listed, nor are by-reference inputs, whose default the engine ignores.
- Node struct values: every `UPROPERTY` of the node's inner `FAnimNode_*` struct that differs from the struct's defaults, editable in the Details panel or not, e.g. `bAllowStretching=True`, `LODThreshold=1`. Excluded: fields currently exposed as pins (shown as pin defaults, bindings, or wires instead), pose links, the struct's copies of the node functions (shown as `OnX=` instead), `_DEPRECATED` fields, and transient fields (never saved).
- Node functions: `OnInitialUpdate=Fn`, `OnBecomeRelevant=Fn`, `OnUpdate=Fn`.
- The anim node reference tag: `Tag=Name`.

Wired pins appear only in the `Data:` edge line. Properties that are not exposed and not changed from the default produce no output.

Every graph containing anim nodes starts, after any header lines (see state machines below), with a summary line:

```
Anim nodes: 12 (fast path 9, Blueprint-updated 3), bound pins: 5, wired pins: 20, node functions: 1
```

Wired pins exclude pose links. Blueprint-updated nodes are the ones carrying the anim compiler's "uses Blueprint to update its values" warning, which is saved with the asset. A Blueprint that has not been compiled since that warning first appeared reports 0. The warning is matched by its English text, so an editor running in another language also reports 0.

Each Blueprint-updated node then gets a line naming the wires that keep it off the fast path. A wired pin stays on the fast path when it is fed by a member variable of the anim instance, optionally through struct breaks (`BreakVector`, `BreakRotator`, ...), a constant-index array get (`Get (a copy)`), or one boolean `Not`. This mirrors the anim compiler's check. Any other node in the chain is reported by function name, or by node title; a variable get that is impure or reads another object shows as `<Var> (not a pure self member get)`. When no wire is to blame (a warning saved before the graph last changed, a split pin left at defaults, or fast-path member access turned off in project settings) the line says `no blocking wire found`. The check reads the graph as edited, before the compiler expands it: a wire routed through a collapsed graph or macro is reported by its node title even if it expands to a plain member read, and a split output on a member variable (e.g. a Transform) is accepted although the compiler rejects the break it expands to:

```
Blueprint-updated 16 (Blend): Alpha fed by Subtract_DoubleDouble
Blueprint-updated 22 (Sequence Player): Sequence fed by Select
```

```markdown
| 14 | Other | Modify Curve | pure, CurveMap <- bind FacePose.Curves, Alpha=1.000000 |
| 15 | Other | Two Bone IK | pure, EffectorLocation <- bind GetHandTarget (function) (only when active), bAllowStretching=True, OnUpdate=UpdateHandIK |
```

The state machine node row in its parent graph always lists the machine's Details-panel settings, defaults included, e.g. `MaxTransitionsPerFrame=3, MaxTransitionsRequests=32, bSkipFirstUpdateTransition=True, bReinitializeOnBecomingRelevant=True, bCreateNotifyMetaData=True, bAllowConduitEntryStates=False`. `bReinitializeOnBecomingRelevant=True` sends the machine back to its entry state whenever it becomes relevant again, an exit from the current state that no transition shows.

**State machines** add lines right under their sub-graph headings:

```markdown
### State Machine: Locomotion
Entry: StartConduit (conduit, its rule graph is the entry rule)
Conduit StartConduit order [priority]: Crouch [0] (via alias AnyState), Jog [1], Walk [2]
State Crouch order [priority]: Crouch [0] (via alias AnyState), Walk [1]

| Id | Type | Name | Details |
...

#### State: Walk
Settings: StateEntered=OnWalkEntered, bAlwaysResetOnEntry=True

#### Transition: StartConduit to Jog
Settings: bAutomaticRuleBasedOnSequencePlayerInState=True, AutomaticRuleTriggerTime=1.1, LogicType=Inertialization

#### Transition: Walk to Jog
Never fires: automatic rule is off, the rule result is a constant false, and no native rule is bound
```

- `Entry:` is the start target. Each state or conduit with more than one exit lists its outgoing transitions sorted by `PriorityOrder` (lower first). The list is built the way the compiler bakes it, so transitions with equal priority appear in the order the runtime evaluates them, and the first passing rule wins. Transitions leaving an alias that covers the node (a global alias, or one listing it) are merged in and marked `(via alias X)`. Disabled transitions are left out.
- `Settings:` on a state or transition lists every Details-panel field that differs from the class defaults. Fields are read by reflection, so the set follows the engine version. Enums use their display names, floats are short (`1.1`), and asset references (`CustomBlendCurve`, `BlendProfile`) are full object paths. Notify events (`StateEntered`, `StateLeft`, `StateFullyBlended`, `TransitionStart`, `TransitionEnd`, `TransitionInterrupt`) print the custom event name, and are left out when no name is set. Transitions also print `SharedRulesName` and `SharedCrossfadeName` when they use shared rules or a shared crossfade.
- `Never fires:` marks a transition that is disabled (`Never fires: disabled`, UE 5.6+), or one whose automatic rule is off, whose rule result pin is unwired and unbound with the value false, and which has no native rule bound by the parent C++ anim instance (`AddNativeTransitionBinding`). Transitions to or from an alias are not judged on their rule, since native rules for them are keyed by the aliased states. Only transitions are checked, not conduit rules.
- `Bidirectional:` marks a bidirectional transition. The anim compiler warns that these are unsupported and compiles the reverse end as a self-transition on the next state, taken when the rule is false. With a constant false rule the line reads `Never fires forward; the reverse self-transition passes on every update and is taken unless a higher-priority exit passes first` instead of `Never fires:`. `Settings:` leaves out `Bidirectional` and `bDisabled`, which these lines already cover.
- Transition headings read `A to B`, or `A <-> B` when bidirectional. Parallel transitions between the same two states get their node id appended (`A to B #12`) so headings stay unique.
- A rule graph shared by several transitions is listed once per Blueprint, even across state machines. The other transitions get their own heading with their settings and `Rule graph: shared, see Transition: A to B in Locomotion`, naming the state machine path of the transition that lists it.
- State aliases own no graph. Their row in the state machine table is `| 7 | StateAlias | AnyMove | aliases=Jog / Walk |`, or `bGlobalAlias=True`.

**Anim getters** (`GetInstanceStateWeight`, `GetRelevantAnimTimeRemaining`, `GetInstanceTransitionTimeElapsed`, ...) are typed `AnimGetter`, show the editor title, and name what they read. The machine is a path of enclosing state machines and states, outermost first:

```markdown
| 3 | AnimGetter | State Weight (Walk) | pure, fn=GetInstanceStateWeight, machine=Locomotion, state=Walk |
| 4 | AnimGetter | Time Remaining (ratio) (Walk_Fwd) | pure, fn=GetRelevantAnimTimeRemainingFraction, asset player=Sequence Player 'Walk_Fwd' (in Locomotion > Walk) |
```

A transition getter prints `transition=A to B` instead of `state=`, and a getter on a state alias prints `alias=Name`.

**Edge one-liners**: Compact notation after each node table.
- Exec edges: `SrcId-[PinName]->DstId`. Pin name omitted when it is "then": `0->1`.
- Data edges: `SrcId.PinName->DstId.PinName`.

**Graph headings**:
- Event graphs: `## EventGraph` (or the graph name)
- Functions: `## Function: Name(params) -> returns`. Interface functions implemented as graphs (those that cannot be events because they have outputs or are const or thread-safe, and anim layers) follow the Blueprint's own functions, with an `Interface: <InterfaceClass>` line under the heading. Other interface functions are events in the event graph.
- Macros: `## Macro: Name`
- Sub-graphs nest one heading level below their owner and are labelled by kind: `### Collapsed: Name`, `### State Machine: Name`, `#### State: Name`, `#### Conduit: Name`, `#### Transition: A to B` (the rule graph; a custom blend graph is `Transition: A to B (custom blend)`), and `Sub-graph: Name` for any other node that owns graphs (e.g. blend space graphs). Anim layers are function graphs.

**Widget tree**: Indented list with `[var]` suffix for variable widgets and `[slot:Name]` suffix for content placed in named slots of template widgets.

**Node types**: `FunctionEntry`, `FunctionResult`, `Event`, `CustomEvent`, `CallFunction`, `Branch`, `Sequence`, `VariableGet`, `VariableSet`, `MacroInstance`, `Timeline`, `CollapsedNode`, `Tunnel`, `StateMachine`, `State`, `Conduit`, `Transition`, `StateAlias`, `AnimGetter`, `Other`. Anim graph nodes other than state machines are `Other`.

Reroute/knot nodes are skipped; edges trace through them to the real endpoints.

**Instanced subobjects** (UPROPERTY with the `Instanced` specifier, e.g. `UGameplayEffect::GEComponents`): expanded inline as a nested bullet block instead of a path string. Each subobject is labelled with its `EditorFriendlyName` if present, otherwise its class name; fields are filtered against the class CDO so only overrides appear. Recursion is bounded (cycle guard plus an 8-level depth cap). Example for a GAS gameplay effect:

```markdown
## Property Overrides
- GEComponents:
  1. Grant Abilities While Active (GameplayEffectComponent_GrantAbilitiesWhileActive)
    - GrantAbilityConfigs:
      - 1.
        - Ability: CollectPickupsAbility
        - Level: 1.0
        - InputID: -1
        - RemovalPolicy: Cancel Ability Immediately
```

Non-instanced object references (regular `UTexture2D*`, asset refs, etc.) keep the existing behavior of emitting just the asset name.

## Control Rig

Control Rig Blueprints (`Type: ControlRig`) use their own layout:

```markdown
## Variables
| Name | Type | Public | Default |
|------|------|--------|---------|
| Reach | double | Yes | 0.5 |

## Hierarchy

### Controls
| Name | Parent | Type | Animation Type | Animatable | Initial | Min | Max |
|------|--------|------|----------------|------------|---------|-----|-----|
| CurlAll | Bone 'hand_l' | Float | AnimationChannel | Yes | 0.0 | 0.0 | 1.0 |

### Bones
| Name | Parent |
|------|--------|
| root | (root) |
| pelvis | root |

## Graph: RigVMModel
(root graph)

### Nodes
| Id | Type | Name | Details |
|----|------|------|---------|
| 0 | Unit | RigUnit_BeginExecution | /Script/ControlRig.RigUnit_BeginExecution, event Forwards Solve, mutable |
| 1 | Unit | SetControlFloat | /Script/ControlRig.RigUnit_SetControlFloat, mutable, runs on Forwards Solve, Control=index_curl_l, Weight=1.0, FloatValue=0.5 |
| 2 | FunctionRef | CurlFinger | mutable, calls CurlFinger (local), runs on Forwards Solve, CurlControl=index_curl_l |
| 3 | Unit | Remap | /Script/RigVM.RigVMFunction_MathDoubleRemap, pure, SourceMinimum=0.0, SourceMaximum=1.0, TargetMinimum=0.0, TargetMaximum=90.0, bClamp=True |

## Function: CurlFinger
Access: Public
Call sites (2): RigVMModel: CurlFinger, RigVMModel: CurlFinger_1

### Inputs
- CurlControl (FName) = None
- Rotation (FVector) = (0.0, 0.0, 0.0)
```

**Variables**: `Public` is `Yes` for a variable the AnimGraph Control Rig node can expose as an input pin, `Read-only` for a public read-only one, `No` otherwise. `Default` follows the Blueprint Variables table.

**Hierarchy** lists the bones, nulls and controls of the rig's saved hierarchy, as the Rig Hierarchy panel shows it before Construction runs; elements the Construction event spawns are not in it, nor are curves, sockets or connectors. Each element shows its first parent only. Parents are `Type 'Name'`, except a bone's parent bone, which is a plain name. Empty sections are left out. Controls with `Animatable` set (animation controls and channels) can be exposed as pins on the AnimGraph Control Rig node. `Initial` is the control's initial value (rotators `(Pitch, Yaw, Roll)`, enum-backed integers by enum name); `Min` and `Max` list only the channels whose limit is enabled, by name for multi-channel types, e.g. `(X=-10.0, Z=0.0)`. Transform values are `(Translation=(X, Y, Z), Rotation=(Pitch, Yaw, Roll), Scale=(X, Y, Z))`, with the rotation's Euler angles as the Details panel shows them. Values within 1e-6 of zero print as `0.0`, hiding float noise from rotation round trips.

**Graphs** are the root graph(s) (`## Graph:`), collapsed nodes (`## Collapsed: Path`, the node path through any enclosing collapsed nodes, e.g. `Outer\|Inner` with the `|` escaped; the internal graphs of nodes with added inputs or outputs, such as a 3-input Add or a 5-output Sequence, are not listed; those nodes are listed as their unit) and the local function library's functions (`## Function: Name`). A function lists its access specifier, description, category and keywords (when set), its call sites in this asset as `Graph: Node`, and its inputs and outputs with their default values (an output's only when its return pin is unwired).

**Node Details** add, after the struct path and flags:
- `event Name` on event nodes (`Construction`, `Forwards Solve`, `Backwards Solve`, or a custom event name).
- `calls Name (local)` or `calls Name (from /Game/Path/Asset)` on function references, and `get Name` / `set Name` on variable nodes.
- `runs on Event + Event` on mutable nodes of a graph with events: the events whose execution chain reaches the node.
- `unreachable` on a node that is neither on an execution chain (from an event, or a function's entry) nor feeding, directly or through other nodes, a node that is or the graph's return node. A mutable node off every execution chain is `unreachable` even when its outputs are wired: it never runs.
- Unwired input values as `Pin=Value`, in pin order. Element keys are `Type 'Name'`, enums their display name (an enum pin with no stored value shows what runs: the enum's zero value, or for a struct member the struct's default), reals in their shortest form, structs `(Field=Value, ...)` over the fields that differ from the struct's defaults (`()` for a struct at its defaults, such as an identity transform), arrays `[a, b]`. When only part of a pin is wired (a struct member or array element), the unwired parts are listed by path, e.g. `Rotations.0.Weight=1.0`. Constant (`Visible`) pins are included, unresolved template (wildcard) pins are not, and a partly wired pin lists at most 8 unwired sub-pins, then `Path.*=...`. Edges include wires from struct members of split output pins.
