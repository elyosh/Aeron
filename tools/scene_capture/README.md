# scene_capture

Renders fixed scenes through Aeron's renderer to capture images (motion blur,
bloom, game scenes), compare them with references, and benchmark rendering.

## Build and run

From the OpenXWA root, with a Release build:

```sh
cmake --build cmake-build-release --target scene_capture
./cmake-build-release/scene_capture aeron/tools/scene_capture/presets/bloom.yaml
./cmake-build-release/scene_capture benchmark aeron/tools/scene_capture/presets/benchmark.yaml
```

Standalone Aeron: configure with `-DAERON_BUILD_SCENE_CAPTURE=ON`, then build
the `scene_capture` target.

- The YAML path, `asset_root` and `output_dir` are relative to the working
  directory, not to the YAML file.
- Captures never overwrite: use a new `output_dir` for each run.
- Unknown keys are rejected. Start from a preset.

## Presets

| Preset | Scene |
|---|---|
| `motion-blur.yaml` | Moving cuboids, with a motion-blur reference. |
| `bloom-motion.yaml` | Bright moving cuboids, with bloom and a motion-blur reference. |
| `bloom.yaml` | Static HDR chart for bloom measurements. |
| `models.yaml` | Motion blur on OPT models. |
| `benchmark.yaml` | Repeating 30-frame scene with timing settings. |
| `flight-benchmark.yaml` | Cockpit view of a game flight scene. |
| `bolts-benchmark.yaml` | The same scene with 1000 laser bolts and torpedoes. |
| `flight-sun.yaml` | The same scene with a procedural sun and its lens flare, with the game's default flare elements. |
| `asteroids.yaml` | An asteroid field from about 150 m to 5 km away, to compare asteroid materials. |
| `lod-ships.yaml` | Six kinds of craft at radii from 60 to 2.5 px, in front of the lit hull of a Super Star Destroyer, to check levels of detail against a bright background. Needs the TFTC-R models. `lod_ships_scene.py` writes it. |
| `shadow-casters.yaml` | A battle above a Super Star Destroyer, with shadows on its hull from 2 to 17 km away, to tune the culling of small objects and shadow casters. Needs the TFTC-R models. `shadow_casters_scene.py` writes it and can change the camera, the number of ships or the seed. |
| `particles-sixway.yaml`, `particles-small.yaml` | 2,000 copies of a six-way explosion, about 40 pixels wide at 3108 × 1748, drawn as six-way sprites and as particles, to compare their cost and their look. Put `game_explosion_1.yaml` and its textures in `captures/flipbooks`, or change `dir`. |
| `hangar-lights.yaml` | Hangar lit by point lights; `hangar-tubes.yaml` and `hangar-one-sided.yaml` use tube lights. |
| `hangar-probes.yaml`, `flight-probes.yaml` | Scenes with environment probes. Build the test probes first with `probe_bakes.py --baker <build dir>/environment_bake --out captures/probe-assets`. |
| `anim-example.yaml`, `anim-example-target.yaml` | The animated-material example. Build its assets first with `tools/gltf_cook/example/build.sh <build dir> captures/anim-example-assets`. |

Presets that use game models need `asset_root` set to your game data.

## Settings

| Setting | Meaning |
|---|---|
| `width`, `height` | Image size in pixels. |
| `frames`, `fps` | Number of camera poses and the time between them. |
| `pan_degrees_per_second`, `pan_direction_degrees` | Camera turn speed and direction (0 = yaw). |
| `quality` | Motion blur: 0 off, 1 Low, 2 High. |
| `shutter` | Exposure time, `shutter × 32 ms` (0 to 1). |
| `reference_samples` | Sub-frames averaged for the motion-blur reference (0 = none, max 256). |
| `msaa_samples` | 1, 2, 4 or 8 (default 2). |
| `views` | 1 (default), 2 or 3. With 2, each frame is rendered into the two eyes of a stereo pair, 64 mm apart. With 3, it is rendered into the left, centre and right screens of a surround setup (screens 0.6 m wide, 0.7 m away, the side screens turned by 45 degrees). Each view is `width` by `height`, and is saved as `frame_NNN_viewK`. Each view is then rendered again alone, with the same camera, as `frame_NNN_viewK_alone`, and `frame_NNN_viewK_metrics.yaml` says how much the two differ. They are identical unless the scene has shadows, which are fitted to all the views together. It can't be used with `reference_samples`, bloom, benchmarks or temporal upscaling. |
| `fixture` | `shapes` (default) or `bloom_chart`. |
| `models`, `asset_root` | OPT or `.glb` models replacing the cuboids, and the folder they are read from. |
| `effect_dir`, `time` | Material animation: the effects folder under `asset_root` (`mod/flight/effects`) and the start time in seconds. The fog's drifting clouds also start at `time`. |
| `anim` | Material animation state of every instance: `{ damage_stage, energy, state_mask, seed, energy_start, onset }`. Needs `effect_dir`. |
| `blast_mark` | `{ image, center, size }`: a blast mark on the first model (not with `game_scene`). Needs `effect_dir`. |
| `cull` | `none` (default), `front` or `back`. Use `back` for game models. |
| `backface_fill` | `true` (default) or `false`. |
| `screen_test` | `{ eye, yaw_degrees, pitch_degrees, display_strength }`: shows the first model from that point with test images on its screens. `display_strength` (default 1) multiplies what the screens show, and so the light that they cast; 0 makes them dark. |
| `emissive_scale` | Emission multiplier (default 1). |
| `bloom` | `{ intensity, kernel }` (kernel 1 or 4). Omit to disable bloom. |
| `exposure_ev100` | Camera exposure in EV100, for scene values in W/m² at 683 lm/W (default 9.153, which shows a scene value of 1 as 1). |
| `tonemap` | `agx` (default) or `aces`. |
| `agx_highlight` | `{ saturation, ev_start, ev_end, hue }`: the AgX saturation of very bright pixels, reached at `ev_end` EV of scene luminance (0 = white), from the punchy saturation at `ev_start`; `hue` (0 to 1, default 0) is how much of them keeps its hue over the same ramp. Omit it to keep the renderer's default. |
| `vertical_fov_degrees` | The camera's vertical field of view (default 60). |
| `volume_effects` | Explosions (`aeron/scene/volume_effect.h`): `{ explosions, sun, resolution, alone }`. `explosions` makes up to 2048 `{ dir, name, time, position, rotation, scale, smoke_lighting, play }`, with their copies: the pack `name.yaml` and `name.volume` in folder `dir` (explosions with the same pack share one copy), shown at stored frame `time` (with `play: true`, it plays from there at the pack's rate as the capture's time goes on, looping), its simulation origin at `position` (camera axes, scene units), turned by `rotation` (a quaternion w, x, y, z, from the volume's axes to the camera's; default none), `scale` scene units per metre of the simulation (default 1), and `smoke_lighting` (default 1). With `sixway: true`, the explosion is a six-way flipbook (`aeron/scene/sixway_flipbook.h`) instead: `name.yaml` and its textures in `dir`, in another folder than the packs, `time` in seconds (with `play: true`, it plays from there as the capture's time goes on, looping over its duration), drawn as a sprite facing the camera, `scale` scene units per metre wide as its pictures, turned by `roll` degrees; `rotation` doesn't apply. A six-way explosion can change its look (`AeronSceneSixwaySpriteLook`): `smoke_tint` and `fire_tint` (linear RGB), `fire_brightness`, `opacity`, `mirror` (true or false) and `fire_ramp`, a list of up to 8 `[place, [r, g, b]]` stops, which needs the flipbook's `fire_peak`. `loop: { from_s, to_s, blend_s }` makes a six-way explosion loop over that stretch of its flipbook (`AeronSixwayFlipbookLoop`; `blend_s` defaults to 0). With `play: true`, the tool passes the time without wrapping it, and the sprite wraps it. With `small: true`, a six-way explosion is drawn as a particle (`aeron/scene/particles.h`) instead of a six-way sprite. With `flat: true`, the explosion is a flat flipbook drawn as a particle: the atlas `name.yaml` in `dir` with its pages `name.ktx2`, `name_p1.ktx2` and so on, BC7 in sRGB, as an image group's atlas; `time` is the picture it shows, from 0, and with `play: true` its pictures play at 15.625 a second, over and over; `scale` is scene units per pixel of its pictures; `smoke_tint` is its colour and `opacity` its opacity. All the six-way and flat explosions' flipbooks go into one pool, which the six-way sprites and the particles draw from, and the small and flat explosions' particles go into one ring, each with its own look, loop and smoke lighting; with `play: true` a particle plays on from its time and stays on its last frame unless it loops. `copies: { count, spread, time_spread, seed }` turns an explosion into `count` copies of itself: each is moved by up to half of `spread` (scene units, camera axes) each way, starts up to `time_spread` seconds later, and is turned by a roll of 0 to 360 degrees more, drawn from `seed` (default 0). `sun` is `{ direction, color }`: toward the sun in camera axes, and its light relative to the one the look was fitted under (default +X, white). `resolution` is the march's fraction of the render size (default 0.5). `alone: true` draws only the explosions, over black, or over `background`, a linear grey: two captures over different greys give the explosions' colour and alpha, as for a flipbook. `lights` lists up to 16 point lights for the explosions' tests, `{ position, velocity, intensity, half_axis, range, radius }` in scene units and camera axes: `intensity` is the illuminance 1 unit away, the light is at `position` + `velocity` × the capture time, `half_axis` makes it a tube, `range` defaults to where it falls under the scene's light cutoff, and `radius` (default 0.25) is its sphere's. `ambient` is the radiance of a uniform environment around the scene (default 0, none). `sprites` lists up to 1024 stand-ins for laser bolts, `{ from, to, width, color, velocity }`: additive OVERLAY billboards from `from` to `to` (scene units, camera axes), `width` wide, in linear `color`, moving at `velocity` per second. `fog` is `{ visibility, color, quality }`: a plain fog of that visibility (scene units) and linear colour, drawn at `quality` (0, the default, the formula; 1 to 3 the volume). `lighting` is `{ fitted_illuminance, point_lights, ambient, shadow_steps, shadowed_lights, weak_light }`, as in `AeronSceneVolumeEffectLighting` (defaults 1, 1, 1, 0, 4, 0.01). `streaming` is `{ async, pool_mb }` (`AeronVolumeEffect_SetStreaming`): by default each frame's streamed levels are unpacked and copied before it's drawn, so pictures don't depend on timing; `async: true` unpacks them ahead on the worker thread, as the game does, with the capture's frames as display frames (1 / `fps` apart); `pool_mb` is the pool's size (default 0, aeron's). The run logs the pool's use, the overflows, the late frames and the bytes copied at the end. |
| `suns` | Up to 4 `{ direction, color, size_degrees, radiance, core_brightness }`: procedural suns on the sky, as the game draws backdrop suns. `direction` points toward the sun in camera axes (+X right, +Y down, +Z forward), `color` is sRGB from 0 to 1, and the sun's quad is `size_degrees` wide. `radiance` is the radiance of a white texel (default 1), and the bright core adds `core_brightness` times it (default 0). The rays move with the capture time. One sun may have `flare: true`, which draws the procedural lens flare of `lens_flare` from the sun's disc. |
| `lens_flare` | `{ intensity, elements }`: the procedural lens flare that a sun with `flare: true` draws. `elements` lists the flare's shapes, in the format of the game's `suns.flare_elements`: each entry has `shape` (`halo`, `disc`, `hexagon` or `streak`), `color` and `size`, and optionally `position`, `offset`, `stretch`, `power`, `rotation` and `tinted`. `intensity` scales them (default 1). The flare fades as models cover the sun's disc. |
| `output_dir` | Where images and reports go. |
| `game_scene` | Renders like the game; see below. |

The bloom chart needs `quality`, `pan_degrees_per_second` and
`reference_samples` at 0, `msaa_samples: 1`, `emissive_scale: 1` and no models.

### game_scene

Renders the models with the game's renderer settings (SSAO, shadows, point
lights). Positions are in metres, in camera axes (+X right, +Y down, +Z
forward).

| Setting | Meaning |
|---|---|
| `defaults` | Required: `aeron/config/scene3d_defaults.yaml`. |
| `instances` | Required, up to 1024; see below. |
| `ssao`, `shadows` | `true` (default) or `false`. |
| `temporal_upscaling` | `{ mode, sharpness }`, mode `off`, `native_aa`, `quality`, `balanced` or `performance`. Benchmarks only, with `msaa_samples: 1`. |
| `sun_direction`, `sun_color` | Direction toward the sun and its linear RGB illuminance. |
| `ambient` | Ambient light (default 0.08). |
| `point_lights` | Up to 256 `{ position, intensity, half_axis, direction, cone }`: intensity is the linear RGB illuminance 1 m away; `half_axis` makes a tube, `direction` makes it one-sided. `cone: [inner, outer]` (half angles in degrees, 0 ≤ inner < outer ≤ 90, with a direction and no `half_axis`) makes it a spot light, full within the inner angle and dark past the outer one. |
| `model_light_intensity` | Brightness of the lights built into the models (default 1/683, 0 turns them off). |
| `environment` | `{ folder, manifest, name, sky, fog_quality }`: the environment manifest and the environment to use. `sky: true` draws its sky. Its fog, if it has one, is always on. `fog_quality` is 0 (the formula), 1 or 2 (the volume; 2 is the default) or 3 (the volume with the ships' shadows), as the game's Fog Quality video option (Low, Medium, High, Very High). |
| `cockpit_follows_camera` | `true` turns the cockpit with the camera; `false` (default) keeps it in place. |
| `cluster_debug` | `true` shows the number of lights per cluster instead of the lit scene. |
| `key_probe_shadow`, `key_shadow_all_sides`, `probe_occlusion`, `planar_reflection` | Hangar lighting options, as in the game's Hangar Lighting tool. |
| `small_objects` | `{ prepass_min_size, draw_min_size, shadow_min_size }`: the game's `small_objects` settings, in pixels of a 1080-line view scaled to the image height. 0 (the default) turns one off. Instances smaller than `prepass_min_size` aren't drawn in the depth prepass and cast no shadow. Instances smaller than `draw_min_size` aren't drawn at all. As in the game, these two only apply with MSAA on and temporal upscaling off. A caster smaller than `shadow_min_size` at the depth of a shadow cascade's nearest receivers is left out of that cascade. |
| `model_lod` | `{ max_error, force, tint }`: the game's `model_lod.max_error`, in pixels of a 1080-line view scaled to the image height (default 0, full detail); `force`, a level of detail (0 to 3) to draw every model at for comparisons; and `tint`, which colours models by their level (green, yellow, red for 1, 2, 3) in builds with the debug UI. Models have levels only once cooked with them. |
| `emissive_light` | `{ strength, static_strength, static_levels }`: the strength of the light that a model's lit surfaces cast on the model (`AeronSceneEmissiveLightSettings`), from 0 to 16, default 1. `strength` is for a cockpit's animated lightmap, and `static_strength` for a static lightmap that wasn't baked with probes, such as a ship's. 0 turns the light off. `static_levels` is how many levels of detail below level 0 draw with such a static lightmap, from 0 to 3, default 3. Only the instances with `emissive_light` take the light. |
| `isolate` | Shows one PBR term alone, as the game's debug view does, in builds with the debug UI (0, the default, for none). 12 shows the texels of the emissive light's lightmap as a checker, and the surfaces without lightmap texels in dark blue-grey. 13 shows the emissive light alone, before the surface colour, to compare with Cycles' Diffuse Direct pass. 14 shows the sky visibility after the sky occlusion's strength. 13 and 14 show nothing for a lightmap baked with probes, such as a hangar's. 15 shows the key light's shadow alone, white where lit, and the surfaces that face away from the light in dark blue. |
| `bolts` | `{ models, count, center, extent, seed }`: up to 8192 bolts of the `models` listed (taken in turn), drawn as the game draws laser bolts, at random places in the box `center` ± `extent` (metres, camera axes) with random headings. They don't move. `seed` (default 1) picks the places. `min_width_px` (default 0, off) widens the bolts thinner than this many pixels and spreads their light over the wider strip, as the game's `projectiles.min_width_px` does. `fade_width_px` and `fade_power` (default 0, off) fade them as the game's `projectiles` settings do, in render pixels. |

Each instance is `{ model, role, position, rotation_degrees, velocity, markings, probes, emissive_light, emissive_light_dark, profile }`:

- `model`: one of `models`.
- `role`: `ship` (default) or `hangar`, placed at `position` with
  `rotation_degrees: [yaw, pitch, roll]`; `cockpit` or `exterior`, placed at
  `screen_test`'s eye.
- `velocity`: metres per second; the instance moves, in the motion blur and
  its reference too.
- `markings`: a markings value (0–255).
- `probes`: a probes bake folder to use instead of the model's own.
- `emissive_light`: `true` makes the instance take the light that its
  model's lit surfaces cast on it, when the model was cooked with an emissive
  light. A cockpit always takes it. Only the first visible instance takes an
  animated lightmap. Every instance takes a static one, except that a
  lightmap baked with probes needs the instance to use its model's probes.
- `emissive_light_dark`: `true` turns off the light of a ship's static
  lightmap and keeps its sky occlusion, as for a disabled craft.
- `profile`: hides the parts in the model's component set
  `hidden_by_profile.<profile>`, such as `freedom`. Without it, the instance
  shows the parts of all the profiles at once. A ship that has several
  lightmaps is drawn with the one that fits these parts best.

## Outputs

Each image is written as PFM and PNG. The PFM holds the linear scene values
(float32), with its rows from the bottom up. The PNG (8-bit sRGB) shows the
image as the game would: through `exposure_ev100` and `tonemap`, without
bloom. The `present` image has the bloom too.

| File | Contents |
|---|---|
| `frame_NNN_sharp`, `frame_NNN_blur` | Scene without and with motion blur. |
| `frame_NNN_reference` | Motion-blur reference, when `reference_samples` is set. |
| `frame_NNN_present` | Final image with bloom and tonemapping. Use it to judge bloom. |
| `frame_NNN_bloom` | Bloom alone. |
| `frame_NNN_scene` | The bloom chart's input. |
| `frame_NNN_metrics.yaml` | Motion-blur error against the reference (RMSE, MAE, max), over pixels brighter than 0.02. |
| `frame_NNN_bloom_metrics.yaml` | Bloom energy, peak, centre and spread. |
| `capture.yaml` | The settings used. |

Captures are deterministic on one machine, except with temporal upscaling.

## Compare bloom across resolutions

Capture the bloom preset at several sizes with the same aspect ratio, then:

```sh
./cmake-build-release/scene_capture compare \
  captures/bloom-1080p/frame_000_bloom_metrics.yaml \
  captures/bloom-2160p/frame_000_bloom_metrics.yaml > captures/bloom-comparison.yaml
```

It reports the ratios of spread and energy between the two. Ratios near 1 mean
bloom looks the same at both sizes.

## Compare with Cycles

Renders a game scene with `scene_capture` and in Blender's Cycles (5.1), then
compares them. The .blend holds each model under its own root object, and a
camera. `cycles_match.py --vertical-fov` sets the vertical field of view of
both renders (default 60).

### A hangar

Compares the light of a hangar's probes, per light term. The .blend also
holds the lights that the probes were baked from.

```sh
blender -b scene.blend --python cycles_match.py -- --out DIR \
    --asset-root GAME_DATA --hangar OPT_HANGAR \
    --model OPT_HANGAR=mod/flight/models/hangar.glb \
    --model OPT_SHIP=mod/flight/models/ship.glb \
    --probes PROJECT/hangar/bake/probes --defaults aeron/config/scene3d_defaults.yaml
(cd DIR && for c in full diffuse reflect; do SCENE_CAPTURE $c.yaml; done)
blender -b scene.blend --python cycles_render.py -- DIR
blender -b --python cycles_compare.py -- DIR [--box NAME X0 Y0 X1 Y1]
```

- `cycles_match.py` writes three configs: the whole scene, the probes' diffuse
  light only and their reflections only.
- `cycles_render.py` renders the Cycles reference (about two minutes at 1080p).
- `cycles_compare.py` writes `DIR/compare`: both renders, their ratio per term,
  an edge overlay to check the views line up, and `regions.txt` with mean
  values per region.

### A cockpit

Compares a cockpit's emissive light, the light that its lit surfaces cast on
it, with Cycles' direct light. Blender can't read the cooked GLB, so import
the cockpit into the .blend from the `.gltf` in the mod importer's authoring
folder. Put the camera at the pilot's eye, without roll.

```sh
blender -b cockpit.blend --python cycles_match.py -- --out DIR \
    --asset-root MOD --cockpit OPT_COCKPIT \
    --model OPT_COCKPIT=flight/models/xwingcockpit.glb \
    --effect-dir flight/effects --authoring-effects AUTHORING/effects \
    --defaults aeron/config/scene3d_defaults.yaml --vertical-fov 50.38
(cd DIR && SCENE_CAPTURE light.yaml)
blender -b cockpit.blend --python cycles_render.py -- DIR --samples 1024
blender -b --python cycles_compare.py -- DIR [--box NAME X0 Y0 X1 Y1]
```

- `MOD` is the mod's folder, and `AUTHORING` its authoring folder, whose
  effect libraries hold the flipbook frames as PNG images.
- The game's cockpit view uses the field of view of the craft's cockpit
  camera: 50.38° for the X-wing.
- Both renders show the cockpit at time 0 with no material state on: each
  flipbook that always plays shows its first frame. In Cycles, the surfaces
  are white and diffuse and only direct light is traced, so the image holds
  the light before the surface colour, as `isolate: 13` shows it.
- The game's screens are dark, because Cycles can't show their pictures, so
  they cast no light. Screens, blended materials and glass aren't compared.
- `cycles_render.py` takes about a minute at 1600 × 900 with 1024 samples.
- `cycles_compare.py` compares the surfaces that don't give light themselves.
  It writes `DIR/compare`: both renders, their ratio, an edge overlay, and
  `regions.txt` with the mean light of all these surfaces, of those facing up,
  sideways and down, and of each `--box`.
- In Cycles, the parts that a profile can hide block light like the other
  parts. The bake lets them block only the rays that start or end on them.

Remove `DIR/captures` before running the captures again.

## Benchmarking

```sh
./cmake-build-release/scene_capture benchmark <preset.yaml>
```

It renders the scene repeatedly without writing images and saves the timings
to `benchmark.yaml` in `output_dir`. Optional settings, with their defaults:

```yaml
benchmark:
  warmup_seconds: 1
  sample_seconds: 1
  samples: 7
  min_frames: 120
  frames_in_flight: 2
  real_time: false
```

`real_time: true` starts each frame no sooner than 1 / `fps` after the one
before, as the game would at that rate, for work spread over real time such
as the explosions' streaming (`volume_effects.streaming.async`). The timings
then measure the pacing; take the GPU's time from a trace.

- `mean_frame_ms` and `sample_mean_frame_ms` (median, min, max, variation)
  are wall-clock time per frame, CPU and GPU together. There is no GPU-only
  time; use a GPU profiler for that.
- The log ends with the instances and the triangles that the last frame drew
  at each level of detail, for a scene whose models have levels.
- Compare builds by alternating them (A B B A) over several runs; a long run
  heats the GPU and slows later runs.
- Light scenes don't keep the GPU busy, and clock changes then make
  differences of about 0.1 ms unreliable.
