# Project bindings

The engine loads project data under the project's own `assets/` directory. Two open projects have separate catalogs. New games can start without either catalog. For this SDK update, rebuild older native game modules and C++ component providers once against ABI 29 and the matching CRT.

## Choose the editing scope

| Change | Where to edit | When it applies |
| --- | --- | --- |
| Sound, typed setting, schema default | Inspector → Bindings → Project bindings → Save slots | New audio requests use the saved mapping. Restart Play for settings read on game startup. |
| Model clip, material or texture | Select the model → Bindings → Open model slots → Save and apply | Editor retires its model cache and loads the changed assets. All instances of this model share the catalog. |
| One object's properties | Inspector → Object → Add Component | Scene undo and redo apply. Save the scene or prefab. |
| Animation graph on one object | Inspector → Animation → State Machine → States and transitions | Stored with that object's components. Save the scene. |
| GPU stage | Project GLSL under `shaders/` | Compile the affected project stage and reopen the project. |
| Custom native behaviour | Project module or V2 plugin | Build that module or plugin and reopen the project. |

Use Edit mode for authoring. Without a selection, **Project bindings** is available in the Inspector. **Reload** discards an unsaved catalog draft only when the button explicitly says so. A catalog save checks for concurrent disk edits. After an external change, reload before editing again. The editor checks paths and model compatibility before publishing a replacement. Keep the original cooked model, animation files and imported materials. Removing an override restores their data.

## Configure the standard player

In **Inspector → Bindings → Project bindings → Built-in gameplay settings**, choose a group to add its missing slots and filter the Inspector to that group. **Save slots** and restart Play. Selecting a scene object first also offers **Use selected object as player and spawn**. Save the scene so the object's UUID persists. The active scene must contain that object. Remove the node slot when switching to a different scene with its own native player selection.

| Prefix | Controls |
| --- | --- |
| `nane.player.` | Scene UUID, animated controller, default cube and spawn distance from camera |
| `nane.movement.` | Speeds, gravity, turning, capsule dimensions, step and slope limits |
| `nane.camera.` | Mouse look, distance, target height, pitch in radians and collision probe |
| `nane.animation.` | Standard controller clip names, looping, root motion, rates, thresholds and timing |
| `nane.noise.` | Per-event hearing radius, loudness, cooldown in seconds and landing threshold. Zero radius disables an event. This affects NPC perception independently of audio playback. |
| `nane.ui.` | Title, subtitle, main menu, pause, HUD, crosshair, markers, subtitles and FPS |

These apply to the built-in controllers. Both hosts load them before the game module. In C++, copy `session.player_setup()` before overriding individual values with `set_player_setup`. Supplying an entirely new setup replaces those values. A custom controller or overlay consumes its own project slots. Catalog validation checks ranges and related limits together.

## Author input and the controls menu

In **Audio & Input → Input Actions & Gamepad → Project actions**, create an ID, choose a context, assign keys, extra keys, a mouse wheel direction or gamepad button. Use **Settings menu** to order project and built-in actions together. Press **Save Bindings** to persist the editor's configuration in `assets/config/input_bindings.json`. Restart the standalone game to read changes. Settings made from the game's controls page last for that session.

```json
{
  "schema": "nane.input_bindings",
  "version": 1,
  "actions": {},
  "project_actions": {
    "inspect": {"label":"Inspect", "context":"gameplay", "primary_key":"b"},
    "advance": {"label":"Next item", "wheel":"up", "extra_keys":["y"]}
  },
  "controls_menu": ["move_forward", "inspect", "advance"]
}
```

The four contexts are `gameplay`, `ui`, `cutscene` and `secondary`. In the standard settings UI, Tab advances to the next page. A project action named `nane.ui.next_tab` in the UI context replaces this shortcut. Omit `controls_menu` to retain the standard list. Up to 1024 project actions can coexist with standard actions. IDs must be distinct from the built-ins. Query `action_down(id)`, `action_pressed(id)`, `action_released(id)` and `action_value(id)` through the host's input system. Use the current binding to display a prompt. A new input mapping can drive existing behavior immediately. Implement genuinely new behavior in a project controller, component or plugin.

## Create a project catalog

In **Add slot**, choose a type, enter a stable name, select an asset in Assets and click **Add**. Drag a different item onto its value or press **Use selected**. Audio slots have **Listen** and **Stop**. A project may also write `assets/config/bindings.json` directly.

```json
{
  "version": 1,
  "slots": {
    "panel.activate": {"type": "audio", "value": "audio/activate.ogg"},
    "panel.image": {"type": "texture", "value": "ui/screen.nanetexture.json"}
  },
  "components": {
    "sample.pulse": {
      "label": "Pulse",
      "kinds": ["point_light", "spot_light"],
      "fields": {
        "period": {"type": "float", "value": 4, "min": 0.1, "max": 120, "step": 0.1},
        "enabled": {"type": "bool", "value": true},
        "tint": {"type": "color", "value": [1, 0.8, 0.5]},
        "mode": {"type": "choice", "value": 0, "choices": ["Smooth", "Sharp"]}
      }
    }
  }
}
```

IDs have up to 127 ASCII letters, digits, dots, underscores or hyphens. Model animation slots accept UTF-8 clip names up to 127 bytes. Use project-relative paths below `assets/` with forward slashes. Absolute paths, traversal, links, duplicate keys and aliases that recursively name aliases are invalid. A catalog may contain up to 16,384 slots in 4 MiB.

Scalar fields accept `float`, `int`, `bool`, `color` (linear RGB in 0–1), `choice` (zero-based index) and `text`. Supply both `min` and `max` if a number has bounds. Use a positive `step` for the drag control. Asset fields accept `audio`, `animation`, `material`, `texture`, `model`, `prefab` and `file`. File bindings tell Ship about additional data files. Schema fields can also use `entity` with a default of `{"$entity":""}`. Entity references participate in scene and prefab remapping.

Use **New component type** and **Add field** to define a schema in the project catalog. Keys beginning with `nane.` are reserved. Optional `kinds` and `assets` lists limit which nodes offer the component. Select the node and choose **Add Component** to override individual values. The serialized data lives under `components.project`. Saving the scene leaves the catalog defaults intact. A schema provides data and editor controls. The project decides how that data affects play.

## Consume the data

Include `project_bindings.hpp`. At load time call `catalog.load(asset_root, {}, error)` on a `nane::ProjectBindings`. Check the result. `catalog.text("panel.image","texture")` resolves the path. For an instance, read `catalog.field("sample.pulse","period",node.component("sample.pulse"))`. It returns the override when present and the schema default otherwise. Check for missing entries and types. Resolve names once and cache the runtime representation during initialization. Views expire when the catalog or scene data changes.

A V2 plugin can publish service `nane.runtime.component.sample.pulse`, version 1, with the `nane::RuntimeComponentV1` table in `runtime_component.hpp`. Its `noexcept` callback receives a `RuntimeComponentFrame` before update on the host thread. Use `frame.phase` to choose Edit, Play or Pause behaviour. When `frame.changed` is true, refresh cached data from `frame.bindings` and the matching node handles in `frame.nodes`. The flag covers phase, scene, structure, content and catalog changes. Check each handle with `frame.host.scene.node(id)`. The span and references are borrowed during the callback. Keep plugin state alive until stop. For custom UI publish `nane.editor.component.<type>` or `nane.editor.panel.<id>`.

## Sounds and material contacts

Use `@panel.activate` in an audio source, sound marker or `AudioEngine::play_asset`. A slot targets WAV, OGG, FLAC, MP3, a cooked `.naneaudio.json` or a variation cue `.nanecue.json`. Individual cue takes are physical clips. Audio controls include bus, gain, pitch, variation, repeat, spatial distance attenuation, cone, Doppler and reverb. Active voices finish on their original recording. Replacing bytes at the same cached path can require reopening the project.

With the bundled weather audio plugin, optional `weather.rain.light` and `weather.rain.heavy` audio slots replace the two loops independently. Add one or more slots under `weather.thunder.` to replace the stock set of takes. Use individual recordings, each with its own duration. Reopen the project to rebuild the in-memory bank. The engine decodes the clips once at up to 24 kHz, with a shared 64 MiB budget. Omitted layers retain the stock recordings. A custom frame plugin can configure other role names via `configure_audio(AudioEngineOptions&)`.

In Material Editor use **Contact properties** to attach values of type `audio`, `text`, `int`, `float`, `color` or `bool`. For example, a material can store `"contact":{"impact":{"type":"audio","value":"@panel.activate"}}`. After a collision query, `world.contact_value<nane::ContactAudio>(hit,"impact")` returns the named value or null for a missing property or wrong type. Use it while the collision data is alive. The project chooses the reaction.

## Replace or add animation, material and texture slots

For smooth terrain transitions on any mesh with suitable UVs, [paint and bake a layered material](TERRAIN_PAINT.md) and bind its `blend.nanematerial.json` to the original material index.

In **Assets**, right-click a model and choose **Edit model slots...**. This opens **Model slots** even if no instance exists in the scene. You can then select a different file in Assets and keep the target model open. The same draft is available by selecting a scene instance and opening **Bindings → Model slots**. Save the current draft or explicitly discard it before switching models. In **Add slot** choose **animation**. Choose a name under **Clip slot** to replace a take, or enter a new name. Import a standalone `.naneanim` through **Assets → Import** or drag the clip into Assets. The importer checks the file and preserves its bytes. Pick the compatible clip in Assets. A skinned model import with supported animation channels can produce these files under its animations directory. Click **Add** and **Save and apply**. A clip must bind to the target skeleton. Retarget incompatible bone names before authoring. New names become available to Animator and to project code that enumerates clips.

For a new image, choose **Assets → Import** and set **Image usage** beside each source before importing. Use **Base color** for albedo or landscape detail, **Emission** for emissive colour, **Normal** for a normal map, **Metallic and roughness** for the packed map, or **Displacement** for height. The importer sets sRGB or linear storage and checks the file before publishing a typed map. Select the resulting `.nanetexture.json` in Assets. An unspecified image remains untyped. It can be reimported with a usage into another project folder without changing the source. For a static mesh the model window offers material and texture slots. Animation slots require a skeleton.

A project can advertise named roles even when the default poses live in its own playback system. Add `"animation_sets":{"group":{"assets":["actors/body.naneasset.json"],"clips":["A","B"]}}` alongside the project slots. This populates **Clip slot** for matching assets. The project supplies the playback conditions.

For a model at `actors/body.naneasset.json`, the editor writes `assets/config/bindings/actors/body.naneasset.bindings.json`. For materials choose the original model index in the **Material** list. For a texture, also select its **Map**. Supported channels are `base_color`, `emissive`, `normal`, `metallic_roughness`, `displacement`, `landscape_detail` and `detail`. Choose a cooked texture with the matching semantic and colour space. [Tiled PBR detail](MATERIALS.md#tiled-pbr-detail) uses a repeating linear `data` texture with `independent_channels: true` and a matching material `detail` block. Each target accepts a single override. A texture override applies after material replacement.

```json
{
  "version": 1,
  "slots": {
    "A": {
      "type": "animation",
      "value": "motion/take.naneanim",
      "events": [
        {"phase": 0.3, "name": "click", "kind": "sound_cue", "payload": "@panel.activate", "value": 0.7}
      ]
    },
    "finish": {"type": "material", "index": 0, "value": "materials/finish.nanematerial.json"},
    "tint": {"type": "texture", "index": 0, "channel": "base_color", "value": "textures/tint.nanetexture.json"}
  }
}
```

**Define replacement events** supplies a complete list of markers. Phase is normalized from 0 to 1. An empty list suppresses embedded events. **Restore embedded events** removes the list. Markers may be generic, sound cues with an asset path or alias, or hitbox start/end. The engine assigns no timings or sounds from clip names.

Attach Animator, choose **State Machine**, then **States and transitions → Create controller**. The node's `nane.animation` component can hold the following graph if both clip names exist.

```json
{
  "initial": "Closed",
  "states": [
    {"name": "Closed", "clip": "A", "loop": true},
    {"name": "Open", "clip": "B", "loop": false, "speed": 1}
  ],
  "transitions": [
    {"from": "Closed", "to": "Open", "axis": "x", "op": ">", "value": 0.5, "fade": 0.2},
    {"from": "Open", "to": "Closed", "exit": 1, "fade": 0.1}
  ]
}
```

Rules read Animator's `x` and `y` parameters. The project can drive them during play. Use `>`, `<`, `==` or `!=`. A normalized `exit` can stand alone or gate a comparison. Use `*` for any source state. Use **Blend 1D** or **Blend 2D** and **Add sample** to edit a blend in the Inspector. Change rule order with **Higher priority** or **Lower priority**. In JSON, replace the state's `clip` with `"samples":[{"x":0,"clip":"A"},{"x":1,"clip":"B"}]`. Supply `y` on every sample for a 2D blend. Each sample may set `rate`.

## Local lights

Add a point or spot in the scene. **Object → Use cone** switches distribution on the same UUID and retains its children, transform and components. A cone aims along local negative Z. Set inner and outer half-angles in degrees, colour, range, intensity, GI, scattering, shadows and **Night only** independently. Night follows the scene's solar cycle. Use project logic for other schedules.

**Add Component → Area emitter** stores `nane.emitter`. Shape 0 is a single sample, 1 a line, 2 a rectangle, 3 a disk and 4 a ring. Width and height describe the local XY area in metres. Lines and rings use `columns` samples. Rectangles and disks use `columns × rows`. The samples share total intensity. This is a finite set of point or spot sources. Higher sample counts use more of the 65,535 local light budget and the shared 96 point shadow cubes. Spots use the [adaptive 2D shadow atlas](ENGINE_GAMEPLAY_API.md) with up to 128 tiles and supported half-angles of about 0.82° to 69.5°.

`initial_gain` ranges from 0 to 1. Call `Renderer::set_runtime_light_gain(node, gain)` to modulate the authored intensity. A zero `shadow_near` selects the automatic cube near plane. `density` adds scattering in clear air. An optional `profile` from 1 to 4095 identifies the project's lighting response. Read it via `GpuPunctualLight::profile_id()` in C++ or `naneLightProfile(light.directionType.w)` from `light_profile.glsl`. Profile zero preserves stock behaviour.

Submit a transient batch with `Renderer::set_runtime_emitters` for mixed shapes and distributions or `Renderer::set_runtime_lights` for compact points. Both replace the same transient set after validation. The previous batch survives a rejected update. Leave capacity for authored lights and shadows. An empty span clears the transient set.

## Per-material GLSL

1. In **Inspector → Project bindings** add a slot of type `shader`. Give it a name such as `enamel` and a unique, stable integer between 1 and 65535. Save the catalog. The equivalent entry in `slots` is `"enamel": {"type":"shader","value":3}`.
2. Create `shaders/materials/3.glsl` under the project root. A file can contain a material function like this one.

```glsl
void NANE_MATERIAL(inout NaneMaterial m) {
    float amount = clamp(m.parameter, 0.0, 1.0);
    m.baseColor = mix(m.baseColor, vec3(0.05, 0.32, 0.82), amount);
    m.roughness = mix(m.roughness, 0.15, amount);
}
```

3. From the SDK run `python -B scripts/compile_project_shaders.py C:\Games\Example --materials` with Python 3.10+ and the Vulkan SDK tools, including `spirv-opt`, on PATH. The first build creates starter files for new numbers if needed. A missing source for a previously compiled number is an error. Rebuild this project library after GLSL or program number changes, then reopen the project.
4. Open a standard or subsurface model material. In **Project shader** choose the name and set **Shader parameter**. Save to apply. Choose **Standard** to remove the override. The material stores `"project_shader":"enamel"` and `"shader_parameter":0.4` at the top level. Choosing a compiled shader and changing the scalar require no rebuild. The existing `surface_layer` is independent.

See [NaneMaterial](../shaders/project_material_api.glsl). Read `worldPosition`, `uv`, `uvDx`, `uvDy` and `parameter`. The gradients are captured before the program branch. Write `baseColor`, world-space `normal`, `metallic`, `roughness`, `occlusion`, `emission`, `emissionScale` and transparent-pass `opacity`. The hook runs in colour passes. Depth, cutout and shadows retain their own stage contracts.

The compiler records the sorted program numbers in `programs` and the stage overrides under `nane_materials/` in `assets/shaders/stages.json`. Remove material references before retiring a slot. Rebuilding with no slots detaches the generated overrides and keeps the source and binary files. Avoid reusing a number for a different program.

Projects that own a `surface_shader` family or individual model stages must integrate the hook in their own compiler. Load `script = runpy.run_path(str(sdk / "scripts/compile_project_shaders.py"))`, read `slots = script["material_slots"](project)` and call `script["material_header"](project, scratch, slots)` with existing source files and a temporary include directory. Pass `-DNANE_PROJECT_MATERIALS=1` and include the temporary, project shader and SDK shader directories for every applicable model fragment variant. Publish `list(slots)` as `programs` alongside the validated binaries. The generic `--materials` command refuses to replace custom model stages.

### Static batches with a project surface

The Vulkan renderer compacts compatible opaque draws from the same vertex and index buffers. Both initial and streamed meshes share buffer ranges. The mesh keeps its own bounds, LOD choices, transforms and material records. A package can use the original surface shader for groups with one material binding. Opaque depth and eligible sun casters can also use the indirect path independently of the color shader.

The compute pass uses three storage buffers. It requires GPU visibility, counted multi-draw indirect and indirect first instance. Mesh mode and cluster LOD currently use separate paths. The renderer checks the actual scene, lighting and material descriptor counts before adding the material table. Groups with common maps use the table without texture arrays. Mixed texture sets additionally require nonuniform indexing and partially bound descriptors. Each descriptor page addresses 256 material bindings. The renderer can allocate multiple pages. A page boundary only changes the descriptor set used for the next packet.

For different material records, compile the optional `surface_batch_shader_files` in [surface_shader.hpp](../src/surface_shader.hpp) alongside the regular family in `assets/shaders/<surface_shader>/`. Keep the same project includes, defines and material programs as the corresponding ordinary stage. The `surface_batch_shared_` templates use one set of textures and fetch each material's parameters separately. The `surface_batch_` templates also select textures per material. Both receive the original `surface_layer`, including zero. The SDK supplies the batch vertex stages.

The SDK's `material_recipe(filename)` returns the fragment template and flags for each companion, including AA, depth and subsurface variants. Remove `-DNANE_PROJECT_MATERIALS=1` when the project has no material programs. Rebuild any mip feedback variants with the same surface source. Ship validates and copies the available binaries. A missing companion keeps the original draws for that pass when no compatible alternative exists. A sparse replacement of an ordinary model stage needs its corresponding batch replacement to use mixed materials.

Leave `NANE_STATIC_BATCHES` unset for the default selection. This can group depth while retaining direct color bindings when the material lookup adds more work than it saves. Diagnostic settings apply before renderer initialization.

| Setting | Effect |
|---|---|
| `0` | Disable camera and sun compaction |
| `geometry` | Allow geometry compaction and single-binding color packets |
| `shared` | Also allow material records with shared texture maps |
| `1` | Force all compatible packets, including mixed texture pages when supported |

The values `mesh_shader_stats().static_groups` and `static_batches` count input groups and submissions across camera passes. The same group can contribute to both depth and color. The `sun_visibility` object in `debug.get_metrics` reports the full sun input, the last work list and cumulative compact update and batch counters. Compare counter deltas across a capture.

The native test `nane_surface_batches` compares project surfaces with direct rendering, including a moving camera and a caster that starts moving. The optional `nane_renderer_skinning_tests.exe --dense-batches` and `--material-pages` fixtures exercise dense geometry and texture pages. To test mip feedback, pass a prepared project assets directory after `--material-pages`.

### Content feedback and additional geometry levels

Run `python -B scripts/compile_content_profile.py <game-root> --surface-source <glsl-directory>` against the corresponding shader family. Omit the surface argument for a project without a custom surface. Diagnostic binaries live in `.nane/cache/profile/slots`. Add `--stream` for runtime variants in `assets/shaders/stream_mips/slots`. Rebuild these variants together with the ordinary project shaders. Each frame exposes five texture channels per resident material and three surface channels. LOD feedback uses one word per camera group and one per group across the four sun cascades. The CPU consumes the masks after the frame fence.

Projects can generate additional index ranges with `bake_index_lods` and their own `IndexLodPolicy` from [prepared_topology.hpp](../src/prepared_topology.hpp). Append `.nanelod` to the full model asset key, for example `models/bridge.naneasset.json.nanelod`. Publish the binary as a typed `lod_indices` entry through the project asset store. The loader validates the base mesh and section layout before applying the ranges. The base vertices, collision data, original index range and source asset remain intact. An authored LOD chain takes precedence. Verify the loaded result with `apply_index_lods` before publication.

## Project tone mappers

Put each curve in one project file such as `shaders/tone_mappers/soft.glsl`. The basename uses one to 55 lowercase ASCII letters, digits, underscores or hyphens. Each file declares a single entry function.

```glsl
vec3 NANE_TONE_MAP(vec3 rgb) {
    return rgb / (vec3(1.0) + rgb);
}
```

The input is nonnegative linear HDR after exposure. Return display-linear SDR RGB before grading and sRGB encoding. The renderer clamps to [0, 1] and rejects nonfinite results. Give helper symbols unique names. Use include guards and a different extension such as `.inc` for shared code.

```powershell
python -B scripts/compile_project_shaders.py $project --tone-mappers
python -B scripts/compile_project_shaders.py $project --check
```

The compiler collects up to 256 curves, builds all eight display stages, validates SPIR-V and publishes the sorted registry in `assets/shaders/stages.json`. It refuses to replace manually mapped display stages. Migrate those overrides first. Other stage mappings are preserved. Reopen the game or editor after building new GLSL. Switching among compiled curves uses the existing pipeline.

Select **Tone mapper → project.soft** and save the scene. The JSON field `"tone_mapper":"project.soft"` stores the name independently of the library's numeric order. The command-line override is `--tone-mapper project.soft`. The editor MCP response to `editor.get_state` includes `tone_mappers`. Call `render.set_tone_mapper` with `{"mapper":"project.soft"}`, then `editor.scene.save` in Edit mode. The standalone runtime command changes only the current session.

Reassign any scenes that use a removed curve. Run `--tone-mappers` to update the remaining set or `--clear-tone-mappers` to detach all generated mappings without deleting files. Ship rejects unregistered selections and incomplete libraries.

## Project shaders

Use Python 3.10+ and the Vulkan SDK tools on PATH. Run the commands from the engine or installed SDK. Set the project directory to your game's actual path.

```powershell
$project = 'C:\Games\Example'
python -B scripts/compile_project_shaders.py $project --list
python -B scripts/compile_project_shaders.py $project --bind point_volume.frag.spv=local/volume.frag
python -B scripts/compile_project_shaders.py $project --only point_volume.frag.spv
python -B scripts/compile_project_shaders.py $project --check
```

The first bind creates `shaders/local/volume.frag` in the game when a matching template is available. Edit it and repeat `--only`. Supply your own source for variants that require defines. Omit the option to compile all mapped sources. The script runs `glslangValidator` and `spirv-val` before publishing the compiled set. The project keeps its sources, SPIR-V and this mapping in `assets/shaders/stages.json`.

```json
{"version":1,"stages":{"point_volume.frag.spv":"local/volume.frag.spv"}}
```

The editor and runtime resolve the selected stage first, then the selected family and finally the stock stage where available. Use `--unbind point_volume.frag.spv` to remove the mapping while keeping both project files. Ship validates the mapped entry points and exports the selected binaries. Reopen the project to recreate graphics pipelines.

Keys are existing renderer stage filenames for vertex, fragment, compute, mesh or task programs. Keep the matching execution model, `main`, set and binding numbers, push constants and pipeline inputs and outputs. SPIR-V validation alone cannot prove compatibility with a host pipeline. Test it in the editor with Vulkan validation. Use a compatible renderer provider for a new pass, descriptor layout or execution model.

For a whole surface family, the project can also set `surface_shader` in its manifest. The SDK lists variants in `surface_shader.hpp`. Use the surface hooks for material-specific code and `surface_layer` for selecting the response. `NANE_PROJECT_SPOT_PROFILE` enables a project-provided `project_spot_profile.glsl` on applicable variants. Keep all family variants consistent with the active SDK.
