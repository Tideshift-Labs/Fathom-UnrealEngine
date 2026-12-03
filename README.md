# Fathom-UnrealEngine

The Unreal Engine companion plugin for [Fathom](https://github.com/Tideshift-Labs/Fathom). Provides UE5-specific project analysis that Fathom surfaces to AI agents.

Unreal Engine keeps much of its project data in binary formats (`.uasset`) that external tools cannot read. This plugin runs inside the UE editor to extract that data and make it available to Fathom, which in turn exposes it to agents via its MCP server and HTTP API.

**You do not need to install this plugin manually.** The Fathom Rider plugin bundles it and prompts you to install it. You can choose to install to the **Engine** (`Engine/Plugins/Marketplace/`, recommended) or the **Game** project (`Plugins/` directory).

## What it provides

- **Blueprint Audit**: Extracts comprehensive Blueprint metadata (variables, components, graphs, timelines, widget trees, CDO overrides, AnimBlueprint state machines and anim node settings/pin bindings) into token-efficient Markdown files. See [docs/audit_format.md](docs/audit_format.md)
- **Asset Reference Server**: HTTP API for querying asset dependencies, referencers, fuzzy search, and metadata (ports 19900-19910)
- **On-Save Hooks**: Automatically re-audits Blueprints when saved, and cleans up audit files when assets are deleted or renamed
- **Startup Stale Check**: Background state machine detects and re-audits stale Blueprints on editor launch without freezing the UI
- **External Change Re-Audit**: Re-audits assets changed on disk while the editor runs (for example by a source control sync); `Fathom.Reaudit` re-checks everything
- **Commandlet Support**: Run audits headless from the command line for CI/automation
- **Staleness Detection**: MD5 hashes of `.uasset` files detect when audit data is out of date

## Installation (Development)

For normal use, Fathom installs this plugin automatically. The instructions below are only for developing or debugging the plugin itself.

### Symlink

```powershell
# From your UE project directory (Junction doesn't require admin or Developer Mode)
New-Item -ItemType Junction -Path "Plugins\FathomUELink" -Target "path\to\Fathom-UnrealEngine"
```

### Copy

Copy the `FathomUELink` plugin folder to your project's `Plugins` directory.

## Usage

### Commandlet (Recommended for CI/Automation)

Audit all Blueprints in the project:

```bash
UnrealEditor-Cmd.exe "path/to/Project.uproject" -run=BlueprintAudit -unattended -nopause
```

Audit a single Blueprint:

```bash
UnrealEditor-Cmd.exe "path/to/Project.uproject" -run=BlueprintAudit -AssetPath=/Game/UI/WBP_MainMenu -Output=audit.md
```

### Output Location

- **All Blueprints**: `<ProjectDir>/Saved/Fathom/Audit/v<N>/<relative_path>.md`
- **Single Blueprint**: Specified via `-Output` or defaults to `<ProjectDir>/BlueprintAudit.md`

The `v<N>` segment is the audit schema version (`FAuditFileUtils::AuditSchemaVersion`). When the version is bumped, all cached files are automatically invalidated because no files exist at the new path.

### On-Save (Automatic)

When the editor is running, the `UBlueprintAuditSubsystem` automatically re-audits Blueprints when they are saved.

### External Changes (Automatic)

Assets that change on disk while the editor runs, for example after a source control sync or a branch switch, are re-audited in the background. Fathom waits until the asset registry has reported no changes for 3 seconds (at most 2 minutes) before hashing the changed files, and starts loading only once no change has arrived for 3 seconds (at most 5 minutes), so a sync in progress is not read half-written. A file saved in the editor is hashed and skipped without loading.

An asset that is loaded in the editor and whose file changed underneath it (or whose loaded copy Fathom cannot match to the file) is not audited from memory, and neither is anything that depends on it: auditing then would stamp the old content with the new file's hash. A notification instead reads "Fathom: N assets are loaded with content that changed on disk or cannot be verified." Its **Reload** button reloads those assets from disk, after which their audits, and those of the assets waiting on them, are re-checked. Only project assets without unsaved changes are offered, and only if their file on disk is safe to load; maps, engine content and assets held by the engine are never reloaded in place (restart the editor to load the change; this includes Blueprints loaded at engine startup, for example by C++ `ConstructorHelpers`), and audits waiting on unsaved changes are counted separately. Reloading closes any open editors of those assets. Saving such an asset instead of reloading it overwrites the revision on disk with the loaded copy. **Dismiss** hides the notification until another asset needs a reload; `Fathom.ShowReloadNotification` brings it back. The notification works with `Fathom.Audit.WatchExternalChanges 0` too.

After an update that changes how audits are written, the first startup re-audits every asset once, including those whose audit looks fresh, so audits written by earlier versions with the wrong content correct themselves. The pass is recorded in `Saved/Fathom/writer-revision.txt` once it finishes uncancelled. Assets it could not audit (waiting on a reload, unsaved, skipped as unsafe to load, or failing) are listed in `Saved/Fathom/forced-reaudit-pending.txt` and re-audited in full by later runs until each succeeds. Progress is saved as the pass goes, so a pass cancelled or cut short by closing the editor resumes with only the assets it had left.

When an asset is deleted or renamed outside the editor, its audit is removed once its source file is gone, or once the file is a redirector. A file that fails to read or load is retried with the next batch and set aside after 5 attempts; any later change to it, or `Fathom.Reaudit`, tries again.

Console commands and variables:

| Name | What it does |
|---|---|
| `Fathom.Reaudit` | Re-checks every audited asset against its file on disk, as at editor startup, and re-audits the changed ones. Also retries assets set aside after repeated failures, and finishes an unfinished one-time re-audit after an update. Use it when the editor missed a change, such as with the registry's directory watcher disabled. |
| `Fathom.CancelAudit` | Stops the current audit (startup, re-audit, or a batch of external changes) and drops queued changes, keeping queued removals. Unprocessed assets are re-checked on the next launch or by `Fathom.Reaudit`. |
| `Fathom.ShowReloadNotification` | Shows the reload notification again after **Dismiss**. |
| `Fathom.Audit.WatchExternalChanges` | `1` (default) re-audits external changes automatically. `0` turns the trigger off: changes are not queued and a removed asset's audit is deleted at once. `Fathom.Reaudit` still works, loaded assets are still protected, the reload notification still appears, and audits waiting on a loaded asset are still re-checked once it is reloaded or saved. |

### Audit Output

The audit produces Markdown optimized for LLM consumption (more token-efficient than JSON). Each file includes a header block (name, path, parent class, hash), followed by sections for variables, components, event graphs, functions, widget trees, and more. Sections with no data are omitted. See the [audit format reference](docs/audit_format.md) for the full specification and examples.

## Versioning

This plugin's `VersionName` in `FathomUELink.uplugin` is kept in sync with the Rider plugin's `PluginVersion`. The Rider plugin compares these at runtime to detect outdated installations. Do not bump the version here manually; use the bump script in the Fathom repo instead:

```powershell
# From the Fathom repo root
.\scripts\bump-version.ps1 -Version X.Y.Z
```

See [Fathom/docs/release.md](../Fathom/docs/release.md) for the full release process.

## Requirements

- Unreal Engine 5.x (tested with 5.7)
- Editor builds only (not packaged games)

## Troubleshooting

### `BuildPlugin` fails with `MarketplaceRules.dll` being used by another process

When the plugin is installed to the engine (`Engine/Plugins/Marketplace/...`), `BuildPlugin` compiles every marketplace plugin's `*.Build.cs` into a single per-user rules assembly at `%LOCALAPPDATA%\UnrealEngine\Intermediate\Build\BuildRules\MarketplaceRules.dll`. If anything else has that DLL loaded, the build aborts with:

```
IOException: The process cannot access the file '...\MarketplaceRules.dll' because it is being used by another process.
```

Epic Games Launcher being open is not on its own a reliable trigger; many builds succeed with the Launcher running. The lock typically shows up when something is actively touching the marketplace plugin set, for example:

- Epic Games Launcher is verifying, installing, updating, or repairing the engine version (including applying a fix-pack such as 5.7.3 to 5.7.4).
- The Launcher is refreshing its Vault or Installed Plugins view right after a marketplace install or uninstall.
- A second `UnrealBuildTool` invocation is running in parallel (another editor instance, a `Generate Project Files` run, or a concurrent build from Rider).
- A previous build crashed and left a helper process holding the assembly.

Workarounds, in order of preference:

1. Close the contending process (most often Epic Games Launcher), wait for any in-flight engine verify or install to finish, and rerun the build.
2. If the lock persists after closing the Launcher, check Task Manager for stray `UnrealBuildTool`, `MSBuild`, or `dotnet` processes referencing `MarketplaceRules.dll` and end them.
3. As a more permanent workaround, install the plugin to the game project (`<Project>/Plugins/FathomUELink`) instead of the engine. Project-level plugins compile into a per-project rules assembly and do not contend with `MarketplaceRules.dll`.

## Documentation

- **[Audit Format](docs/audit_format.md)**: Full Markdown output specification with examples
- **[HTTP API](docs/http_api.md)**: Asset reference server endpoints, parameters, and scoring
- **[Architecture](docs/architecture.md)**: Source tree, core files, module dependencies, and important notes
- **[Development](docs/development.md)**: Setup, testing, and cross-repo coordination

## License

This project is licensed under the MIT License - see the [LICENSE](LICENSE) file for details.
