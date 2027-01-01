# Rendering and environment

## Startup camera and lighting

A scene uses the `nane_scene` format. Choose a startup camera when saving a level. The editor and standalone runtime can load the scene's camera, lighting, tone mapper, fog and exposure. Use `diagnostic_hud: false` in the scene to hide the AA label during capture. Explicit CLI settings can override scene defaults.

A startup camera looks along its transformed local −Z axis. With no parent or roll, positive X rotation pitches up, Y = 0 looks along −Z and Y = 90° looks along −X. The fly camera preserves world +Y and clamps pitch to ±89°. Moving in the viewport leaves the authored camera transform intact. An explicit `--camera-z` selects the diagnostic camera.

Time of day is expressed in hours, world lengths in meters and day length in real seconds. The dynamic lighting path supports cascaded sun shadows and voxel GI. Use `--day-cycle off` to hold the sun still for lighting work. `--shadow-resolution` sets the side of the entire atlas to 1024, 2048, 4096 or 8192. Check support on the target device.

```bat
scripts\run_windows.cmd --lighting dynamic --gi voxel --day-length 600
scripts\run_windows.cmd --lighting-room --time-of-day 12 --day-cycle off --camera-z 4 --gi-extent 48
```

### Directional shadow coverage

Sun and moon shadows follow a one-second step in scene time. A warm cache refreshes the nearest pending cascade on each rendered frame. The farthest can retain its matching matrix and depth for up to three additional frames. A second tick or a clock jump flushes the remaining work. Losing camera coverage forces the affected cascades to update immediately. The rigid depth cache uses each cascade's actual projection while the shading clock advances continuously. Octahedral cards and relief surfaces derive their light direction from that projection. The renderer skips a rigid batch when all its instances lie outside the padded light frustum. Moving instances leave the rigid cache.

The static depth cache starts with full tiles. On a regular clock refresh it can restrict rigid depth to the current receiver rectangle. A camera turn, new receiver or viewport change that escapes the resident area repopulates the full tile before the next sample. When moving casters reuse that cache, the renderer projects the visible receiver slice into the light's coordinate system. The depth restore and the moving draws use the same rectangle, including the cascade blend, camera jitter and PCF footprint. Each live atlas tracks the area tested for moving casters, even when a tile only holds rigid depth. Entering an uncovered area refreshes the tile even if the light projection stays fixed. Casters behind the camera can still shadow the view.

Sun and spot shadows restore rigid depth by fetching the corresponding atlas texel and writing it in the same rendering pass as the moving casters. Once the last mover leaves a sun tile, the restore covers the entire resident area so subsequent frames can reuse it. The optional sun cache takes one extra depth atlas at the selected resolution. Allocation uses the device-local memory budget. If it fails, direct rendering at the requested resolution continues until the next scene or atlas recreation.

The CPU tests moving draw bounds against the rectangle in light space. GPU visibility uses the same planes for instances and skinning when the rigid depths are ready. During a rigid refresh both the CPU and GPU keep the full depth interval along the light direction for the resident rectangle. The renderer measures LOD against the original projection in both cases.

The rectangle expands for falling snow and for the maximum radius of sprites that sample sunlight at their center. Scenes with impostor atlases retain full tiles because reconstructed surfaces may sample beyond the camera frustum. Set `NANE_SUN_SHADOW_CROP=0` to compare full-tile updates. Both modes use the configured resolution, identical cascade splits and the same filter.

The GPU selects shadow detail in shadow texels. Per-object detail scales above one can increase caster detail. Lower camera scales retain the normal shadow error budget to keep adjacent parts together.

By default the sun uses the original mesh ranges selected for each cascade. Set `NANE_SKIN_SHADOW_LOD=1` before launching to test simplified silhouettes on content with expensive skinned LODs. For opaque skinned meshes, the outer three cascades can then reuse the simplified index range used by spot shadows. The nearest cascade always retains its selected mesh. A replacement must save triangles, fit the projected error budget and use only vertices present in the current skinning dispatch. The error estimate uses the rest pose, so check animated silhouettes when testing new rigs. The original selection also stays in effect for LOD0, objects with a restricted maximum LOD, masked surfaces, strands and relief materials. Camera geometry and skin weights stay unchanged.

This option affects directional shadows only. It uses GPU visibility and the scene's LOD settings. CPU visibility retains its original draws. Compare identical animated views with the option off and on. Efficient cooked LODs can leave little work for the extra simplification to save.

Open opaque surfaces in the depth-only pass block directional light from both sides. On devices with `VK_EXT_conservative_rasterization`, these sheets also cover partially intersected shadow texels. This can widen a silhouette slightly. Skinned meshes and wind-driven vegetation retain ordinary sample coverage to limit the cost of animation. Other devices use ordinary sample coverage throughout and may show narrow gaps. Masked and transparent surfaces keep their own coverage rules.

When comparing clear and overcast scenes, check `gpu_shadow_ms` in `debug.get_metrics` separately from GI. A fully opaque cloud layer can skip the directional atlas altogether. Use `scripts/compile_shaders_windows.ps1 -SunShadowOnly` to rebuild the directional visibility, card and relief variants.

### Geographic daylight

Set `solar_day` in `project.naneproject.json` to use the same local calendar day in the editor, Play and the packaged game. Restart the project after editing the manifest.

```json
{
  "solar_day": {
    "latitude": 52.52,
    "longitude": 13.405,
    "utc_offset_hours": 1,
    "date": "2000-02-15"
  }
}
```

Latitude is positive north and longitude is positive east, in degrees. Supply the civil UTC offset in hours for the chosen date, including any summer time adjustment. Dates range from 1800 through 2200. The [US Naval Observatory solar equations](https://aa.usno.navy.mil/faq/sun_approx) give the declination and equation of time at local mean noon. These stay fixed through the repeating day. Changing the length of the day only changes the speed of the clock.

In dynamic lighting, `weather.get` reports `current_sun.solar_noon` in local decimal hours, geometric `elevation` in degrees, and `bearing` clockwise from north. The sun, directional shadows, moon, stars and night-only lights share the same solar track. Night-only lights turn on when the sun's center drops below the geometric horizon.

At sunrise and sunset, the sky, fog and direct light respond to the coverage and optical density of the cloud layer above the camera. The estimate follows moving fronts and rain buildup. Individual gaps and cloud shadows are resolved by the volume shaders.

### Diffuse daylight

Dynamic lighting evaluates a sky and ground hemisphere for each surface normal. Upright surfaces receive horizon light and a warm estimate of light reflected by sunlit ground. The ground estimate follows the directional light and fades out when sky intensity reaches zero. This changes the light on materials without changing the visible sky, exposure or tone mapper.

With voxel GI off, surfaces outside baked probe volumes use this open-air estimate. It has no information about nearby walls or roofs. With voxel GI on, the renderer weights the sky by directional visibility and adds reflected radiance. Each probe reuses its six directional samples to estimate additional diffuse bounces, including partial sky openings in narrow streets. `gi_strength` scales the combined indirect light, so zero strength and disabling voxel GI yield different results.

To reduce light leaks, each probe checks up to 16 cells overhead and tests the width of the first solid layer seen from above. Under broad cover it also checks eight paths leading sideways and then up, using the first reduced mip of the radiance volume. Open sides of an arcade or gaps in a canopy relax the extra roof occlusion while the traced cones still determine visibility. Enclosed areas retain the roof correction for diffuse lighting and reflections. The finite search can miss narrow openings, sloped roofs or ceilings beyond the probe halo.

### Moving surfaces in voxel GI

The first runtime transform binding marks an instance as mobile, even when it starts at its authored pose. A new generation or a scene reset clears that state. The renderer evaluates the scaled bounds of each mobile submesh independently for every cascade. For skinned meshes it uses the rest geometry stored in the GI cache when its bounds are available. Animation travel still counts for visibility culling. A submesh contributes if it spans at least one probe interval on all three axes, or two probe intervals on two axes. The second condition keeps broad thin occluders such as moving walls. A rigid rotation preserves these measurements.

Smaller mobile surfaces still receive indirect light and render direct shadows. Omitting their contribution avoids sampling a stale, coarse representation of the object itself. The tradeoff is less indirect occlusion and color bleeding from those surfaces. The previous contribution is invalidated when ownership or scale changes. Static surfaces keep their usual coverage test. No change to the solar clock or background queue is required.

### Directional SSILVB (experimental)

Enable **Directional SSILVB (experimental)** with voxel indirect lighting or launch with `--gi voxel --ssilvb on`. The default is off. Scenes store the switch in `lighting.ssilvb`. The optional boolean `ssilvb` in MCP `lighting.set` can change it live. The pass requires active voxel GI, positive GI strength, sampled depth, HDR blending and sufficient descriptor capacity. Unsupported devices retain the voxel result.

Screen-space indirect lighting with visibility bitmasks gathers current HDR and depth at half width and height. Two slices each track 32 angular sectors. Each newly occupied sector contributes to the signed X, Y and Z probe weights according to the sample direction. The gather estimates the difference between the local bounce and the blocked probe light. A depth-aware 3×3 filter applies a bounded relative correction before antialiasing. Geometry outside the screen remains represented by the voxel probes.

Forward HDR includes direct light and highlights. The correction approximates diffuse response and cannot brighten a completely black channel. Thin surfaces, silhouettes and high-frequency relief can produce speckling or flicker. The pass uses no history.

For an A/B test, keep the scene, camera, lighting, exposure and resolution fixed and toggle only `--ssilvb off` and `--ssilvb on`. The benchmark field `ssilvb` reports the setting. `average_gpu_ssilvb_ms` measures the gather and resolve together inside postprocess. A skipped pass costs zero recorded time. Compare total GPU frame time with `--gi off` separately to estimate the combined frame impact. Background compute can overlap graphics.

### Voxel GI distance

Enable **Voxel indirect lighting** and use **GI distance** to set the camera cutoff in metres. The setting is stored as `lighting.gi_distance`. Zero or a missing field selects the full automatic range. The command line accepts `--gi-distance 0..1536`. The runtime MCP command `lighting.set` accepts the same optional `gi_distance` value. Check `gi_effective_distance` and `gi_ready_cascades` in the lighting section of `debug.get_state`.

`gi_extent` remains the width of the near grid. Five nested grids use voxel sizes of 1, 2, 4, 8 and 16 times `gi_extent / 64`. Each level blends into the next between 12 and 24 cells from the common focus. The outermost level fades to open sky between 16 and 24 cells. Forward shading and SSILVB use the same weights. The final camera fade spans the last 20% of the selected range. The cutoff is limited to six times `gi_extent`. With a 54 m near grid, cells grow from 0.844 m to 13.5 m and the automatic cutoff is 324 m. Shorter ranges and compact scenes can skip unused levels.

Each level retains its own geometry and directional probes. The renderer shares a staging volume, a radiance volume and the scene triangle budget across levels. The two finest levels use full vegetation meshes. Coarser levels use the first cooked LOD with at most a quarter of the original indices, falling back to the full mesh. Adjacent levels only share aligned blocks when they use the same source meshes. This keeps a tree's silhouette consistent as the overlap moves.

On coarser grids, horizontal cone traces slope slightly upward to reduce self-occlusion by the ground. Beyond the reach of the finest trace, partially covered samples receive less weight. Thin objects can therefore cast a lighter indirect shadow at long range. The closest sample and fully opaque blockers keep their full weight.

Camera motion can trigger an eight-cell scroll up to two cells early on each axis. The renderer estimates velocity from the focus path and looks ahead by one update interval plus two frames, capped at 125 ms. Reversing direction discards the previous velocity on that axis. The blend still follows the current focus. A level becomes visible only after a complete update. Loading large scenes or moving the camera beyond the current grids can take multiple frames. Sun and sky changes refresh distant levels less frequently.

**Inspecting SVOGI**. With dynamic voxel GI enabled, use **Renderer > SVOGI debug** or press **F12** in the editor or a development game. The shortcut respects existing F12 action bindings. **Shift+F12** cycles through Auto and C1 to C5. **Ctrl+F12** exits immediately. These settings are temporary and leave the scene unchanged.

| F12 view | Auto | Isolated cascade |
| --- | --- | --- |
| Grid | Voxel edges on visible surfaces, blended by GI weight. White lines mark eight-cell bricks. | The inner 64-cell grid of the selected level. |
| Cascades | Surface blend weights including the distance fade. Dark shading indicates little or no voxel contribution. | Only the selected level's weighted contribution. |
| Voxels | Occupied geometry cells, switching at the midpoint of each overlap. | The complete 128-cell resident bank, including its outer margin. |
| Off | Normal display | Clears the selection |

The scale shows each cell edge in metres. Grey indicates an inactive or unpublished level. A white dot briefly marks a published grid changing origin. Check **Cascades** while driving to distinguish a smooth blend from a grid scroll. The colors indicate sampling weights independently of scene brightness. **Voxels** reads the committed geometry before light propagation and skips solids enclosing the camera. It temporarily runs GI on the graphics queue to avoid concurrent writes. Switching queues may briefly pause rendering and repopulate the grids.

For automation, `render.set_voxel_debug` accepts `mode` (`off`, `grid`, `cascades`, `voxels`) and optional `cascade` (0 for Auto or 1 to 5). Use `scripts/compile_shaders_windows.ps1 -VoxelGiOnly` to rebuild the inspector and geometry kernels.

**Atmospheric fog** uses `color` as a daylight tint. The sky and the active directional light (Sun or Moon) determine its brightness and hue. With no incoming light the fog still obscures distant surfaces. The separate `sun_scattering` control adds shadowed directional scattering. Local lamps do not brighten the entire fog layer.

In **Renderer → Atmospheric fog**, set **Fog start distance** closer than the objects casting the shafts and increase **Sun scattering**. The light follows the shadow maps of the active directional light. **Sun directionality** (`sun_directionality`, integer 0–90) sets the Henyey–Greenstein asymmetry in percent. At zero, light scatters equally in every direction. Higher values concentrate light toward the sun and keep off-axis views clear. The default is 62. **Filter light shafts** (`filter_light_shafts`, off by default) blends nearby low-resolution traces at similar depths, trading some sharpness in thin beams for less grain and fewer full-resolution shadow lookups. Use `--fog-sun-directionality` and `--fog-filter-shafts on|off` for launch overrides. The extinction controls are `density`, `height_falloff`, `base_height`, `start_distance`, `maximum_distance` and `maximum_opacity`.

Blowing snow uses local wind, streaks and shelter intersections in the first 180 m. In a blizzard a second, distance-dependent layer carries the haze to the horizon. It fades on steep rays and in light snowfall. The renderer smooths abrupt changes to snow or fog over 0.35 s of presentation time. Distant surfaces rejoin the camera draw list before they can show through. A bounded fog opacity can still leave distant objects visible. Directional fog shafts and rain can require scene depth and prevent rejection. See [Weather visibility](GEOMETRY_LOD.md#weather-visibility).

Use fixed exposure for repeatable screenshots. Emissive materials accept linear HDR RGB factors and an optional sRGB texture. [Emission and scene exposure](MATERIAL_EMISSION.md)

## Anti-aliasing and motion blur

In the runtime, **F6** cycles supported methods and **F7/F8** adjust quality. Select `--aa off`, `smaa`, `msaa2x`, `msaa4x` or `fsr3` at launch. SMAA supports spatial `--smaa-mode 1x` and temporal `t2x`. Example settings are `--aa smaa --smaa-mode t2x --smaa-quality ultra` or `--aa fsr3 --fsr-quality quality`. Inspect `debug.get_capabilities` for available sample counts, resolve policy and temporal support.

The MCP command `render.set_motion_blur` accepts mode, quality, shutter, angle, maximum radius and fade range. Modes are off, camera, objects and all. Quality selects 8 or 16 taps. Set the angle from 0–360° and the radius from 1–64 px. Two zero fade distances disable camera fade. Blur supports AA Off, SMAA 1x and FSR Native. Check requested and actual settings in the returned state.

## Baked diffuse probe volume

A scene can store one room-sized `baked_probe_volume` alongside `lighting`. Set `lighting.voxel_gi` to `false` to use it. Toggle **Baked light probe volume** in the editor lighting panel to compare the same view. Opaque, skinned and hair materials sample diffuse irradiance at the shaded world position. Direct lights, shadow maps and specular reflections retain their own lighting paths.

`minimum` and `maximum` are XYZ bounds in metres. An optional `anchor` node UUID makes the bounds and lighting directions follow the node at runtime. With no anchor, the bounds use world coordinates. `dimensions` contains at least two cells on each axis and at most 256 cells in total. `samples` contains one record per cell centre, X varying fastest, then Y, then Z. Each record contains four linear irradiance coefficients (constant, X, Y, Z) for red, then green, then blue. The renderer interpolates within the box and uses the scene ambient outside it. Bake a volume within one connected space to keep probes on opposite sides of a partition separate.

## Weather and water

Open **Window → Weather**. **Enable cloud layer** controls cloud visibility. **Preview weather in Edit** advances the weather simulation. Switching it off freezes clouds and cloud shadows at their current position. Vegetation can still sway in Edit. Changing parameters updates the view. Save the scene to author weather for Play and the standalone game. Play starts at the authored weather phase. Pause holds it. Stop restores the editor snapshot. The day clock is independent.

| Control | Effect |
| --- | --- |
| Coverage and Density | Fraction of sky and optical thickness. Try coverage 1 and density 2 for overcast. |
| Initial cloud gradient and Gradient heading | Contrast between the cloudy and clear sides, and the direction toward clear sky. 0° is +X and 90° is +Z. |
| Start offset and Center start at camera | Distance of the front from the origin along its heading. The button places it over the camera. |
| Gradient width and Edge blending | Width in meters and softness within that width. Edge blending defaults to 75%. |
| Base altitude and Layer thickness | Vertical position and depth in meters. The camera can enter the layer. |
| Varied formations and Variation range | Fraction of formations with individual variation and the maximum variation in size and density. |
| Wind heading and Wind speed | 0° points along +X and 90° along +Z. Speed in m/s also drives [vegetation](GEOMETRY_LOD.md#wind-across-lods). Zero stops cloud drift and returns vegetation to rest. |
| Shadow strength and Transition | Attenuation of direct sunlight and time in seconds to reach the target settings. |

For a half-cloudy sky, raise the initial gradient, place its center at the camera and orient the heading toward clear sky. Set wind and preview the front crossing the camera. Use **Rain enabled** or the **Drizzle** and **Downpour** presets for precipitation. Intensity changes droplet count, rain haze and sound. Set fall speed, splashes and volume separately. A solid box collider following a roof shelters the area beneath it. The runtime accounts for up to eight nearby shelters and dries wet surfaces over time.

**Rain buildup** thickens, darkens and lowers storm clouds. **Storm enabled in scene** saves automatic lightning. **Start simulation** and **Stop simulation** audition the effect. Set discharge interval (2–120 s), flash strength, thunder volume and duration. Thunder uses the SFX bus and travels from the discharge at 343 m/s. [Thunder credits](../LICENSES/thunder.txt) · [Rain credits](../LICENSES/rain.txt)

An ocean node stores its surface settings. Scene weather stores the sea state. Adjust calm and storm appearance, waves, foam and sound in the water controls. Local lakes, rivers and streams can coexist with the ocean. Set `ocean.shore_reflections` (0–1) to blend in screen-space reflections of visible shores and objects.

An optional scene-level `ocean_bathymetry` object supplies a static map of the bed for one coastal area. Set `origin_xz` to the minimum world X and Z in metres, `size_xz` to the two positive map spans, and `datum_y` to the world elevation used as zero. Store 64 × 64 signed integer elevations in `samples_cm`, measured in centimetres relative to that datum. The first and last samples lie on the edges of the rectangle. X varies fastest, followed by increasing Z. Bake these samples from the beach mesh in world coordinates. The water uses the local water column for transmission and crest foam and blends into the ocean node's offshore depth across the outer cell. Moving the sea level changes the water column over the same bed.

The editor and game accept partial `weather.set` updates. To bring in a storm over eight seconds, send the following arguments.

```json
{"sea_state":1,"transition_seconds":8,"ocean":{"foam":0.9,"sound_volume":0.8},"rain":{"enabled":true,"intensity":1,"fall_speed":12,"splashes":1,"volume":0.8}}
```

Read `weather.get` for targets, current cloud and sea state, current rain and surface wetness. Native modules can update `SceneDocument::weather`.

### Moon

Open **Window → Weather → Moon** and enable **Show moon**. Select **Full**, set **Hour** to 20 and click **Look at moon** to turn the edit camera toward the rising moon. Enable **Advance time** to watch it cross the sky. The starter and empty templates enable the moon. Existing scenes without moon settings retain their original lighting.

| Control | Range and effect |
| --- | --- |
| Phase | Sets the orbital angle from the sun. 0 and 1 are new moon, 0.25 is first quarter, 0.5 is full and 0.75 is last quarter. Changing phase moves the moon even when time is stopped. |
| Diameter | Angular diameter from 0.1° to 45°. Try 0.5° for a small disc or 3.5° for the template size. |
| Intensity and Moon color | Brightness from 0 to 16 and linear RGB channels from 0 to 1. Zero intensity hides the disc and removes its light. |
| Azimuth and Elevation | Read-only position. Azimuth runs from 0° along +X through 90° along +Z to 360°. Elevation is the angle above the horizon. |

Projects without `solar_day` use the original repeating equatorial day in local solar time. +X is east and −Z is north. The moon follows the ecliptic with a fixed phase until you change it. There is no monthly progression. The full moon is opposite the sun and rises at sunset. First quarter is highest in the evening and last quarter in the morning. The illuminated side always faces the sun, including below the horizon. Diameter, color and intensity remain independent of orbital position.

In dynamic lighting the moon takes over directional shadows after sunset, with strength weighted by phase and altitude. Cloud cover can hide the disc. The legacy panorama has a fixed sun and no running day clock. Changing **Hour** switches to dynamic lighting.

For a pale blue waxing moon, send this partial update to `weather.set` in the editor or game.

```json
{"hour":19,"moon":{"enabled":true,"phase":0.16,"diameter_degrees":5,"intensity":1.2,"color":[0.72,0.85,1]},"transition_seconds":0}
```

`weather.get` reports the target in `moon` and the live settings in `current_moon`. While enabled, the latter includes the computed `azimuth`, `elevation` and `illuminated_fraction`. Timed phase changes take the shortest arc. Old scenes load without their manual coordinates. New scene saves omit them and `weather.set` rejects them.

### Stars and the Milky Way

In **Window → Weather**, set **Hour** to 22, select **New** under **Moon** and clear the clouds and precipitation. Look southeast, about 24° above the horizon (engine azimuth 32°). With **Advance time** enabled, the galactic center climbs toward the south and reaches about 61° elevation at 02:10. The following command sets up the same view conditions in a scene with clear air.

```json
{"hour":22,"cycle":false,"transition_seconds":0,"moon":{"enabled":true,"phase":0},"clouds":{"enabled":false},"rain":{"enabled":false},"snow":{"enabled":false}}
```

The star field rotates around the local celestial pole with the Sun and Moon. Its orientation uses the [ICRS to Galactic rotation from ESA](https://gea.esac.esa.int/archive/documentation/GDR4/Data_processing/chap_cu3ast/sec_cu3ast_intro_tansforms.html). Individual stars, dust lanes and the glow of unresolved stars are procedural. The same sky repeats each day without seasonal drift.

The brightest stars appear first during twilight. The band reaches full contrast when the Sun is [18° below the horizon](https://aa.usno.navy.mil/faq/RST_defs). Moonlight reduces contrast according to the Moon's phase, altitude, brightness, color and angular separation from the view. A high full moon at default brightness washes out the band. Clouds block the sky along each sight line, and heavy rain or snow hides the stars.

Stars and the Milky Way add a faint diffuse light to the dynamic sky. The renderer estimates their combined contribution across the hemisphere. Cloud coverage, density and precipitation reduce it. **Sky light intensity** scales all skylight on surfaces and in fog.

**Window → Weather → Time of day → Starlight** is on by default. Turn it off to remove just the stellar contribution from surfaces and fog. The stars, Milky Way, base sky lighting and Moon remain in place. Three sliders in the same panel are saved with the scene. Each defaults to 100% in older scenes.

- **Starlight intensity** scales the stellar contribution to surfaces and fog when Starlight is on.
- **Star brightness** scales the points of light in the sky.
- **Milky Way** controls the galactic band. Set it to zero to keep individual stars over a brightly lit city.

A `weather.set` patch such as `{"starlight_percent":65,"star_brightness_percent":15,"milky_way_percent":0}` takes effect immediately and preserves ongoing weather transitions. Each value is an integer from 0 to 100.

## Particles

Choose **Scene → Add particle emitter**, then **Inspector → VFX emitter → Apply preset**. Fire uses elongated additive sprites. Smoke uses spread, turbulence and an end-radius multiplier. Lightning follows local +Y and supports length, jitter, branching and flash interval. Use the node transform for direction and world meters for size. A fire and a smoke emitter grouped under a common parent can be saved as a prefab.

A game module may call `GameplayUpdateContext::emit_particle_burst` once per event. The call copies settings and world transform, returns success, and releases the effect after its lifetime. The runtime supports 64 simultaneous GPU bursts in addition to 256 visible scene VFX nodes. To preview the presets, run `nane.exe --render-fixture particle-gallery --no-audio`.
