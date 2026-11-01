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
| Name | Type | Category | Editable | Replicated |
|------|------|----------|----------|------------|
| PlayerName | String | Default | Yes | No |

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
| 5 | VariableSet | bIsActive | |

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

**Node tables** use `| Id | Type | Name | Details |` columns. The Details column contains target class, flags (pure, latent, not-native), and hardcoded default input values.

**Anim graph nodes** (AnimBlueprint nodes deriving from `UAnimGraphNode_Base`, including vendor nodes) add more to the Details column, in this order:
- Bound pins (property access, the pin "bind" dropdown): `Pin <- bind Member.Path`, with optional qualifiers `(function)`, `(promoted from <type>)`, `(only when active)`, `(context: <name>)`. A bound pin's default value is not listed.
- Unconnected pin defaults: `Pin=Value`. A pin listed this way is exposed but neither bound nor wired, so the node uses this value.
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
- Functions: `## Function: Name(params) -> returns`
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
