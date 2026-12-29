# Vulkan compute benchmarks

The graphics queue records the frame's compute and rendering passes in a
single command buffer. GPU skinning precedes TressFX. The cloud cache is
updated before voxel lighting, which produces radiance mip levels and probes
for scene rendering. The frame fence protects command buffer reuse.

For the optional `nane_groom_benchmark` target, `NANE_BENCH_RELIGHT=1`
enables animated sunlight, voxel GI and clustered local lights.
`NANE_BENCH_CLOUD_BAKE=1` additionally varies cloud cover and implies
relighting. It loads the trusted standard providers from the executable's
`plugins` directory and requires the gameplay host, weather and clouds.
These are stress tests. Each sun edit makes lighting due
even when frame rate exceeds the configured 120 Hz. Use the measured
radiance and cloud bake counts in the JSON to compare work between
runs, excluding warmup and capture. Use `NANE_TRESSFX_FIXED_STEP=1` and
`NANE_PROFILE_HAIR=1` for repeatable input and guide timings.

Other independent checks include `NANE_HIZ_BATCH=0` for per-level Hi-Z,
`NANE_TASK_SHADERS=0` for the mesh path without a task stage and
`NANE_STATIC_BATCHES=0` or `1` to disable or force compatible draw groups.

## Motion and Hi-Z history

Camera movement expands the depth query for the whole view. When a scene
instance moves or a skin pose changes, the renderer projects its previous
bounds into the depth image that supplied the pyramid. A 32×32 bitmap
protects those cells from occlusion for the current camera pass. Moved
instances skip historical depth at their destination. The scene, cluster,
meshlet and streamed surface paths share this protection. Shadow lists
continue to use their own light frustums.

Visibility packets track the pyramid generation across the two frame slots.
A new scene snapshot, a broken transform history or incompatible depth
disables reuse until fresh depth is available. Partial surface edits can
extend the bitmap on the GPU. If the renderer lacks previous bounds for
removed surface geometry, it retains the camera candidates for that frame.

Build the optional `nane_hiz_gpu_tests` target. From the engine root, run
`python -B tests/hiz_gpu_smoke.py build/windows-debug/bin/nane_hiz_gpu_tests.exe`.
The test creates a temporary foliage mesh and compares the first exposed
frame and settled frames against the same GPU visibility path with Hi-Z
disabled. Each RGB comparison uses 24,000 alpha-tested leaves with 100
triangles each. The test also repeats the reference to catch unstable pixels.
Use `--mesh` with `NANE_TASK_SHADERS=1` or `--clusters` to check
other paths. Inspect the reported active draws and groups on the device.

For timing, use the Release executable with `--profile` and repeat with
`--profile --open`. Each case warms up for 96 frames and measures 360 frames
at 1440×900 with 400 triangles per leaf (9.6 million total). The last case
moves an instance entirely outside the view.
Compare equal steps across builds. Motion can also invalidate shadow caches,
so the stationary frame is a visibility reference and has different costs.

### Local measurement on 2026-12-28

Windows x64 Release, Ryzen 7 9700X, Radeon RX 6800 (driver 32.0.21045.35002),
IMMEDIATE, AA off, dynamic shadows, fixed camera. A used the global motion
margin. B used the local mask. The table shows medians of three runs per
build in AB, BA, AB order. Rejections and triangle counts are frame averages
for the camera pass. Both builds rejected 21,256 instances at rest.

| Moving instance | Build | Rejected | Triangles | GPU ms (min–max) | FPS | 1% low |
|---|---|---:|---:|---:|---:|---:|
| 0.02 m | A | 20,320 | 1,472,036 | 2.088 (2.081–2.126) | 440 | 357 |
| 0.02 m | B | 21,224 | 1,110,436 | 2.046 (2.045–2.124) | 449 | 379 |
| 0.20 m | A | 0 | 9,600,036 | 3.145 (3.142–3.231) | 300 | 265 |
| 0.20 m | B | 21,224 | 1,110,436 | 2.040 (2.031–2.129) | 452 | 377 |
| 2 m | A | 0 | 9,600,036 | 3.172 (3.141–3.202) | 297 | 259 |
| 2 m | B | 21,232 | 1,107,236 | 2.040 (2.025–2.070) | 451 | 379 |
| 200 m offscreen | A | 0 | 9,600,024 | 3.158 (3.146–3.208) | 298 | 258 |
| 200 m offscreen | B | 21,256 | 1,097,624 | 2.041 (2.040–2.052) | 449 | 375 |
| 2 m open view | A | 0 | 9,600,012 | 3.391 (3.376–3.471) | 279 | 252 |
| 2 m open view | B | 0 | 9,600,012 | 3.374 (3.367–3.400) | 280 | 249 |

| 2 m step, median ms | CPU frame | Prepare | Fence | Acquire | Record | Submit | Present | Visibility | Geometry | Shadows | Post |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| A | 3.364 | .006 | .006 | .031 | .043 | .015 | 3.175 | .031 | 1.352 | 1.730 | .053 |
| B | 2.217 | .006 | .005 | .027 | .039 | .014 | 2.045 | .032 | .252 | 1.716 | .037 |
| A open | 3.584 | .006 | .005 | .030 | .041 | .014 | 3.399 | .031 | 1.562 | 1.731 | .062 |
| B open | 3.571 | .009 | .008 | .034 | .051 | .016 | 3.368 | .039 | 1.558 | 1.718 | .053 |

The open view spent an extra 0.0075 ms in GPU visibility. Total frame
times overlapped. The Balanced power plan, unlocked clocks and other
applications on the host limit the precision of small differences. These
are synthetic workloads measured with Vulkan timestamps. Hardware counters
were unavailable. Real scenes can have much less screen coverage by walls.
