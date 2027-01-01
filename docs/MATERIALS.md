# Materials, water surfaces and LOD

## Material factors

A scene node stores its color alongside its `pbr` object. A cooked `.nanematerial.json` stores its color in `pbr.base_color`. This example gives a lit surface a medium subsurface profile.

```json
{
  "color": [0.45, 0.45, 0.45, 1.0],
  "pbr": {
    "metallic": 0.0,
    "roughness": 0.25,
    "ambient_occlusion": 1.0,
    "ior": 1.33,
    "model": "subsurface",
    "subsurface_profile": "medium",
    "subsurface_strength": 0.75
  }
}
```

Choose `standard` for direct and environment lighting, `unlit` for linear base color times the base-color texture, or `subsurface` for scattering. Accepted profiles are `none`, `narrow`, `medium`, `wide`, `foliage` and `skin`. Strength is a finite number from 0 to 1. The defaults are standard shading, no profile, zero strength and IOR 1.5. The dielectric IOR must be finite and at least 1. Keep glTF optical extensions in `extensionsUsed`. OBJ material import uses IOR 1.5. Full subsurface rendering and MSAA are mutually exclusive.

Base-color and emissive maps use sRGB decoding. Normal maps use a linear view with the model tangent basis. Cooked FBX/OBJ geometry preserves the original UVs. Published model manifests retain per-submesh material assignments. See [Emission](MATERIAL_EMISSION.md) for emissive texture factors and exposure.

## Tiled PBR detail

Add a seamless linear RGBA tile to an opaque `standard` material. The two repeats count periods per unit of the original UVs. This fragment of a `.nanematerial.json` can coexist with `textures.base_color`, `normal`, `metallic_roughness`, packed occlusion, displacement and [SPOM](#silhouette-parallax-occlusion-mapping).

```json
{
  "textures": { "detail": "textures/grain.nanetexture.json" },
  "detail": {
    "repeats_u": 32, "repeats_v": 16,
    "normal_strength": 0.6, "brightness_strength": 0.12, "roughness_strength": 0.08
  }
}
```

Specify both the reference and all five finite numbers. Each repeat accepts 0.000001 through 1000000. Each strength accepts 0 through 1. Omit both the map and block to remove the layer. Setting one strength to zero disables that component. Emissive maps, nonzero emission, runtime emission control, landscape detail, tidal shading, alpha masks and transparency are incompatible. A zero emissive RGB factor is fine.

An example of the authoring file `textures/grain.nanetexture.json` follows. Use tightly packed RGBA8 with four bytes per texel. Paths are relative to the model package, including the `textures/` prefix for this directory layout.

```json
{
  "schema": "nane.asset", "version": 1, "kind": "texture", "name": "grain",
  "usage": "data", "color_space": "linear", "independent_channels": true,
  "storage": "rgba8", "dimensions": [512,512], "source": "textures/grain.rgba8"
}
```

Keep repeat addressing (omit `clamp_to_edge` or set it to false). Set `independent_channels` to true so filtering averages RGBA separately. Existing data textures retain their original alpha weighting by default. All four channels decode as `clamp((byte - 128) / 127, -1, 1)`. A neutral pixel is `[128,128,128,128]`.

| Channels | Authoring and shading |
| --- | --- |
| RG | Tangent normal XY in the same convention as the base normal. Keep XY inside the unit disk. The shader scales XY by normal strength, reconstructs positive Z and rotates the result onto the base tangent normal before applying the mesh tangent frame. |
| B | Multiply linear base RGB by `1 + B * brightness_strength`. |
| A | Add `A * roughness_strength` after the scalar, map and instance factors, before the usual specular filtering. |

Center each signed variation on zero (mean byte 128). Use symmetric deviations and leave headroom for clamping. BC7 is lossy and saturation at material limits can shift the mean. The shader samples once with the surface UV and explicit gradients scaled componentwise by the repeats. SPOM uses the hit UV and corrects its footprint before discard. Gradients select filtered mips. An additional fade removes residual bias between a quarter and one full tile per pixel. At a full tile the sample is skipped. The layer affects shading only. Displacement, silhouette, alpha, depth, shadows, metallic and occlusion keep their original inputs.

### Publishing and editing

1. Stage the complete package under `.nane/work/import-<id>/assets`, including texture metadata and source. Use `publish_binary_package(project, staging_assets, {entry, previous, revision}, error)` from `binary_store.hpp`. Use the current `binary_package_revision` for a replacement, an empty previous revision for a new package and a fresh UUID for the revision. The publisher cooks the texture to full-mip BC7. For a separate bake check, scope `AuthoringReads` around `prepare_texture(staging_assets, key, doc, 0.F)`, where key is the metadata path relative to the staged assets. Keep source files in the author's workspace.
2. Outside the authoring scope, reopen with `AssetVfs::open(project, true)` and `publish_assets(project / "assets", view)`. Check `load_cooked_texture_asset(...)->supports_pbr_detail()` on a successful load and `model->materials[i].pbr_detail()` on a successful `load_cooked_model_asset`. The material's shared tile path is `landscape_detail_texture` for SDK layout compatibility. Only `material_landscape_detail_bit` selects landscape shading. The material depends on the texture metadata, which depends on its typed texture payload. Ship carries these dependencies. No storage migration is needed.
3. Open a material with a tile in **Material Editor → PBR detail**. Change the repeats or strengths and save. Dev reloads its material binding. Use `editor.material.get` to read `detail_texture` and `detail`. Model texture bindings can replace the `detail` channel using a project-root relative metadata path. An incompatible binding fails validation. At render time an unavailable or incompatible map falls back to the base surface.

Deploy matching runtime and shader binaries. Recompile custom opaque model fragment overrides, including batch, mesh, SPOM, resolve and mip-feedback variants, once against the updated `editor_model_fragment.glsl`. No game module ABI change or per-material shader rebuild is required. The five texture bindings and six-vector material record are unchanged. Negative emission RGB identifies a tile, and the first proxy vector holds brightness and roughness strengths. The ordinary path has a conditional check and performs no extra tile or proxy-vector read.

Run `python -B tests/pbr_detail_smoke.py build/windows-release/bin` on Windows with Python 3.10+. The test creates a private Dev V2 project and compares rotated UVs, base-normal composition, roughness, minification and SPOM against reference renders. Set `NANE_SPOM_VISIBILITY=0` to exercise the direct trace.

## Material residency

Runtime MCP exposes `render.resident_models` and `render.material_bindings` in `debug.get_state`. These count resident model entries (including retained LOD predecessors) and unique immutable bindings since the last asset cache reset. Repeated instances can share both. The renderer resolves the five sampled textures and compares all six vectors of shader constants before sharing a binding. Color, roughness, other instance data and the submesh's material path stay independent.

The Vulkan pools grow automatically at asset publication. The material capacity follows the scene record limit, device storage-buffer range and 24-bit static draw offset. Mesh and texture byte budgets still apply. Existing mip feedback shaders track the first 4096 bindings. When a visible binding falls outside that range, streaming requests its full texture detail and the diagnostic trace leaves unobserved mip samples unconfirmed.

## Silhouette parallax occlusion mapping

Set a linear `textures.displacement` map and enable **Silhouette Parallax Occlusion Mapping (SPOM)** in the material editor. The red channel runs from the deepest point at 0 to the highest point at 1. A cooked brick material can use these fields.

```json
{
  "textures": { "displacement": "textures/brick_height.nanetexture.json" },
  "spom": { "enabled": true, "displacement_scale": 0.042, "displacement_center": 0.5, "max_steps": 32 }
}
```

`displacement_scale` is the full relief thickness in model units. Heights equal to `displacement_center` lie on the original mesh. The renderer adapts the ray step count to the projected texture footprint. `max_steps` accepts integers from 4 to 64 and defaults to 32. `up_facing_only`, `normal_threshold` and `uv_edge_fade` can limit relief to upward-facing surfaces and taper it at the outer UV bounds. Existing `tessellation` blocks select SPOM automatically and preserve their height scale, midpoint and enable state.

The indexed triangles rasterize a shell. The color and depth passes trace the view ray through that shell. Directional shadow maps trace from the light. Material maps use the hit UVs, and lighting, depth and temporal reprojection use the hit position. Collider geometry stays on the authored mesh.

With LOD enabled, the renderer projects the maximum displacement from the reference surface. It uses the current pose, transform, object detail scale and render resolution. At half a pixel or more the camera retains full relief. The height scale fades smoothly between half and a quarter pixel. At or below a quarter pixel the camera uses the ordinary material in both depth and color passes and skips the height map entirely. A masked surface keeps its alpha test. The nearest visible instance in an instanced draw can keep relief active for the whole draw. A large continuous surface can also span the transition.

Each directional cascade makes its own decision in shadow texels. Point shadow cubes evaluate masked relief relative to the light and face resolution. Opaque point casters already use the reference mesh. A distant object can still be close to a light. The light and camera therefore select their own relief independently.

For single-sample full depth prepasses, the visibility attachment uses two 32-bit words. One identifies the source instance, mesh section and primitive. The other holds the full nonnegative ray distance with the sign bit indicating the previous LOD during a fade. The prepass writes the displaced depth once. The color shader tests the invariant shell against reverse Z and shades only the matching hit before depth-writing hair and cards. A draw that cannot reserve a unique primitive range uses regular relief evaluation. This leaves other ranges available and preserves every surface.

Recompile all four `resolve_spom_editor_model*.frag.spv` stages of a custom surface family with the matching Nane shader includes. The visibility prepass and these stages share the attachment layout and the first eight bytes of the camera pass projection push constants at offset 16. Shadow passes retain their full projection matrix.

Set `NANE_SPOM_LOD=0` before launch for a comparison with full relief and the original indirect LOD0 restriction. Turning mesh LOD off also keeps full relief. For diagnosis, `inspect_rendered_node` reports `camera_spom_weight` for the first matching draw. The active material count includes loaded relief materials even if their current weight is zero. `NANE_SPOM_VISIBILITY` controls hit reuse in the full prepass separately.

Use `"alpha_mode":"mask"` with SPOM for a perforated surface. The ray tests the base texture's alpha multiplied by the material's base alpha at candidate hit UVs against `alpha_cutoff`. A cutout can expose a deeper occupied sample along the ray. The displaced depth, directional and point shadow paths use the same mask. Keep the height and coverage charts registered, including their gutters and mip levels. Large texel jumps, very thin features and grazing angles can need more steps. This is useful for shaved hair, frayed cloth and surface wear.

```json
{
  "alpha_mode": "mask",
  "alpha_cutoff": 0.48,
  "textures": {
    "base_color": "groom_roots_base_color.nanetexture.json",
    "displacement": "groom_roots_displacement.nanetexture.json"
  },
  "spom": { "enabled": true, "displacement_scale": 0.0011, "displacement_center": 0.5, "max_steps": 16 }
}
```

Character Studio can also bake [TressFX guides](TRESSFX.md) for secondary motion. A `strand_hair` material with an alpha mask uses full 2D atlas UVs, with a depth-writing core and feathered transparent edges. Legacy unmasked procedural ribbons keep the analytic cylinder profile.

For an open edge, give the face its own submesh with a rectangular UV domain. UVs can tile across that domain. Silhouette clipping uses its outer bounds and a local curvature approximation on smooth surfaces. Irregular atlas islands, overhangs and disconnected layers need modeled geometry for an accurate outline.

## Skin and indoor reflections

Use `pbr.model = "subsurface"`, `pbr.subsurface_profile = "skin"` and positive `pbr.subsurface_strength` for skin. Direct lights and sky reflections share two equally weighted GGX lobes with roughness scales of 0.80 and 1.10. Pore normals shape the reflections. Curvature and the skin profile control the diffuse transition into shadow. The skin BRDF also works with screen-space scattering off. In full mode the red, green and blue diffusion widths are 2.8, 1.1 and 0.55 mm respectively.

To vary the skin's reflectance across the face, set the root material field `"skin_specular_in_metallic_roughness": true` and supply a linear metallic/roughness texture. Its alpha scales the normal-incidence reflectance derived from IOR. Green still controls roughness and blue controls metallic. The texture cooker filters these channels independently through the mip chain. Materials that omit the flag use the reflectance specified by IOR.

With voxel GI active, skin samples sky visibility along the reflected direction. With GI off, the renderer selects up to 16 nearby opaque boxes within 32 m of the camera from model manifests' `occlusion_boxes`. Place the boxes inside solid geometry and leave window and stair openings clear. Adjacent panels of the same model can cover a continuous ceiling. Roughness softens the edges of the reflected opening. A model without boxes contributes no blocker to this calculation.

## Shore and stream materials

Set the root material field `"tidal_surface":"sand"` for sand whose wetness, roughness and surface relief respond to height relative to the ocean. To add a swash strip, use a narrow shore mesh with `"tidal_surface":"swash"` and `"alpha_mode":"blend"`. Store bottom height in meters in each vertex's U coordinate. Place the submerged part of the strip near the ocean surface.

For flowing water, use `"stream_water":true` and `"alpha_mode":"blend"`. Point the surface tangents downstream and model the rapid's profile in the geometry. The linear `metallic_roughness` texture supplies optical transmission by depth (red), turbulence near rocks (green), shoreline coverage (blue) and the transition from a thin film to free flow (alpha). An RGB texture implies an alpha of 1. Bake depth and coverage against the riverbed and wet rocks in the same coordinate system as the water mesh. Flow follows scene time and works independently of an ocean.

Enable `stream_bank_probes` to use a sequence of upper-hemisphere bank reflection probes in `base_color`. Each probe uses the full image width and one quarter of that width in height. U covers the full azimuth from −π to π, from +X toward +Z. V runs from horizon to zenith. Alpha records visible sky fraction. RGB stores coverage-weighted diffuse bank radiance encoded in sRGB. The stream's U coordinate interpolates adjacent probe positions.

## Geometry and detail transitions

Set `--lod-fade off|bayer4|bayer8` for authored model transitions. `--lod-fade-seconds` accepts 0.05–2 seconds, with a default of 0.25 s. The editor and `render.set_lod_fade` expose the same controls. Omitting `seconds` in MCP retains the duration. Set **Detail AA** on a model or node to `coverage` or `off`. A node without an override inherits the model setting. Enable **Renderer → Output Pipeline → Vegetation AA** to smooth edges on marked surfaces when full-screen anti-aliasing and motion blur are off. This optional display filter defaults to off. The editor saves the checkbox with the scene.
