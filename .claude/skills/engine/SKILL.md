---
name: engine
description: Mainline Godot internals (4.7.x, with the 4.8 changes in the last section) that hogdot's port touches — the RenderingDevice and RenderingDeviceDriver contract, the renderer_rd storage layer (texture/mesh/light), forward-mobile rendering and the compositor, and how a rendering driver is registered and selected.
when_to_use: Load when a port hunk needs the mainline side understood — what a RenderingDeviceDriver method is expected to do, how storage_rd owns a resource, where the forward-mobile pass boundaries are, how driver selection works. Boundary — this is upstream 4.7.1 as it ships; the WebGPU backend is godotwebgpu, slice sequencing is port, and class-level API lookup is the docs skill.
user-invocable: false
---

# Mainline engine internals hogdot touches

⚠ **This skill is still being filled.** Sections marked `FILL:` are not yet authored; the bullets under
them are what porting has actually established, and are trustworthy. Add to each section as the slice
that touches it lands — never speculatively, and never by copying the fork's 4.6.2-era descriptions
(`godotwebgpu/references/index.md` explains why those drift). As of 2026-08-06 (Phase 3 complete) the
`ApiTrait` mechanism, storage_rd and forward-mobile bullets are written; the pure-virtual set, the
RD↔driver split, and driver registration are not.

⚠ **The `docs` skill comes first for anything class-level.** `doc/classes/RenderingDevice.xml` is 215 KB
of in-tree, exactly-this-version reference. Don't re-document what it already states — this skill is for
the *C++ internals* the XML doesn't cover.

## Scope — the files, straight off the conflict list

These are the mainline files GodotWebGPU modifies *and* 4.7.1 moved. Re-derive with
`./hogdot/port-surface.sh --conflicts`.

| Seam | Files |
| --- | --- |
| RD core | `servers/rendering/rendering_device.cpp/.h`, `rendering_device_driver.h`, `rendering_device_graph.cpp/.h` |
| storage_rd | `servers/rendering/renderer_rd/storage_rd/{texture,mesh,light}_storage.cpp/.h` |
| forward-mobile | `servers/rendering/renderer_rd/forward_mobile/render_forward_mobile.cpp/.h` |
| compositor / viewport | `renderer_canvas_render_rd.cpp`, `renderer_compositor_rd.cpp`, `renderer_viewport.cpp`, `effects/tone_mapper.cpp` |
| registration | `main/main.cpp`, `servers/display/display_server.cpp` |

## The driver contract

FILL: the pure-virtual set, the object-handle convention (`ID` opaque pointers), and which methods have
default implementations a backend may skip. This is the single most important section; the fork adds
+134 lines to this header and everything downstream depends on the shape it settles.

**`ApiTrait` — the capability-query mechanism, and its one trap.** A backend advertises optional
behavior by overriding `api_trait_get(ApiTrait)`; callers read it through thin
`RenderingDevice::supports_*()` wrappers. Every native driver's override ends in
`default: return RenderingDeviceDriver::api_trait_get(p_trait)`, and that base implementation's own
`default:` is **`ERR_FAIL_V(0)`** (`rendering_device_driver.cpp`).

⚠ **Adding an `ApiTrait` enumerator is therefore a two-file change**: the enum in
`rendering_device_driver.h` *and* a canonical default case in `rendering_device_driver.cpp`. Omit the
second and the value is still correct (0), but every query from a native backend prints
`ERROR: Method/function failed. Returning: 0`. ⚠ **No cheap verification tier catches this** — it
compiles, links, and passes a headless boot, because headless runs the **dummy** driver and never
queries these traits. It took a windowed native run to surface 189 of them (ledger RL-016,
fixed in `4dc5bbb`). `ApiTrait` is never serialized and is only used symbolically, so appending new
enumerators after mainline's is safe and renumbering is a non-issue.

## RenderingDevice ↔ driver split

FILL: which responsibilities sit in `rendering_device.cpp` versus the driver, and what
`rendering_device_graph.cpp` does with barriers and pass ordering. ⚠ Relevant because the WebGPU driver
makes every barrier a no-op — establish what mainline expects a barrier to *mean* before deciding that is
safe under 4.7.1.

## `MEMORY_TEXTURES` / `MEMORY_BUFFERS` accounting (written 2026-09-21)

`RenderingDevice::texture_memory` and `buffer_memory` are plain running sums, so **every `+=` needs a
`-=` that can only fire when the `+=` did**. Both invariants were broken in 4.7.2 as shipped.

- ⚠ **`texture_memory` underflowed on every shared view.** The free path subtracted
  `driver->texture_get_allocation_size(texture->driver_id)` for *every* disposed texture, while only
  `texture_create()` ever added. A shared view's driver texture reports the **parent's** size (the
  WebGPU driver's `texture_create_shared` does `*tex = *orig`), and views are everywhere — the render
  target's sRGB view, every backbuffer mip, every radiance mip and layer, every `get_texture_slice`.
  `texture_create_from_extension` was a second, quieter hole: it adds nothing and subtracted anyway.
  hogdot adds `Texture::owns_allocation`, set true beside the one `+=`, and guards the one `-=` with
  it. ⚠ Do not "simplify" it to `owner.is_null()` — that reads true for an extension texture.
  The symptom was `RENDER_TEXTURE_MEM_USED` reading `1.8446744e19` (a wrapped `uint64_t`) after any
  scene change, which made the whole texture-attribution tool useless.
  ⚠ **And clear it in BOTH shared paths.** `texture_create_shared*` start with
  `Texture texture = *src_texture;`, so a new flag on that struct is INHERITED from the parent and
  a guard keyed on it is inert. Measured 2026-09-21 on a Metal editor: with the flag copied,
  freeing one 512² RGBA8 view still took 1,064,960 bytes off `MEMORY_TEXTURES`, exactly as before
  the fix. Every field the two share-constructors do not override is a hazard of this shape.
- **Shared views deliberately add nothing.** A view is a `VkImageView`/`GPUTextureView`; the honest
  reading of `MEMORY_TEXTURES` is the sum of the *owning* allocations.
- ⚠ **`MEMORY_BUFFERS` silently omitted the staging pools**, which are up to 32 MiB of real GPU
  allocation that only ever grows. `_insert_staging_block()` and the transfer workers' resizable
  staging buffers call `driver->buffer_create` directly; hogdot charges both. Staging blocks are
  inserted and never removed before `finalize()`, so the pair is two sites, not a lifecycle.
- The driver's own `_tracked_memory_used` (`MEMORY_TOTAL` on WebGPU) always counted all of this and is
  the honest total; only the two RD-side sub-counters were wrong. Read all three together.

## storage_rd

FILL: the general resource-ownership model. What the port established (2026-08-06, slice 2):

- **`LightStorage::light_omni_get_shadow_mode()` is the single choke point for omni shadow mode.**
  Everything downstream (atlas layout, pass count, `_render_shadow_pass`'s dual-paraboloid branch)
  follows from its return value, which is why the fork can force dual-paraboloid globally by
  short-circuiting this one function. Returns `RSE::LightOmniShadowMode` in 4.7.1.
- **`MeshStorage` skeletons: one storage buffer per skeleton, one uniform set per skeleton.**
  `skeleton_allocate_data()` creates `skeleton->buffer` + `uniform_set_mi`; `_update_dirty_skeletons()`
  walks an intrusive `skeleton_dirty_list` and issues one `buffer_update` each. ⚠ **`skeleton_free()`
  is `skeleton_allocate_data(p_rid, 0)`** — freeing is expressed as resizing to zero bones, so any
  allocation scheme added here must handle `p_bones == 0` as its release path. The fork's atlas does
  not, which is ledger RL-011.
- ⚠ **The skeleton compute shader's push constant is shared with `skeleton.glsl`.** The fork renames
  its `pad1` field to `bone_offset` on both sides. Mainline sets `pad1 = 0`, so the shader change is
  inert until `mesh_storage.cpp` lands — the two can be ported in separate commits, unlike the canvas
  binding pair below.
- **`TextureStorage::_validate_texture_format()` is where a `Image::Format` becomes an
  `RD::DataFormat` plus a swizzle.** Backends without component swizzle (WebGPU) must convert the
  pixel data instead, which is why the fork's L8/LA8 handling lives here and nowhere else.

## Forward-mobile and pass structure

FILL: the subpass structure proper. What the port established (2026-08-06, slice 3):

- **Shadow rendering is three phases, not one.** `_render_shadow_begin()` clears
  `scene_state.shadow_passes` → `_render_shadow_pass()` is called once per light/pass and *appends*
  to that list via `_render_shadow_append()` without touching the GPU → `_render_shadow_process()`
  fills the instance buffer → `_render_shadow_end()` is where every draw list is actually opened.
  ⚠ **That deferral is what makes the fork's pass-merging possible at all**: by `_render_shadow_end()`
  the whole frame's shadow work is a flat `LocalVector<ShadowPass>` that can be regrouped freely.
- **`ShadowPass` carries no light type.** It is `{element_from, element_count, flip_cull, pass_mode,
  rp_uniform_set, lod…, framebuffer, rect, clear_depth}` — deliberately light-agnostic. Anything that
  must treat one light type differently in `_render_shadow_end()` has to be *recorded* into the struct
  at append time; there is no way to recover it later. hogdot adds `mergeable` for exactly this
  (RL-010).
- ⚠ **`_render_shadow_append()` takes 18 parameters.** Do not add a 19th. Record the pass index range
  before calling it and post-process `scene_state.shadow_passes` after it returns.
- **Omni, spot and area lights all render into the same atlas framebuffer**
  (`light_storage->shadow_atlas_get_fb()`), each scoped to its own `atlas_rect`; only directional uses
  `direction_shadow_get_fb()`. Omni dual-paraboloid splits its rect in two across `p_pass` 0/1; area
  lights (new in 4.7.1) set `using_dual_paraboloid = true` without splitting.
- ⚠ **`instances.data[draw_call.instance_index]` in `scene_forward_mobile.glsl` is a contract with
  `_render_list_template()`, not a local detail.** Once instance batching is on, the correct index is
  `batch_instance_index` (`= draw_call.instance_index + gl_InstanceIndex` for non-multimesh). Every
  mainline addition that reads instance data direct from `draw_call.instance_index` is a latent
  mis-render — grep for it after every rebase-forward. See RL-014.
- ⚠ **`renderer_canvas_render_rd.cpp` and `shaders/canvas_uniforms_inc.glsl` are a matched pair.**
  The SET3 binding indices are duplicated between them with nothing to detect a mismatch but a runtime
  `uniform_set_create` failure that kills all 2D rendering, editor UI included. Change both or
  neither, in one commit.
- **Every area light sets `uses_softshadow`** — unconditional on light type at
  `renderer_scene_cull.cpp:1795`. An instance pairing any area light therefore carries
  `use_soft_shadow = true` into pipeline specialization and the batch predicate (phase 10; RL-046's
  exposure analysis rests on this).
- ⚠ **`VIEWPORT_RENDER_INFO_DRAW_CALLS_IN_FRAME` is not draw calls on forward-mobile** — the
  renderer fills it with `instances->size()` (`render_forward_mobile.cpp:965`). Batching is
  invisible to it; nothing script-visible counts real draws.
- **The scene shader is four groups, and which one is *enabled* is a property of the machine, not
  the project.** `SHADER_GROUP_{FP32,FP32_MULTIVIEW,FP16,FP16_MULTIVIEW}` are declared in
  `SceneShaderForwardMobile::init()` with `default_enabled = (use_fp16 == fp16)`, where `use_fp16 =
  RD::has_feature(SUPPORTS_HALF_FLOAT)` — so a Metal or Vulkan editor boots with FP16 on and FP32
  *off*, and a WebGPU runtime the reverse. ⚠ **Anything reasoning about "which shaders exist" across
  a device boundary — the export shader baker above all — must not read the local enablement.**
  `ShaderRD::enable_group()` deliberately has no counterpart: disabling one mid-session starves every
  version created afterwards, and the editor creates versions while it exports. hogdot's bake gate is
  the separate `ShaderRD::set_group_excluded_from_baking()` for exactly that reason — **`build-export`**.
- **Within a depth bucket the opaque render list runs in reverse creation order** (probe-verified
  2026-08-10 on WebGPU). The batch representative — whose pipeline specialization the whole merged
  draw uses — is whichever eligible instance that ordering lists first.
- **The forward-mobile singleton mutex protects `ShaderCompiler::compile()`, not `ShaderRD` waits.**
  `ShaderRD::version_*()` owns a per-version mutex and may wait for `ShaderCompilation` work on the
  shared `WorkerThreadPool`. Holding `SceneShaderForwardMobile::singleton_mutex` across that wait can
  starve a two-worker pool when queued `PipelineCompilation` tasks need the singleton mutex. Keep the
  compiler call in a narrow scope and never wrap `version_get_shader()`, `version_is_valid()`,
  `version_get_native_source_code()` or `version_free()` in the singleton lock. This is the Mobile
  counterpart of upstream Godot #102877 / `09282c316a`; CommonGrounds WEB-01 demonstrated the omitted
  path twice during web export.

## `ShaderRD` and the two shader caches (written 2026-09-08)

`ShaderRD` compiles one GLSL shader into N *variants*, grouped, per *version*. Everything about the
cache is upstream code the fork must keep working on desktop, so read this before touching it.

**The path is `<dir>/<name>/<group_sha256>/<version_sha1>.<api>.cache`**, and both hashes are
*derived*, not stored:

- `base_sha256` (`setup()`) mixes `GODOT_VERSION_NUMBER`, **`GODOT_VERSION_HASH`**, the three stage
  sources and the debug-info flag.
- `group_sha256[g]` (`_initialize_cache`) mixes `base_sha256`, the general defines, the group id,
  every variant define in the group and the dynamic-buffer list.
- `_version_get_sha1` mixes the version's code sections and custom defines.

⚠ **`GODOT_VERSION_HASH` is therefore a PATH COMPONENT.** Every engine rebuild moves every
`group_sha256`, which is why an editor and a template built from different commits share no cache
entry (RL-055) — and why the user directory only ever grows. Nothing deleted the old trees:
`shader_cache_cleanup_on_start` was declared, defined and read **nowhere** until 2026-09-08. It is
now wired to `_cleanup_stale_cache_groups()`, which deletes any `<name>/<subdir>` this shader's live
group set does not claim.
⚠ Safe only because `ShaderRD` names are unique — each is the class name generated from one `.glsl`
path, so one shader owns its whole directory. The only duplicate basenames in the tree are
`renderer_rd` vs `gles3`, and GLES3 uses `ShaderGLES3`, a different cache.
⚠ `user://` only, at `_initialize_cache` time only, and **off in the editor**
(`RendererCompositorRD` passes `!is_editor_hint()`): switching between two engine builds is a normal
day there, and each boot would delete the other build's warm cache.

**Two directories, and they are NOT symmetrical.** `shader_cache_user_dir` is written and read;
`shader_cache_res_dir` (`res://.godot/shader_cache`) is the exported bake and is read-only.
`_load_from_cache` tries user first, then res.

⚠ **The res-dir-only hole, fixed 2026-09-08.** `_initialize_cache` returned before the
`group_sha256` loop when the user directory was empty, and the *grouped* `initialize()` overload —
the one every scene, canvas, sky and fog shader uses — did not call it at all in that case. So a run
whose user directory could not be created had no group hashes, `shader_cache_res_dir_valid` was
never set, and **the entire baked pack was ignored in silence**: full glslang plus, on WebGPU, full
Tint, on the main thread. The group hash is a path component of the *res* lookup too, which is what
makes a user-directory failure break the read-only cache.
The fix is structural: compute every `group_sha256` whenever *either* directory is set, then return
before the DirAccess block, which only ever decided whether this run may WRITE.
⚠ That DirAccess block is a **second loop** on purpose. Its failures are `ERR_FAIL_MSG`, which
returns from the function — fused into the hash loop, one unwritable directory left every LATER
group without a sha256 and broke the res:// read that has nothing to do with writing.

## The sky radiance map, and the fork's REALTIME rebuild interval (written 2026-09-21)

`SkyRD::update_radiance_buffers()` (`renderer_rd/environment/sky.cpp`) is the **single choke point** for
a radiance rebuild — Forward+ and forward-mobile both reach it and nothing else does. One rebuild is a
sky draw into the octmap plus, in REALTIME, `create_reflection_fast_filter()` over every roughness layer:
measured on CommonGrounds at **8 render passes, ~60 driver draws and ~26 bind-group sets per frame**.

- **`SKY_MODE_AUTOMATIC` resolves to REALTIME on `uses_time` or `uses_position` alone**, provided
  `radiance_size == Sky::REAL_TIME_SIZE` (256) — `sky.cpp`'s `setup_sky()`. ⚠ A `TIME`-scrolled cloud
  layer therefore re-dirties the map every frame; the sky shader decides the mode, not the project.
- ⚠ **`SkyMaterialData::update_parameters()` sets `uniform_set_updated` on EVERY parameter write**, and
  `setup_sky()` turns that into `reflection.dirty`. So replacing `TIME` with a uniform written per frame
  rebuilds exactly as often — there is no game-side way to slow this down.
- **hogdot adds `rendering/reflections/sky_reflections/realtime_update_interval_frames`** (default 1 =
  stock behavior, bit for bit). Above 1, a REALTIME sky rebuilds at most once every N **rendered frames**
  (`RSG::rasterizer->get_frame_number()`, not a per-call counter, so multiple viewports cannot spend the
  budget N times over). The dirty flag stays **pending**, never cleared, so a delayed rebuild is late by
  less than one interval and is never dropped. INCREMENTAL and QUALITY are untouched.
- ⚠ **A rebuild that must not be delayed is expressed as "not yet built", never as a shorter interval.**
  `update_dirty_skys()` clears `Sky::radiance_rebuilt` beside `processing_layer = 0`, and that one line
  covers first use, a changed radiance size and a changed process mode — all three free the radiance RID
  and route through `invalidate_sky()`, so the texture's content is meaningless until it is redrawn.
  A changed sky *material* does not invalidate; it is an ordinary dirty and waits out the interval.
- `SkyRD::~SkyRD()` prints the session's rebuild count and last rebuild frame under `--verbose`. That is
  the count-shaped proof the interval works; there is no script-visible counter for sky rebuilds, and
  `VIEWPORT_RENDER_INFO_DRAW_CALLS_IN_FRAME` cannot see them either (see forward-mobile above).

## The float 3D buffer key, and the tonemap's noise (written 2026-09-22)

The forward-mobile colour buffer is `A2B10G10R10_UNORM` at a luminance multiplier of 2 unless the render
target is HDR, and near black that buffer is coarser than an 8-bit display: after AgX one buffer step is
4–8 output codes, so dark walls, occlusion ramps, fog and faint blends band there and no dither at the
tonemap can put a level back. **hogdot adds `rendering/viewport/hdr_3d`** (default false = stock):

- `RenderSceneBuffersRD::configure()` sets `force_hdr` from the render target OR the key (read live,
  so a probe can flip it and reconfigure); `get_base_data_format()` and the luminance multiplier follow.
- ⚠ `RenderForwardMobile` precompiles pipelines against `buffers_color_format`, which used to follow the
  render target alone; it reads `hdr_3d_color_buffer` (init-time, like `hdr_2d`) too, or every
  precompiled pipeline targets the wrong framebuffer format and compiles again at first draw.
- The material dither (`use_material_debanding`, per frame in `_render_scene`) and the glow-upsample
  dither key on the buffer FORMAT now, not on the render target: a 1/1023 offset in a float buffer is
  only noise. Stock behavior is bit-identical when the key is off.
- The sky radiance map stays 10-bit (`sky.set_texture_format` reads the preferred format once); it feeds
  ambient and reflections, which are low-frequency.

The tonemappers own one RGBA8 512² noise texture (`ToneMapper::_create_noise_texture`, binding 4 of the
mobile set, set 3 binding 1 on Forward+): r is a Gaussian-blurred film-grain tile, gba are three 64²
void-and-cluster blue-noise tables (`effects/blue_noise_64.h`, generated by `hogdot/gen_blue_noise.py`,
never edited by hand). The 8-bit debanding dither is triangular blue noise from them, folded back to
uniform within half a step of black and white. `Environment.film_grain_*` →
`RS::environment_set_film_grain` → the three floats that were padding in both tonemap push constants;
grain is added in display space before the dither and is 0 on an HDR target. ⚠ `tonemapper_subpass`
never sets `dest_texture_size`; the grain scale comes from `texture_size` there. ⚠ An RD `.glsl`
identifier named `signed` compiles on Vulkan and fails on Metal. Design record:
`.claude/work/plans/features/tonemap-noise.md`.

## Driver registration and selection

FILL: how a rendering driver is registered and chosen — `main/main.cpp`, `servers/display/display_server.cpp`,
and the `rendering/rendering_device/driver.*` project settings. Short section; mostly a call-order trace.

## What Godot 4.8 changed in this surface (written 2026-12-20, at the rebase-forward)

The sections above were written against 4.7.x. These are the 4.8 changes a reader of them must
know; each was met while porting, in `servers/rendering/rendering_device_driver.h` unless said.

- **`RenderingDevice` is a build option** (`rendering_device`, with `forward_plus_renderer` and
  `forward_mobile_renderer`; upstream `3d195b099e`). SConstruct defines `RD_ENABLED`,
  `MOBILE_RD_ENABLED` and `FORWARD_RD_ENABLED`; no platform appends them any more. Upstream forces
  the option off on the web. hogdot sets it to the value of `webgpu` there (SConstruct), and
  `drivers/SCsub` builds every RD driver, `webgpu` included, only under it.
- **New pure virtual `texture_get_nearest_supported_samples(const TextureFormat &)`.**
  `RenderingDevice` clamps `format.samples` through it before `texture_create`. The WebGPU driver
  answers 4x for 4 or more and 1x otherwise, because WebGPU has only those two counts.
- **`API_TRAIT_CLEARS_WITH_COPY_ENGINE` is two traits**, `..._BUFFER_...` and `..._TEXTURE_...`.
  The WebGPU driver answers 0 to both.
- **New trait `API_TRAIT_TEXTURES_REQUIRE_LAYOUT_TRANSITIONS`**, default true, Metal answers
  false. The WebGPU driver keeps the default. WebGPU has no layouts, so false is a possible gain in
  the render graph; nobody measured it.
- **New hooks with no-op defaults**: `command_begin_compute_pass`, `command_end_compute_pass`,
  `command_group_begin`, `command_group_end`. The WebGPU driver keeps its own lazy compute pass.
- **`get_shader_spirv_version()` takes the `ShaderStage`** (`fdf679200d`): Vulkan asks 1.4 for ray
  tracing stages only. The WebGPU container answers 1.3 for every stage.
- **Shader reflection carries `texture_type` and `texture_format` per uniform**, and
  `uniform_set_create` checks each bound texture against them (`rendering_device.cpp`). A wrong
  view type is now an engine error before it reaches the driver. The base container layout changed
  with no `CONTAINER_VERSION` bump; the `ShaderRD` cache key holds the engine version and hash, so
  an old cache is not read.
- **`buffer_memory` and `texture_memory` are `SafeNumeric`** (`facc1d46ae`). The accounting rules
  in the `MEMORY_TEXTURES` section above still hold; the fork's staging-pool sites use `.add()` and
  `.sub()`.
- **Buffers carry `alloc_type`** (`MEMORY_ALLOCATION_TYPE_GPU_MAPPABLE` and others) from creation.
  The fork's `buffer_create_with_data` path sets it the same way.
- **`get_compressed_image_format_pixel_rshift()` is gone** (`5d87e9b616`); use
  `get_compressed_image_format_pixels_shifted()`.
- **`ShaderPreprocessor::preprocess()` lost its error out-parameters upstream** (they moved to the
  editor-only `preprocess_for_editor()`). hogdot adds two optional ones back, because
  `scene/resources/shader.cpp` prints the error in export templates.
- **The shader baker's base plugin lives in `editor/export/shader_baker/`** and is built only with
  `rendering_device`. The platform plugins, WebGPU's included, stay in
  `editor/shader/shader_baker/`.
- **Texture streaming** (`modules/texture_streaming`, `ed28e815c1`): off by default. When on, the
  forward-mobile shader gains a fragment-stage read-write storage buffer and subgroup operations.
  Untested on WebGPU.

---

*Source of truth for mainline internals hogdot depends on — fill and update it as each port slice lands.*
