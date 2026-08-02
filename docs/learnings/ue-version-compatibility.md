# UE Cross-Version Compatibility (5.5 / 5.6 / 5.7 / 5.8)

How to keep the plugin compiling cleanly across every UE version we support.

## Constraint

Project minimum is UE 5.5. Development happens against 5.7. Code written only against one version bites on enum tail-additions, newly-added UPROPERTY fields, renamed function signatures, and headers that do not exist yet. The failure mode is a **hard compile error** in the older build (the symbol literally does not exist in that header), not a runtime fallback we can `if`-around.

All four engines are installed locally, so this is verifiable rather than guessed. See "Test discipline" below for the command.

## Per-module version floors

| Module | Floor | Why |
|--------|-------|-----|
| `FathomUELink` | 5.5 | Core. Must build everywhere. |
| `FathomUELinkPCG` | 5.5 | |
| `FathomUELinkStateTree` | **5.6** | Uses the `PropertyBindingUtils` API (`PropertyBindingBindingCollection.h`, `PropertyBindingPath.h`), which does not exist in 5.5. StateTree 5.5 used `FStateTreeEditorPropertyBindings` instead; supporting it would mean a parallel implementation of the binding walk, not a version guard. |

The StateTree module is an optional plugin module, so a 5.5 user still gets a working plugin; they just get no StateTree audits.

## Concrete failure: enum case label for a 5.7-only enumerator

Adding `case EStateTreeExpressionOperand::Multiply: return TEXT("MUL");` to a switch in StateTree audit broke 5.6 builds. `Multiply` is a 5.7 addition; in 5.6 the enum stops at `Or`. Referencing the symbol in a case label is a hard compile error.

The fix is straightforward but easy to forget when developing only against 5.7.

## Pattern: `!UE_VERSION_OLDER_THAN`, never `UE_VERSION_NEWER_THAN_OR_EQUAL`

Engine ships comparison macros at `Runtime/Core/Public/Misc/EngineVersionComparison.h`. They are **not auto-included via `CoreMinimal.h`**, so every file that uses one needs the explicit include.

**`UE_VERSION_NEWER_THAN_OR_EQUAL` does not exist before 5.6.** 5.5's `EngineVersionComparison.h` defines only `UE_VERSION_NEWER_THAN` and `UE_VERSION_OLDER_THAN`. Using it in a version guard produces, on 5.5, an undefined-macro error that the plugin build treats as fatal:

```
error C4668: 'UE_VERSION_NEWER_THAN_OR_EQUAL' is not defined as a preprocessor macro,
             replacing with '0' for '#if/#elif'
```

Note the perverse failure mode: it silently evaluates to `0`, so the guard takes the wrong branch. Only `-WarningsAsErrors` turns that into a visible build failure instead of quietly wrong behavior.

Use the logically identical `!UE_VERSION_OLDER_THAN`, which exists in every version we support:

```cpp
#include "Misc/EngineVersionComparison.h"

switch (Operand)
{
case EFoo::Stable:   return TEXT("Stable");
case EFoo::AlsoOk:   return TEXT("AlsoOk");
#if !UE_VERSION_OLDER_THAN(5, 7, 0)
case EFoo::NewIn57:  return TEXT("NewIn57");
#endif
default:             return TEXT("");
}
```

The same applies to guarding an `#include` for a header introduced in a later version.

## Inverse: an enumerator that was *removed* in a newer version

If an enumerator exists in 5.5/5.6 but was deleted in 5.7, you can't reference its symbolic name on 5.7 (compile error there instead). The trick used in `BlueprintGraphAuditor.cpp` for `EMessageSeverity::CriticalError` is **ordinal comparison**:

```cpp
// CriticalError (removed in 5.7, value 0 in 5.5/5.6) is covered without
// referencing the deprecated enumerator.
if (Node->ErrorType <= EMessageSeverity::Error)
{
    Severity = TEXT("Error");
}
```

`EMessageSeverity` is ordered most-to-least severe, so `<= Error` includes the removed `CriticalError` (which has a lower numeric value) without naming it. Works when the enum has a meaningful ordinal ordering; doesn't work for arbitrary flag enums.

## Other surfaces beyond enums

The same problem applies to:

- **UPROPERTY fields added in newer versions.** Reading a field that doesn't exist on 5.5/5.6 is a compile error. Wrap field-access in version guards or feature-detect via reflection (`UStruct::FindPropertyByName` returning non-null).
- **Function signatures that changed.** A method whose argument list changed between versions needs an `#if`/`#else` block or an inline lambda that picks the right call.
- **Types that moved namespaces / were renamed.** Less common but happens; rare enough to fix on report.

`FInstancedPropertyBag`, `FStateTreeDelegateDispatcher`, and similar are stable in 5.5+ per their introduction dates and are safe to use unconditionally.

## How to spot risky symbols when developing only against 5.7

When writing a `switch` over an unfamiliar UE enum, **eyeball the tail of the enum declaration** in the 5.7 header for hints that the last entries are recent additions:

- Last entry in the enum list, especially if it has a verbose comment like the others were not getting.
- Comments explicitly mentioning "5.7" or "Added in".
- Recent file timestamps in the engine source (less reliable; engine ships rebuilt headers).
- Plugins that have lots of version guards in their own code typically signal that subsystem evolves often.

For StateTree, GAS, MovieScene, and other rapidly-evolving subsystems, default to suspicion. For Core, Engine, AIModule, and similar long-stable surfaces, less so.

## Test discipline

Build the plugin standalone against each engine with `RunUAT BuildPlugin`. This compiles every module, including the optional ones, without needing a per-version test project:

```powershell
& '<EngineRoot>\Engine\Build\BatchFiles\RunUAT.bat' BuildPlugin `
    -Plugin="D:\github\Fathom-All\Fathom-UnrealEngine\FathomUELink.uplugin" `
    -Package="C:\Users\<user>\AppData\Local\Temp\fbp\<ver>" `
    -TargetPlatforms=Win64 -Rocket
```

Two gotchas:

- **Keep the `-Package` path short.** UBT hard-fails at 260 characters on intermediate paths, and the nested `HostProject\Plugins\FathomUELink\Intermediate\Build\...\FathomUELinkStateTree\...` layout eats most of the budget. The session scratchpad path is too long.
- **Do not pass `-NoHostPlatform`.** Every module here is `Type: Editor`; without the host build the command reports `BUILD SUCCESSFUL` in two seconds having compiled nothing.

Verifying local behavior (running the editor) is still 5.7-only. These builds catch compile-level breakage, which is the failure mode this doc is about.

## Files

- `Source/FathomUELink/Private/Audit/BlueprintGraphAuditor.cpp`: ordinal-comparison pattern for `EMessageSeverity::CriticalError`.
- `Source/FathomUELinkStateTree/Private/StateTreeAuditor.cpp`: `!UE_VERSION_OLDER_THAN` guard for `EStateTreeExpressionOperand::Multiply`.
- `Source/FathomUELinkPCG/Private/PCGGraphAuditor.cpp`: same pattern for `FPCGPinProperties::AllowedTypes`.
- `Misc/EngineVersionComparison.h`: where the comparison macros live; explicit include required.
