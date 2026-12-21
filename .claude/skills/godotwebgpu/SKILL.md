---
name: godotwebgpu
description: How GodotWebGPU's WebGPU backend actually works — RenderingDeviceDriverWebGPU and RenderingContextDriverWebGPU over emdawnwebgpu/Dawn, the push-constant ring buffer, subpass flattening, the SPIR-V preprocess plus Tint SPIR-V-to-WGSL pipeline, wgsl_precompile.py, the IPC-elimination optimizations, and browser workarounds. Owns the 50 imported fork documents in references/.
when_to_use: Load when porting or debugging anything under drivers/webgpu/, when a WGSL translation or shader compile misbehaves, when reasoning about WebGPU-vs-Vulkan capability gaps (bind group limits, missing push constants, no subpasses, no sync readback), or when you need a fact from the fork's own documentation. Boundary — this is how the backend works; sequencing the port and citing provenance is the port skill, and mainline 4.7.1 internals are the engine skill.
user-invocable: false
---

# GodotWebGPU — the backend hogdot exists to carry

A complete `RenderingDeviceDriver` + `RenderingContextDriver` implementation targeting the browser's
WebGPU API through Emscripten's **emdawnwebgpu** port (Dawn's C API → browser JS API). It lets Godot's
**Mobile** renderer run in a browser instead of the GLES3/WebGL2 Compatibility path, and brings compute
shaders to web. Measured at `webgpu/webgpu-4.6.2`: **17,095 lines across 26 files** in `drivers/webgpu/`.

⚠ **Everything below describes Godot 4.6.2. hogdot targets 4.7.1.** Paths and reasoning carry over; line
numbers, counts and API signatures must be re-derived. `./hogdot/port-surface.sh` is the authority.

## The files (sizes at `webgpu/webgpu-4.6.2`)

| File | Lines | Role |
| --- | ---: | --- |
| `rendering_device_driver_webgpu.cpp` | 8,856 | The driver. Buffers, textures, pipelines, draw, compute, all command encoding. |
| `rendering_device_driver_webgpu.h` | 646 | Driver interface — the file that must match 4.7.1's `RenderingDeviceDriver`. |
| `spirv_preprocess.cpp/.h` | 2,674 | SPIR-V rewriting passes run *before* Tint. |
| `wgsl_precompile.py` | 896 | Build-time SPIR-V→WGSL precompilation. |
| `SCsub` | 738 | Builds the driver, Tint, and the precompile step. |
| `pixel_formats_webgpu.h` | 705 | Godot `DataFormat` → `WGPUTextureFormat` table. |
| `webgpu_objects.h` | 481 | `WGBuffer`/`WGTexture`/`WGShader`… opaque-pointer wrappers. |
| `rendering_context_driver_webgpu.cpp/.h` | ~330 | Device import from a JS-preinitialised `GPUDevice`, surface from `#canvas`, swapchain. |
| `rendering_shader_container_webgpu.cpp/.h` | ~330 | Shader container format (SPIR-V storage + WGSL conversion). |
| `tint_wrapper.cpp/.h` | ~110 | Isolates Tint's C++20 headers from Godot's C++17 build. |
| `tint_cli/` | — | Standalone Tint driver + libFuzzer targets for the preprocess passes. |

## The five design decisions that shape everything

- **Push constants don't exist in WebGPU.** Emulated with a **256 KB read-only storage ring buffer at
  binding 120 in group 3**, 256-byte-aligned slots, dynamic offsets, one bind group reused. Dirty-state
  tracking skips unchanged data. ⚠ Ring *wrap* corrupted data once — see `references/notes/push_constant_ring_buffer.md`
  before touching this.
- **Subpasses don't exist.** Each Godot subpass becomes its own `WGPURenderPassEncoder`, with load/store
  ops derived per pass. This is why `render_forward_mobile.cpp` is in the conflict set.
- **Shader translation is a build-time+runtime pipeline**: GLSL → SPIR-V (glslang, build time) →
  **`spirv_preprocess.cpp` rewrites the SPIR-V** (split combined image-samplers into texture+sampler,
  rewrite push-constant blocks to the binding-120 storage buffer, depth-image flags, position-Y negation,
  point-size stripping) → **Tint** emits WGSL. `wgsl_precompile.py` moves the translation to build time
  using WGSL `override` constants for Godot's specialization constants.
  ⚠ **`freeze_spec_constant_ops` is CONDITIONAL as of 2026-08-30** — the runtime-overrides
  prototype. Default OFF, so every runtime translation freezes exactly as it always has. Turn it on
  per session with **`?webgpu_overrides`** in the URL or the project setting
  **`rendering/rendering_device/webgpu_runtime_overrides`** (web-only driver ⇒ never in the editor's
  Project Settings dialog; write the line into `project.godot` by hand). With it on the freeze is
  skipped, Tint emits `@id(N) override`, `has_override_declarations` goes true for
  runtime-translated shaders, and `_create_module_with_spec_constants`'s per-variant-per-stage
  fan-out — **58% of every shader module the driver creates** — stops existing for them.
  ⚠ **"Does Tint accept live spec constants" was never an open question**: `tint_convert_cli
  --overrides` has skipped this one pass and run the identical remaining twelve passes and the
  identical `tint_wrapper_spirv_to_wgsl` since the WGSL bake shipped, so every WGSL blob in a baked
  pck is the evidence. What is unproven is the *runtime* taking that path for shaders the baker
  never saw — hence the flag.
  ⚠ **The mode is part of the `_spv_to_wgsl_cached` key** (a fixed XOR salt). The same SPIR-V
  translates to two different WGSL texts under the two modes; a shared key would serve whichever
  ran first to whoever asked second, silently. An overrides translation that fails **retries
  frozen** and caches the result under the overrides key, bumping
  `counters.override_translate_fallback` — nonzero means the flag did not take for that many
  shaders and each reverted to the fan-out, which is the first number to read when an A/B win looks
  small.
  ⚠ A Tint internal error (`TINT_ASSERT`/`TINT_ICE`, e.g. a `.gdshader` switch fallthrough) used to
  abort the wasm module and kill the tab. Since RL-053 it is contained: vendored patch 0008 adds a
  global ICE handler and `tint_wrapper.cpp` longjmps back, so it reports as an ordinary translation
  failure and the material falls back. Gate: `?scene=badshader`.
- **Barriers are no-ops.** WebGPU tracks hazards itself; every barrier/sync command returns immediately.
- **Buffer mapping is async, so the driver shadows it.** A CPU-side copy is flushed with
  `wgpuQueueWriteBuffer()` on unmap; reads go through `wgpuBufferMapAsync` + callback. There is **no
  synchronous readback** anywhere. Async lifetimes use a two-flag pattern that makes use-after-free
  impossible even if the owner dies mid-callback.

Also live: **BGL rebinding** — when a shader's expected bind-group layout doesn't match the uniform set's
(specialization variants, merged push-constant layouts), the driver builds *adapted* bind groups on the
fly behind a cache (`_get_compatible_bind_group`).

⚠ **Three lifetime rules hold that path together** (fixed 2026-08-30; all three were live defects,
and together they are the best explanation for the 3310 validation errors and ~1655 consecutive
frames whose `Queue.Submit` was rejected in the `20260830-151615` cold-r2 artifact):

1. **A uniform set's `source_shader` is a weak back-reference and must never be dereferenced
   directly.** `shader_free` deletes the `WGShader` and clears nothing, and `new` may hand the same
   address to a different shader — so a raw pointer compare is an ABA test, not an identity test.
   `WGShader::generation` plus the driver's `live_shader_generations` map make it decidable;
   `_resolve_source_shader()` is the only legal reader and nulls the field when it is stale. A
   `shader_free_epoch` compare keeps the common case a single integer test, because that path runs
   thousands of times per frame.
2. **`rebind_cache`'s KEY holds a reference.** `wgpuBindGroupLayoutAddRef` on insert,
   `wgpuBindGroupLayoutRelease` in `uniform_set_free`. The layouts belong to a *target* shader that
   can be freed while the uniform set lives on; without the retain the address is recycled and a
   later lookup returns a bind group built for a dead layout.
3. **A failed rebind is never cached and never falls back to `p_us->handle`.** `p_us->handle` was
   built with the *source* layout; binding it against a pipeline expecting the target layout is
   precisely the "bind group layout … does not match" error, and caching the failure made every
   later frame repeat it forever. The function returns `nullptr` and both call sites SKIP the set —
   locally wrong instead of contagiously wrong. ⚠ The dynamic-offset unpack must still run for a
   skipped set or every later set in the same call reads the wrong 4-bit slot of the mask.

⚠ **You cannot detect a failed `wgpuDeviceCreateBindGroup` after the fact.** emdawnwebgpu allocates
the wrapper and only then calls `device.createBindGroup()` (`library_webgpu.js`), so it returns
non-null unconditionally; and WebGPU's *contagious invalidity* means a validation failure yields a
live-looking but internally invalid object. Error scopes do not help either — `popErrorScope`
resolves through a JS promise, which cannot run while wasm holds the stack, **and** pushing a scope
would capture the very validation error `counters.uncaptured_error` is the gate for, turning a
regression into a silent pass. So the failure is detected **before** the create, structurally: WebGPU
requires a bind group's entries to correspond exactly to its layout's, so a uniform set that does not
supply every binding the target layout declares cannot produce a valid bind group. That check is
synchronous and cannot false-positive — it only fires where the create was already going to fail.
`counters.bindgroup_rebind_fail` and the `bindgroup_rebind_fail` event (set index, both shader
names, coverage) are the record; **any nonzero value means some geometry drew with a stale binding.**

## Hard limits you cannot design around

- **4 bind groups max** (WebGPU spec). Godot uses sets 0–3, and **set 3 is shared** between material
  uniforms and the push-constant ring.
- **No 3-component texture formats** — RGB8/RGB16F/RGB32F map to RGBA equivalents.
- **No multi-draw-indirect** (dispatched individually), **no subgroup ops** (`LIMIT_SUBGROUP_IN_SHADERS` = 0).
- **Mobile renderer is auto-selected**: Forward+ needs ≥48 sampled textures per stage, most WebGPU
  implementations report 16. This is *why* CommonGrounds is a Mobile-renderer consumer.
- **Timestamp queries are optional** — gated on the `timestamp-query` feature, with dummy fallback.
- **No `shader-f16`** — `has_feature(SUPPORTS_HALF_FLOAT)` is false unconditionally, so forward-mobile
  runs the FP32 shader group and the export baker skips the FP16 one
  (`ShaderBakerExportPluginPlatformWebGPU::supports_half_float()`; ⚠ the two flip together, and that
  second copy was 40.3 MB of CommonGrounds' baked shaders — **`build-export`**).

## Binding a depth texture (all measured against Dawn in Chrome 151, 2026-08-11)

Four rules, in the order Dawn applies them. Getting any one wrong looks like the others, which is
how WA-18 (`hint_depth_texture` reading zeros engine-wide) survived the whole port. See RL-049.

1. **Aspect first.** A view over a depth/stencil format with `aspect = All` cannot be bound as a
   sampled texture at all — "Multiple aspects (Depth|Stencil) selected" — whatever its sample type.
   ⚠ `texture_create` builds every `default_view` with `All`, and Godot's Mobile depth attachment is
   `D24_UNORM_S8_UINT`, so a depth binding always needs the separate depth-aspect view
   (`_get_sampled_depth_view`).
2. **Leave that view's `format` Undefined**, so Dawn resolves it to the *aspect's* format. Naming
   the texture's own format is an error: "The view format (Depth24PlusStencil8) is not compatible
   with TextureAspect::DepthOnly … (Depth24Plus)".
3. **Sample type: `depth` and `unfilterable-float` both work; `float` never does.** Dawn's rejection
   names the permitted pair verbatim. Verified for depth16unorm, depth24plus, depth24plus-stencil8,
   depth32float and depth32float-stencil8, multisampled and not. ⚠ The blank-fallback shim was never
   the only option.
4. **The real constraint is the sampler.** What cannot be expressed is a depth texture *statically
   paired with a filtering sampler* — a property of the shader, not the binding. So the driver
   declares a binding `unfilterable-float` only when no sampler is paired with it
   (`_wgsl_texture_is_sampled`), and engine shaders that copy depth texel-fetch it instead of
   sampling (`resolve_raster.glsl` `MODE_COPY_DEPTH`, `bokeh_dof_raster.glsl`).

⚠ **`readonly_and_readwrite_storage_textures` is a WGSL *language* feature**, on
`navigator.gpu.wgslLanguageFeatures`, spelled with underscores — never a `GPUFeatureName` and never
on `adapter.features`. And it does not make every storage format read-writable: `read_write` is
confined to **r32float / r32uint / r32sint**, so the read_write split is decided per declaration on
the format. `read` (read-only) has no such restriction. See RL-051.

## Thread model (proven 2026-08-10, phase 8)

**Game threads are real; rendering is pinned to the browser main thread, permanently.** A `GPUDevice`
is a JS object owned by one realm and a wasm pthread is a Worker with its own realm and object table,
so a `wgpu*()` call from a worker aborts in emdawnwebgpu's `getJsObject()`. No lock fixes it — it is
not a data race. No browser ships cross-realm `GPUDevice` sharing, and emdawnwebgpu has no proxying
layer (Emscripten's own WebGL bindings do; that is why `opengl3=yes` can thread rendering and this
cannot).

⚠ **The engine puts worker threads on the device by itself** — this was the phase's central surprise,
and `research/web-threads-feasibility.md` predicted the opposite ("zero driver changes") because it
audited `drivers/webgpu/` for thread use instead of auditing the engine code that *calls* the driver.
Four sites needed gating behind
`RenderingDeviceDriver::is_multithreaded_resource_creation_supported()` (default `true`, WebGPU
`false`): `ShaderRD::_compile_variant`, `PipelineHashMapRD::compile_pipeline`,
`PipelineDeferredRD::_start`, and `RendererCompositorRD::can_create_resources_async`. Full inventory
and reasoning: **RL-043**; the shipping guide is `.claude/work/plans/THREADS.md`.

⚠ **Mainline adds such sites, and a merge carries them in with no conflict.** 4.8 added a fifth:
a ShaderRD cache hit (`_load_variant_from_cache`), gated in `_load_from_cache` (**RL-063**). On
every bump, list the new `WorkerThreadPool` dispatch sites with the command in RL-063.
`shader_create_from_container` now fails with an error when it is not on the main thread, so an
unguarded shader caller costs the bake and not the tab; the other `wgpuDeviceCreate*` entry points
still abort there.

⚠ `proxy_to_pthread=yes` and `RENDER_SEPARATE_THREAD` are unsupported and not planned.
⚠ **`thread_model = Multi-Threaded` is CLAMPED, not fatal, since 2026-09-01.** Mainline's only guard
is `#if !defined(THREADS_ENABLED)`, which the threaded template does not trip — so that setting used
to spawn a render thread that aborted in `getJsObject()` on its first frame, in the browser, with
nothing in the engine's logs naming the setting. `main/main.cpp` now forces
`separate_thread_render = 0` under `WEB_ENABLED` with one `WARN_PRINT`. Still unsupported; now
unsupported survivably.

⚠ **The fork's own docs were right, and the research doc's claim that they overstate the limitation is
wrong.** `site/CORRECTNESS_AND_COMPATIBILITY.md:289` says *rendering* is main-thread-only and
`site/FAQ.md:195-199` frames `threads=yes` as audio/physics offload needing COOP/COEP — which is
exactly the configuration that now works. Nobody had built the combination; the documents were
accurate.

## HDR display output (added 2026-08-10, phase 10)

The canvas can carry values above 1.0, and hogdot drives it. Three facts are load-bearing:

- **Colour management is a CONFIGURATION property, not a creation one.** `WGPUSurfaceColorManagement`
  chains into `WGPUSurfaceConfiguration` and is forwarded to `GPUCanvasConfiguration.toneMapping`.
  ⚠ Chaining it into the *surface descriptor* aborts the runtime: emdawnwebgpu's
  `wgpuInstanceCreateSurface` asserts its chain is exactly the canvas selector. HDR therefore flips
  format and tone mapping together in `swap_chain_resize()` — `RGBA16Float` + `Extended` when
  granted, the browser's preferred canvas format + the canvas default otherwise. Nothing is
  recreated.
- **Detection takes two questions, not one.** `godot_js_display_hdr_supported()` (navigator.gpu +
  `(dynamic-range: high)` + a context exposing `getConfiguration`) is answerable *before*
  configuring and decides the format; `godot_js_display_hdr_granted()` adds the live tone-mapping
  mode and is answerable only *after*. Both require the media query, because a browser that echoes
  the requested dictionary instead of the granted one would otherwise report HDR on an SDR panel.
- **The colour path does not change.** Web reports `COLOR_SPACE_REC709_NONLINEAR_SRGB` in both
  modes; `blit.glsl`'s `linear_to_srgb` encodes without a clamp and extends past 1.0 through its
  `pow` branch, which is exactly the extended-sRGB an `extended` canvas decodes. Only the range
  widens.

⚠ **Headroom is a guess and always will be** until a web API reports one. `reference 100 / max 200`
gives `output_max_value = 2.0`; only that ratio reaches a shader. macOS EDR headroom is dynamic —
near zero at full SDR brightness — so a bigger assumption puts detail where the compositor clamps it.

⚠ **A driver cannot deliver HDR alone.** The 4.7 docs require an AGX or LINEAR tonemapper (ACES and
FILMIC produce SDR-range output and clamp first), `Viewport.use_hdr_2d` on every viewport, and no
glow SOFTLIGHT or colour adjustment. `request_hdr_output` is read only at startup;
`DisplayServer.window_request_hdr_output()` is the runtime channel. Tell any consumer this.

### WGSL-only shader containers (opt-in, added 2026-09-01)

`rendering/rendering_device/webgpu_wgsl_only_containers` (default **false**) makes the shader baker
drop every stage's SPIR-V payload from a container whose WGSL bake succeeded, and set
`FLAG_WGSL_ONLY` (bit 1) beside `FLAG_HAS_BAKED_WGSL`. Roughly half the baked bytes in a pack.

- **Why it is safe:** the only consumer of `WGShader::stage_spirv` is
  `_create_module_with_spec_constants`, and a baked shader never reaches it — the baker translates
  with `tint_convert_cli --overrides`, so the WGSL carries `@id(N) override` declarations,
  `has_override_declarations` is true, and specialization becomes `WGPUConstantEntry` values at
  pipeline creation. All three call sites are also guarded by `is_empty()`.
- ⚠ **It removes the fallback.** A stage whose baked WGSL fails to decompress at runtime has
  nothing left to translate from and the shader **fails to create**, where an ordinary baked
  container would have degraded to live Tint. `FLAG_WGSL_ONLY` exists so the driver's error says
  that rather than "empty SPIR-V for shader stage".
- ⚠ **The bake state is part of the export cache key** (`wgsl-<pipeline id>-wgslonly`). The export
  platform caches customized resources by a per-plugin hash and never re-validates them, so a shared
  key would serve a SPIR-V-carrying container to a WGSL-only export, or the reverse, forever and
  silently — the same shape as the 2026-09-01 stale-container defect.
- The setting is honored only when WGSL baking is actually available; with a missing or stale
  `tint_convert_cli` it warns and keeps the SPIR-V, because a container with neither is empty.
- ⚠ Registered from the **editor** side (the export plugin), so unlike the `webgpu_*` runtime
  settings it does appear where a project can set it — but it still only matters at bake time.
- `HeaderData` is unchanged in size: `flags` was already a `uint32_t`. ⚠ It must stay exactly this
  size, because `from_bytes()` parses the header extra block before it validates `format_version`.

### The SDR canvas format is the browser's, not a constant (added 2026-09-01)

`_swap_chain_pick_format()` returns `navigator.gpu.getPreferredCanvasFormat()` for the SDR case
instead of the `BGRA8Unorm` it hardcoded since the port began. The HDR branch is unchanged.

- The glue is **`godot_js_display_preferred_canvas_format()`** in `library_godot_display.js` (0 =
  bgra8unorm, 1 = rgba8unorm; 0 on any error, which is the old behavior), declared in
  `platform/web/godot_js.h` beside the two HDR probes it mirrors. The driver resolves it once into a
  file-scope static — the answer is a property of the platform, not of a canvas or a device.
- ⚠ **Getting it wrong is invisible.** The browser accepts either format and silently converts every
  presented frame to the one the compositor wants; nothing logs, and the cost is a full-screen blit
  per frame. This is what the API exists to prevent.
- ⚠ **Measured 2026-09-01: Chrome on Apple silicon answers `bgra8unorm`,** so on the machine every
  number in this repo is taken on, the change is a no-op. It is `rgba8unorm` platforms (Android, some
  Linux/Vulkan-backed Chrome) that were paying the conversion. Do not expect a local A/B to move.
- The chosen format is on the boot line as `canvas_fmt=`, and the *configured* format (which HDR can
  still promote) stays on the `reconfigure` event's `fmt=`/`hdr=` fields.
- ⚠ Any format added here needs a `_wgpu_to_data_format()` case, or the swap chain's render-pass
  attachment becomes `DATA_FORMAT_MAX` and every pipeline built against it is rejected for a colour
  mask mismatch.

## Render areas are sub-rects, and the scissor clamp must respect that

⚠ WebGPU has no render-area concept, so the driver emulates Vulkan's with viewport and scissor. A
pass that targets part of a shared texture — **every positional shadow-atlas pass does** — arrives
with a scissor in absolute attachment coordinates. Clamp it against the render area's **right and
bottom edges** (`origin + size`), never its extents. Comparing an absolute coordinate to a width
scissored every off-origin pass to nothing and silently deleted all positional shadows for the
project's entire history (RL-048). An empty scissor raises no validation error.

## Performance — measured 2026-09-01, and the IPC story is only half of it

Every GPU call crosses a WASM→JS→browser-GPU-process boundary, so the fork's campaign (batching,
merging, dedup; `references/site/PERFORMANCE_AND_OPTIMIZATION.md`) was right to count calls. But the
2026-09-01 session's bed (`webgpu_tests/perf/`, CommonGrounds-shaped scenes, real Chrome, rAF busy
time + a per-frame WebGPU API census) found the frame was dominated by **two defects that count as
one call each**, present in GodotWebGPU 4.6.2 and hogdot alike:

| defect | per frame (40 SubViewport puppets) | fix |
| --- | --- | --- |
| dynamic-persistent buffers (`MultiUmaBuffer`: canvas + mobile instance data) flushed as a whole 2 MB slice per update | 169 `writeBuffer` calls, **163 MB**, 48 % of CPU samples | range-aware `RDD::buffer_flush(id, offset, size)`; callers pass what they wrote; the canvas flushes only its own instances (`instance_data_flush_from`) — the slice base is derived from `frame_idx` on every call |
| "proactive encoder isolation" (5f5efee119): finish + `queue.submit` + new encoder before every render pass whose attachment is TextureBinding\|RenderAttachment, i.e. every render target | **65 submits** | off by default; `rendering/rendering_device/webgpu_encoder_isolation=true` or `?webgpu_encoder_isolation` restores it (it only ever preserved earlier passes when a validation error invalidated a command buffer) |

Result on the M5: `world` 55.9 fps / **15.0 ms** busy → 118.5 fps (vsync cap) / **1.5 ms**; 81 puppets
31 → 120 fps. Per-draw cost after the fix is ~1.2 µs (draw + setBindGroup), linear to 4096 draws.
Material sets with dynamic offsets are no longer rebound when unchanged. ⚠ **Every driver change gets
a screenshot A/B** (`bench.mjs --screenshot`, `hold`): the first flush patch made 39 of 40 puppets
vanish while the fps "improved". The ledger is `webgpu_tests/perf/HANDOFF.md`.

### Bind groups are content-addressed and shared (added 2026-09-01)

`uniform_set_create` no longer creates a `WGPUBindGroup` unconditionally. The finished
`(layout, entries)` pair is hashed (murmur3 over the raw bytes) and resolved in
`bind_group_content_cache`; an identical live pair hands back the existing group with a fresh
reference. A WebGPU bind group is immutable, so two built from the same layout and entry list are
indistinguishable to everything downstream.

- ⚠ **The slot retains everything it keys on** — the layout and every entry's buffer, sampler and
  texture view. Handles are addresses, and an address released to zero references can be recycled by
  emdawnwebgpu's object table; without the retain the byte compare would be an ABA test, which is
  RL-052's rebind-cache failure one level down.
- ⚠ **Entries compare in ORDER.** WebGPU treats them as a set, so a differently-ordered equivalent
  list misses. That costs a creation, never a wrong group.
- **Refcounting:** the slot holds one reference plus one per sharer, so a shared group outlives
  whichever uniform set is freed first and dies with the last. `uniform_set_free` releases
  `us->handle` and then the slot, unconditionally.
- **`counters.bindgroups_created` still counts real creations only**, which is what makes the win
  readable; the hits are `counters.bindgroups_shared`. ⚠ Read the two together — `created + shared`
  is the number of uniform sets built, and only the ratio distinguishes "the cache worked" from "the
  game built fewer sets".
- Everything else on `WGUniformSet` stays per-set: `cached_entries`, `bound_textures`,
  `dynamic_buffers`, `source_shader` and the `rebind_cache`. The rebind path
  (`_get_compatible_bind_group`) is untouched, including its deliberately-uncached failure branch.
- ⚠ Sets that build their own texture views (`temp_views`, the `rw_storage` shadow views) get a
  unique address per set and therefore never share. That is a miss, not a bug.
- ⚠ `set_object_name` on a shared group is last-writer-wins. Labels are diagnostic; do not read one
  as proof of which uniform set is bound.

### Encoder-owned redundant state (added 2026-09-01)

Three per-draw calls were unconditional and are now cached on `WGCommandBuffer::RenderState`:

| call | why it was unconditional | the cache |
| --- | --- | --- |
| `setPipeline` for the Uint16 strip variant | `command_render_draw_indexed(_indirect)` re-selected `render_handle` vs `render_handle_u16` on **every** indexed draw of a strip mesh, because the index format can change after the pipeline bind | `last_set_pipeline` holds the HANDLE, so the wrapper-identity check in `command_bind_render_pipeline` cannot answer it |
| `setViewport` | the engine re-issues the same rect per draw list | `last_viewport` (the requested values) |
| `setScissorRect` | same, plus the render-area clamp | `last_scissor` (the values **after** the clamp) |

⚠ **All three are per-ENCODER and must be dropped whenever a new `WGPURenderPassEncoder` begins**
— `reset_encoder_redundancy()`, called at both `BeginRenderPass` sites and at the push-constant-ring
mid-pass restart. A fresh encoder starts with the default full-attachment viewport and scissor and
no pipeline, and **the restart path deliberately restores neither the viewport nor the scissor**, so
a cache surviving that boundary would skip the very call that re-establishes them and draw the rest
of the pass at the attachment's extents. The restart also rebinds the **base** pipeline handle, and
records exactly that, so the next strip draw re-selects its variant.


Pipelines: on web `PipelineHashMapRD` compiles inline (RL-043), so the first draw of a new mobile
variant waited ~130 ms for Dawn's GPU-process compile while the main thread was idle (rAF busy < 1 ms).
`RDD::pipeline_creation_set_deferred` + `pipeline_is_ready` let non-blocking requests use
`wgpuDeviceCreateRenderPipelineAsync` while the ubershader draws; the completion is
`AllowSpontaneous` and only stores handles (the fork's parked attempt lost fps to per-draw polling and
Tint-worker plumbing, `references/notes/finish_async_shader_comp.md` — none of that is here).

## Driver telemetry — `window.__cgPerf` (added 2026-08-30)

The driver publishes an **always-on, release-safe** telemetry channel at `window.__cgPerf`, plus a
greppable `[CGPERF]` boot line. Storage and layout: `drivers/webgpu/cgperf_channel.h`; the JS boundary
is `_cgperf_install()` / `_cgperf_publish_build()` in the driver `.cpp`. The 1 Hz `[PERF]` text line is
unchanged and byte-compatible.

```
__cgPerf.version        1
__cgPerf.build          { engine_commit, pipeline_id, threads, adapter{…}, browser{…}, storage{…} }
__cgPerf.counters       live getter over the heap; 23 monotonic doubles (see the header's Counter enum)
__cgPerf.frames         live getter → { head, cap: 3600, stride: 13, count, buf: Float64Array }
__cgPerf.frames_schema  13 names, fixed order, index == column
__cgPerf.compiles       plain array, cap 512, { t, frame, kind: render|compute|module, label, ms, translate_ms, baked }
__cgPerf.events         plain array, cap 256, { t, frame, type, detail, count, t_last, frame_last }
__cgPerf.ts             live getter → { supported, requested, degraded_frames } — OPT-IN, see below
```
Oldest→newest row `i`, field `f`: `buf[((head - count + i) % cap) * stride + f]`.

⚠ **`frames_schema` slots 2..6 are driver-local creation counts** (render pipelines, compute
pipelines, shader modules, bind-group layouts, bind groups) — **not** the engine's five
`RENDERING_INFO_PIPELINE_COMPILATIONS_*` deltas, which the driver cannot see (deviation D-3, and the
channel says so out loud in `frames_schema_note`). A consumer that wants both merges its own
engine-side ring by `frame_idx`: on web one engine iteration is one `begin_segment` is one rAF, so
the two rings are at identical granularity by construction.

**Consumer protocol** — CommonGrounds' `perf` skill, `references/hogdot-tooling.md`, owns how the
game repo reads this channel; do not restate it here.

### The two release-visible console lines (D-1, D-7)

```
[CGPERF] build engine=<sha12> pipeline_id=<stamp> baked=0/0 threads=<0|1> adapter=<vendor>/<device|architecture> canvas_fmt=<bgra8unorm|rgba8unorm> browser=<name>/<engine>/<version> userfs=<persistent|session> persisted=<-2|-1|0|1> wgsl_cache=<entries>/<n>KiB
[CGPERF] baked=<hit>/<hit+miss> spv_wgsl=<hit>/<hit+miss> engine=<sha12> rd_miss=<n>
```

⚠ **The build line's last four fields were APPENDED 2026-09-08, never inserted.** Consumers grep
`[CGPERF] build engine=` and read fields by name, and the position of the existing six is part of a
release-visible contract. `wgsl_cache=-1/0KiB` means the persistent WGSL cache is off for this
session; `userfs=session` means the whole `user://` tree dies with the tab, which is what a Safari
private window looks like and is the difference between a known no-cache session and a mystery slow
one.

- The **first** goes out at driver init, before the first frame, so a build-currency assertion can
  key on `[CGPERF] build engine=` immediately and a device lost during boot still leaves provenance
  behind. Its `baked=0/0` is structural, not a measurement — no shader has loaded yet.
- The **second** is emitted once, ~3 s after the first `begin_segment`, and is the only line
  carrying a true baked ratio. Same `[CGPERF] ` prefix on purpose, so one grep finds both.
  ⚠ Its `rd_miss=` field is **not** redundant with `baked=` (added 2026-09-01). `baked_wgsl_miss`
  counts containers that reached the driver without WGSL; `shader_rd_miss` counts `ShaderRD`
  versions that found no container in either cache, which the driver structurally cannot see —
  a container that never reaches it cannot be counted by it. Measured: a live boot printed a
  `Shader cache miss for …` line and still reported `baked=335/335`. A nonzero `rd_miss` beside a
  full `baked=` ratio means the bake is complete for what was baked and something was never baked.
  ⚠ It is bumped on the miss itself, not inside the `is_print_verbose_enabled()` branch that
  reports it, so it counts in a release run — the only kind the bench measures.
  ⚠ It is the **one** counter fed from outside `drivers/webgpu/`, through
  `cgperf_external_count()` (declared in `cgperf_channel.h`, defined beside the channel instance,
  called from `servers/rendering/renderer_rd/shader_rd.cpp`). Keep that list short: anything the
  driver can observe belongs on the driver side, where it costs no coupling.
- ⚠ **The adapter's second field falls back to `architecture`.** Chrome leaves
  `GPUAdapterInfo.device` and `.description` empty for fingerprinting reasons on every platform
  measured (2026-08-30: `apple/metal-3` reports vendor and architecture, the other two `""`), so the
  literal `<vendor>/<device>` printed `apple/unknown` on the one line meant to identify the machine
  a report came from. All four fields stay on `__cgPerf.build.adapter` verbatim.

Six rules, each of which cost something to learn:

- ⚠ **Never cache a typed-array view over the wasm heap.** `-sALLOW_MEMORY_GROWTH=1` detaches it, and
  the heap grows during world load — exactly when the interesting stalls happen. Both getters
  re-derive from `Module['HEAPF64']` / `Module['HEAPU32']` on every read.
- ⚠ **One clock, and the offset is MEASURED, never assumed.** `emscripten_get_now()` has two
  definitions in one toolchain and the build picks one silently — verified in the generated JS of
  both templates built from this tree (emcc 6.0.8-git, 2026-08-30):

  | build | `_emscripten_get_now` |
  | --- | --- |
  | `threads=yes` | `() => performance.timeOrigin + performance.now()` |
  | `threads=no` | `() => performance.now()` |

  So the install brackets a `MAIN_THREAD_EM_ASM_DOUBLE` read of `performance.now()` between two
  `emscripten_get_now()` reads and stores the midpoint difference as `time_origin_ms`. That is
  correct under both definitions and on a worker, whose own performance origin differs from the
  window's (`proxy_to_pthread` is off by default but is one linker flag away). The one-time install
  and boot blob are `MAIN_THREAD_EM_ASM` so the object lands on the page's `window`, not a worker's
  global.
  ⚠ **This was shipped wrong and the failure was total and silent** (found 2026-08-30 by running the
  gate, not by reading it): hard-coding the `threads=yes` form made every timestamp on a nothreads
  template ≈ `-1.79e12`, and `begin_segment`'s `if (cgperf_prev_begin_ms > 0.0)` guard then never
  fired, so the frame ring — the centrepiece — stayed empty for the entire session with no error
  anywhere. Hence the second rule below.
- ⚠ **Never gate state on the sign of a clock reading.** `cgperf_have_prev_begin`,
  `cgperf_have_first_begin` and `WGFence::submit_stamped` are explicit flags for exactly this reason:
  a `> 0.0` test conflates "not yet stamped" with "stamped on a clock whose zero is not page load",
  and the second case disables the instrument rather than reporting anything.
- ⚠ **`EM_JS_DEPS` is mandatory** for a JS-library helper used only inside an `EM_ASM` body
  (`UTF8ToString` here). Emscripten does not scan those bodies; miss it and the template links clean
  and dies in the browser.
- ⚠ **clang-format formats `EM_ASM` bodies as C++, and this repo is clang-format green.** A JS object
  literal's `key : value` desynchronises its brace tracking and it reindents the whole file; `!==` is
  not a C++ token and gets rewritten to `!= =`, which silently breaks the JS. Build every object with
  property assignments, use function *declarations* rather than assigned function expressions (the
  semicolon gets stripped), and never write `:` or `!==` in an `EM_ASM` body. ⚠ The pre-existing
  `WEBGPU_VERBOSE` diagnostic block already carries two `== =` from this trap and does not parse.
- ⚠ **`EM_ASM` is a macro** — its body splits on every top-level comma; parentheses protect one,
  brackets and braces do not. Field-name lists cross the boundary newline-joined, once.

Per-frame cost is bounded structurally, not by discipline: the ring is static `.bss` (≈366 KB, so it
costs no file bytes), and the only per-frame JS crossings are two-to-three `emscripten_get_now()`
imports, one of which replaces the `EM_ASM_DOUBLE` `begin_segment` already paid. A `static_assert` in
the header fails the build if a name list ever drifts from its enum.

**Verified end-to-end 2026-08-30** against freshly built templates on a real GPU (`apple/metal-3`),
not by reading: the ring recorded 403/403 frames on **both** the nothreads and the threads template,
and `compiles[].t` (2960 ms) agreed with `events[].t` (2948 ms) on the page's own `performance.now()`
timeline. Sample ring stats from that run, for calibration: `cpu_frame_ms` p50 8.37 / p95 16.03,
`submit_ms` p50 0.025 / p95 0.055, `draw_calls` p50 1026 / max 8194, `fence_lag` p50 0.87 with 76 of
that dump's 403 frames negative (worst −71.96 ms) — a fifth of the frames completed with the CPU
already past the submit.

`build.pipeline_id` is the **template's** Tint translation stamp, newly generated for `webgpu=yes`
builds by `drivers/webgpu/SCsub` from the same input list and builder as the editor's copy, so the two
agree by construction. Comparing it against the editor's stamp is what detects a template that
translates differently from the pck it was fed.

### The `boot_mark` event (added 2026-09-21)

`OS_Web::benchmark_begin_measure()` publishes one event, `{type: 'boot_mark', detail:
'Startup/Main::Start'}`, at the entry of `Main::start`. It is the **only** mark a released web build
puts inside its own startup: every `OS::benchmark_*_measure` call in `main/main.cpp` compiles out of
an export template (`#ifdef TOOLS_ENABLED` in `core/os/os.cpp`), and CommonGrounds measured
**1.55 s at 1x and 6.2 s at 4x with nothing in it at all** between the renderer's first console line
and the first autoload `_ready`. This mark cuts that window into `Main::setup2`'s tail and
`Main::start`'s own script and scene loading.

- **Overriding the OS method is the mainline seam, not a fork invention** — `OS_Android` overrides
  the same three methods for its own tracing. Nothing in `main/main.cpp` changes, so this costs
  nothing at the next rebase-forward.
- ⚠ **Widening it to every mark is one edit and is deliberately not taken.** `events` holds 256
  records; ~50 boot marks would evict a quarter of a session's driver events for a one-off reading.
- The event goes through `__cgPerf._event`, so it is absent with any other rendering driver and on
  every other platform, and it carries the page's `performance.now()` stamp like every other event.

### Reading `compiles`, `events` and `fence_lag` (added 2026-08-30, chunk 2)

- ⚠ **`ms` times the `wgpuDevice*Create*` call's RETURN, not the GPU's compile.** Dawn
  defers real backend compilation to first draw — a fully baked project measured ≈0 s of JS-visible
  GPU compile while the stall reappeared at first draw. What the number *is* worth: it is the
  **synchronous render-thread** cost, which is exactly what `pipeline_hash_map_rd.h`'s inline compile
  spends inside the frame. Do not read a 0.3 ms `'render'` record as "pipeline creation is free".
- Five creation sites, all recorded: the main-path and specialization `createShaderModule`, the base
  and Uint16-strip `createRenderPipeline` (a strip primitive genuinely pays two), and
  `createComputePipeline`. `baked` on a pipeline record comes from `WGShader::used_baked_wgsl`; on a
  specialization module it is always `false` — but do NOT read that as "the bake misses
  specializations" (a 2026-08-30 audit did, and chased a non-gap): a **baked** shader never reaches
  the spec-module path at all, because its `--overrides` WGSL carries `@id()` declarations and
  specialization becomes `WGPUConstantEntry` at pipeline creation. A `specmod#` record existing at
  all means a bake **miss** (or, with `webgpu_runtime_overrides` on, a frozen-retry fallback —
  `override_translate_fallback` counts those).
- ⚠ **`translate_ms` is the second, separate number, and it is the big one** (added 2026-08-30). `ms`
  brackets only the create call; `translate_ms` brackets everything before it — the SPIR-V
  spec-constant patch, Tint, and every WGSL rewrite pass — which was previously not measured at all.
  Reconciling the 2026-08-30 gauntlet artifacts put the unmeasured half at **23.3x** the measured one
  (293.9 ms measured vs ≈6.8 s of synchronous in-frame work between consecutive records), so any
  sizing taken from `ms` alone describes ~4% of the real cost. `ms` is deliberately unchanged so the
  existing series stays comparable. A `baked` record reports a near-zero — not exactly zero —
  `translate_ms`: baking skips Tint, not the shared rewrite passes. `render`/`compute` records
  report `0.0`, because the modules they consume push their own records.
  ⚠ **`counters.translate_ms` is the monotonic session sum and is the only translate number that
  survives `COMPILE_CAP = 512`.** Every recorded run truncates to its tail; quote the counter, not
  a sum over `compiles[]`. It also charges failed translations, which produce no record.
- **A specialization record names its shader** — `specmod#<n>:<shader>:stg<N>` (added 2026-08-30).
  The id stays first so a `specmod#` prefix match and the consecutive-pair analysis keep working.
- ⚠ **Identical `events` records coalesce** into `count` / `t_last` / `frame_last` instead
  of pushing. `acquire_fail` and `resize_skip` can fire every frame of a bad run, and 256 identical
  records would evict every other event in the session — destroying the context that makes the run
  diagnosable. The `counters` carry the true totals regardless. Every event site also keeps its
  original `WARN_PRINT_ONCE` / `ERR_PRINT_ONCE` / `console.error`: those are the only signal a session
  without the in-page harness gets. ⚠ The comparison window is the **last 8** records, not the last
  one: a single-record window is defeated by any interleaving, and the 3310 `uncaptured_error`s of
  2026-08-30 arrived as a strictly alternating pair that never coalesced, so 256 slots held 128
  frames of a ~1655-frame burst and evicted every earlier event in the session. Do not widen it
  further — a large window stops a genuine per-frame storm of *distinct* events from coalescing.
- **`fence_lag` is signed, and the sign is the whole point.** `fence_wait()` force-signals a fence the
  GPU has not reported on, to avoid deadlocking the single-threaded browser main loop — so the driver
  reports completions it never observed and the CPU can run arbitrarily far ahead. Positive = a real
  `signal - submit` measurement from the work-done callback. Negative = the callback had not fired,
  and the magnitude is how far past the submit the CPU had already run. Zero = no fence waited that
  frame. ⚠ The force-signal itself is deliberately **unchanged** — measuring it is in scope, fixing it
  is not. ⚠ `WGFence::signal_time_ms` is stamped **before** the `freed` check in
  `_fence_work_done_callback`, which deletes the fence and returns.

### GPU timestamp queries — opt-in, and how to judge the numbers (added 2026-08-30, chunk 3)

Timestamp readback is **off by default and always will be until `degraded_frames` says otherwise.**
Turn it on for one session with **`?cgperf_ts`** in the URL (no re-export needed — that is the whole
point of the flag), or with the project setting **`rendering/rendering_device/webgpu_timestamps`**.
⚠ That setting is registered from the web-only driver, so **it never appears in the editor's Project
Settings dialog** — write the line into `project.godot` by hand.

- ⚠ **`writeTimestamp` is gone, and it took the render loop with it (fixed 2026-09-21).**
  `GPUCommandEncoder.writeTimestamp` was an early Chrome extension; the spec removed it and
  **Chrome 153 dropped the method**. emdawnwebgpu still forwards `wgpuCommandEncoderWriteTimestamp`
  straight to it (`library_webgpu.js`), so `?cgperf_ts` died with
  `commandEncoder.writeTimestamp is not a function` and a black canvas. The spec's replacement
  writes only at a **pass boundary**, so `command_timestamp_write` now issues an **empty compute
  pass** carrying `timestampWrites`: the beginning of that pass is a GPU timestamp at exactly the
  point in the command stream the engine asked for, and no real pass descriptor in the driver
  changes. `RenderingDevice::capture_timestamp()` refuses to run inside a draw, compute or
  raytracing list, so a capture is never mid-pass.
- ⚠ **`WGPU_QUERY_SET_INDEX_UNDEFINED` does NOT work through emdawnwebgpu.**
  `WebGPU.makePassTimestampWrites` copies both indices out of the struct as plain `u32` and never
  converts the sentinel to `undefined` (several neighboring fields in that file do), so the browser
  receives `4294967295` and rejects it as out of range. **Both ends of a pass pair must therefore be
  real, in-range and distinct.** The query set is allocated at `2 * count` and capture `i` sinks its
  unwanted end write at `count + i` — which also keeps every index written at most once per command
  buffer. Only the lower half is ever resolved or read.
- **The consumer is the engine's own frame profile, not a new channel.**
  `RenderingServer.set_frame_profiling_enabled(true)` plus `get_frame_profile()` returns one
  `{name, gpu_msec, cpu_msec}` per `RENDER_TIMESTAMP` site — ~90 named passes a frame — and it is
  GDScript-visible on every backend. Nothing needs to be added to `__cgPerf` for per-pass GPU ms.
  ⚠ Captures only happen while `RSG::utilities->capturing_timestamps` is set, so `?cgperf_ts` alone
  measures nothing: the game must turn frame profiling on as well.
- **Why it was off.** The imported driver hard-disabled it: a stuck `mapAsync` on the readback buffer
  produces `buffer used in submit while mapped` validation errors that corrupt rendering. ⚠ Reading
  the code says the hazard is **already defended three times over**, all landed in the same import
  commit (`813189e2c4`): `command_buffer_end` drains → unmaps → drains → re-checks and **skips the
  resolve entirely** on a still-stuck buffer, so the copy is never encoded;
  `command_queue_execute_and_present` never issues a second `mapAsync` while one is outstanding; and
  `_timestamp_readback_callback` discards stale callbacks by generation. That was a reading, not a
  result, which is why the flip shipped opt-in rather than default.
- **First result, 2026-08-30 (chunk 4).** `smoke_test.mjs --query=cgperf_ts` against the `benchdraws`
  bench reported `ts = {supported: true, requested: true, degraded_frames: 0}` over 403 frames on
  `apple/metal-3`, exit 0, with no rendering corruption — the first evidence that path has ever
  produced. ⚠ **One run, one adapter, one browser** (Playwright's bundled Chromium on macOS/Metal);
  the run log does not distinguish which of the two templates carried it, so treat even the
  threads/nothreads split as unproven. Nothing at all is known about TIMESTAMP QUERIES on Firefox,
  Safari, or any Windows/Linux adapter — the 2026-09-08 cross-browser section below covers boot and
  translation on those two, not this path. That is not enough to flip the default — it is enough to
  stop calling the defense unexercised. The bar for flipping is `degraded_frames = 0` across more than one adapter.
- ⚠ **`__cgPerf.ts.degraded_frames` is the number that decides whether a GPU timing is real.** It
  counts every resolve the skip path threw away. While it climbs, rendering stays correct and the
  timings quietly stop advancing — the failure mode is *stale numbers*, not an error. A nonzero value
  means the run's GPU times are incomplete and a consumer must say so. A stuck buffer also costs one
  extra `wgpuInstanceProcessEvents` per pool per frame for the rest of the session; that is the one
  real cost of the flip, and the counter is how it gets caught.
- The skip path now also emits a `WARN_PRINT_ONCE`. It was previously silent in every tier.
- `ts` is a **live getter** over the heap for the same reason `counters` is: `degraded_frames` is
  bumped by a plain `double` store from C++ on a path that can run every frame, so an `EM_ASM` there
  would put a JS crossing on the per-frame path in exactly the state where the driver is struggling.

## Firefox and Safari — the first measurements (2026-09-08)

⚠ **This supersedes "Nothing at all is known about Firefox, Safari, or any Windows/Linux adapter"
for those two browsers.** Everything below is one machine (M5 MacBook Pro, macOS 27 beta), one
build, the perf bed's `world` scene exported unbaked. It is a first data point, not a survey — the
Windows and Linux half is still unknown.

| | Chrome 152 | Firefox 155.0 | Safari 27.0 |
| --- | --- | --- | --- |
| `navigator.gpu`, boots, renders | yes | **yes** | **yes** |
| `GPUAdapterInfo` | `apple` / `metal-3`, device+description empty | **all four fields EMPTY** | **all four fields `"apple"`** |
| `float32-blendable` | available | **NOT available** | available |
| `uncaptured_error` over a full session | 0 | 0 | **1, reproducible** |
| cold SPIR-V→WGSL, 339 stages, shipped template | 3 080 ms | 3 916 ms | 3 113 ms |

- ⚠ **A retracted number, kept because the mistake is the lesson, and because the A/B that killed it
  is worth more than the number was.** A first Firefox pass measured **37 649 ms** for that last row
  — a 9× gap over Chrome that would have become this session's headline. It was **CPU contention,
  and nothing else**: that run happened while four web templates were compiling at `num_jobs=4` on
  the same machine. The controlled A/B, both arms idle, same scene, same fresh profile:

  | Firefox 155 cold `translate_ms` | non-`production` template | shipped `production` template |
  | --- | ---: | ---: |
  | idle machine, one A/B pair | **3 804 ms** | **3 740 ms** |
  | machine compiling four templates | 37 649 ms | not measured |

  So the build flags are worth ~2 % and the background load **~10×**. **Never quote a browser
  number taken while the machine is building.** ⚠ The corollary is more useful than the warning: a
  contended machine multiplied Firefox's synchronous translation by ten, which is a reasonable proxy
  for the low-end hardware the reports come from — but it must be labeled as load, never as
  "Firefox is slow".
- ⚠ **Safari raises a real `GPUValidationError` that no other browser does**, once per session:
  `storageBufferCount(9) > maxStorageBuffers(8)`. Safari reports the WebGPU **spec minimum** of 8
  storage buffers per shader stage and the forward-mobile bind group asks for 9 — the
  push-constant ring at binding 120 in group 3 is the ninth. `maxUniformBuffers`,
  `maxSamplersPerShaderStage`, `maxSampledTextures` and `maxStorageTextures` all pass; only the
  storage-buffer count fails. **Something does not draw on Safari.** Not diagnosed further here;
  it is the first hard capability gap the port has hit, and it is structural rather than a bug.
- The adapter row is why the boot line needed a browser field at all: on Firefox
  `adapter=unknown/unknown`, and Safari answers the literal string `apple` to all four questions,
  so the device name prints as `Apple - apple - apple - apple`. Neither identifies an
  implementation; `browser=` does.
- The depth-texture blank-fallback warnings (`_warn_fallback_substitution`) fire on Firefox and
  Safari in this scene. Not investigated.

**How to reproduce without Playwright.** `webgpu_tests/scene_smoketest/open_3browsers.mjs` is the
sanctioned three-browser tool but needs `playwright` installed, which this tree does not carry. The
2026-09-08 runs instead served the export from a plain node server and launched the real browser
binary, letting the PAGE report itself back over HTTP — no automation driving the window, which is
also the rule here. Two mechanics are load-bearing and cost time to learn:

- ⚠ **Pin the server port.** The origin is part of the IndexedDB partition key, so `listen(0)` makes
  every run a different origin and `user://` can never survive one. A whole first attempt at the
  two-session measurement reported "the cache does not persist" for exactly this reason.
- ⚠ **Safari has no CLI profile flag**, so isolation comes from the origin instead: a port that
  Safari has never seen is a fresh partition, which makes run 1 genuinely cold without touching any
  other browsing data. `open_3browsers.mjs` uses three ports for the same reason.
- ⚠ **Give the page time to die.** The report is sent, the page navigates to `about:blank` (which is
  what fires `pagehide`), and only then may the browser be killed — 20 s here. Kill it sooner and the
  IndexedDB reconcile is still running, which looks exactly like a cache that does not work.
- ⚠ **A fresh Firefox profile opens an onboarding tab**, which can take focus from the measured one.
  A backgrounded tab throttles `requestAnimationFrame`, and on web rAF **is** the engine's main
  loop — so the run keeps reporting, just from a page that is barely running. Write
  `browser.aboutwelcome.enabled=false` (and `trailhead.firstrun.didSeeAboutWelcome=true`) into the
  profile's `user.js`, and cross-check every run against the bench's own `visible=1` and a steady
  fps near the refresh rate before believing its numbers. Checked for the 2026-09-08 runs: all
  `visible=1` at 112–120 fps, so none of them was throttled.
- ⚠ **Set the storage permission in `user.js` too** — `permissions.default.persistent-storage` 1 to
  grant, 2 to block. Otherwise `persist()` raises a dialog a human has to answer, which makes the
  durability state of a run depend on whether somebody clicked, in a series measuring durable
  storage. That happened here, and those runs had to be discarded.

## The persistent WGSL cache — `user://wgsl_cache` (added 2026-09-08)

The in-memory `_spv_to_wgsl_cache` lives for the process lifetime, and in a browser **the tab is the
process**. Every visit paid Tint again for every shader the export bake did not serve. The engine's
own `user://shader_cache` does not close that gap: `ShaderRD::_save_to_cache` stores **SPIR-V**, so a
hit there skips glslang and still pays full Tint, on the main thread, inside the frame.

⚠ **No browser caches the TRANSLATION.** A browser-side WebGPU pipeline cache — Chrome has one; the
others are not known to — starts *after* WGSL exists, so it can never remove a Tint run. Measured
2026-09-08: a warm Chrome profile with `?webgpu_no_wgsl_cache` pays the full cold translation again.
The saving here is engine-side or it does not happen.

**Measured 2026-09-08** — the perf bed's `world` scene exported UNBAKED (339 translated stages, the
maximal case), shipped release `nothreads` template, idle machine, one browser profile per column,
two consecutive sessions. Full table and method: `webgpu_tests/perf/HANDOFF.md` § r10.

| `counters.translate_ms` | Chrome 152 | Firefox 155 | Safari 27 |
| --- | ---: | ---: | ---: |
| first visit | 3 080 | 3 916 | 3 113 |
| warm visit | **281** | **403** | **170** |

1.9 MB on disk. `spv_wgsl_cache_miss` goes 339 → **0**; a warm Chrome profile run with
`?webgpu_no_wgsl_cache` returns to 3 299 ms, which is the control that says the win is the cache and
not warm-up. The `threads=yes` template behaves identically (4 178 → 250 ms).

- Layout: one flat directory, one file per entry, named `<build:8>-<key:16>-<size:8>.wgsl`. The
  payload is zstd over the Tint output, behind a 32-byte header (magic, format version, build salt,
  key, flags, raw size).
- **The name carries everything the init scan needs**, so a cold start is one `DirAccess` listing
  and opens nothing it is about to delete. Anything that does not parse, or names another build, is
  removed unopened.
- ⚠ **Deliberately NOT a directory per build.** That is the mistake `user://shader_cache` makes —
  `GODOT_VERSION_HASH` is a path component there, so every engine rebuild orphans a whole subtree
  (see the `engine` skill). One flat directory plus a build tag in the name cannot do that.
- Cap and eviction: `rendering/rendering_device/webgpu_wgsl_cache_size_mb`, default **64**, `0`
  disables. Over the cap, the coldest entries go until the store is back at 90 %. ⚠ Registered from
  a web-only driver, so it never appears in the editor's Project Settings dialog — write it into
  `project.godot` by hand. `?webgpu_no_wgsl_cache` in the URL turns it off for one session, which is
  the A/B arm that needs no re-export.
- ⚠ **A cap BELOW the working set is worse than no cache at all.** Measured 2026-09-08 with the cap
  forced to 1 MiB against a 1.94 MB working set: session 1 stored 339 and evicted 225, ending at
  114 entries / 998 560 B (correctly under the cap); session 2 booted with those 114, **hit zero of
  them** and evicted 337. Entries found by the init scan are the coldest class, so each new store
  throws one out just before it would have been asked for — classic thrash, and the session pays
  every write for nothing. The default 64 MB is ~33× the measured need; do not tune it down without
  measuring `wgsl_disk_hit` afterwards.
- ⚠ **Recency is real within a session and approximate across them.** Entries found by the init scan
  start cold, so "not used this session" is the first class evicted; within a session it is true
  LRU. Nothing on this platform can update an access time without rewriting the file, and rewriting
  one per hit would put the entire warm cache back through IndexedDB on every boot.

### What is cached, and why the key is what it is

The entry is the Tint output **exactly as `_spv_to_wgsl_cached` returns it** — before
`_apply_common_wgsl_passes`, the `read_write` split and the depth-sample rewrite, all of which the
two call sites run afterwards on whatever they are handed. Caching anywhere else would give a caller
a different string on a hit than on a miss.

⚠ **Poisoning is the failure mode**, so the key carries everything that decides the WGSL text
byte-for-byte (RL-027):

| part | why |
| --- | --- |
| the SPIR-V bytes | two murmur3 passes, as the in-memory key already did |
| `SPV_WGSL_OVERRIDES_KEY_SALT` | the same salt, for the same reason — the two modes emit different text |
| `GODOT_VERSION_HASH` | everything the engine can change about the SPIR-V that arrives |
| `TINT_BAKE_PIPELINE_ID` | the pass list, the preprocessing and this driver's own source, which is already a pipeline-id input |

The last two are hashed into one **build salt** that is both the file-name prefix and a header field,
so a stale entry is caught by the listing *and* re-checked before its bytes are used. A file that
fails any check is deleted rather than retried: a cache that can hand back the wrong text is worse
than no cache, and the cost of being wrong is a shader that renders incorrectly with nothing in the
console.

⚠ **A frozen-retry fallback is recorded in the entry's flags.** `_spv_to_wgsl_cached` caches a
frozen translation under the *overrides* key when the override-preserving attempt fails, and bumps
`override_translate_fallback`. A disk hit re-bumps it from the stored flag — without that the
counter would read 0 on every warm session while the shaders were still degraded, which is exactly
the silence the counter exists to break.

### Three new counters, and one that changed meaning

| counter | means |
| --- | --- |
| `wgsl_disk_hit` | the persistent cache served a translation a PREVIOUS session paid for |
| `wgsl_disk_store` | a fresh translation was written to it |
| `wgsl_disk_evict` | an entry was dropped to stay under the cap |

⚠ **`spv_wgsl_cache_hit` now counts BOTH tiers.** The two answer the same question — did Tint have
to run — and the console line's `spv_wgsl=<hit>/<total>` ratio would otherwise silently lose every
shader the disk served. `hit - wgsl_disk_hit` is what the in-memory cache answered. On a first-ever
visit `wgsl_disk_hit` is 0 by construction; on a second visit of the same content it is the whole
point. `store` climbing every boot with `hit` stuck at 0 means the writes are not surviving — read
`build.storage` next, not the cache code.

## `user://` on web actually surviving the tab (added 2026-09-08)

Three edges, all in `platform/web/js/libs/library_godot_os.js`, all of which made the caches above
(and every other `user://` write) less durable than they looked.

- **`pagehide` now calls `GodotFS.sync()`.** Nothing did before — grep the directory. The engine
  already schedules a sync on the frame after any closed `/userfs` write
  (`OS_Web::file_access_close_callback` → `main_loop_iterate`), but a sync in flight when the tab
  goes away loses that batch, and `idb_is_syncing` suppresses a second one, so during a compile wave
  the newest writes are precisely the ones still queued. ⚠ **`pagehide`, not `beforeunload`** —
  `beforeunload` does not fire on mobile Safari or on a backgrounded tab the browser discards, which
  are the sessions that lose a cache.
  ⚠ `GodotFS.sync(true)` **skips the in-flight guard and does not touch `_syncing`**. A page that is
  going away cannot wait for the running sync and then start another. Two concurrent IDBFS
  reconciles read the same in-memory tree and write the same entries, so the redundant one costs a
  transaction, not consistency — and clearing `_syncing` from the forced path would tell the other
  sync's owner it had finished.
- **Durable storage is now REPORTED always and REQUESTED only on demand.**
  `navigator.storage.persisted()` runs at boot unconditionally — it never prompts — and publishes
  the state. `navigator.storage.persist()`, which can prompt, runs **only** with
  **`?webgpu_persist_storage`** in the URL. ⚠ There is deliberately no project setting: this code
  runs before the engine starts, so no project setting is readable yet.
  `build.storage.persisted` is **-2 not requested** (the default), -1 requested and unanswered,
  0 denied, 1 granted.
  ⚠ **What the three browsers actually answered, measured 2026-09-08 against `127.0.0.1`:**

  | browser | `build.storage.persisted` |
  | --- | --- |
  | Chrome 152 | **0 — denied**, fresh profile and reused profile alike |
  | Safari 27 | **0 — denied** |
  | Firefox 155 | **-1 — never answered** across three visits on a fresh profile; **1 — granted** from visit 2 on a profile that had already seen the request |

  ⚠ **The Firefox `-1` is a permission doorhanger nobody clicked, and that is CONFIRMED, not
  inferred** — the repeated launches during this session raised the dialog on Ethan's screen every
  time. The promise simply never settles while it is open.
  ⚠ **And the grant buys the cache nothing.** Every measurement kept in this skill ran with no
  durable grant (Chrome and Safari denied, Firefox unanswered) and every warm boot still hit the
  full cache. The grant protects `user://` from *eviction under storage pressure*; it does not gate
  whether IndexedDB persists. `userfs_persistent` is the flag that decides whether the cache can
  work at all.
  ⚠ So a boot-time `persist()` ships a dialog to every Firefox player for a benefit nothing here can
  measure. **It is therefore OPT-IN** — see the flag below. `persisted()`, which never prompts, still
  runs unconditionally so the state is reported.

  **The controlled experiment**, Firefox 155 with the permission written into the profile's
  `user.js` before launch (no dialog possible, no human deciding), fresh profile per arm:

  | condition | `persisted` | cold `translate_ms` | warm `translate_ms` | warm hits |
  | --- | ---: | ---: | ---: | ---: |
  | granted (`permissions.default.persistent-storage=1` + `?webgpu_persist_storage`) | 1 | 3 823 | **349** | 339 |
  | default — never requested | -2 | 3 762 | **336** | 339 |

  Identical. ⚠ This experiment exists because the first Firefox series ran with a human answering
  the dialog by hand, sometimes with "remember this decision" — so durable storage was granted for
  some runs and not others, in a series whose subject *is* durable storage. Those runs were
  discarded. **Set the permission in the profile; never let a dialog decide a condition.**
- **The verdict is published**, because a no-cache session must say so rather than looking like slow
  hardware: `__cgPerf.build.storage.userfs_persistent` (false = `syncfs(true)` failed at boot,
  `GodotFS._idbfs` is false, `user://` is per-session RAM — a Safari private window),
  `.storage.persisted` (-2 not requested, -1 unanswered, 0 denied, 1 granted) and the WGSL cache's own entry count,
  bytes and cap. Both are on the boot line too.

⚠ **What is still open: whether visit 1 is always kept.** Measured 2026-09-08 on the shipped
template with an idle machine and a 20 s window between the report and the tab closing, **every**
browser kept all 339 entries from visit 1. Earlier runs under build load, with that window cut to
5 s, appeared to lose part of it — but those runs also had a human answering storage-permission
dialogs partway through, so **they are withdrawn rather than explained**; the loss was never
attributed. What remains true regardless is the mechanism that would produce it: the files reach the
Emscripten FS immediately, but reach IndexedDB only through `FS.syncfs(false)`, a **whole-mount
reconcile** whose cost grows with the mount, and its callback reports success whether or not the
tail made it. A slow machine plus an abrupt tab close is the shape that would lose entries, and
nothing would say so.
**The fix shape, when someone spends on it:** write the WGSL cache to IndexedDB directly — a small
async key/value store in `library_godot_os.js`, one small transaction per entry — so each entry
commits independently of the mount. Platform-layer only, no renderer semantics, verifiable the same
way this batch was.

## Sample volumes and the suspended AudioContext (added 2026-09-21)

⚠ **A `GainNode.gain.value` write is an insert into an automation timeline, and a context that is
not `running` never drains it.** `AudioServer` writes six gains per active positional voice per
physics tick, so on a page whose audio was never unlocked by a click **every write costs more than
the last one**: CommonGrounds measured `setVolumes` going 1.5 ms → 1624 ms per 12 s window between
t≈40 s and t≈215 s of one idle page, taking whole-frame busy from 4.26 to 6.37 ms. With the context
running the same page is flat for 170 s. It bites every `cg bench web` page (no user gesture), the
menu before the first click, and any tab with autoplay blocked.

- **`AudioDriverWeb::set_sample_playback_bus_volumes_linear` returns early unless
  `audio_context.state == AUDIO_CONTEXT_RUNNING`.** That skips the `itos()`+`utf8()` of the playback
  id, both scratch buffers and the JS crossing, not just the gain writes.
- ⚠ **A skipped write means the node never took the value, so the cache cannot be trusted across a
  state change.** `ctx.onstatechange` bumps `GodotAudio.sampleVolumeEpoch`, and a `SampleNodeBus`
  whose epoch is behind writes all six gains unconditionally — that is what stops a voice keeping a
  stale volume after the first click. A fresh bus starts at epoch `-1` for the same reason: a
  `GainNode` starts at **1.0**, not at 0, so its first write can never be elided.
- **With the context running, a gain is written only when it moved by more than
  `GodotAudio.VOLUME_EPSILON` (1e-5) from the value the node last took.** Comparing against the last
  *written* value, never the last *requested* one, is what bounds a slow ramp's error at one epsilon
  instead of letting it accumulate.
- **Three allocations per call per voice per tick are gone**: `Array.from(buses)`, the `.map()` to
  `Bus` objects and a `volumes.slice()` per bus. `setVolumes` takes bus indexes and reads `volumes`
  at an offset; the C++ side reuses two `thread_local LocalVector`s.
- ⚠ **The playback id is still a decimal STRING on every call** — `itos(instance_id).utf8()` in C++,
  `UTF8ArrayToString` in JS, and a `Map` keyed by that string. Making it numeric touches ~10
  `godot_audio_sample_*` signatures plus `_sample_playback_finished_callback`, which parses it back,
  so it was left alone. It is the next thing to remove on this path.
- ⚠ **Unrelated upstream defect, left alone deliberately:** `GodotChannel.CHANNEL_SR` is `8` while
  `MAX_VOLUME_CHANNELS` is `8`, so that channel has always read out of range and written 0. The
  rewrite preserves that exactly rather than quietly changing a surround mix.

## The dlink side module and `$asyncLoad` (read before streaming-compiling it)

**Chrome code-caches WebAssembly only for `compileStreaming` / `instantiateStreaming` over a
`Response`.** The `dlink_enabled` side module — 52 MB for CommonGrounds — goes through
`$asyncLoad` → `readAsync` → `arrayBuffer()` → `WebAssembly.instantiate(bytes)`, so **no visit ever
reuses compiled code**, while the 1.4 MB main module already streams. Moving the side module onto
`compileStreaming` is worth a whole recompile per visit. It has not been done, and this section is
why.

**Verified against the pinned emsdk (`src/lib/libdylink.js`, read at 6.0.9): the Module path is
equivalent, on the main thread and on the 8 pthread workers alike.**

- `getDylinkMetadata(binary)` has an explicit `binary instanceof WebAssembly.Module` branch that
  reads `dylink.0` through `WebAssembly.Module.customSections`. Custom sections survive compilation.
- `loadWebAssemblyModule`'s `loadModule()` handles a Module on **both** branches — async
  (`new WebAssembly.Instance(binary, info)`) and sync (`binary instanceof WebAssembly.Module ?
  binary : new WebAssembly.Module(binary)`).
- `postInstantiation` stores `sharedModules[libName] = module` on the main thread only, and every
  worker's `loadLibData` returns that Module. **The workers already take the Module path today**, so
  handing the main thread a Module changes nothing about them.

⚠ **The blocker is that `$asyncLoad` is SHARED, and overriding it by URL suffix breaks the
GDExtension.** `FS_preloadFile` (`libfs_shared.js`) calls `asyncLoad(url)` and hands the result
straight to `FS_createDataFile`; `emscripten_wget_data` and `emscripten_async_wget_data` copy it
into the heap. CommonGrounds preloads its Rust extension's `.wasm` through `engine.preloadFile`, so
a `url.endsWith('.wasm')` override would write a `WebAssembly.Module` into the Emscripten FS and the
client would boot with no simulation core — the 2026-09-16 outage class, exactly.

**The safe shape, when someone spends on it:** scope by URL, never by suffix. Both
`dynamicLibraries` and `locateFile` are in scope in the generated JS, so the override compares the
requested URL against `dynamicLibraries.map(locateFile)` **at call time** (a game-supplied
`Module.locateFile` rewrites asset URLs, so the set cannot be precomputed). Everything else keeps
the byte path untouched.

Three more things that must be decided, not discovered:

- ⚠ **The fallback re-downloads.** `compileStreaming` consumes the `Response` body, so a `catch`
  cannot recover it: falling back to `readAsync(url)` issues a **second** request for the whole 52 MB.
  `response.clone()` avoids that and buffers the entire body in memory instead. Neither is free.
  Whatever is chosen, count it — a silent fallback is a silent regression.
- ⚠ `compileStreaming` **requires `Content-Type: application/wasm`** and throws otherwise. Caddy
  serves it locally; the edge has to be checked before this ships.
- ⚠ **`libdylink.js` is upstream's generated JS and moves between releases.** The reading above is
  6.0.9 (the local Homebrew keg at the time); CI and the shipped templates pinned 6.0.8 then and
  pin **6.0.12** since 2026-12-20. Re-read it at the pinned version before landing anything that
  depends on these branches.

Seeding `sharedModules` from the page instead was considered and does not work as it stands: it is a
module-scope `var` in `runtime_pthread.js`, not a property of `Module`, so nothing outside the
generated JS can reach it without exporting it first.

## Browser identity (added 2026-09-08)

Nothing under `drivers/webgpu/` could tell Chrome from Safari from Firefox; `navigator.userAgent` was
read only for OS and keyboard purposes and `GPUAdapterInfo` reports vendor and architecture, not the
implementation.

`GodotOS.browser_id()` in `library_godot_os.js` is the engine's **one** classifier, and both
consumers read it so they cannot disagree about a session:

- `OS.has_feature("web_browser_<name>")` and `OS.has_feature("web_engine_<engine>")` from GDScript —
  names are `chrome`, `chromium`, `edge`, `firefox`, `safari`, `opera`, `samsung`, the three iOS
  brands (`chrome_ios`, `firefox_ios`, `edge_ios`) and `other`; engines are `blink`, `gecko`,
  `webkit`, `other`.
- `godot_js_os_browser_id()` (declared in `platform/web/godot_js.h`) → `__cgPerf.build.browser`
  `{name, engine, version}` and the boot line's `browser=` field.

⚠ **`engine` is the load-bearing half.** On iOS every brand is WebKit, and what decides how WebGPU
behaves is the implementation, not the badge. Brand order in the table matters: Chrome's UA contains
`Safari`, Edge's contains `Chrome`, and Safari reports its own version as `Version/x.y`.

⚠ **Report and schedule with this; NEVER relax a correctness workaround on it.** A validation-driven
rewrite runs for every browser, because the browser that needs it is the one whose UA string the
next release changes.

## Microbench gates — `[CGBENCH]` (added 2026-08-30, chunk 3)

`webgpu_tests/test_project/` carries three driver microbenches beside the correctness gates, reached
by the same `?scene=<key>` dispatcher (`scripts/shader_coverage.gd`): **`benchcompile`**
(first-use compile cost by shader class), **`benchdraws`** (draw-call throughput vs. ramped instance
count) and **`benchsubmits`** (encoder splits + `submit_ms` vs. ramped SubViewport count). Shared
plumbing is `scripts/bench_common.gd`.

- They emit `[CGBENCH] …` lines only. `smoke_test.mjs` takes `--expect-prefix=<p>`, `--scene=<key>`
  and `--query=<raw>` so one harness drives a bench: e.g.
  `node smoke_test.mjs ./export --scene=benchcompile --expect-prefix='[CGBENCH]'`.
- `--dump-cgperf[=<path>]` reads `window.__cgPerf` out of the live page just before the browser
  closes and writes it as JSON (build blob, counters, `ts`, per-column frame-ring stats, the newest
  24 rows decoded by name, the compile tail, every event). It is also the **channel gate**: absent
  channel, missing `build.engine_commit`, or an empty frame ring fails the run. That last check
  exists because an empty ring beside a live channel is the exact shape of the clock bug of
  2026-08-30, which nothing else noticed.
- ⚠ **The Chrome launch flags decide whether a GPU takes part at all, and getting it wrong is
  silent.** `--use-angle=vulkan --enable-features=Vulkan,UseSkiaRenderer` is what a Linux CI box
  needs; on macOS the same flags push Chrome off Metal onto **SwiftShader**. Measured 2026-08-30,
  same machine, same page: with those flags `navigator.gpu.requestAdapter().info` is
  `google/swiftshader`, without them `apple/metal-3`. Every browser number this harness produced on
  macOS before that date was software-rendered. `smoke_test.mjs` now picks its args per
  `process.platform`, prints them, prints the adapter the run actually got, and warns loudly on a
  software adapter; `--gpu-args='<flags>'` overrides when a specific backend is the point.
- ⚠ **A device lost *after* the scene's verdict is teardown, not a failure.** A scene that does not
  `?hold` quits on pass, the wasm instance goes away, and the always-on listener faithfully reports
  it. Counting that failed a green gate on whichever machine was slow enough to let the quit land
  inside the harness's 1 s poll — a flake whose probability is a function of GPU speed. The harness
  now counts those separately and reports `(+N at teardown, ignored)`.
- ⚠ **These measure the driver, not the game.** They answer "what does a draw call / a pipeline
  create cost here", never "why is CommonGrounds slow". Anything gameplay-shaped belongs in that
  repo's `/bench`.
- ⚠ `benchcompile` attributes compiles **by time window**, not by label — Godot's engine shaders share
  one name across material feature classes, so a label prefix cannot separate unshaded from
  screen-reading. Each class is added in its own phase and the `__cgPerf.compiles` slice that appears
  during that phase is the class's cost.
- The baked/unbaked A/B falls out of the checked-in `export-unbaked/` directory for free: run the same
  scene against both exports and diff `baked_hit`/`baked_miss`.
- The baked/unbaked A/B key is `baked_wgsl_hit` / `baked_wgsl_miss` on the per-phase line.
- ⚠ Without `__cgPerf` (a native run, or an OpenGL web build) every bench still runs and reports the
  engine-visible half, marking the driver-only fields `na`. A row of `na` means *not measured*, never
  zero.
- ⚠ **An occluded window measures nothing, and it looks healthy.** Measured here 2026-08-30: a native
  run whose window lost the foreground reported `eng_draws` frozen at the first step's value and
  `cpu_ms` pinned at ~6.9 ms from 64 instances to 8192 — a perfectly flat, plausible ramp, because
  the compositor had stopped asking for frames. A hidden browser tab does the same thing via
  `requestAnimationFrame`. `benchdraws` and `benchsubmits` cross-check the renderer's own draw and
  object counts against what they spawned and **fail the run** with `stale=1`; keep the window
  frontmost and the tab foreground anyway.
- ⚠ On web `cpu_frame_ms` is clamped by the display: the engine tick IS `requestAnimationFrame`, so
  a step under the refresh budget always reports the refresh interval and the ramp only becomes a
  cost curve once it overruns. `submit_ms` from the ring is the per-frame driver cost that is not
  clamped that way — read it first.

## Build and selection

```bash
scons platform=web target=template_release dlink_enabled=yes webgpu=yes opengl3=no threads=no
```

⚠ **`threads=yes` works too** and produces a zip *without* the `.nothreads` suffix — the suffix is the
only thing telling the two apart, and naming the wrong one in a preset fails at runtime, not at
export. Both templates are supported; see the thread-model section above.

`webgpu=yes` defines `WEBGPU_ENABLED` and adds `--use-port=emdawnwebgpu` to compile *and* link flags.
Selection is by project setting — `rendering/renderer/rendering_method.web` (`mobile` / `forward_plus` /
`gl_compatibility`) and `rendering/rendering_device/driver.web` = `webgpu`.

⚠ **Emscripten**: `--use-port=emdawnwebgpu` requires **≥4.0.10** and replaced `-sUSE_WEBGPU=1`, which was
removed in 5.0. The fork shipped and benchmarked on **5.0.0**; this machine is on the **6.0.x** line and
it moves — ask `emcc --version`, never a doc (RL-039 is what a stale version assertion cost). Build
config details live in the `build-export` skill, not here.

## Reference material

- [index.md](references/index.md) — **read this before opening any other reference.** Maps all 50 imported
  fork documents with a one-line what/when each, groups them by port slice, and carries the two traps that
  make the raw tree dangerous (the naga→Tint generational split, and 4.6.2-vs-4.7.1 drift).
- [driver-readme.md](references/driver-readme.md) — the fork's own `drivers/webgpu/README.md`, verbatim.
  The densest single page on the backend. ⚠ Its per-file line counts are stale (says ~5,250 for the driver;
  actually 8,856) — trust the table above.
- `references/site/` (5 files) — the polished, **current (Tint-era)** synthesis: architecture, technical
  reference, performance, correctness, FAQ.
- `references/notes/` (44 files) — the working notes, design docs, debugging sessions and measurement logs.
  ⚠ `notes/review_v3/` predates the Tint migration; `index.md` says which file supersedes which.

---
*Source of truth for how the WebGPU backend works — update it in the same change as any `drivers/webgpu/` port.*
