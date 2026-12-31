# Geometry LOD and vegetation

## Hybrid cluster LOD

The editor offers **Mesh LOD** and **Hybrid cluster LOD** under **Renderer → Geometry LOD**. Switching modes reloads model geometry and keeps the camera. The editor remembers the choice in the workspace. Use `--geometry-lod mesh` or `--geometry-lod cluster` to override the saved choice. The live command `editor.renderer.set_geometry_lod` accepts the same two mode values.

A project can set `"cluster_lod": true` to select hybrid geometry at startup. The default is mesh LOD. **Cluster screen error** controls the projected simplification target in pixels, from 0.1 to 8. Higher values allow coarser geometry. At startup, `--cluster-error` takes precedence over the scene's `lod_error_pixels`, then the manifest's `cluster_error_pixels` (default 1). This is a geometric error estimate. It does not bound changes in lighting or texture samples.

### Geometry selection

Ordinary visibility and the mesh ladder first determine which instances enter each level. Only visible LOD 0 instances of prepared sections use a camera cluster cut. A single instance can select different depths across the model, with individual frustum and valid depth-pyramid tests. Multiple fine instances share a cut based on the tightest projected error budget and draw each selected range once with the original instance stream. A member intersecting the near plane can retain the complete base range. Coarser instances still use the authored or generated indexed levels, including per-instance fades and impostors. Disabling LOD retains the original index order.

Depth and color consume the same selected ranges. A static draw packet can contain ordinary and clustered sections together. If a project binds a material directly, its individual draw reads the same range list. Shadows keep their light-space LOD, batching and cached tiles. Mesh shaders can serve other eligible sections on supported hardware.

A hierarchy covers one material section. The builder preserves shared border vertices and keeps the original streams intact. Skinned, morphed, strand, GPU grass, transparent, displaced and impostor sections follow their own rendering paths. Eligible masked foliage can include alpha-aware crown geometry. A project can exclude masked sections at cook time.

### Preparing geometry

With `cluster_lod` enabled, model imports and shipping use the project's `cluster_lod_min_triangles` (default 0) and `cluster_lod_include_masked` (default true). The minimum applies per section after the standard geometry and deformation checks. Both values participate in the recipe key. A project that supplies its own trees can set `cluster_lod_auto_bake` to false. Prepared trees use the typed `clusters` entry at the model key plus `.nanecluster`. A separate `.nanelod` entry can extend the ordinary ladder.

Run `nane_content_cooker.exe --check-cluster-lods <project>` to compare an existing binary Dev catalog against the automatic policy. Run `--prepare-cluster-lods <project>` to append missing entries. The cooker validates the plan against the mounted generation and the model hashes, rebuilds and verifies each payload, checks the previous inventory, and publishes one generation. Imported packages take ownership of their supplements so a later package replacement can regenerate or retire them. A mismatched existing tree stops publication. Reimport its source with the intended policy. A mounted model without a matching tree retains its ordinary mesh levels.

### Verifying a capture

Check `geometry_lod` and `cluster_error_pixels` together with the following counters. The hybrid path requires GPU visibility, indexed indirect count, multi-draw and sufficient storage descriptors. The CPU path uses the mesh ladder.

| Counter | Meaning |
| --- | --- |
| `cluster_groups` | Prepared draw groups in the camera plan, including offscreen groups. |
| `cluster_instances` | Visible fine instances that enter cluster selection. |
| `cluster_input_triangles` and `cluster_triangles` | Fine triangles before and after selection, including instance multiplicity. The reported frame triangle total already includes the difference. |
| `clusters` and `cluster_leaves` | Selected ranges and the subset at full detail. A repeated range counts once. |
| `cluster_coarse_draws` | Ordinary draws retained by prepared groups, including full-detail draws when LOD is disabled. |
| `cluster_command_bytes` | Per-frame storage for selection counts, feedback and the cut command list. This excludes mesh data and the shared static packet buffer. |
| `cluster_fallbacks` | Prepared groups that kept their ordinary mesh ladder because the device could not address their indirect or storage ranges. |

## Hierarchical LOD for static groups

Set `hlod_pixels` to a positive projected group size in the project manifest or use `--hlod-pixels PIXELS` at load time. Zero skips preparation and is the engine default. **Renderer → Static group HLOD** and `editor.renderer.set_hlod` (`enabled`) switch a prepared scene live. **Group size** adjusts the threshold. A live switch retains geometry and frame storage. Use a separate launch with `--hlod-pixels 0` to compare memory and loading.

The engine builds a spatial tree of compatible rigid opaque sections per render state and texture page. A repeated mesh retains instancing. Skinned, deforming, displaced, masked, transparent, impostor and locally fading sections keep their own representations. A runtime transform change invalidates that member and the path to its root. The remaining branches keep using their ranges. A scene rebuild replaces the tree. The scene objects and their collision shapes stay independent.

The camera first tests spatial branches against the padded frustum. It skips individual classification for a rejected branch. For a sufficiently distant branch one projected error test and ancestor search can choose a cut for all members. When the parent is too close, its members choose finer subtrees. Members of surviving branches retain their individual occlusion, weather, omission and streaming decisions. A clustered LOD 0 keeps its finer cut.

Each member references the original vertex buffer by device address. A compact table identifies the vertex block, source transform and material record. A distant group can use a simplified range of the last nonempty mesh level, preserving borders and accounting for accumulated mesh error. The camera compacts the selected indices directly into a shared draw for the texture page. Depth and color use the same index stream. Shadows retain independent light-space choices.

Indexed material arrays keep the original textures, material parameters and compatible project surface shading. Project vertex overrides or unavailable indexed surface variants can disable the path. The renderer keeps the original shading inputs and does not bake lighting, texture atlases or combined building shells. Wireframe, CPU visibility, disabled LOD and global LOD transitions use the independent representations.

| Statistic | Meaning |
| --- | --- |
| `hlod_supported`, `hlod_enabled`, `hlod_active` | Device and pipeline support, requested mode and actual camera path for the reported frame. |
| `hlod_nodes`, `hlod_candidates` | Prepared tree nodes and source sections, including offscreen geometry. |
| `hlod_culled_sources` | Sources outside the camera frustum rejected as a branch before individual visibility and LOD tests. |
| `hlod_sources`, `hlod_draws` | Visible nonempty source sections replaced and nonempty page commands. Each depth or color pass uses these commands. |
| `hlod_parents` | Distinct internal nodes selected by visible members. A page can combine multiple branches. |
| `hlod_input_triangles`, `hlod_triangles` | Triangles in replaced mesh levels and actual proxy indices drawn. The frame total includes the delta. |
| `hlod_geometry_bytes`, `hlod_frame_bytes` | Shared geometry and the sum of tree and output buffer capacities over all frame slots. CPU caches, staging, shared material data and driver overhead are outside these counters. |

## Material and texture detail

An authored mesh LOD selects an index range of a submesh. Its material slot and texture bindings stay the same. A baked impostor can have a separate material. [SPOM](MATERIALS.md#silhouette-parallax-occlusion-mapping) can switch off independently of mesh LOD, including on a mesh with only one index range. A skinned mesh needs authored or generated skin-compatible levels to use reduced geometry.

The sampler chooses mip levels from the UV footprint of each texture. A surface can use several mips in one frame, including on LOD0. The height trace also accounts for its step budget. A switch to LOD3 does not force mip 3 or release the finer levels from GPU memory.

Asset VFS resolves files. Ordinary material maps use mipmapped images. When a texture has a deferred mip chain, the renderer can initially load its coarser levels and request finer ones using projected bounds or [sampled mip feedback](EDITOR.md#optional-windows-profiling). This path streams whole mip levels.

## Inspector settings for groups and instances

Select a folder, model, vegetation layer or planting preset. In **Inspector → Level of detail**, enable **Override group LOD** or **Override object LOD**. A branch inherits the nearest enabled set of controls. Clearing an override restores inheritance. Two instances of the same asset can use different settings.

| Control | Effect |
| --- | --- |
| Detail scale | Multiplies projected geometric error before testing mesh and cluster thresholds. Values above 1 retain detail farther away. The renderer quantizes the scale to steps of 1/128. |
| Last mesh LOD | Sets the coarsest level of an authored mesh chain, from LOD 0 through LOD 5. The hybrid camera may still simplify within LOD 0. |
| Mesh LOD fade | Inherit scene, off, bayer4 or bayer8. Applies to transitions between mesh levels. |
| Fade seconds | Enable the override to set 0.05 through 2 seconds. Clear it to use the current renderer duration. |
| Impostor scale | Multiplies the renderer switch diameter and the asset scale. Higher values switch sooner. Zero keeps the mesh. Renderer Off and missing bakes still take precedence. |

For procedural vegetation, select a layer or preset in the hierarchy and **Alt-click** in the viewport to restrict picking to that group. Enable **Override picked instance**. The outline and focus shortcut follow that instance. A grass patch or intact stand is one instance. The individual blades or triangles inside the mesh share the setting.

Scenes and prefabs save optional `lod` objects with `detail_scale`, `max_level`, `impostor_scale`, `fade` and `fade_seconds`. Sparse `placement_lods` entries identify the patch, original candidate and optional split stand member independently of draw order. Density edits can temporarily hide a candidate. Replacing or reordering source patches or changing the random seed can change which plant occupies the slot. Reset stale overrides in the Inspector. For editor automation, `editor.selection.set` accepts a group handle and optional `ray_origin` and `ray_direction` vectors in world space and reports the picked placement.

### Per-object mesh transitions

With `"lod_fade": "off"` at the scene root, add the following fields to a model node to blend just that instance. Keep any other existing `lod` fields.

```json
{
  "lod": {
    "fade": "bayer8",
    "fade_seconds": 0.35
  }
}
```

An absent `lod` inherits the nearest group policy. Inside an explicit policy, omitting `fade` or using `"inherit"` follows the scene pattern, including live changes through `render.set_lod_fade`. Explicit `"off"` keeps a hard switch even with a scene-wide fade. Omitting `fade_seconds` follows the renderer duration independently. Scene and prefab saves omit inherited fields. The same JSON applies to loose files and binary publication.

For a live edit, pass the node handle as `id` and a partial `lod` object to `editor.scene.update_node`. The first edit starts from the inherited settings. For example, `"lod": {"fade_seconds": 0.5}` preserves the pattern and detail settings. Pass `"fade_seconds": null` in the patch to restore the renderer duration, or `"lod": null` to restore group inheritance. Inspect the authored policy with `editor.scene.get_node` and persist with `editor.scene.save`.

CPU and GPU visibility use matching screen-space masks for color and depth. Only a transition emits both mesh levels. A section missing at one level fades to or from empty coverage. Reversing a transition preserves the current weights. A third target, camera cut or long pause can snap to the target. Shadow maps keep their light-space LOD and cache. Global LOD must be enabled. Cluster cuts and the spatial mesh-to-impostor handoff retain their existing controls.

## Impostors

Choose **Renderer → Impostor type** or **Settings → Graphics → Distant tree impostors** in the game. Mesh LOD and Cluster LOD support **Off**, **Spherical**, **Octahedral**, **Hemi-Octahedral** and **Per model**. The editor saves the selection in the scene. Game overrides last for the session. The global choices force one representation across the scene without erasing individual choices. A missing requested atlas leaves the original mesh visible.

### Per-model selection

Choose **Per model** in Renderer, then select a model or vegetation layer and set **Inspector → Impostor**. The override applies to every instance of that asset in the scene. **Asset default** removes the override. Saving and undoing changes preserves these choices. To set a project-wide default for a model, set its optional top-level `impostor_type` in the `.naneasset.json` to `off`, `spherical`, `octahedral` or `hemi_octahedral`. With no explicit preference the renderer looks for a hemi-octahedral bake first, then an octahedral bake, then a spherical bake.

The scene can mix types by asset path. An example follows.

```json
{
  "impostor_type": "per_model",
  "impostor_quality": "auto",
  "model_impostors": {
    "models/oak/oak.naneasset.json": "spherical",
    "models/house/house.naneasset.json": "hemi_octahedral",
    "models/aircraft/aircraft.naneasset.json": "octahedral",
    "models/sign/sign.naneasset.json": "off"
  }
}
```

### Adaptive card quality

**Renderer → Card quality** controls octahedral and hemi-octahedral sampling. **Auto** uses projected diameter in render pixels for the camera and texels for the light. Below 24 px it samples one view. From 24 to 32 px it smoothly introduces the two other views. Between 32 and 56 px it uses all three views without parallax. From 56 to 64 px it gradually enables parallax. Above 64 px it uses full correction. All three tiers keep depth offset and the material channels. **Impostor debug → Quality tiers** shows cyan for Performance, green for Balanced and orange for Quality. Spherical always uses its single-view shader.

| Fixed preset | Views | Parallax | Atlas samples per shaded pixel |
| --- | ---: | --- | ---: |
| Performance | 1 | Off | 3 |
| Balanced | 3 | Off | 9 |
| Quality | 3 | On | 12 |

The quality setting does not change the mesh switch diameter. It reuses the same three maps. The renderer keeps uploaded variants cached for switching, so baking only the types required by a model limits residency.

Use Hemi-Octahedral for upright scenery. Below-horizon directions project onto the horizon. Use Octahedral for arbitrary viewing directions. Both mappings fill a square grid with Y up. The baker and GLSL use the same normalized ellipsoid, projection width of 2.25 and 64 texels per view. Full-sphere edges include paired directions.

### Baking

Run the following commands with model paths relative to the asset root. Each invocation updates a single variant.

```text
nane_asset_lod_cooker cook-impostor ASSET_ROOT MODEL.naneasset.json
nane_asset_lod_cooker cook-impostor ASSET_ROOT --type octahedral --grid 12 --geometry horizontal_strips --strips 8 MODEL.naneasset.json
nane_asset_lod_cooker cook-impostor ASSET_ROOT --type hemi_octahedral --grid 16 --geometry convex_hull --format rgba8 MODEL.naneasset.json
```

The default is an 8×8 hemi-octahedral grid, six horizontal strips and BC7. The supported grid range is 4–16. Choose 1–16 horizontal bands. Each nonempty band encloses the union of all views, padded by three texels. A strip contributes two triangles. A convex hull uses a fan. Use `--geometry quad` for a two-triangle reference. The cooker prints the estimated GPU payload including mip levels. The editor reports total resident atlas bytes including inactive variants and device allocation padding.

The model retains its original mesh and LOD chain. Its optional `impostors` object contains `version` 1 and one or both of `octahedral` and `hemi_octahedral`. Each variant stores `grid`, `tile_size`, `center`, `half_extents`, `geometry` and three package-relative texture references. Geometry stores a type and normalized clockwise UV points with the origin at the top left. Strips store `strip_count` and use four successive points per band. An optional `diameter_scale` between 0.0625 and 1 delays the handoff for fine detail such as low grass.

| Map | RGB | Alpha |
| --- | --- | --- |
| atlas | sRGB albedo | coverage |
| normal_depth | linear object-space normal | normalized signed view depth encoded in [0,1] |
| surface | occlusion, roughness, metallic | foliage subsurface strength |

BC7 writes `.nanetex` payloads. RGBA8 uses lossless PNG with deferred decoding. Sampling stays inside individual cells through the last mip with at least four texels per tile. Bakes require static opaque or masked input. Convert procedural grass to a static rest pose on an isolated copy before baking.

### Rendering and diagnostics

**Impostor switch diameter** accepts 8–256 pixels and defaults to 48. LOD fading uses complementary Bayer coverage over ±12.5% around the effective threshold. Turning fading off selects a hard switch. The camera, depth pass and shadow views share card reconstruction. Automatic depth prepass skips cards because they write corrected depth during color rendering. Explicit Full mode also reconstructs them in the depth pass when MSAA is disabled. Shadows select casters using the light's resolution. Indexed cards coexist with mesh shaders for eligible source geometry. Wireframe uses per-triangle barycentrics.

Use `--impostor-type off|spherical|octahedral|hemi_octahedral|per_model`, `--impostor-quality auto|performance|balanced|quality` and `--impostor-debug off|wireframe|weights|depth|normals|quality`. The MCP tool `render.set_impostors` accepts `type`, `quality`, `debug` and `diameter_pixels`. Red and blue show the two diagonal endpoints. Green shows the remaining triangle corner. Inspect `impostor_instances`, `impostor_triangles` and `impostor_atlas_bytes` in MCP state.

### Spherical impostors

Existing `spherical_impostor` model data, including color-only bakes, remains supported. The 8×4 bake and 20-triangle shell are available via `--type spherical`. The scene field `spherical_impostors`, CLI flag `--spherical-impostors` and MCP method `render.set_spherical_impostors` remain supported. An explicit `impostor_type` takes precedence over the old boolean.

**Leaf alpha mask** in the Renderer panel and the in-game Graphics settings controls cutouts on masked foliage cards. **Always** uses the material’s alpha mask at every distance and is the default. **Up to distance** makes the cards solid from the selected camera distance onward. The slider starts at 100 m and covers 1–5000 m. **Off** makes the cards solid at every distance. Depth and shadow passes follow the same camera distance. Baked impostors keep their baked silhouette in all three modes. The editor saves the setting with the scene. In-game changes apply to the current session.

## Experimental mesh shaders

Select `--mesh-shaders vegetation`, `terrain` or `on` (both) in the game or editor. Use `--mesh-shaders off` for the indexed baseline. A project can save the same string in its `mesh_shaders` manifest field. Other projects start with indexed geometry. In a project with mesh shaders enabled, the **Mesh shaders** checkbox in **Renderer** switches drawing paths immediately for the current session.

The Vulkan path groups the authored triangles of each material and LOD into meshlets of up to 64 vertices and 96 triangles. The mesh stage also rejects rigid meshlets outside the camera frustum using a conservative sphere. Camera visibility, LOD fades, impostors and shading use the same scene data in both paths. Terrain here means imported landscape tiles with a detail material, including Forest Steppe. The color pass uses mesh shaders on supported devices with GPU visibility and Mesh LOD. Shadow, depth-only, wireframe, skinned and SPOM draws retain their indexed pipelines. The benchmark JSON records the selected device path in `mesh_shaders`, the number of mesh draw calls in `mesh_shader_draws`, and the landscape subset in `mesh_shader_terrain_draws`.

## Depth prepass and foliage

**Performance → Depth prepass** and `--depth-prepass auto` use the scene to choose the pass. The renderer counts instances of alpha-masked foliage sections when it builds the scene. At 1,024 or more it selects a full prepass for solid rendering without MSAA. The count stays stable when the camera turns. MSAA cutouts need per-sample coverage during color rendering.

Clustered lighting also favors a full prepass when at most half the model instances use alpha masks and the visible triangle count fits the view. Auto allows three triangles per internal render pixel with a minimum budget of two million triangles. This accounts for the cost of shading at higher resolutions. A 2560×1440 view gets a budget of 11,059,200 triangles. Rendering at 1280×720 and upscaling to the same display gets 2,764,800.

GPU visibility reports counts from earlier frames. Once the view qualifies, Auto tolerates four consecutive frames above the triangle limit with two frames in flight. This gives the depth pyramid and visibility feedback time to catch up during camera motion. Explicit modes bypass this rule.

Overlapping leaf cards can cover the same pixel many times. The full pass first writes depth with the alpha mask and LOD dither. Depth equality then rejects hidden fragments before costly lighting. The extra geometry pass costs time even where there is little overlap. Compare `--depth-prepass off`, `partial` (terrain and primitives) and `full` on the same view. The runtime MCP tool `render.set_depth_prepass` accepts the same four modes including `auto`.

On the single-sample GPU Mesh LOD path, animated scenes with a full prepass can build the Hi-Z pyramid after drawing stationary opaque meshes. The remaining depth draws load the same image. Each prepassed section is recorded once. A change of pose or a passing vehicle then leaves the depth of stationary walls usable. The first movement of a previously stationary group invalidates the old pyramid and restores the group to the dynamic path. Camera changes and LOD transitions refresh the pyramid. MSAA and partial or disabled prepasses retain full-scene depth history when available.

The benchmark reports `depth_prepass_requested` and `depth_prepass_actual`. The GPU geometry interval **includes** `average_gpu_depth_prepass_ms`. The visible triangle count describes the selected geometry. It does not measure fragment overdraw or sum work across depth, color and shadow passes.

With GPU visibility and Mesh LOD, camera depth and color passes can skip recording an entire rigid draw when all its instances lie outside the padded camera frustum. The CPU checks at most 32 instances per draw. Larger groups, shared static batches and moving models keep their usual GPU path. Shadow casters remain independent of the camera test.

## Wind across LODs

Use **Window → Weather → Wind** to set heading and speed in projects with Weather and Vegetation. A speed of zero returns vegetation to rest. Tagged static vegetation uses one height range for trunk, leaves, all six mesh LODs and the active impostor. The root stays fixed. Taller plants flex less relative to their height. Authored grass materials retain their own wavelength, response and wave speed. World vegetation follows the weather heading. Standalone grass materials retain their authored heading.

Indexed geometry, mesh shaders and cluster cuts use the same displacement function. Each instance estimates maximum projected travel using wind strength, scale, camera depth, projection and render height. Wind evaluation stops at 0.35 render pixels and fades to full strength at 1.35. Nearby branches get an additional ripple above 3.5 pixels of tip travel. Impostors keep the broad sway. Temporal rendering also evaluates the previous position with the previous transform and wind.

Shadow maps use the light's texel size. With cascade caching enabled, wind alone triggers a refresh when estimated travel since the last draw reaches 0.2 texels. Subpixel casters can keep their cached shadows. Changes to light, camera and scene geometry can still invalidate tiles. Use `--shadow-cache full` as a reference when checking a moving shadow edge.

## Inspecting triangles

The editor and game window titles show the current triangle count as `tris`. Press **F4** or enable **Wireframe (F4)** in Scene View to overlay the selected geometry. The overlay shares the visibility and depth of the color draw. Use `--wireframe` to start with it enabled on a device supporting non-solid fill.

### Weather visibility

The camera can use a coarser populated mesh LOD as contrast falls. It keeps the clear-weather LOD history separately. Both CPU and GPU visibility omit eligible static draws only when the entire bounds lie in the opaque part of the atmospheric fog or blowing snow. Large static meshes can use an 8 × 8 footprint of occupied columns built from all LODs. One potentially visible column keeps the whole draw. This requires no mesh edits. Shadows have their own visibility tests.

The **Rejected** line in the editor reports weather separately. MCP exposes the instance count in `editor.get_state.weather_rejected` and `debug.get_state.render.visibility.weather_rejected`. The latter is included in the existing `occlusion_rejected` total. To check a distant group, hold the camera and weather fixed and toggle the group. Compare `tris` once LOD transitions have settled and the frame counters have updated. Repeat in clear weather to check that the group returns.

## Planting presets

A `vegetation_preset` node groups a planting region, deterministic layer patches and reusable stands. The inspector exposes density, the seed, the center and size of the region, mask offsets and elliptical clearings. Stand definitions retain per-tree variation in scale and rotation. Editing or moving a preset updates instances from the stored seeds and takes part in scene undo and redo. A project can increase `scene_draw_capacity` from 100001 to 262144 when it needs extra visible material sections and impostor draw records.
