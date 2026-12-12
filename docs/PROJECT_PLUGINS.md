# Project plugins on Windows x64

Select **Plugins...** in a project's Launcher inspector or **File → Project plugins...** in the editor.
Launch the updated Launcher once to make its built-in registry available to a standalone editor.
Select an engine build that includes `bin/nane-plugin-host.json` and `bin/nane_plugin.h`.
Use Nane 0.1.6 and Launcher 0.1.3 or later. Hello v1.1.0 supports this engine release.

1. Click **+ Add plugin**. Pick **Hello** or paste an HTTPS Git URL.
2. Click **Find versions** to list stable tags, newest first. Leave the version blank for the latest stable
   release, enter `1.1.0` or `v1.1.0` to pin a tag, or enter `branch:main` to follow a branch.
3. **Add plugin** downloads source and resolves dependencies. Review each repository and commit.
4. Click **Build** and then **Enable**. Only trust code you have reviewed. CMake scripts and DLLs run
   with your Windows permissions. Installing a package does not build or activate it.
5. Reopen the project or start the game. **Disable** keeps the installation. **Remove** also drops
   dependencies no longer referenced by the project.

**Pull** follows a selected branch or verifies a pinned tag. A moved tag is rejected.
**Update to latest** selects the newest stable tag. Enter a specific version to upgrade or downgrade.
A changed commit invalidates its build and dependent builds. Build and enable again.
**Rebuild** runs a clean build of the selected plugin and its dependencies.
The running editor keeps its current DLLs until restart. If startup fails, it opens the plugin panel
with a diagnostic and rolls back the plugins it already started.

## Repositories and versions

Use the [Hello repository](https://github.com/nan-engine/nane-plugin-hello) as a working example.
Each repository has a root `CMakeLists.txt` and `nane.plugin.json`. An example that depends on Hello follows.

```json
{
  "id": "example",
  "version": "1.2.0",
  "engine": ">=0.1.5 <0.2.0",
  "dependencies": [
    {
      "id": "hello",
      "url": "https://github.com/nan-engine/nane-plugin-hello",
      "version": "1.1.0"
    }
  ]
}
```

- IDs start with a lowercase ASCII letter and contain up to 64 lowercase letters, digits, underscores or hyphens.
- Use numeric `major.minor.patch` versions. Stable tags must match the manifest, with an optional leading `v`.
- `engine` accepts an exact version like `0.1.5`, a space-separated conjunction of `=`, `<`, `<=`, `>` or `>=`
  comparisons, or `*` (also the default if omitted). Checks use the selected engine in Launcher,
  the current host in the editor and runtime, and the Release engine during Ship.
- Plugin dependencies use exact versions and explicit URLs. The resolver installs a single version per ID,
  shares common dependencies, checks the entire graph for cycles and rejects conflicting sources or pins.
  At most 128 packages may be installed. Dependencies build and start before consumers and stop in reverse order.
  A dependency stays active while any enabled consumer needs it. Disable those consumers first.
- Use HTTPS repositories accessible through noninteractive Git. Keep tokens out of URLs.
  Git, CMake 3.22+ and Visual Studio 2022 Desktop development with C++ are required for the source workflow.

## Native interface

Build a CMake shared library target named `nane_plugin` producing `Release/nane_plugin.dll`.
The manager sets `NANE_PLUGIN_SDK` (directory containing [nane_plugin.h](../src/nane_plugin.h)),
`NANE_ENGINE_VERSION`, and `NANE_DEP_<id>_DIR` and `NANE_DEP_<id>_DLL` for each direct dependency.
Use the dependency directory for shared headers. The host manages dependency lifetimes. Each
plugin must be self-contained apart from the host and system libraries. Additional runtime files
and arbitrary DLL import chains are not packaged.

Export `nane_plugin_v1` and return a static `NanePluginV1` whose ID and version match the manifest.
The host verifies DLL SHA-256 and the exported contract. Callbacks are optional and must never throw.
The host and frame services are borrowed from successful start through stop. The C header works without
linking the engine. Access to native C++ frame services requires a matching SDK, build configuration and ABI.
Frame callbacks follow the [frame extension contract](ENGINE_MODULES.md#rendering-and-extensions).
Avoid per-frame logging, allocations and filesystem access.

## Project files and automation

Commit `nane.plugins.json` alongside `project.naneproject.json`. It records source URLs, refs, commits,
versions, constraints, dependencies, activation and built DLL hashes. Mutations take an exclusive
project lock and replace the JSON atomically. A failed resolution or build keeps the old lock.
The generated `.nane/plugins/` directory holds detached checkouts, CMake output and DLLs.
Use **Restore sources** after cloning a project, then review and build its plugins.
Keep source changes in your own repository. Modified checkouts are rejected and retained.
Ship includes only the active graph and verified DLLs, without source paths, Git metadata or build directories.

Use [project.plugins over MCP](MCP.md#project-plugins) for agent access. The Launcher CLI also exposes
the same operations. An example with a pinned version follows.

```bat
nane_launcher.exe --plugins "C:\Games\MyProject" add --id hello --version 1.1.0
nane_launcher.exe --plugins "C:\Games\MyProject" build --id hello --trust
nane_launcher.exe --plugins "C:\Games\MyProject" enable --id hello --trust
```
