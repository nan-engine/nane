# Geometry LOD and vegetation

Mesh LOD is the default. To switch a running editor, open **Renderer → Geometry LOD** and choose **Cluster LOD (CLOD)**. The editor rebuilds scene geometry and keeps the camera. The selection lasts for the editor session. Set `"cluster_lod": true` in the project manifest to start in CLOD. The renderer makes CLOD available when GPU visibility and its required device features are available.

**CLOD polygon reduction with distance** sets the maximum projected error from 0.1 to 8 pixels. Increasing it lets the renderer draw coarser clusters sooner. Mesh LOD uses its own thresholds. The game exposes the same slider under **Settings → Graphics**. To compare modes from the command line, use `--geometry-lod mesh` or `--geometry-lod cluster --cluster-error 5`.

CLOD builds a per-material hierarchy for eligible static opaque and alpha-masked meshes. GPU selection uses projected error and visibility for the camera and selects shadow geometry for each cascade. Skinned, tessellated and transparent geometry retain their existing rendering paths. For cutout foliage, coarse representatives sample the source alpha texture and preserve source UV footprints to retain crown coverage. Empty parts of a leaf card still reveal the background.

## Spherical tree impostors

Bake an asset with `nane_asset_lod_cooker cook-impostor ASSET_ROOT MODEL.naneasset.json`. The cooker samples eight azimuths and four elevations from LOD0. It writes color and opacity, object-space normals and surface depth, and material properties for lighting. Newly baked impostors respond to the current sun, sky and local lights. Re-bake older color-only impostors to supply this lighting data.

Enable **Renderer → Spherical tree impostors**, use **Settings → Graphics → Distant tree impostors** in the game, or pass `--spherical-impostors on`. Impostors work with both geometry modes. With LOD fading enabled, a tree hands off to its 20-triangle shell over a projected diameter of 54 to 42 pixels. With fading disabled, the switch occurs at 48 pixels.

## Inspecting triangles

The editor and game window titles show the current triangle count as `tris`. Press **F4** or enable **Wireframe (F4)** in Scene View to overlay the selected geometry. The overlay shares the visibility and depth of the color draw. Use `--wireframe` to start with it enabled on a device supporting non-solid fill.

## Planting presets

A `vegetation_preset` node groups a planting region, deterministic layer patches and reusable stands. The inspector exposes density, the seed, the center and size of the region, mask offsets and elliptical clearings. Stand definitions retain per-tree variation in scale and rotation. Editing or moving a preset updates instances from the stored seeds and takes part in scene undo and redo. A project can increase `scene_draw_capacity` from 100001 to 131072 when it needs extra visible material sections and impostor draw records.
