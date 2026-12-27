# Paint a terrain or an imported surface

## Editor

Open **Terrain brushes and spline meshes**, select **New terrain** or **Edit selected terrain**, then set **Brush** to **Paint**. Each RGBA channel stores a separate layer weight. Choose a channel and adjust **Brush radius**, **Paint flow** and **Brush hardness**. The square canvas previews tints and slopes. The baked model shows the actual PBR textures. Sculpting and painting use independent grids.

1. Import the layer textures through **Assets → Import**. Set **Image usage** to **Base color**, **Normal** or **Metallic and roughness**. Select each resulting `.nanetexture.json` and click **Use selected** beside its map in the brush panel.
2. Set **Layer tint** to white to reproduce the source albedo unchanged. Choose **UV repeats** per layer. The three **ORM values** set occlusion, roughness and metallic when there is no map. With an ORM map the controls multiply its channels.
3. Choose the output resolution based on the texel density needed for the patch. Use **Surface layer** to select the project's surface response. Paint on the canvas.
4. Use **Bake terrain** to publish geometry, the material, textures and a brush recipe. Reopen a placed terrain with **Edit selected terrain**. Older cell IDs are converted to editable weights at their original cell centers.
5. For an existing mesh, use **Bake material**. In Assets, right-click the model and choose **Edit model slots...**. Add a material slot for the original submesh material index, choose the generated `paint_<id>/blend.nanematerial.json` and use **Save and apply**. To resume painting, select this material and click **Load paint material**. A new bake produces a new package. Update the binding to use it.

The imported surface needs continuous UVs in the unit square for the painted region. Overlapping UVs share paint. The map clamps at the border. The brush edits UV space, so UV distortion and seams follow the imported model. A project can generate its own mask in the same layout.

## Project workflow

Use the Windows content cooker from the engine root with a project asset root, a JSON recipe and a new package name relative to that root. Existing packages are preserved. The names `materials` and `textures` have special path resolution and cannot be the final directory name.

```powershell
& .\build\windows-release\bin\nane_content_cooker.exe --paint-material C:\Example\assets C:\Example\ground.json surfaces/ground
```

This complete recipe needs no input files. It uses a 2 × 2 mask to blend three tints.

```json
{
  "version": 1,
  "layers": [
    {"tint":[0.1,0.25,0.08]},
    {"tint":[0.54,0.37,0.18]},
    {"tint":[0.09,0.12,0.03]}
  ],
  "width": 2, "height": 2,
  "weights": [255,0,0,0, 0,255,0,0, 0,0,255,0, 0,210,45,0],
  "output_width": 384, "output_height": 256,
  "surface_layer": 4
}
```

For a project mask, replace the array with `"weights":"maps/ground.nanetexture.json"`. Import it as **Other data (linear)**. Dimensions come from the texture. Alternatively supply four bytes per texel, left to right and top to bottom, with `width` and `height`. The fourth channel represents a layer, so supply explicit alpha weights when using all four. Unused channels are ignored. The baker filters weights bilinearly and normalizes them. Zero total weight selects layer one.

Replace any layer in the example with a texture set. Paths are relative to the project asset root.

```json
{
  "base_color": "maps/loam_color.nanetexture.json",
  "normal": "maps/loam_normal.nanetexture.json",
  "metallic_roughness": "maps/loam_orm.nanetexture.json",
  "repeats": [8,8],
  "tint": [1,1,1],
  "orm": [1,1,1]
}
```

The baker wraps layer UVs, converts sRGB albedo to linear RGB before blending, normalizes the blended tangent-space normal and interpolates linear ORM. Missing maps default to white, a flat normal and ORM values of `[1,0.9,0]`. Use one to four layers. Dimensions range from 1 to 4096 per side and output dimensions default to the mask size. The recipe limit is 2 MiB. Layer maps share a 256 MiB decoded RGBA8 budget. Use a texture reference for large masks.

## Output and runtime

- `blend.nanematerial.json` references the standard `paint_color`, `paint_normal` and `paint_orm` textures. The renderer filters these maps across the mesh independently of triangle boundaries. A [model binding](PROJECT_BINDINGS.md#replace-or-add-animation-material-and-texture-slots) can point at this material.
- `paint_weights.nanetexture.json` exposes the mask as linear data. A standalone package contains `paint.studio.json`. A terrain contains `terrain.studio.json` with heights and a nested paint recipe. The cooker accepts either JSON document. In a loose standalone package the recipe references the mask texture. In binary Dev, brush masks up to 256 × 256 RGBA texels are also stored verbatim in the recipe. For larger masks keep the original source for lossless editing, since cooked textures can use block compression.
- `surface_layer` is a single material tag. Zero skips the project surface hook. Values from 1 to 255 pass the blended PBR inputs through [project surface shading](ENGINE_GAMEPLAY_API.md). Snow geometry and its updates remain independent. Changing a mask or a layer requires a new bake. This path uses the existing shader interface and has no live mask sampler. Texture detail is limited by the baked resolution, so split very large areas into UV patches if needed.

Native authoring tools linked with `nane_asset_import` can use [TerrainPaint](../src/terrain_paint.hpp), `read_terrain_paint`, `publish_terrain_material` and `load_terrain_material` directly. A project controls the sources, layer order, mask generation, response tag and material binding.
