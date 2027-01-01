# Depth and shadow geometry

The project manifest accepts `"depth_geometry": "compact"` or `"depth_geometry": "shared"`.
Omitting the field selects `shared`, which keeps the material geometry as the only
vertex stream and avoids allocating the optional depth ranges. The editor, Play
and the standalone runtime use the same setting. Shipping preserves it.

Use `--depth-geometry compact` or `--depth-geometry shared` to override the
manifest for one process. Compare separate launches when measuring memory or
loading. No asset recook, project shader variant or change to the light setup
is required. The existing depth prepass, LOD and shadow policies still apply.

## Geometry and lifetime

At load time the model preparation worker remaps the indices of eligible
triangle meshes. It keeps index order, first index and count for every section,
LOD, cluster and extra light range. The material pass uses its original data.
The remap never changes the selected triangles or introduces a position error.

* Rigid models store XYZ as three 32-bit floats per unique position. Bitwise
  equality permits welding across UV, tangent and normal seams. The camera
  prepass and directional shadow map use the same position transforms as the
  regular position-only pipelines.
* Skinned models reuse the current pose buffer and store remapped indices only.
  Position, joint IDs and weights all participate in equality. The lowest
  matching index stays within the prefix processed by skinning, including
  when a coarser LOD draws only a subset of the model.
* Indices use 16 bits when every address fits, including vertex 65535. A
  skinned model uses the original vertex domain for this decision. Larger
  domains use 32 bits. An unchanged 32-bit pose topology needs no extra copy.

The optional data follows the original index ranges in the same GPU page.
The page is uploaded, refreshed, accounted for and retired with the source
model. Optional ranges are dropped as a unit if they would exceed the available
upload or device allocation budget. Mandatory geometry remains usable.

## Pass selection

Opaque indexed draws with final positions can use compact data in the camera
prepass, sun cascades, point and spot shadow maps. A custom vertex stage can
require the material layout. So can alpha coverage, wind, displacement and
morphs. These draws keep their required inputs. Mesh shader draws and HLOD
proxies keep their own topology. Mixed scenes can use all paths in one frame.

For compatible static camera batches the GPU uses a single visibility result,
prefix scan and draw count for both address layouts. Indirect commands differ
only in the base indices and vertex offsets. A mixed batch can keep drawing
from its material layout. Sun batches choose a single set of addresses and
retain their per-cascade visibility and moving-caster membership. Spot buckets
distinguish buffer ranges and index types even when two models share a page.

Hosts can set `VisibilitySettings::compact_depth` before loading assets. Turning
the flag off later selects the original ranges without invalidating the scene.
Turning it back on uses ranges already prepared. Models loaded in shared mode
need a refresh or a fresh load to acquire the extra data.

## Measuring the result

The editor state, runtime diagnostics and benchmark JSON expose
`depth_geometry_*` counters. The matching C++ values live in
`Renderer::mesh_shader_stats().depth`.

* `bytes` counts active model payload, including the subset `skin_bytes`.
  Reserved page slack and frame-local indirect buffers are separate.
  `referenced` counts distinct referenced source vertices and `positions`
  counts equivalence classes after welding. `models` and `narrow` count
  resident streams and streams using 16-bit indices.
* `camera_groups`, `sun_groups`, `point_groups` and `spot_groups` count
  recorded work, including groups that can later have an empty indirect
  draw. A light can submit the same group for several views. A cached
  view can submit zero groups.
* With `NANE_PROFILE_DEPTH=1` and Vulkan `pipelineStatisticsQuery` support,
  the renderer reads input assembly primitives and vertex shader invocations
  after the frame slot fence signals. `measured_passes` bit 0 marks valid
  camera counters and bit 1 marks valid sun counters. Compare `camera_vs`
  and `sun_vs` at equal `camera_primitives` and `sun_primitives` respectively.
  These measurements cover the whole recorded pass, including ordinary draws.
  They describe a completed submission, while group counts describe the current
  recording. Disable profiling for FPS comparisons.

Fewer vertex invocations can help a vertex-bound view. Extra payload, indirect
command writes and unchanged raster work can offset the gain. Use identical
camera, simulation, lighting, shadow cache state and output resolution for an
image comparison. Compare frame times with simulation running separately.
