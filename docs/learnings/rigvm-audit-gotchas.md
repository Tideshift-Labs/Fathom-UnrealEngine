# RigVM (Control Rig) Audit Gotchas

Engine behaviors that shaped `ControlRigAuditor.cpp`. Each one produced wrong or missing audit output before it was handled. Verified against the 5.5 to 5.8 engine source.

## Variables

- `URigVMGraph::GetVariableDescriptions()` only returns variables that have a get or set node in that graph. Read the Blueprint's `NewVariables` instead, with defaults from the generated class CDO.
- "Public" for the AnimGraph Control Rig node means not `CPF_DisableEditOnInstance` and not `CPF_BlueprintReadOnly`. That matches `FControlRigIOMapping::GetVariables`, which decides which variables become input pins.

## Pins

- A pin with an empty default string compiles to zeroed memory: the memory storage skips empty defaults. An enum pin with no value therefore runs as enum value 0, not the unit struct's member default. The exception is a struct member sub-pin: the struct's compiled default is built from the root pin, so an empty member keeps the struct's own default. Hidden pins also take the struct default, but the audit does not list them.
- `GetSourceLinks(false)` sees only links into the pin itself; `GetSourceLinks(true)` includes links into its sub-pins. A partly wired struct or array pin needs the recursive form to tell "fully unwired" from "split".
- The exec pin is named `ExecuteContext` on 5.5 and `ExecutePin` on 5.6+. Find it with `IsExecuteContext()` rather than by name.

## Nodes

- A unit given extra inputs or outputs (a 3-input Add, a 5-output Sequence) becomes a `URigVMAggregateNode`, a `URigVMCollapseNode` subclass that chains copies of the unit internally. Classify it by `GetFirstInnerNode()` before the generic collapse branch, and skip its internal graph. `AddAggregatePin` keeps the node's name.
- A mutable node whose outputs feed a reached node is still never run if no execution chain reaches it. Reachability has to walk exec links forward first, then data links backward only through pure nodes.
- A pure function has no execution chain to its return node, so seed the return node as reached.

## Hierarchy controls

- Rotator controls store Euler angles as `FVector3f(Roll, Pitch, Yaw)`. Limit channel order follows that storage order.
- Euler transform controls keep their authored angles in `FEulerTransform_Float`. Converting them to a quaternion and back rewraps angles past 180 degrees.
- On 5.5, a rotator's initial value is read from its preferred Euler angles. `AddControl` leaves those at zero, so a test must also call `SetControlPreferredRotator(..., /*bInitial=*/true)`.
- Values saved by the editor carry float noise (1e-14, -0.0) on angles authored as zero. The audit prints anything within 1e-6 of zero as `0.0`.

## Build

- `URigVMBlueprintGeneratedClass` and the RigVM math unit structs live in the `RigVM` module. Without it in `PrivateDependencyModuleNames`, the plugin compiles but fails to link.
