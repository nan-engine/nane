# Controlling nane over MCP

The runtime, editor and studios can run as local MCP child processes. Start the executable with `--mcp-stdio`. Send UTF-8 JSON-RPC over stdin, one message per line. Read responses from stdout and diagnostics from stderr. Initialize using protocol version `2025-11-25`, send `notifications/initialized`, then call `tools/list` for the exact names and argument schemas exposed by that host. Tool results include structured data. A screenshot also returns PNG image content.

```json
{
  "mcpServers": {
    "nane": {
      "command": "C:\\GDF\\nane\\build\\windows-release\\bin\\nane.exe",
      "args": ["--mcp-stdio", "--no-audio"]
    }
  }
}
```

With [Team](TEAM.md) enabled, `team.open` opens project records in the editor or the annotation panel in a development game. For offline inspection from a UID, use `nane_board --get UID`.

Use `--project <game-directory>` to load a game. For editing, replace the executable with `nane_editor.exe`. MCP input stays inside the engine. For unattended playtests, use a private desktop so the operator keeps control of the interactive desktop.

On Linux, use `build/linux-release/bin/nane` and `nane_editor` without the `.exe` suffix. The shared editor listens on the Unix socket `$XDG_RUNTIME_DIR/nane-editor-agents-<pid>`. Run `scripts/editor_agents_mcp.py` with the same `XDG_RUNTIME_DIR`. The `--playtest` adapter is Windows-only.

## Project plugins

On Windows, start `nane_launcher.exe --plugins-mcp <project-directory>` for headless management or
`nane_editor.exe --mcp-stdio --project <project-directory>` for the current editor project.
Call `project.plugins` with one argument object per operation. The launcher uses the active engine.
The editor also accepts `{"action":"open"}` to display the panel.

| Arguments | Effect |
| --- | --- |
| `{"action":"list"}` | Return the engine, registry, standard overrides, effective packages and active order for the next start |
| `{"action":"disable-standard"}` | Disable all engine-supplied services for this project |
| `{"action":"enable-standard"}` | Restore the engine defaults while keeping project pins |
| `{"action":"enable","id":"storm"}` | Enable standard Storm and its standard dependencies |
| `{"action":"versions","id":"hello"}` | List stable Git tags. A custom HTTPS `url` can replace the registry ID |
| `{"action":"import","directory":"C:\\Downloads\\plugins","id":"rain"}` | Import DLLs and dependencies from an extracted ZIP. Omit id for all packages. New entries start disabled |
| `{"action":"add","url":"https://github.com/nan-engine/nane-plugin-hello","version":"1.1.0"}` | Resolve a disabled package and its dependencies |
| `{"action":"update","id":"hello"}` | Select latest stable or set `version` to a specific tag or `branch:main` |
| `{"action":"pull","id":"hello"}` | Refresh the tracked ref |
| `{"action":"restore"}` | Fetch missing sources at locked commits |
| `{"action":"build","id":"hello","trust":true}` | Build the dependency graph. Use `rebuild` to clean first |
| `{"action":"enable","id":"hello","trust":true}` | Enable the verified build and its dependencies for next launch |
| `{"action":"disable","id":"hello"}` | Disable without uninstalling |
| `{"action":"remove","id":"hello"}` | Remove a direct package and unreferenced dependencies |

Engine entries have `standard:true` and use the installed DLLs.
Review all external source URLs and commits before setting `trust`. Native plugins and CMake execute with the
user's permissions. See [Project plugins](PROJECT_PLUGINS.md) for version and lifecycle rules.

## Runtime

| Task | Tools or arguments |
| --- | --- |
| Query support and performance | `debug.get_capabilities`, `debug.get_state`, `debug.get_metrics`, `debug.reset_metrics` |
| Move the camera | `input.key` with `{"key":"w","action":"down"}`, `input.mouse_move` with `{"delta_x":120,"delta_y":-25}`, then `input.key` with `action:"up"` |
| Use the player menu | While the game UI requests a cursor, `input.mouse_move` moves it in output pixels and returns the clamped `x` and `y`. Use `input.mouse_button` with `{"button":"left","action":"press"}` to click without capturing the mouse. Use `down` and `up` for a drag. |
| Scroll horizontally or vertically | `input.mouse_wheel` with `{"delta_x":0,"delta_y":0.5}` adds fractional steps for the next frame. Positive X scrolls right and positive Y scrolls up. |
| Release input | `input.release_all` clears held controls. Escape releases mouse capture. |
| Change rendering | The `render` tools control mode, instance count, workload, presentation, shadows, exposure, AA and motion blur. Inspect state for the actual mode. |
| Control lighting and weather | `lighting.set`, `weather.get`, `weather.set` and `weather.simulate` |
| Capture and close | `capture.screenshot`, then `engine.quit` |

## Editor

To profile the live viewport, warm up the scene, call `debug.reset_metrics`, then sample `debug.get_metrics` after the interval you want to measure. The result includes average FPS, 1% low, CPU waits and GPU pass timings for the editor frame.

Start `nane_editor.exe --project <game-directory> --mcp-stdio`. Read the document with `editor.scene.list_nodes`, `get_node` or `find_by_uuid` under the same prefix. Lists support offset/limit pagination (maximum 1,000). Node handles carry an index and generation. Reacquire them after deletion, undo and redo. Use persistent UUIDs when names are ambiguous.

Use `window.set_fullscreen` with `{"enabled":true}` for fullscreen Scene View or `{"enabled":false}` to restore the workspace. Wait for `editor.get_state` to report the requested `fullscreen` value before capturing the new view.

Use `editor.selection.set` and `editor.camera.focus_selection` to frame a node. Pass `"extend": true` with an ID to toggle group membership as with Shift-click. Both `editor.get_state` and the selection response report the active `selection` and `selection_count`. Pass `"id": null` to clear the group. Transform a node with `editor.scene.update_node` and its `translation`, `rotation_degrees` and `scale` fields. `duplicate_node` duplicates the selected subtree in a single undoable operation. `editor.history.undo` and `editor.history.redo` act on document transactions.

Call `editor.scene.save` to write the canonical scene and then the workspace. In stdio sessions the editor reads and writes `imgui.ini` in the working directory. Use a separate working directory per test project. A workspace write error reports that the scene was saved and allows a retry.

For Dev projects, `editor.get_state` reports the mounted catalog in `storage.generation`. After a changed scene is saved, wait for this value to advance before checking the effect of the file watcher. `storage.editor_asset_resets` counts full cache resets. In binary Dev projects, watch `scene_merges`, `changed_scene_slots`, `material_updates`, `model_updates`, `resident_models` and `external_conflict` to distinguish partial updates from a reset.

To click a visible surface, call `editor.selection.set` with `{"viewport_x":0.5,"viewport_y":0.5}` for the center of Scene View. Coordinates run from 0 to 1, starting at the top left of the scene image. Omit `id` and ray arguments. The response includes the visible `hit` (null on background), the resulting selection and an optional scatter `placement`. With `"extend":true`, clicking a selected node removes it from the group.

- **Assets and landscape.** `editor.assets.import` queues an import. Read `editor.get_state` for its status. `editor.landscape.scatter_model` accepts a cooked manifest, count, seed, center, size and scale range. With `procedural:true` it creates a vegetation layer with up to 100,000 candidates and an optional project-relative PNG density mask. `editor.white_box.place` returns the root of a placed block assembly.
- **Components.** The scene tools set or remove colliders, rigid bodies, audio sources/listeners, reverb, animators and gameplay components. `editor.audio.preview` auditions audio. `editor.animation.preview` can play, pause, scrub and stop in Edit mode.
- **Project data.** In Edit mode use `editor.bindings.get` to list `names` or pass `name` to read one value. The default section is `slots`. The other project sections are `components` and `animation_sets`. For model slots, pass an asset-relative `model` path. The model list also returns indexed `materials`, embedded `clips` and matching project roles under `animation_sets`. Use `editor.bindings.open` with `model` to present the same model in a dedicated window without creating an instance. Use `editor.bindings.set` with `name` and a complete descriptor in `value` to save one entry. Use `null` to remove it. `editor.bindings.reload` applies external changes. Pending Inspector edits block writes and reloads to that catalog.
- **Image import.** For `editor.assets.import`, pass an absolute `source_path`, optional asset-relative `destination_directory` and `image_usage` such as `base_color`, `normal`, `emissive`, `metallic_roughness` or `displacement`. The default `unspecified` leaves the image untyped. Wait for the import to finish before binding the new `.nanetexture.json` to its model.
- **Material shaders.** `editor.material.get` returns `shader` and `shader_parameter` in `material`. In Edit mode use `editor.material.set_shader` with an asset-relative material `path`, a compiled slot `name` and an optional numeric `parameter`. Pass an empty `name` to restore Standard. See [per-material GLSL](PROJECT_BINDINGS.md#per-material-glsl).
- **Object data.** `editor.component.set` takes a node `id`, a type in `name` and an object or `null` in `value`. Save the scene after editing. Both setters support `expected` for conflict detection. Use `expected: null` for create-only. On a light, `editor.scene.update_node` accepts `use_cone`. See [project bindings](PROJECT_BINDINGS.md) for complete descriptors.
- **Play and saves.** `editor.gameplay.save_or_load` accepts start/stop Play and save/load actions. Save slots are sandboxed under the project. Studio-specific MCP profiles are documented in [Character Studio](https://github.com/nan-engine/nane-character) and [Vegetation Studio](https://github.com/nan-engine/nane-vegetation).

In 0.1.9 the editor reports the effective Weather panel state in `weather.get` as
`editor_panel_open`. Inspect `providers` for the active services. `editor.weather.preview`
requires Weather. `weather.simulate` requires Weather, Clouds and Storm.

## Edit binary Dev V2 resources

Start the local stdio adapter with Windows Python and a built `nane_content_cooker.exe`.

```bat
python -B scripts\vfs_mcp.py --projects-root "%USERPROFILE%\Documents\nane\Projects"
```

Pass the direct project folder name as `project` on every call. For one project, start the adapter
with `--project <project-directory>` instead and omit `project` from requests. Use `--cooker <exe>`
to select a build. The adapter works without a running editor. It reads saved resources through
the native VFS and publishes through the Dev writer. Unsaved UI edits stay in the editor.

| Tool | Arguments and result |
| --- | --- |
| `vfs.list` | Filter by `prefix`, `search` or `kind`. Use `offset` and `limit` (1 to 1000). Paths are relative to the virtual assets root. |
| `vfs.read_json` | Supply `path` and optionally a node `uuid` or JSON `pointer`. Read `value`, `revision` and `generation`. For large scenes page through `pointer: "/nodes"` with `limit`. |
| `vfs.diff` | Supply the same scope and a proposed `value`. Returns a JSON Patch relative to the document or selected node, including any pointer prefix. |
| `vfs.patch_json` | Apply up to 1024 JSON Patch operations (`test`, `add`, `replace`, `remove`) with `expected`. |
| `vfs.write_json` | Replace a document or selected node with `value`. Use `expected: null` only for a new document. |
| `vfs.transaction` | Pass 1 to 256 edits in `edits`. Each needs `path`, `expected`, either `patch` or `value`, and optionally `uuid`. All changes publish in one catalog generation or none do. |

Use `vfs.read_json` on one node before changing it.

```json
{"project":"demo","path":"scenes/main.json","uuid":"311aea7e-dcef-4ad5-9865-4ae5ae07f7c8"}
```

Copy the returned `revision` into `expected` for `vfs.patch_json`. The token below is illustrative.

```json
{"project":"demo","path":"scenes/main.json","uuid":"311aea7e-dcef-4ad5-9865-4ae5ae07f7c8","expected":"n:123456","patch":[{"op":"replace","path":"/name","value":"Bridge"}]}
```

Node revisions (`n:`) let different agents change different UUIDs in the same scene or prefab.
Use a document revision (`d:`) for structural changes, including adding, deleting or reparenting nodes.
Keep parent indices and other references valid. Supply stable UUIDs for new nodes. A pointer narrows
the returned value while retaining the selected scope's revision. On `VFS_CONFLICT`, reread the scope,
compare the new value and reapply only the intended changes. Never retry an old replacement with a fresh token.
Scene, prefab and metadata documents support JSON editing. Import models and textures with their payloads.

In Edit mode the editor reconciles the open scene by UUID and preserves surviving handles and selection.
Play, active edits, preview and pending asset uploads can delay application. Independent local edits
are kept as one undo step against the new saved scene. Earlier undo and redo history is cleared on an
external scene merge. A conflicting edit leaves local work in place and blocks an outdated save.
Use **Save Scene As** to preserve a separate copy or reopen the saved scene.

## Inspect a saved scene without launching the editor

Start a read-only server with Windows Python 3.10 or later.

```bat
python -B scripts\scene_spatial_mcp.py --projects-root C:\GDF\projects
```

| Tool | Result |
| --- | --- |
| `level.nodes` | Search name, UUID and asset path. Results are paged, with sublevel references. |
| `level.bounds` | LOD0 world bounds including parent transforms, triangle count and declared collider. |
| `level.contacts` | Bounds and triangle contacts, material information and coplanar overlap vs edge contact. A bounded search can return `complete:false`. |
| `level.support` | Floor/support gap sampled beneath the object, including a 3 × 3 grid and footprint extremes. Inspect sample coordinates for narrow legs. |

By default the server reads the startup scene. Pass `scene` to choose another project-relative scene or sublevel. Results describe saved geometry in its authored pose. Animation, gameplay displacement, simplified colliders and alpha masks can change the visible or simulated result. One closed solid entirely inside another can have no intersecting surface triangles.

## Share one editor

1. In **Window → Participants**, choose **Share this editor**, or start `nane_editor.exe --project <game> --agent-host`. The panel displays the editor PID and current reservations. **Take over** frees an area for the operator. **Stop sharing** ends the sessions.
2. Configure a separate stdio child for each participant with `python -B scripts\editor_agents_mcp.py --name Lighting`. Choose distinct names and add `--editor-pid <pid>` when multiple editors are open.
3. Call `agent.nodes`, select a UUID and use `agent.claim`. Add `subtree:true` to include children. Read the claimed nodes again and submit the returned `ticket` and an `operations` array to `agent.commit`. A successful batch produces one undo record and a new ticket. On a lost response, inspect the journal before retrying.
4. Create a separate root with `agent.create_branch`. In a reserved branch you can create folders, cubes and point/spot lights, edit transforms and visibility, or reparent and delete descendants. Release with `agent.release`. The operator saves the canonical scene with **Ctrl+S**.

Use `agent.status` with the last cursor as `after`. Refresh via `agent.nodes` when `history_gap` is true. Requests renew the session (90 s by default). Use `agent.reconnect` after a drop. Each editor supports eight participants, one reservation of up to 256 nodes per participant, 64 operations per batch and 128 journal events.

For a private playtest, start another adapter with its own name and `--playtest`. It stages the current scene, project assets and game module in a temporary project, starts the game muted on its own Windows desktop, and exposes runtime MCP. Quit through `engine.quit` or close the adapter's stdin to clean up.
