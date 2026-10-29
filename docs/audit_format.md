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
- Details-panel settings: fields of the node's inner `FAnimNode_*` struct that differ from the struct's defaults and are not exposed as pins, e.g. `bAllowStretching=True`.
- Node functions: `OnInitialUpdate=Fn`, `OnBecomeRelevant=Fn`, `OnUpdate=Fn`.
- The anim node reference tag: `Tag=Name`.

Wired pins appear only in the `Data:` edge line. Properties that are not exposed and not changed from the default produce no output.

Every graph containing anim nodes starts with a summary line:

```
Anim nodes: 12 (fast path 9, Blueprint-updated 3), bound pins: 5, wired pins: 20, node functions: 1
```

Wired pins exclude pose links. Blueprint-updated nodes are the ones carrying the anim compiler's "uses Blueprint to update its values" warning, which is saved with the asset. A Blueprint that has not been compiled since that warning first appeared reports 0.

```markdown
| 14 | Other | Modify Curve | pure, CurveMap <- bind FacePose.Curves, Alpha=1.000000 |
| 15 | Other | Two Bone IK | pure, EffectorLocation <- bind GetHandTarget (function) (only when active), bAllowStretching=True, OnUpdate=UpdateHandIK |
```

**Edge one-liners**: Compact notation after each node table.
- Exec edges: `SrcId-[PinName]->DstId`. Pin name omitted when it is "then": `0->1`.
- Data edges: `SrcId.PinName->DstId.PinName`.

**Graph headings**:
- Event graphs: `## EventGraph` (or the graph name)
- Functions: `## Function: Name(params) -> returns`
- Macros: `## Macro: Name`
- Sub-graphs nest one heading level below their owner and are labelled by kind: `### Collapsed: Name`, `### State Machine: Name`, `#### State: Name`, `#### Conduit: Name`, `#### Transition: A to B` (the rule graph; a custom blend graph is `Transition: A to B (custom blend)`), and `Sub-graph: Name` for any other node that owns graphs (e.g. blend space graphs). Anim layers are function graphs.

**Widget tree**: Indented list with `[var]` suffix for variable widgets and `[slot:Name]` suffix for content placed in named slots of template widgets.

**Node types**: `FunctionEntry`, `FunctionResult`, `Event`, `CustomEvent`, `CallFunction`, `Branch`, `Sequence`, `VariableGet`, `VariableSet`, `MacroInstance`, `Timeline`, `CollapsedNode`, `Tunnel`, `StateMachine`, `State`, `Conduit`, `Transition`, `Other`. Anim graph nodes other than state machines are `Other`.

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
