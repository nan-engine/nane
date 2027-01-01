# Engine Gameplay & Content API Reference

This document describes the reusable C++23 core engine APIs available for game projects without modifying core renderer internals or embedding project-specific gameplay logic into the engine.

See also [CONTENT_PIPELINE_CONTRACT.md](CONTENT_PIPELINE_CONTRACT.md) for the Blender/glTF export JSON schema (`asset_manifest.json`, `scene_layout.json`, `animation_manifest.json`).

---

## 1. Coordinate System & Units

- **Units**: metric meters (`1.0` = 1 meter), radians internally in C++ physics/controllers.
- **World / Runtime Axes**: right-handed, `+Y` up, `+Z` forward for authored characters and directional assets (`yaw = 0` points along `+Z`).
- **JSON Quaternions**: serialized as `[x, y, z, w]` arrays in content manifests (converted cleanly to/from `glm::quat(w, x, y, z)`).

---

## 2. Authoritative Runtime Simulation Pipeline (`GameplaySession`)

Headers: [`src/gameplay_session.hpp`](../src/gameplay_session.hpp), [`src/gameplay_framework.hpp`](../src/gameplay_framework.hpp)

`GameplaySession` provides deterministic ordering across 5 per-frame stages (`dt = clamp(delta_seconds, 0.0f, 0.1f)`) and supports opt-in project customization with zero per-frame heap allocations:

1. **Stage 1 — Input & AI** (`on_input_ai`)
2. **Stage 2 — Movement & Physics** (`AnimatedCharacterController` or `CharacterController`, `on_movement_physics`, `PhysicsWorld::step`, trigger & entity updates)
3. **Stage 3 — Transforms & Child Attachments** (`RuntimeTransformRegistry::sync_outputs` updating live `CollisionWorld` colliders + `Renderer` transforms, `on_post_transforms`)
4. **Stage 4 — Animation & IK** (`AnimatorRuntimeSystem::update` reading updated live world matrices, `on_post_animation`)
5. **Stage 5 — Camera, Spatial Audio & UI Overlay** (`ThirdPersonCamera` or `GameplayUpdateContext::set_camera_pose` / `set_camera_angles` overrides, `GameOverlayCanvas`, `Renderer::set_game_overlay_vertices`, `AudioEngine` spatial sync from `RuntimeTransformRegistry`)

### Project Customization Hooks

- `GameplaySession::set_player_setup(const GameplayPlayerSetup&)`:
  - `custom_player_node`: bind a scene node instead of spawning the default `"Runtime Player"` cube.
  - `disable_default_player_cube`: opt out of automatic cube creation.
  - `use_animated_character` & `animated_character_config`: switch on `AnimatedCharacterController`.
  - `spawn_position`, `spawn_yaw_radians`, `initial_input_context`.
- `GameplayFrameInput::mouse_wheel` carries fractional horizontal and vertical scroll steps (right and up positive). Use `InputActionSystem::key_pressed(key)` to read simultaneous press edges, including `InputKey::caps_lock`. These raw inputs are available in each context. The game decides which contexts accept them.
- `GameplaySession::relocate_player(feet, facing_yaw)` moves the active unattached player during the input callback. It resets both movement controllers and the listener's velocity history. Angles are in radians. A non-finite spawn or a player attached to another node returns `false` and preserves the current pose. Set the camera direction through the project's usual camera hook.
- `GameplaySession::set_default_camera_look_enabled(bool)` and `GameplayUpdateContext::suppress_default_camera_look`: allow project modules to suppress built-in `ThirdPersonCamera` mouse/stick orbit during cutscenes, custom cameras, or alternate control modes.
- `GameplaySession::set_extension_callbacks(const GameplayExtensionCallbacks&)`:
  - Stateless C function pointers + `void* user_data` for `on_start`, `on_stop`, `on_input_ai`, `on_movement_physics`, `on_post_transforms`, `on_post_animation`, `on_camera_audio_overlay`, `on_save_project_state`, `on_load_project_state`, `on_query_debug_state`.
- `GameStateSnapshot::custom_project_json`: persisted under `"project_state"` in save files via `save_game_state` / `load_game_state`.

---

## 3. Authoritative Transform Hierarchy & Sockets (`RuntimeTransformRegistry`)

Header: [`src/runtime_transform_registry.hpp`](../src/runtime_transform_registry.hpp)

- Register runtime nodes (`register_node`, `register_node_pose`) and local sockets (`register_socket(owner, name, local_pose)`).
- Attach rigid children (`attach_child`, `attach_child_to_socket`) for articulated props, attachments, or mounted characters with cycle detection.
- Query world transforms (`world_matrix`, `world_pose`, `socket_world_matrix`, `socket_world_pose`) or call `sync_outputs(&collision_world, &renderer_sink)` once after transform updates.

A scene node carrying a point or spot light can use the same runtime transform binding as a mesh. Register its scene node ID with the transform registry and update its world transform through the game module. On synchronization the Vulkan backend moves the light to the world translation. A spotlight also follows its local negative Z axis. Colour, luminous intensity, range and cone angles continue to come from the scene. A light on a moving vehicle and a lamp transferred between two rooms can both use this path.

Common socket naming conventions:
- Character limbs & IK contacts: `hand_l`, `hand_r`, `foot_l`, `foot_r`, plus arbitrary project-defined mount sockets.

---

## 4. Animated Character & Root Motion

Headers: [`src/animated_character.hpp`](../src/animated_character.hpp), [`src/skeletal_animation.hpp`](../src/skeletal_animation.hpp)

- `AnimatedCharacterController`:
  - Data-driven `CharacterClipBinding` slots for `idle`, `walk`, `run`, `stop`, `turn_left`, `turn_right`, `jump`, `fall`, `land`, plus explicit `root_motion_bone` and `set_override_clip`.
  - Root-motion deltas are extracted via `extract_root_motion_delta(skeleton, bone_idx, ...)` and resolved against `CollisionWorld::resolve_capsule`.
- `AnimatorRuntimeSystem::set_root_motion_bone(SceneNodeId, std::string_view)`: specifies the root-motion bone per animator node; root-motion translation is reconciled against `CollisionWorld` capsules during `update`.
- Renderer skeletal draws lock skinned assets to LOD0 with expanded bounds to prevent bone/LOD popping artifacts.

---

### Moon

Game modules can edit `SceneDocument::weather.moon` (`MoonSettings`) during play. The daylight clock and the selected phase determine position and tilt. The phase stays fixed across midnight. The editor and runtime expose the same controls via [weather.set and weather.get](ENVIRONMENT.md#moon). Rebuild native game modules against the updated SDK because the scene layout changed.

`SceneDocument::weather.starlight` controls the contribution of stars and the Milky Way to surface and fog lighting. It defaults to `true`. Setting it to `false` keeps the visible night sky and moonlight. `weather.stars.fill` scales this illumination when enabled. `weather.stars.brightness` and `weather.stars.milky_way` control the visible star field and the galactic band independently of the lighting switch. Each level is a whole percentage from 0 to 100 and defaults to 100.

### Project bindings and overrides

[Project bindings](PROJECT_BINDINGS.md) describes typed slots, per-model replacements, contact properties, schema-defined components, runtime callbacks and shader stage selection. A model's clip names and an entity's `nane.animation` controller are independent. Animator reads states and transitions from the component. Without a graph the primary clip plays. The optional character helper above has its own explicit roles.

### Project surface shaders

The optional `surface_shader` manifest field names a family in `assets/shaders/<family>`. Use 1 to 64 ASCII letters, digits, underscores or hyphens. Individual mappings in `assets/shaders/stages.json` have priority over the family and stock fallback. Both hosts and the ship tool use the same [variant list](../src/surface_shader.hpp). Supply the full set and validate it with `spirv-val --target-env vulkan1.3`. Shipping checks the expected stage and `main` entry point for each binary.

Compile the SDK templates with `NANE_PROJECT_SURFACE=1` and your project include directory. Implement `shadeProjectSurface` and `projectSurfaceOpacity` in `project_surface.glsl` following the calls in [editor_model_fragment.glsl](../shaders/editor_model_fragment.glsl). Standard model materials can supply a `surface_layer` integer from 1 to 255. Zero skips shading. The custom snow stages include `project_snow_vertex.glsl` and `project_snow_fragment.glsl`. These expose `snowMaterial` and `snowShadingNormal`, including a writable roughness argument.

Pass [SurfaceData](../src/project_surface.hpp) to `ctx.set_surface_data`. The lighting set reserves storage binding 20 for up to 1 MiB of project-defined data. The renderer copies the aligned header and optional static tail before returning. For subsequent updates with the same header size, omit the tail to reuse it. An empty submission zeroes the buffer and clears any tile. Shaders should handle all-zero data before the first submission and after Play stops.

### Static submesh morphs

Set one top-level material property, either `"morph_y": 1` or `"morph_xyz": 1`. The integer selects a channel from 1 through 4. Omit both on ordinary materials. Use standard or subsurface materials on rigid models without baked impostors. A vegetation tag is allowed. The morphing submesh skips automatic canopy wind while sibling materials keep their usual wind. The selected material cannot use wind, landscape detail or relief. No project shader is required.

Author each LOD at full extent. Store the signed distance from the base in UV.x in model units. The Y mode uses local +Y. XYZ uses the authored unit tangent XYZ as its axis, so preserve tangents at export and allow for packed direction quantization. UV.y remains available. The GPU computes `position - axis * (uv.x * (1 - weight))` before the instance transform. Set `"morph_hide_zero": true` to collapse all primitives to zero area at exactly zero, including shadows. Normals and collision remain authored. Moving parts stay out of static GI voxelization.

```cpp
nane::SurfaceData data{};
data.morph_weights[0] = weight; // material channel 1
return ctx.set_surface_data(data);
```

Weights default to one. Every submission supplies all four finite weights in [0, 1]. If also using project surface data, set the weights on that same header submission. Empty streams retain their usual map and tile clearing behavior. In a preview callback publish the new snapshot with `map_changed` when a weight changes. The renderer uses the previous rendered weights for temporal motion. Rebuild modules against the [current SDK](#8-c-game-module-abi-v2--sdk) and refresh any custom vertex or mesh stage overrides from the matching SDK.

To vary one shared mesh by entity, add `"morph_value": 2` beside `morph_y` or `morph_xyz` on each relevant LOD material. The integer is a zero-based index from 0 through 6 into [EntityMaterialParameters::values](../src/entity_material.hpp). The three binding bits reserve one code for unbound materials. The final weight is `clamp(channel_weight * multiplier, 0, 1)`. An unbound material, anonymous placement, missing entry or short span uses a multiplier of one. `morph_hide_zero` tests the final weight.

Use the [entity material callback](MATERIAL_EMISSION.md) in Play and set `"editor_material_preview": true` in the manifest for Edit. Keep entries and values alive until the next module call. Return a full snapshot with one entry per affected node. Change the nonzero batch revision whenever the snapshot changes, including removal. Omitting the entry restores the channel weight. Here the two nodes share channel 1 and use index 2. At channel weight 0.8 their final weights are 0.2 and 0.6.

```cpp
// The project owns both arrays for the lifetime of the returned snapshot.
values[0][2] = 0.25F;
values[1][2] = 0.75F;
entries[0] = {.entity = first,  .values = values[0]};
entries[1] = {.entity = second, .values = values[1]};
output = {.entries = entries, .revision = revision};
```

Deploy the matching engine and SPIR-V together. Projects overriding model geometry stages must refresh those stages from the SDK. The regular scene set reserves storage binding 11 for current and previous multipliers. Spot depth uses binding 2 in its own set.

### Snow cover in Weather

A preview provider may expose up to 32 named `SnowControl` floats. Scene JSON preserves overrides by key even when the provider is absent.

Query `nane_service<WeatherChannelV1>(host.services, "nane.weather.snow")` for the optional standard Snow channel. Read blended precipitation from `ctx.precipitation()` and the scene settings from `scene.snow_cover`. The project owns the simulation, history, contacts and materials.

### Authored spot visibility and shadows

The optional `nane_spot_visibility_v1` export follows [SpotVisibilityFn](../src/punctual_light.hpp). Play supplies the game instance ID and Edit supplies the V2 lighting preview ID. For each frame the module receives the borrowed authored light span before night filtering and shadow assignment, along with a zeroed `SpotVisibility`. The renderer supplies consecutive windows of up to 4,096 elements to preserve the v1 layout. Call `output.enable(i)` with the zero-based index inside this call. Supply the same visibility distances and gain on every call. The renderer takes those four values from the first window and combines the masks from all windows. The span includes expanded area samples and mixed emitters submitted with `set_runtime_emitters`. Compact runtime points keep their own scattering path.

Set `detail_m` and `cone_m` to the end distances of detailed scattering and the projected cone in snowfall. Set `halo_m` and `halo_gain` for the weather-independent luminous core and halo. All distances are from camera to emitter in metres. Zero disables a component. The last 30% of each range is a smooth fade. Set the cone distance beyond the detail distance for a continuous transition. Non-finite or negative settings discard the profile for this frame. Lights outside the profile retain the default scattering behaviour. Selection is independent of shadow maps, indirect lighting and scene order. Visibility never turns a switched-off light on.

A project can optionally export `nane_select_spot_shadows_v1` with the [SelectSpotShadowsFn](../src/punctual_light.hpp) signature. Play passes the gameplay instance ID. Edit passes the lighting preview V2 instance ID when the project enables `editor_light_preview`. The callback receives the current camera and active authored spots of any orientation with supported outer half-angles (about 0.82 to 69.5 degrees). It writes indices into the candidate span in priority order and returns the number written. Both spans are borrowed for this call only. Respect the output span size, which accounts for the supported spot shadow slots. The renderer drops duplicate or invalid indices and rejects an oversized result. Without a callback the renderer uses eligible lights marked with `cast_shadows` in scene order, subject to the available slot count. A callback can explicitly return an empty selection. The renderer keeps persistent tile locations for the selected lights across selection reordering.

Spot shadows use a 2D depth atlas with up to 128 tiles. The atlas edge is 2048 or 4096 texels, subject to the device limit. Tile edges range from 128 to 1024 texels. Projected size, hysteresis and available space determine the tier. The allocator reduces the largest requests under pressure and reserves a minimum tile for each selected light up to physical capacity. Each frame in flight has a separate live atlas. Stationary lights can restore changed regions from a shared static snapshot. After atlas initialization, moving lights redraw the part of each tile that can affect visible surfaces, including the shadow filter footprint. Objects outside the camera view can still cast shadows along those rays. When a light stops, its first stationary update refreshes the entire tile.

### Clustered lighting and volume lists

A scene and its runtime submissions share 65,535 local light samples. An area light consumes one slot per sample. A larger batch fails validation before replacing the previous one. Shadow maps have their own budgets. Adding local lights does not increase atlas capacity. The dispatch uses one workgroup per source along X. The froxel builder packs the source index and depth slice into one word.

Submit mixed lights and compact points together with `ctx.set_runtime_light_batch(emitters, points, scale)`. Pass an array or span of `RuntimeEmitter` first and `RuntimePointLight` second. Both spans are borrowed for the call. A rejected batch leaves both previous lists and the gain intact. A valid zero gain clears both lists. The mixed prefix can contain spots and area lights. Compact points keep their floating-point scattering coefficients and stay eligible for volume lists when an emitter is added. Both spans and the scene share the point shadow budget. Existing `set_runtime_emitters` and `set_runtime_lights` calls replace the entire runtime batch with one kind of light.

The direct light grid follows the camera. Background GI uses a separate world-space list for the current radiance cascade. The renderer retains sources that can reach its padded extent from any direction, including behind the camera. A light with `voxel_gi` disabled still participates in direct lighting and scattering. Each frame reserves about 4 MiB for emitters and visibility. The background GI queue has its own upload buffer.

The GPU builds a 32 × 18 × 32 grid. A frame owns one 16 MiB cluster buffer. If all cells contain up to 192 candidates, the first pass writes the lists directly. If all assignments fit in the free tail of the buffer, only cells exceeding the stride move to a contiguous range in that tail. Denser frames reclaim the inline storage and repack all nonempty cells. The same culling shader fills the new ranges. The compact grid holds about 4.16 million assignments, or 3.55 million with volume lists. A cell that cannot store every index uses full evaluation. In `debug.get_state`, check `render.lighting.local_light_maximum_list`, `local_light_assignments`, `local_light_overflow_clusters` and `local_light_dropped`. Overflow counts cells that required full evaluation. A high value can be expensive even when no light is lost.

Rebuild custom shaders with the updated shared includes. Use `punctualClusterRange` from [punctual_lighting.glsl](../shaders/punctual_lighting.glsl) for surfaces. Other stages can use `clusterDepthSlice` and `clusterRange` from [cluster_list.glsl](../shaders/cluster_list.glsl). Slice zero reaches the eye. The logarithmic origin in `clusterLog.w` can exceed the near culling plane in `clusterProjection.z`. Each header holds a count and a selector. Zero selects the inline range, one requests a full scan, and larger values give the absolute word offset of a contiguous list. GPU insertion order can change between frames. Evaluate all candidates for order-independent effects. Precipitation shaders reading binding 22 should define `NANE_SNOW_PARTICLES` before including the helper. It reserves specialization constant 22 for packed lists. During snowfall, older stages retain their inline prefixes and surface lighting uses full evaluation in overfull cells. Custom `point_volume.vert` stages must read the complete spot mask at `spot_visibility_offset_bytes` in the local-light storage buffer. The old uniform mirrors only the first window. If a project still uses that legacy mask alone, the renderer rejects an oversized authored or mixed list before drawing.

A project `point_volume.vert` can let the renderer skip a draw and its half-resolution resolve when every enabled light lies outside the camera. Reserve three `float` specialization constants in this vertex stage. Their default values form a conservative radius around the original emitter, including any proxy displacement. Use `max(minimumMetres, rangeScale * range + paddingPixels * pixel)` with `pixel = 2 * eyeDistance / (viewportHeight * max(0.1, abs(projectionY)))`. Include the entire cone, halo and any screen-space expansion. The shader must ignore disabled and zero-range lights.

| Specialization ID | Parameter | Valid values |
|---|---|---|
| 501 | `minimumMetres` | Finite, at least zero |
| 502 | `rangeScale` | Finite, at least one |
| 503 | `paddingPixels` | Finite, at least zero |

The renderer reads all three defaults from the compiled module. Missing, stripped or invalid declarations keep the full volume pass. Leave these IDs unused for unbounded effects. A separate projection test selects the existing outdoor surface shader only when the current view cannot contain any clustered local light. The world-space GI and shadow lists retain their sources.

Set `NANE_FROXEL_VOLUMES=1` before launching to try depth-indexed volume lists in the clustered half-resolution pass. For each column the compute stage deduplicates unshadowed runtime point lights and stores the end of the candidate list for each depth slice. The fragment stage integrates the sphere chord up to scene depth with the same scattering function as an individual draw. Columns exceeding 1,024 unique candidates or containing incomplete cells evaluate the entire eligible interval. Authored sources, mixed emitters, spots and shadowed points keep individual draws. Projects replacing volume shaders must provide a compatible `froxel_volume.frag.spv` variant to opt in. The stock variant compiles `point_volume.frag` with `NANE_FROXEL_VOLUME=1`. Compare the sum of light culling and point volume time, since list construction runs with culling. `NANE_FROXEL_VOLUMES=0` keeps individual draws.

For profiling, compare the same camera and light selection with the default hybrid path and `NANE_SPOT_CULL=cpu`. This override affects spot caster selection only. The hybrid path compacts static instances on the GPU and reuses the CPU dynamic caster list for dirty rectangles. Unsupported devices and scenes exceeding the GPU command budget use CPU selection. In `debug.get_metrics`, `average.gpu_spot_raster_ms` covers the spot shadow update, including GPU culling. Surface shading and shadow sampling contribute to geometry time. `average.gpu_point_volume_ms` measures local light scattering including the half-resolution resolve when active. Set `NANE_HALF_RES_VOLUMES=0` before launch to compare full-resolution scattering. Projects overriding `point_volume.frag.spv` also need a compatible `point_volume_half.frag.spv` to use half resolution.

`PunctualLight::voxel_gi` and `RuntimePointLight::voxel_gi` select individual contributors to voxel indirect lighting. Direct light and shadow selection remain active independently. Scene and prefab files default to enabled if the field is absent. The global `LightingSettings::voxel_gi` gates the voxel pass. MCP node creation and updates accept `affect_gi` and `cast_shadows` for both types. Toggle `use_cone` on an existing light to switch distribution while preserving its UUID. Add `nane.emitter` to control area samples, extra volume and the project shader profile.

Point and spot lights expose **Scattering** in the inspector. Scene and prefab JSON, MCP node creation and updates, and `PunctualLight` accept `scattering_percent` as an integer from 0 to 100. The default of 100 preserves the existing weather volume. Zero suppresses the visible beam in the medium while retaining direct illumination, the optional bulb halo, individual snow particles and the light's GI setting. A runtime transform preserves this value.

For custom direct lighting, define `NANE_PROJECT_SPOT_PROFILE` when compiling project surface shaders and supply `project_spot_profile.glsl`. Implement `float projectSpotProfile(GpuPunctualLight light, vec3 fromLight, float distanceSquared, float angular)`. The ray points from the source to the receiver and has unit length. Return `angular` for ordinary spots. The returned weight is clamped to [0,1] inside the authored outer cone. The renderer still applies distance falloff, range, material response and shadow visibility. This hook does not change GI or volumetric scattering. Shaders built without the define retain the squared cone response.

## Project components

Register a component with an editor service named `nane.editor.component.<type>` and a [NaneEditorComponentV1](../src/nane_editor_panels.h) table. Use a unique, stable namespaced type such as `sample.interaction`. A V2 plugin can publish a table directly. A game module exports `nane_editor_service_v1` and can opt into loading for editing alone with `"editor_components": true` in the project manifest. Enumeration starts at zero and stops on the first null service. A module without a running game or lighting preview receives instance ID zero. Return the schema even in this case.

```cpp
static const NanePropertyV1 fields[]{
    {"enabled", "Enabled", NANE_PROPERTY_BOOL},
    {"distance", "Distance (m)", NANE_PROPERTY_FLOAT, 0, 100, .1f},
    {"target", "Target", NANE_PROPERTY_ENTITY},
    {}
};
static const NaneEditorComponentV1 interaction{
    "Interaction", fields, nullptr, nullptr,
    [](void*,uint32_t,uint32_t,const char*,uint32_t) {
        return R"({"enabled":true,"distance":3.0})";
    }
};
static const NaneService service{
    NANE_EDITOR_COMPONENT_PREFIX "sample.interaction", NANE_EDITOR_COMPONENT_VERSION,
    sizeof(interaction), &interaction
};
```

**Inspector → Object → Components** lists attached types. The optional `accepts` callback filters attachment when the property key is null and filters entity candidates for a reference key. The optional `values` callback supplies inherited values and read-only diagnostics for the selected node handle. Return a UTF-8 JSON object valid through the immediate read. Use the same defaults in gameplay. Stored properties take precedence, and Reset removes the corresponding override. Component data is independent of the provider's lifetime. Editor transactions participate in scene undo and redo.

- Property kinds support booleans, integers, floats, RGB colors, text, choices, entity references, computed values, sections and indexed groups. Terminate each field list with a null key and each choice list with a null string pointer.
- For an indexed group supply its count at the group key in the root values and a child field list in `fields`. The callback then receives the group key and a zero-based item index. Store only edited items under decimal index strings. A section starts a collapsible set of controls ending at the next section or indexed group.
- Read a component with `node.component("sample.interaction")`. An absent component returns null and an attached component without overrides returns an empty object. Use `scene.set_component(id,type,properties)` and `scene.remove_component(id,type)` to edit the document from C++. Each node can carry one instance per type. The module implements behavior and applies values to its own simulation and preview.
- Scene and prefab files store keyed property objects under `components.project`. A reference is encoded as `{"$entity":"<uuid>"}` with an empty string for None. Copies and prefab instances remap internal targets and retain external ones. Unknown components and properties survive saves when a provider is unavailable.

Per-object mesh fades changed the stride of `SceneModelInstance` in game and editor callbacks. See [Per-object mesh transitions](GEOMETRY_LOD.md#per-object-mesh-transitions). Rebuild older modules once against the matching SDK. Editing property values requires only a scene save.

## Editor panel contributions

Publish a version 1 service named `nane.editor.panel.<unique-id>` from a V2 plugin. Its [NaneEditorPanelV1](../src/nane_editor_panels.h) table names the destination window and, optionally, the nested tab such as `Inspector` and `Physics`. Several services may target the same panel. The editor invokes each provider only while that area is visible and scopes its widget IDs. Use `editor_panels::begin` and `editor_panels::begin_tab` for new native panels.

For a standalone dockable window, publish a version 1 `nane.editor.window.<unique-id>` service with a [NaneEditorWindowV1](../src/nane_editor_panels.h) table. The editor adds it to **Window** and remembers its visibility by service name. Keep this name stable when changing the display title. In the draw callback, `ui->option`, `ui->section` and `ui->tabs` return the current state. The editor saves these choices with the [project workspace](EDITOR.md#workspace) on scene save. Give each control a stable label or a stable `###id` suffix. Use `ui->widgets` for provider-owned values and actions.

For native tools, use the same `bool&` from `workspace_.panels("StableID", false)` for the menu item and `editor_panels::begin`. Use `workspace_.toggles` and `workspace_.choices` for menu preferences. The helpers `editor_panels::section`, `tree` and `begin_tab` persist state by scoped ImGui ID. These controls need no per-tool serializer changes.

The same service tables can be returned by an already loaded project module via the optional `nane_editor_service_v1` export. The instance ID identifies the gameplay or lighting preview instance, with zero if no such instance exists. Return null after the last table. The host borrows data only while drawing the current frame. Keep ranges, labels, application and persistence of authored values in the provider. Drag widgets return live changes and `committed()` reports deactivation after editing. A choice or toggle commits when it changes. No ImGui objects cross this API.

Projects opt into **Weather → Snow cover** with `"editor_snow_preview": true` and export `nane_get_snow_preview_v1`. The editor syncs visible model transforms on scene revisions and copies changed data and tile rows before the next call. It destroys the preview before loading gameplay. The [GameSnowPreview](../src/game_module_api.hpp) table can supply up to 16 additional named numeric controls. Use lowercase ASCII letters, digits and underscores in unique keys. The editor copies this schema so controls remain available while the preview module is unloaded. Read overrides with `settings.value(control)`. Scene files, undo and redo, `weather.get` and `weather.set` use the same flat `weather.snow_cover` keys. This preview interface was introduced in C++ module ABI 23.

With a surface family and no authored test bed, `ctx.set_snow_tile` supplies absolute heights, compaction and soil in a [SnowTile](../src/project_surface.hpp). The first update and any move or layout change require a full tile. The original uniform grid is 257 × 257 samples. The wide grid is 385 × 385 with `WideSnowGrid::offset` measured in multiples of the central spacing. X increases along a row and Z decreases between rows. Submit complete changed rows with the original layout, corner, spacing and `first_row`. The renderer rebuilds adjacent normals and uploads changed rows after the frame fence. Send an empty tile to remove it.

#### Project-controlled surface geometry

In Play use the gameplay context. For a snow preview in Edit, enable the scene snow cover and assign the same submission to the output tile in `GameSnowPreview::frame`. Leave the separate authored test field disabled. Keep the descriptor, rectangle or range list, and all referenced data alive through the synchronous call. Preview providers must store them in the preview instance until the next callback. A rejected update leaves the previous surface intact. An empty `SnowTile{}` clears the surface and both patch batches.

Direct `SurfaceGeometry` and `SurfaceMesh` submissions work with the built-in surface material. No custom shader family is required for these paths. An optional [project surface family](#project-surface-shaders) provides custom shading and enables the regular height fields and project compute packets described below. The explicit GPU test accepts `--stock` to exercise the built-in path.

##### Project-defined geometry and subdivision

Use [SurfaceGeometry](../src/project_surface.hpp) to implement a surface generator entirely in a game module. The project chooses partition boundaries, topology, density, update triggers and persistence. It can replace its algorithm without a renderer change. For example, the project can keep a coarse, world-anchored tile until it receives a deformation, replace that tile with an irregular triangulation, and restore the original when the deformation disappears. Match the edges of adjacent tiles in the generator. The renderer accepts all affected tiles in one transaction.

Each reservation defines maximum vertex and index counts and an optional world-space margin for shader displacement. A nonempty `layout` replaces the set of reservations, including any previous geometry. The first submission needs a layout. Later submissions address individual slots by their zero-based position. Reserve space once and omit the layout on ordinary updates. One renderer owns one set with up to `SurfaceGeometry::slot_limit` slots. The sums of their capacities must fit `SurfaceMesh::vertex_limit` and `SurfaceMesh::index_limit`.

```cpp
// In the module's first frame, reserve independent blocks in the shared buffers.
const nane::SurfaceReservation layout[] = {
    {a.max_vertices, a.max_indices}, {b.max_vertices, b.max_indices}
};
const nane::SurfaceChange initial[] = {
    {0, {a.vertices, a.indices}}, {1, {b.vertices, b.indices}}
};
if (!ctx.set_surface_geometry({layout, initial})) return false;

// Later, replace the second block, including its topology.
const nane::SurfaceChange edit{1, {replacement.vertices, replacement.indices}};
return ctx.set_surface_geometry({.changes = {&edit, 1}});
```

Use world-space `SurfaceVertex` positions and two signed 16-bit attributes passed to the vertex shader as SNORM. Indices are local to each slot. Use 32-bit triangle strips with `UINT32_MAX` separators, including strips of three indices for isolated triangles. When the vertex count changes, send new indices too. To change only connectivity, supply just `mesh.indices`. For a deformation, supply only `mesh.updates` with slot-local vertex ranges. A slot with an empty mesh is removed and can be reused. Omitted slots keep their previous contents. A repeated slot, invalid range or capacity overflow rejects the entire update.

In Edit, return `geometry.submission()` as the preview tile. Both paths use the same renderer. GPU frames catch up independently, uploading the changed slots for each vertex or index stream. The renderer culls occupied slots separately for the view and each directional shadow cascade. The project owns surface queries and may supply independent `SnowWork` batches through `work`, `update_fixed` and `update_moving`. The optional `corner` and `spacing` are inputs to those compute stages only. Use the project surface shader family for appearance and `SurfaceData` for extra project data.

##### Regular height fields

For a square height field, the project chooses the window, pitch, resolution, deformation and history. Pass a single full rectangle on entry or after changing any layout field. Subsequent rectangles use vertex coordinates, tightly packed rows in +X, and successive rows toward −Z. Later rectangles win where they overlap. The supported width is 2 through `UniformSnowGrid::max_width` vertices and pitch is 0.02 through 0.50 metres. The physical side length is `(width - 1) * spacing`.

```cpp
nane::SnowRect all{0, 0, side, side, samples};
nane::UniformSnowGrid grid{corner, spacing, side, {&all, 1}};
if (!ctx.set_snow_tile(grid.submission())) return false;

// Later, with the same layout and a tightly packed slice of SnowPrint records.
nane::SnowRect edit{x, z, columns, rows, changed};
grid.rects = {&edit, 1};
return ctx.set_snow_tile(grid.submission());
```

CPU height queries see edits immediately. Each graphics frame consumes outstanding changes after its fence. The renderer includes a one-vertex border for normals, merges touching regions and reuses strip indices across window moves. A frame more than 256 edits behind can refresh from the mirror. Camera and shadow frustums select sections independently. Triangle statistics count the entire bed before visibility tests. This path runs on the graphics queue even when background adaptive meshing is requested.

Optionally set `grid.work` to a `SnowWork` and toggle `update_fixed` or `update_moving` independently. An empty rectangle list updates only packets. A flagged zero count clears that batch. Moving the window retains both batches until explicitly changed. Only stages 4 and 5 run, with their existing packet bindings and vertex addresses. These stages must rely on their packets and push constants for input. The uniform grid does not populate the adaptive field or contact packet. A grid without packet updates works without a project compute shader.

##### Stable clusters and local subdivision

Use `grid.clustered_submission(stride, capacity, subdivisions)` to decouple the render mesh from the full input resolution. This works in Edit and Play with the same rectangles, CPU samples and independent fixed and moving work packets. It returns a `SnowTile::cluster_update` with the descriptor in `tile.clusters.grid`. Supply one complete rectangle when entering this mode or changing any of the three arguments. The regular `grid.submission()` still renders every input cell.

Choose a positive integer stride that divides both `width - 1` and `SnowGridClusters::block`. The positive integer subdivision factor defaults to 3. Their product must be between 2 and `SnowGridClusters::max_segments` inclusive. An unmarked cell covers `stride` input intervals along each axis. A nonzero `SnowPrint::detail` requests local subdivision. The affected cells use a spacing of `grid.spacing / subdivisions` with the same monotone height interpolation as the adaptive bed. The outer edge of a patch joins the adjacent base cell directly. The influence area includes one input sample beyond the cell to account for the interpolation stencil. Clear the mark in the replacement samples when the extra detail is no longer needed. Height queries keep their source-grid resolution throughout.

The project chooses where to request detail and how long to retain it. Keep the lattice anchored in world space. Shift the window by whole multiples of `stride * spacing` on each axis and submit the marks again with the same terrain samples when a region returns. The camera and each shadow cascade cull clusters independently. No camera distance participates in the subdivision decision. Near the outside boundary the interpolation stencil clamps to the available samples.

The project reserves a maximum number of simultaneously refined cells. Use 1 through `SnowGridClusters::capacity_limit(stride, subdivisions)`. Each slot requires `(subdivisions * stride + 1)²` extra 16-byte vertices per frame in flight. Overlapping marks share slots. If the new set would exceed capacity the entire submission fails without evicting previous marks. The caller can reduce the marked area or resubmit the full window with a different budget. The engine counts the actual bed triangles before culling, including transitions.

```cpp
const auto tile = grid.clustered_submission(stride, capacity, subdivisions);
if (!ctx.set_snow_tile(tile)) return false;
```

Use **Renderer → Snow mesh distance** for coverage. Projects can compute spacing from `ctx.snow_mesh_distance_m() / (width - 1)` or the preview frame equivalent. Changing the coverage, input sampling and contact policy requires no renderer rebuild.

The optional Windows target `nane_surface_gpu_tests` checks partial edits, cluster seams, window shifts and removal. Run it with `--compare` from an empty temporary directory for a synthetic comparison with the original adaptive renderer and the full regular grid. It saves color and wireframe captures and reports three rounds of timings. The moving camera uses a stationary field to isolate rendering cost.

##### Project compute topology

For variable GPU-generated geometry, place an optional `surface_topology.comp.spv` in the project's `assets/shaders/<surface_shader>/` directory. Ship includes this file when present. Reopen the host after replacing a shader. The project chooses its workgroup size, sampling pattern, subdivision, edge stitching, overflow strategy and output budget. The same descriptor works through `ctx.set_snow_tile` in Play and `GameSnowPreview::frame` in Edit. A missing generator or unsupported storage limits reject the submission so the project can fall back to another representation.

```cpp
nane::SurfaceCompute surface{
    .grid = grid,                       // UniformSnowGrid, including optional work packets
    .block = cells_per_side,
    .halo = stencil_radius,
    .vertices = total_vertex_capacity,
    .indices = total_index_capacity,
    .bounds_margin = maximum_extra_displacement,
    .parameters = project_words
};
if (!ctx.set_snow_tile(surface.submission())) return false;
```

Use a full field on entry, rebase, grid resize, block size change or pool size change. For subsequent calls keep the descriptor and replace `surface.grid.rects` with just the edited source rectangles. Each set of updates is copied synchronously. An empty rectangle span can change packets, parameters or allocations. Source height queries remain available independently of GPU completion.

Blocks cover `block` input intervals along each axis. The number per row is `across = ceil((width - 1) / block)`. For row-major block `id`, the first vertex is `(id % across, id / across) * block` and the inclusive opposite corner is clamped to `width - 1`. Both blocks sharing a boundary are dirty when a boundary vertex changes. `halo` extends the affected region in input samples. Include any neighbour dependencies of your edge stitching algorithm. Changes to `parameters`, `halo` or `bounds_margin` regenerate all blocks. Bounds use the source height range of the block and the additional world-space margin on every axis.

The two capacities describe one shared device-local output pool. Each vertex takes 16 bytes, each index 4 bytes. The pool grows to the requested capacity and reuses the high-water allocation. The renderer keeps per-frame input, descriptors, indirect lists and statistics. Earlier vertex and index reads on the graphics queue finish before the next dispatch can overwrite the same geometry. No project workgroup runs for an unchanged block. The limits are `SurfaceCompute::vertex_limit`, `index_limit` and `block_limit`. This path requires eight storage bindings and at least 128 MiB per storage buffer range.

On entry, omit `allocations` to divide both capacities evenly among all blocks. For a sparse budget, submit one `SurfaceAllocation{first_vertex, first_index, vertices, indices}` per block in row-major order. Values are element offsets and capacities. Every range must fit three or more elements and stay disjoint from other blocks in the same pool. Later submissions can omit the table to keep the previous ranges, or supply a new complete table. Only blocks whose ranges changed need regeneration in addition to the dirty input regions. An invalid table rejects the whole transaction.

The generator runs one workgroup per dirty block, with `id = dirty[gl_WorkGroupID.x]`. Use these set 0 storage buffers and push constants.

```glsl
layout(push_constant) uniform Config {
    vec2 corner; float spacing; uint width;
    uint block; uint across; uint vertices; uint indices;
    uvec4 parameters[4];
} pc;
layout(std430,binding=0) readonly buffer Field   { uvec2 samples[];  };
layout(std430,binding=1) writeonly buffer Points { uvec4 vertices[]; };
layout(std430,binding=2) writeonly buffer Order  { uint  indices[];  };
layout(std430,binding=3) writeonly buffer Sizes  { uvec2 counts[];   };
layout(std430,binding=4) readonly buffer Slots   { uvec4 ranges[];   };
layout(std430,binding=5) readonly buffer Jobs    { uint  dirty[];    };
```

Read `samples[z * pc.width + x]` as the two words of a `SnowPrint`. Write the world position bits in the first three vertex words and the packed SNORM attributes in the fourth. See [surface_grid.comp](../shaders/surface_grid.comp) for packing. Write vertices starting at `ranges[id].x` and indices starting at `ranges[id].y`. The local strip indices start at zero within each block. Use `0xffffffffu` for restart. The renderer adds the base vertex. Stay within `ranges[id].zw`, reference only initialized vertices, and write `counts[id] = uvec2(indexCount, triangleCount)` every time, including zero for an empty block. Count restart words in the index count only. The renderer discards invalid counts, but it cannot protect against out-of-range stores in a project shader. Use a coarser local fallback before exceeding capacity.

Bindings 6 through 8 are reserved for the renderer. It builds indexed indirect commands on the GPU. Devices without indirect-count support use zero-length commands for rejected blocks. `SnowWork` stages 4 and 5 retain their own bindings and offsets.

##### Camera visibility for streamed surfaces

`SurfaceCompute`, regular and clustered grids, `SurfaceGeometry` slots and individual `SurfaceMesh` strips share the scene's Hi-Z depth pyramid when GPU scene visibility and occlusion are active and compatible depth is available. No project shader changes are required. Each block, section, slot or whole mesh must fit its declared bounds, including shader displacement. The view list is reused for camera passes. Each shadow cascade has an independent frustum and never uses the camera depth test.

The renderer keeps geometry when a bound crosses the near plane or leaves the previous image. A camera cut, a replaced layout, a complete rebuild or unavailable history falls back to ordinary visibility. During partial compute updates a conservative bitmap excludes the previous footprint of each dirty block and changed auxiliary patch from occlusion. Other blocks can still use depth. Edits to CPU strip geometry invalidate the camera test until fresh depth is available. The legacy adaptive bed and separate patch draws have their own paths.

`Renderer::surface_visibility()` returns a single completed camera list. The GPU path copies three 32-bit counters and reads them only after the existing frame fence. Visibility and allocation decisions stay on the GPU. The editor displays the submitted and generated counts and both rejection counts. In `editor.get_state` or the `render` object of `debug.get_state`, check `snow_grid_visibility_valid` and `snow_grid_hiz_active`. The following counts exclude auxiliary patches and shadow passes. The original `snow_grid_triangles` still reports the grid total before culling.

```text
snow_grid_generated_triangles = snow_grid_frustum_rejected_triangles
                              + snow_grid_occlusion_rejected_triangles
                              + snow_grid_submitted_triangles
```

On an unchanged view the renderer reuses a frame slot's indirect list when its surface, visibility mode and depth generation still match. Moving the camera refreshes camera visibility without regenerating geometry. Only directional cascades scheduled for an update need fresh shadow lists.

Build `nane_surface_gpu_tests` and run `python -B tests/surface_gpu_smoke.py build/windows-debug/bin/nane_surface_gpu_tests.exe` with the Vulkan SDK tools on PATH. The fixture compiles an independent project generator and patch program in a temporary directory. Use the Release executable with `--profile-topology` to compare full and one-block updates on identical geometry. Use `--profile-hiz` for three rounds at 1280 × 720 on an open plane and behind an opaque wall, stationary and moving. Mode 0 disables scene Hi-Z, mode 1 shares the scene pyramid with surfaces, and control mode 2 substitutes the frustum-only surface shader while retaining scene Hi-Z. Compare 1 with 2 to isolate the cost of surface occlusion. The test also compares pixels across camera motion, geometry changes and patch removal.

##### Project vertex generation

To change the vertex calculation in the project, override [surface_grid.comp.spv](../shaders/surface_grid.comp) in `assets/shaders/stages.nane`. Use 8 × 8 groups, storage binding 0 for row-major `SnowPrint` input and binding 1 for 16-byte output vertices. The 32-byte push block holds `vec2 corner, float spacing, int width, ivec2 first, ivec2 end`. The upper bound is exclusive. For clustered mode also implement the `first.x == -1` branch. The stride is in `first.y` and the subdivision factor is in `end.x`. Binding 0 has a trailing list of `uvec2(sourceIndex, destinationIndex)` jobs after the square field. Workgroup X identifies the job and workgroup Y/Z tiles its refined vertices. Keep positions consistent with CPU heights and bounds. Include extra affected samples in project updates if a filter needs a wider border.

For arbitrary geometry, use a named `SurfaceMesh` descriptor. The project supplies world-space `SurfaceVertex` positions and two signed 16-bit attributes for its vertex shader. Use 32-bit triangle-strip indices and `UINT32_MAX` for restart. On subsequent frames supply only `updates`, a list of `SurfaceVertexRange{first, vertices}`. Send a new full mesh to replace topology. Limits are `SurfaceMesh::vertex_limit` and `index_limit`. Gameplay owns contact queries for this representation, which has no unique height at an XZ coordinate.

```cpp
nane::SurfaceMesh mesh{vertices, indices};
if (!ctx.set_snow_tile(mesh.submission())) return false;
nane::SurfaceVertexRange range{first, replacement};
nane::SurfaceMesh next{.updates = {&range, 1}};
return ctx.set_snow_tile(next.submission());
```

#### Layered and adaptive tiles

To draw several levels at the same XZ, keep a [SnowLayers](../src/project_surface.hpp) descriptor alive through submission and pass `layers.submission()` to the same callback. Set `update_bed`, `update_fixed` and `update_moving` independently. An empty updated batch clears just that batch. A plain empty tile clears all three. Submit up to 2048 fixed and 256 moving patches of 7 × 7 vertices in world space. Supply the XZ components of the unit normal and mark downward-facing vertices with `downward`. The project vertex hook decodes X from signed bits 6–15 and Z from signed bits 5–15. For patches, X bit 0 is clear and bit 1 indicates negative Y. Patches share the material, depth and directional shadow passes and leave ground height queries unchanged. The editor preview borrows the descriptor and both spans until it copies the result before the next callback.

For adaptive tessellation of a wide bed, set `SnowLayers::topology` and `update_bed` together. Supply a complete triangle strip index stream on each adaptive bed update. Use `UINT32_MAX` for primitive restart. Indices address the original grid in row order followed by `SnowTopology::extra` in world space. Keep the descriptor and its spans alive through the same submission window as the patches. Limits are 48,000 additional vertices and 1,048,576 indices including restarts. Color, depth and directional shadows share this geometry. A bed update without a topology restores the regular grid. Patch-only updates retain the last bed.

For renderer-generated adaptive geometry, submit a `ContactSnowGrid` bed through `SnowLayers::computed_submission()` with no custom topology. Set `SnowPrint::detail` to a nonzero value at contacts that need finer geometry. Start with a full tile, including when switching modes. Subsequent updates can replace complete rows. Height queries use the CPU samples immediately. Vulkan builds normals, classifies blocks, emits indirect triangle strips and refines marked blocks around the camera. Depth, shadows and color reuse the result. `debug.get_state` exposes the latest completed triangle count in `render.snow_grid_triangles` after the frame fence. A rejected submission can be retried with a full CPU tile and optional custom topology.

The total width of the recalculated detailed snow geometry mesh is controlled through **Renderer → Snow mesh distance**, scene JSON `snow_mesh_distance_m` (default `72`, range `36..600` m), CLI flag `--snow-mesh-distance`, and MCP tool `render.set_snow_mesh` (`distance_m`). Projects receive this value in `SnowPreviewFrame::mesh_distance_m` (Edit) and `GameplayUpdateContext::snow_mesh_distance_m()` (Play). `SnowTile::valid()` accepts spacings up to `0.50` m.

Projects can supply `snow_work.comp.spv` alongside their surface shaders. Submit `SnowLayers::work_submission()` with a borrowed `SnowWork`, a full contact grid and all three update flags when entering this mode. Later bed updates also require the complete grid. Use `SnowWork::update_contacts` for contact-only changes. Fixed and moving packets follow their respective layer flags. Each packet is a multiple of 16 bytes, bounded by `SnowWork::capacity`. CPU queries see the submitted base heights. Projects that require immediate deformed heights for gameplay must evaluate their own local contacts.

The Vulkan contract uses set 0 storage buffers. Binding 0 receives the final grid of packed `SnowPrint` records, binding 1 receives the vertex stream and binding 2 is reserved. Bindings 3, 4 and 5 supply the contact, fixed and moving packets. Binding 6 holds the undisturbed grid. Push constants are the XZ corner (vec2), spacing (float) and stage (uint). Stage 3 dispatches 49 × 49 groups for a 385 × 385 grid, using 8 × 8 local invocations. Guard excess lanes. Stages 4 and 5 dispatch one group per fixed and moving patch respectively. A patch contains 49 vertices of three float coordinates and a packed pair of signed 16-bit normal components. The fixed vertex offset is 385 × 385 + 64 × 64 × 49 and the moving offset adds 2048 × 49. These stages write disjoint regions and must be independent. Shadow and scene passes consume the same result. A missing shader rejects work submissions and permits fallback to `computed_submission()`.

A project surface family may also supply three repeatable snow textures beside the shaders in `assets/shaders/<family>/`. The fragment stage can read `layout(set=LIGHTING_SET,binding=21) uniform sampler2D snowMaps[3]`. In order, supply `snow_base_color.nanetexture.json` (base_color, sRGB), `snow_normal.nanetexture.json` (normal, linear) and `snow_surface.nanetexture.json` (data, linear). The project defines the data channels. Use cooked BC7 with a complete mip chain, up to 4096 per side. The normal content packer includes these textures. If all three are absent the slots reference a single 1 × 1 white texture. Check `textureSize(snowMaps[0], 0)` to select procedural shading. The renderer rejects partial sets.

### Snow contact

Enable **Separate snow test field → Enable test field** in the Weather panel to author a horizontal snow bed. The scene stores its world-space center, XZ size in metres and powder depth in `snow_surface`. For a walking character, place the bed at the height of the supporting collider. The field holds 513 × 385 height samples. Camera depth and directional shadows use the displaced mesh.

Game modules receive two callbacks through `GameplayUpdateContext::renderer_bridge`. On a planted foot, query `snow_height(context, world_xz)`, then pass the sole center, its forward direction in world XZ and pressure in (0, 1] to `press_snow`. A second height query gives the compressed surface for foot placement. Outside the field the height query returns an empty optional. A new Play session starts with fresh powder.

`weather.set` accepts `{"snow":{"enabled":true,"intensity":1,"blizzard":1}}`. Intensity controls flake density and refill rate. Blizzard strength adds crosswind and reduces visibility. Wind bearing follows the weather heading, including with the cloud layer disabled. Edit preview can freeze the flakes in place.

**Weather → Snow** exposes four integer percentages in `weather.snow`. The scene loader and `weather.set` accept `flake_size_percent` (25–250), `size_spread_percent` (0–200), `fall_speed_percent` (0–250) and `turbulence_percent` (0–250). Each defaults to 100. A spread of zero makes all physical diameters equal. Turbulence at zero leaves gravity and prevailing wind. Fall speed scales vertical descent. At zero, wind and eddies still move flakes. **Reset flakes** restores all four defaults.

## 5. Physics & Action Input Contexts

Headers: [`src/physics_world.hpp`](../src/physics_world.hpp), [`src/input_actions.hpp`](../src/input_actions.hpp)

- **PhysicsWorld**: rigid-body dynamics and raycasts (`apply_central_force`, `apply_force_at_point`, `apply_torque`, `apply_impulse_at_point`, `point_velocity`, `set_body_enabled`, adaptive CFL substeps, and `ignored_node` raycasts) reusable by arbitrary custom game controllers inside game modules.
- Construct `nane::PhysicsSimulation world(host.services)` with [physics_simulation.hpp](../src/physics_simulation.hpp). Check `if (!world)` before using it. Use `NaneVector3` for positions. The [Jolt DLL](../plugins/jolt) supplies boxes, spheres and pinned cloth at 120 Hz. Each world is independent of the session's `PhysicsWorld`. Register body nodes with the transform registry and submit cloth positions through the mesh skinning palette.
- For externally controlled dynamic boxes, use [`nane::RigidBodyWorld`](PROJECT_PLUGINS.md#externally-stepped-rigid-bodies). The caller supplies the exact step duration, body state, mass, material, allowed axes, optional local inertia and continuous collision detection. Each instance owns a separate Jolt world.
- Construct `nane::CardHair` with `host.services` and three `NaneGuide` values in head space. Check availability, then pass the world head pose to `update`. Apply its local offsets after skeletal animation. Call `reset` when reusing the groom. Destroy worlds and grooms before game unload. See [replacing physics](PROJECT_PLUGINS.md#replace-physics).
- Use `--project PATH --benchmark-gameplay --warmup 3 --duration 7` to include game callbacks, animation, physics and rendering in the same benchmark. The final log includes the module's debug state.
- **InputActionSystem**: context-isolated action/axis mapping (`InputContext::gameplay`, `InputContext::ui`, `InputContext::cutscene`, `InputContext::secondary`) with analog trigger/button values (`action_value(InputAction)`), normalized `move_axis()`, secondary-context 2D `secondary_axis()`, `look_delta()`, rumble motors, conflict detection, and JSON persistence.

---

## 6. Materials & 2D/Projected UI Overlay

- **Glass Materials** ([`src/cooked_model_asset.hpp`](../src/cooked_model_asset.hpp)):
  - `material_coverage_glass_bit` marks architectural/prop dielectric glass for physical specular reflection/transmission rendering.
- **UI Overlay Canvas** ([`src/game_overlay.hpp`](../src/game_overlay.hpp)):
  - `GameOverlayCanvas`: zero steady-state allocation 2D HUD renderer with `512x512` R8 SDF font atlas (`GameUiFontAtlas`, ASCII + Cyrillic + UI glyphs, `.nanefont.json` + PNG I/O), `draw_rect`, `draw_rect_outline`, `draw_rounded_panel`, `draw_line`, `draw_progress_bar`, `draw_arc`, `draw_crosshair`, `draw_text_px`, `draw_text_shadowed`, `draw_text_wrapped`, `measure_text_px`, `measure_text_wrapped`, and `project_world_indicator`.
  - Submitted automatically at the end of Stage 5 via `Renderer::set_game_overlay_vertices` with `VK_FILTER_LINEAR` and `GameUiPushConstants` SDF antialiasing (`shaders/game_ui.vert`, `shaders/game_ui.frag`).

### Full-colour overlay images

List project-relative texture paths in the optional `assets/config/overlay_images.json`.

```json
{"images":["ui/example.nanetexture.json"]}
```

Import an ordinary **Base color** texture or place an RGBA PNG beside `assets/ui/example.nanetexture.json` with this metadata.

```json
{
  "schema":"nane.asset", "version":1, "kind":"texture", "name":"example",
  "source":"example.png", "decode":"deferred", "usage":"base_color",
  "color_space":"srgb", "clamp_to_edge":true
}
```

Use the same UTF-8 path, including case and forward slashes, when drawing in `on_camera_audio_overlay`.

```cpp
auto& canvas = session.overlay_canvas();
using V = nane::GameUiVertex;
const std::array vertices{
    V{{20, 16}, {0, 0}}, V{{84, 16}, {1, 0}}, V{{84, 80}, {1, 1}},
    V{{20, 16}, {0, 0}}, V{{84, 80}, {1, 1}}, V{{20, 80}, {0, 1}}
};
if (!canvas.draw_image_triangles("ui/example.nanetexture.json", vertices))
    canvas.draw_rect({20, 16}, {84, 80}, nane::pack_rgba8(128, 128, 128));
```

Each triangle uses three vertices. Positions are in output pixels with the origin at the top left. Normalized UVs run from the top left to the bottom right with linear filtering and edge clamping. Rotate positions around any pivot. To crop, supply the visible triangles and interpolate UVs and tint at the cut edges. The optional third vertex field is a packed sRGB tint with straight alpha, defaulting to opaque white. The fragment colour is the product of the sampled colour and tint in linear space.

The canvas copies the span during the call and preserves draw order with text and shapes. Only adjacent draws using the same texture merge. An unavailable path, an empty or incomplete triangle list, non-finite coordinates or insufficient vertex capacity returns `false` without submitting any part of the image. Capacity failures also set `truncated()`. All overlay draws share `game_ui_max_vertices` per frame.

The renderer loads each distinct path once at startup through the same texture loader in Dev and Ship. Missing or incompatible textures produce a startup diagnostic. No manifest is needed for text and shapes alone. After changing the list or its textures, restart the host and rebuild any Ship package. Rebuild C++ game modules against the matching SDK.

---

## 7. Content Manifests & Cooker CLI

Headers/Tools: [`src/content_manifest.hpp`](../src/content_manifest.hpp), [`tools/nane_content_cooker.cpp`](../tools/nane_content_cooker.cpp)

```powershell
build/windows-release/bin/nane_content_cooker.exe `
  --export-dir <project>/assets/<pack>/export `
  --cooked-dir <project>/assets/<pack>/cooked `
  [--dry-run]
```

Validates `version == 1` schemas (`asset_manifest.json`, `scene_layout.json`, `animation_manifest.json`), imports deduplicated `.glb`/`.gltf` assets into `--cooked-dir`, and writes `cooked_catalog.json` atomically without mutating `--export-dir`.

---

## 8. C++ Game Module ABI v2 & SDK

Headers/CMake: [`src/game_module_api.hpp`](../src/game_module_api.hpp), [`src/game_module_loader.hpp`](../src/game_module_loader.hpp), [`cmake/NaneEngineSdk.cmake`](../cmake/NaneEngineSdk.cmake)

- Game DLLs export `nane_get_game_module_api` via `NANE_DEFINE_GAME_MODULE`. The API version remains 2. The C++ ABI stamp revision is **34** for menu input, menu items and scene saturation in the embedded canvas and renderer bridge. Rebuild game DLLs and native runtime component providers with the matching headers, engine library and CRT configuration, even if they use the built-in menus. The host checks `nane_current_module_abi_stamp()` before invoking game code.
- **Cross-DLL Error Reporting**: `configure_session(id, host, error_buf, error_buf_size)` writes UTF-8 diagnostics into caller-owned storage instead of returning heap-allocated `std::string` across CRT heaps.
- **Configuration-Matched SDK Linking**: `nane_engine` uses `DEBUG_POSTFIX "d"` (`nane_engined.dll` / `nane_engined.lib` in Debug, `nane_engine.dll` / `nane_engine.lib` in Release/ASan), and `NaneEngineSdk.cmake` selects the configuration-matched binaries strictly while setting `DEBUG_POSTFIX ""` on game module targets.
- **Shadow-Copy Hardening**: `LoadedGameModule::load` rejects non-regular files and symlinks on both the source DLL and temporary shadow-copy directories, and binds `bound_session_` cleanup to unload/failure paths before `FreeLibrary`.

On Windows, direct loads of a game DLL with a Dev catalog mounted retry sharing and lock violations (Win32 32 and 33) for up to one second. This includes scene reloads that overlap a build. The loader checks the path again on each attempt. Other errors, including missing dependencies and incompatible ABIs, stop the load immediately. If the DLL stays locked, the session fails with the module path and the last Win32 error. Ship and editor shadow copies retain their single attempt.

---

## 9. Runtime Game UI, Localization & World Markers

Place a project font at `assets/ui/game.nanefont.json` with its referenced atlas PNG. The standalone host and editor Play mode use its metrics for layout and its texture for rendering. Projects without this asset use the built-in atlas.

Standalone games that implement their own pause, save and display controls can set `"project_keyboard_shortcuts": true` in `project.naneproject.json`. While that game module is active, the player delivers the mapped keys to the input action system and skips its global benchmark, fullscreen, Escape and quicksave handlers. Window close remains available. A custom menu can call `game_ui().request_quit()` or `request_restart()`.

For a project-owned save slot, `GameplaySession::load_checked_game_state` accepts a validator for the project JSON. It reads the file once and validates the same snapshot that it restores. Returning false preserves live state, skips the restore callback and returns the validator's error. Pass the current renderer's transform sink when restoring a rendered session.

Headers: [`src/game_overlay.hpp`](../src/game_overlay.hpp), [`src/localization.hpp`](../src/localization.hpp), [`src/game_ui_runtime.hpp`](../src/game_ui_runtime.hpp), [`src/scene_components.hpp`](../src/scene_components.hpp)

- **Resolution Scaling & Anchors (`UiScaler`, `UiAnchorPreset`, `UiScaleMode`)**: Scales UI elements from a `1920x1080` reference across `720p–4K` and ultrawide viewports using `fit`, `match_height`, `match_width`, or `pixel_constant` modes with configurable `safe_area_fraction` and 10 anchor presets (`top_left`..`stretch_fill`).
- **SDF Font Atlases (`.nanefont.json` + PNG)**: `GameUiFontAtlas::build_default_sdf()` generates a `512x512` signed-distance atlas with ASCII, Cyrillic (`U+0400..U+045F`), and UI glyphs. `save_game_ui_font_atlas_file` / `load_game_ui_font_atlas_file` serialize metrics and companion `.png` textures; `Renderer::set_game_ui_font_atlas` uploads custom atlases.
- **Localization (`LocalizationSystem`, `.naneloc.json`)**: Provides built-in English UI strings and project-defined locale tables, sorted binary-searched zero-allocation runtime lookups (`get`, `try_get`, `resolve`, `format_into` with `{arg}` placeholders), fallback locale chain, and directory loading from `assets/localization/*.naneloc.json`.
- **Runtime Menus, HUD & Dialogues (`GameUiRuntime`, `.nanedlg.json`)**: Dear ImGui-free in-game UI integrated into `GameplaySession`, standalone `Application`, and `nane_editor` Play mode:
  - Screens: `in_game` (HUD, crosshair, interaction prompt, toasts, subtitles, world markers), `main_menu`, `pause_menu`, `settings` (`graphics`, `audio`, `controls` with live keyboard & gamepad rebinding, `interface_loc`), and multi-choice `dialogue` graphs (`*.nanedlg.json`) that can set `GameplayWorld` variables.
  - CLI options: `--main-menu` starts the session on the main menu; `--locale <code>` selects the initial UI locale.
  - Custom game module compatibility: when a module attaches `on_input_ai` or `on_camera_audio_overlay` without calling `GameplaySession::configure_game_ui`, default auto-pause and built-in HUD drawing stay disabled so custom HUD/pause logic keeps control.
- **3D World Markers & Editor / MCP Integration**:
  - `UiMarkerComponent` (`objective`, `waypoint`, `interact`, `speaker`, `hazard`, `info`) projects 3D entity positions via `project_world_indicator` with off-screen edge clamping, distance fading, optional health bars, subtitles, and `dialogue_id` triggers (`"dialogue"` default gameplay behavior).
  - Editor tools: `Inspector -> UI Marker` section with undo support, docked `UI & Localization` panel, Play viewport hover/click cursor tracking, shipping validation (`ship_project` for `.naneloc.json`, `.nanedlg.json`, `.nanefont.json` + `.png`), and MCP tools `editor_set_ui_marker`, `editor_remove_ui_marker`, and `editor_configure_ui`.

### Project menu input and actions

Register any combination of input, item lists and presentation with one call to `session.game_ui().set_menu_callbacks`. The following example keeps the built-in layout and settings. A project that draws a nested page can keep its state in the module and use the same registration for layout and drawing.

```cpp
using namespace nane;
using Action = GameUiMenuAction;
static constexpr GameUiMenuItem pause[]{
    {"ui.pause.resume", Action::resume},
    {"project.help", Action::custom},
    {"ui.pause.settings", Action::settings},
    {"ui.pause.main_menu", Action::main_menu},
};
session.game_ui().set_menu_callbacks({
    .user_data = this,
    .input = [](void* data, GameUiRuntime& ui, const GameUiUpdateInput& in) noexcept {
        return static_cast<MyGame*>(data)->handle_ui_input(ui, in);
    },
    .pause_items = pause,
    .activate = [](void* data, GameUiRuntime& ui, std::string_view id) noexcept {
        static_cast<MyGame*>(data)->activate_item(ui, id);
    },
});
```

- The synchronous `input` hook runs once before built-in input handling on every screen, including `in_game`, frozen menus and rebinding. Return `false` for normal navigation and settings. Return `true` to consume the update, including the gameplay tick, while still drawing the resulting screen. Use `ui.open_screen(GameUiScreen::pause_menu)` to freeze simulation. Keep that screen open for a nested page and consume its input, including the frame that closes the page. The next Escape can then resume normally.
- Read `in.mouse_pos_px` in output pixels, `mouse_left_pressed`, `mouse_left_down`, `mouse_wheel` and the optional `in.input_actions`. Use `key_pressed` / `key_down` for raw keys and mouse buttons, `action_pressed(InputAction::pause)` during gameplay and `action_pressed(InputAction::ui_cancel)` in menus. Project actions follow their input context. Registering `input` routes Escape to the UI even with automatic pause disabled. A closing click or confirm is consumed through release. Set `project_keyboard_shortcuts` for ownership of the player's other in-game shortcuts.
- Nonempty `main_items` and `pause_items` replace the corresponding list. The module owns the arrays and ID strings through replacement or unload. Each ID doubles as a localization key or literal label. The runtime uses the same rows for drawing, hover, paging and activation. Empty spans select the original lists, including the conditional Continue item. Settings retain their own rows.
- Confirm or a click on `custom` calls `activate` with the item ID. A missing handler leaves the screen unchanged. Other actions are `resume`, `new_game`, `restart`, `settings`, `main_menu` and `quit`. A handler can also call `ui.perform_menu_action(action, id = {})` to use the same dispatch, including the host's new-game and restart callbacks.
- The standalone player suspends relative mouse input while `wants_mouse_cursor()` is true. Returning to `in_game` restores a previous capture or the initial capture deferred by the startup menu. New Game and Restart wait for the replacement session. Losing window focus cancels the pending capture. A left click in gameplay can capture again. MCP, offscreen and benchmark runs skip automatic capture.
- In `draw` or a gameplay overlay callback, call `canvas.set_scene_saturation(value)`. Zero gives grayscale, one preserves the scene, and `clear()` resets it to one each frame. Saturation affects the display-linear world before UI blending. It leaves temporal history and UI colors intact. Custom renderer bridges pass the fourth `float scene_saturation` parameter of `submit_overlay_vertices` through to `Renderer::set_game_overlay_vertices`, even for an empty canvas.
- Deploy the matching host and SPIR-V together. For projects with a tone mapper library, rebuild its display stages with `python scripts/compile_project_shaders.py <project> --tone-mappers`. Custom replacements for final display stages need the same float at push constant offset 64 and the final scene saturation operation.

### Project-drawn system menus

A C++ module can supply the entire presentation of `main_menu`, `pause_menu` and `settings`. The session still handles pause, audio, the mouse cursor, input contexts, keyboard and gamepad navigation, settings actions, sliders, Back, paging and rebinding. These screens run before gameplay and `on_camera_audio_overlay`. The HUD and dialogue path is unchanged.

Register during `configure_module` using static functions or non-capturing lambdas. For example, a module with `layout_menu` and `draw_menu` instance methods can register them this way.

```cpp
auto& session = *host.session;
session.game_ui().set_menu_callbacks({
    .user_data = this,
    .layout = [](void* data, const nane::GameUiMenuView& view,
                 nane::GameUiMenuLayout& out) noexcept {
        return static_cast<MyGame*>(data)->layout_menu(view, out);
    },
    .draw = [](void* data, const nane::GameUiMenuView& view,
               const nane::GameUiMenuLayout& layout, nane::GameOverlayCanvas& canvas) noexcept {
        static_cast<MyGame*>(data)->draw_menu(view, layout, canvas);
    },
});
```

- Return `true` from `layout_menu` for a custom screen. Returning `false` or omitting either presentation callback selects the built-in layout and drawing. The input hook and item lists work independently. Calling `set_menu_callbacks({})` restores all built-in behavior. Registration leaves host callbacks and project UI configuration intact.
- Layout starts empty and can run multiple times per frame for pointer input and drawing. Make it deterministic for the supplied view. Keep animation updates, actions and changes to UI state out of layout. The draw callback receives the final view after input, including any screen or page change. It owns all menu drawing, including the background. Use the project font and [overlay images](#full-colour-overlay-images) on the supplied canvas.
- Use output pixels relative to the top left. `view.viewport_px` and `view.scaler` describe the viewport and project scaling. Set `layout.panel` for wheel paging, `layout.tabs[i]` for each settings tab and `layout.rows[i]` for each visible row. Empty or invalid rectangles have no hit area. A project row click acts like Confirm anywhere in the rectangle. Keyboard and gamepad adjustment still use Left and Right.
- `view.title`, `subtitle`, `hint`, `tabs` and row `label` / `value` are ready to display. Use `view.localization` for project strings. `row.id` is the label key or the input action ID for a binding. Use this ID for icons and placement across languages, including menus where Continue is absent.
- `row.index` and `view.selected_index` are absolute. Layout slot `i` corresponds to `view.rows[i]` on the current page, with absolute index `view.first_row + i`. Page indices are zero-based. `row_count` and `page_count` describe the full list. Only iterate the visible spans. `view.settings_tab`, `settings_return_screen`, `has_started_gameplay`, `awaiting_rebind` and `host_state` expose the menu state. During rebinding the selected value contains the capture prompt.
- When `row.slider_fraction` has a value, set `layout.sliders[i]` to its horizontal track. The same rectangle supplies the exact initial hit area and the 0 to 1 range, even outside the row. Dragging continues beyond its ends until release. `view.dragging_slider_row` uses the absolute index. Draw using the supplied fraction to preserve logarithmic scales.
- Callbacks are synchronous on the session thread. The module owns `user_data` and must keep it valid until unregistering or unloading. All callback arguments and referenced text are borrowed for that call. The loader clears registrations before destroying the instance, including after failed configuration. Session reset keeps the registration.

Set the initial menu choice in the `slots` object of `config/bindings.json`. This example starts standalone Dev and Ship in the main menu and opens Editor Play directly in gameplay.

```json
{
  "nane.ui.start_in_main_menu": { "type": "bool", "value": true },
  "nane.ui.editor_start_in_main_menu": { "type": "bool", "value": false }
}
```

Only Editor Play uses the optional second slot. Set it to `true` to open the menu in Play or omit it to inherit the shared choice. The standalone `--main-menu` flag remains available for testing. Both hosts clear the startup flag before configuring the module on New Game or Restart. Forcing it back on in every configuration would reopen the menu.

For a module with custom gameplay hooks, explicitly call `session.configure_game_ui` with a copy of the current config to opt into automatic pause if no UI settings have been authored. See the [native menu tests](../tests/game_ui_localization_tests.cpp) for a working layout and input sequence.

---

## 10. Cutscene Sequencer, 3D Splines & Cinematic Camera

Headers: [`src/cutscene_sequencer.hpp`](../src/cutscene_sequencer.hpp), [`src/cinematic_camera.hpp`](../src/cinematic_camera.hpp), [`src/scene_components.hpp`](../src/scene_components.hpp), [`src/camera_projection.hpp`](../src/camera_projection.hpp)

- **3D Splines (`SplineComponent`, `evaluate_spline`, `build_spline_arc_table`)**:
  - `SceneDocument` nodes support optional `SplineComponent` (`Linear`, `Catmull-Rom`, `Cubic Hermite`, optional `closed_loop`, tension, per-control-point `roll_degrees` and `speed_scale`), saved in `.nanescene.json` and overridable on `.naneprefab.json` instances (`PrefabNodeOverride::spline`).
  - `build_spline_arc_table` and `map_distance_to_spline_u` provide constant-speed distance traversal; `closest_spline_u_to_world_point` projects arbitrary world coordinates onto a spline rail.
  - Built-in `"spline_mover"` gameplay behavior moves an entity along its referenced spline path with optional orientation alignment.
- **Cinematic Camera, Shake & Pose Blending**:
  - `CinematicCameraPose` extends `FlyCamera` (`roll_radians()` / `set_roll_radians()`) with dynamic vertical FOV, exposure offset EV, and `CameraFocusState` (`focus_distance_meters`, `aperture_fstop`).
  - `CameraShakeSystem` layers decayable trauma and clip-driven `CameraShakeParams` offsets/rotations/FOV pulses without heap allocations.
  - `blend_camera_poses` interpolates smoothly between gameplay and cutscene camera poses (`cut`, `linear`, `smoothstep`, `ease_in_out_cubic`).
- **Cutscene Sequences (`.naneseq.json`) & Runtime Playback (`CutsceneRuntimePlayer`)**:
  - `CutsceneSequence` stores `camera_cuts` (rail spline, look-at target, FOV/roll/exposure/focus/rail-u keyframe curves, blend-in easing), `camera_shakes`, `property_tracks` (transforms, `spline_distance_u`, light intensity scale, material colors/alpha, animator parameters, and `gameplay_float_var`), `animation_clips`, `audio_clips`, localized `subtitles`, and `event_keys` with `Constant`, `Linear`, `Cubic Hermite`, and `Cubic Bezier` curve interpolation.
  - `GameplaySession` integrates `CutsceneRuntimePlayer` with `--cutscene <id_or_path>`, `play_cutscene` / `stop_cutscene`, the `"cutscene_trigger"` behavior, optional simulation pause, temporary non-destructive scene node overrides restored on completion, letterbox + localized subtitle rendering via `render_cutscene_overlay`, and `InputContext::cutscene` (`cutscene_skip`, `cutscene_advance`).
- **Editor Sequencer, Viewport Gizmos, Shipping & MCP**:
  - `nane_editor` adds a docked `Sequencer` panel (multi-track `ImDrawList` timeline with scrubbing, Hermite/Bezier Curve Editor, track/clip/keyframe inspectors, Live Edit-mode preview with baseline scene protection), `Inspector -> 3D Spline` with undo support, and viewport 3D spline/handle/camera-frustum wireframes.
  - `ship_project` validates `.naneseq.json` files and copies referenced runtime audio clips cleanly.
  - MCP tools: `editor.scene.set_spline`, `editor.scene.remove_spline`, and `editor.sequencer.control` (total 55 MCP tools, plus `"spline"` node telemetry and `"sequencer"` status in `editor.get_state`).

---

## 11. Navigation, Pathfinding & NPC AI

Headers: [`src/navigation.hpp`](../src/navigation.hpp), [`src/npc_ai.hpp`](../src/npc_ai.hpp), [`src/scene_components.hpp`](../src/scene_components.hpp)

- **NavMesh Baking, `.nanenav.json` & Pathfinding (`bake_navmesh_from_scene`, `NavMeshData`, `NavigationRuntime`)**:
  - Bakes walkable navigation polygons and portal edges from static scene geometry (`ground`, `cube`, `model`, `ColliderComponent`) and procedural `terrain` heightfields respecting `NavMeshAgentParams` (`agent_radius`, `agent_height`, `max_climb_step`, `max_slope_degrees`, `cell_size`).
  - Serializes cleanly to atomic `.nanenav.json` assets with sandboxed asset-path validation.
  - `NavigationRuntime` performs zero-allocation steady-state queries (`find_path` using A* + String-Pulling Funnel smoothing, `project_to_navmesh`, and `compute_local_steering` for obstacle/agent avoidance).
- **Dynamic Obstacles & Off-Mesh Links (`NavObstacleComponent`, `OffMeshLinkComponent`)**:
  - `NavObstacleComponent` and enabled dynamic/kinematic `RigidBodyComponent` entities dynamically block affected NavMesh polygons and steer nearby agents around obstacles at runtime.
  - `OffMeshLinkComponent` connects disconnected navigation regions via directional or bidirectional `jump`, `drop`, `climb`, and `teleport` traversals with configurable cost/speed, persisted in `.nanescene.json` and `.naneprefab.json` (`PrefabNodeOverride`).
- **NPC AI, Behavior Trees (`.nanebt.json`) & Perception (`NpcAiComponent`, `BehaviorTreeAsset`, `AiPerceptionSystem`, `NpcAiRuntime`)**:
  - `NpcAiComponent` drives autonomous agents via either the built-in tactical FSM (`Idle`, `Patrol`, `Investigate`, `Chase`, `Attack`, `Search`, `Return`) or cycle-validated `.nanebt.json` Behavior Trees (`BehaviorTreeAsset` with 20 `BtNodeKind` composite/decorator/leaf node types, fixed-capacity `AiBlackboard`, and `make_default_tactical_behavior_tree`).
  - `AiPerceptionSystem` evaluates FOV vision cones occluded via `CollisionWorld`/`PhysicsWorld` LOS raycasts alongside wall-attenuated hearing from `GameplaySession::emit_ai_noise` and automatic `AudioSource`/impact sound events.
  - `GameplaySession` saves and restores full NPC AI runtime state (`npc_agents` array) in `.nanesave.json` checkpoints.
- **Editor Panel, Viewport Debug Overlay, Shipping & MCP**:
  - `nane_editor` adds a docked `Navigation & AI` panel, Inspector sections (`Nav Obstacle`, `Off-Mesh Link`, `NPC AI`) with undo/redo, and a `"Nav & AI"` viewport debug overlay rendering walkable polygons, portal edges, off-mesh links, dynamic obstacle bounds, active agent paths, and perception cones.
  - `ship_project` validates and packages referenced `.nanenav.json` and `.nanebt.json` assets alongside startup scene configurations.
  - MCP tools: `editor.scene.set_nav_obstacle`, `editor.scene.remove_nav_obstacle`, `editor.scene.set_off_mesh_link`, `editor.scene.remove_off_mesh_link`, `editor.scene.set_npc_ai`, `editor.scene.remove_npc_ai`, and `editor.navigation.control` (total 62 MCP tools, plus `"nav_obstacle"`, `"off_mesh_link"`, and `"npc_ai"` node telemetry and `"navigation"` status in `editor.get_state`).

## Silent standalone playtests

Launch the packaged Windows game with `--no-audio` to suppress sound for that process. The runtime skips audio initialization. The game can still advance cinematics, subtitles and objectives on its gameplay clock. For an MCP-driven run, pass `--mcp-stdio --no-audio` and check that `debug.get_state.audio_hardware_output` is false before sending input. Each concurrent process takes its own command-line setting.


## Project ocean shaders

A game can override the fragment stage for all of its ocean scene nodes. Set `"ocean_shader": "harbour"` in `project.naneproject.json`. Use letters, digits, hyphens or underscores, up to 64 ASCII characters. Omitting the field selects the built-in ocean.

Keep GLSL in the project's source tree. Compile the four fragment modules into `assets/shaders/harbour/`. The renderer resolves the family once at startup. Exit and restart the game after replacing a module. The game DLL and engine binaries can stay installed.

| Runtime module | Compile definitions |
| --- | --- |
| ocean.frag.spv | none |
| ocean_aa.frag.spv | NANE_SSS_TEMPORAL=1 |
| ocean_sss.frag.spv | NANE_SSS_OUTPUT=1 |
| ocean_aa_sss.frag.spv | NANE_SSS_TEMPORAL=1, NANE_SSS_OUTPUT=1 |

Use the built-in `shaders/ocean.frag` as the interface reference. Preserve the fullscreen vertex input, descriptor bindings, std140 frame layout, reverse-Z depth and outputs for each permutation. The stock shader demonstrates water transparency, motion vectors and subsurface attachments. The project override applies to the global ocean. Lakes, rivers and streams use the built-in finite-surface shaders. The weather sea state and the authored ocean sound volume also drive the stock audio mixer. Compile with glslangValidator targeting Vulkan 1.3 and SPIR-V 1.5, then run spirv-val against Vulkan 1.3. Nain Launcher Ship checks all four declared files and copies the binaries to the same relative directory.

Set `"temporal_anti_aliasing": true` to start a project in native-resolution SMAA T2x. An explicit command-line AA selection takes precedence.
