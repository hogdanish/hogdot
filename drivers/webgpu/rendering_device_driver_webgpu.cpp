/**************************************************************************/
/*  rendering_device_driver_webgpu.cpp                                    */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#ifdef WEBGPU_ENABLED

#include "rendering_device_driver_webgpu.h"

#include "core/config/project_settings.h"
#include "core/io/compression.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/thread.h"
#include "core/templates/hash_map.h"
#include "core/templates/hashfuncs.h"
#include "core/templates/local_vector.h"
#include "core/templates/pair.h"
#include "core/version.h"
#include "drivers/webgpu/cgperf_channel.h"
#include "drivers/webgpu/pixel_formats_webgpu.h"
#include "drivers/webgpu/rendering_context_driver_webgpu.h"
#include "drivers/webgpu/rendering_shader_container_webgpu.h"
#include "drivers/webgpu/spirv_preprocess.h"
#include "drivers/webgpu/tint_pipeline_id.gen.h"
#include "drivers/webgpu/tint_wrapper.h"

#include "platform/web/godot_js.h"

#include <emscripten/emscripten.h>
#include <webgpu/webgpu.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

// Define WEBGPU_VERBOSE to enable diagnostic console.log prints in the browser.
// These are disabled by default for production builds.
// #define WEBGPU_VERBOSE

#ifdef WEBGPU_VERBOSE
#define WEBGPU_DIAG(...) EM_ASM(__VA_ARGS__)
#define WEBGPU_DIAG_INT(...) EM_ASM_INT(__VA_ARGS__)
#else
#define WEBGPU_DIAG(...) ((void)0)
#define WEBGPU_DIAG_INT(...) 0
#endif

// =============================================================================
// window.__cgPerf — always-on driver telemetry channel
// =============================================================================
//
// Storage and layout live in cgperf_channel.h; everything below is the JS
// boundary. Design constraints, all load-bearing:
//
//  * Zero EM_ASM calls on the per-frame path. The only per-frame JS crossings
//    are emscripten_get_now() imports, one of which replaces the EM_ASM_DOUBLE
//    that begin_segment already paid. Budget: < 0.05 ms/frame.
//  * Zero allocation per frame. The ring is static .bss; JS reads it through
//    getters that build their object once per *read*, not once per frame.
//  * Release-safe. Nothing here is behind WEBGPU_VERBOSE, and nothing changes a
//    rendering, pacing or compile decision — these are instruments only.
//
// ⚠ Emscripten does not scan EM_ASM bodies for JS library symbols, so a runtime
// helper used only from one gets dead-stripped and fails at run time, not at
// link time (the same trap rendering_context_driver_webgpu.cpp documents at its
// EM_JS_DEPS). UTF8ToString is only ever called from an EM_ASM body here.
EM_JS_DEPS(godot_webgpu_cgperf_deps, "$UTF8ToString");

static CGPerfChannel _cgperf;

// The one cross-module entry point onto the channel; see cgperf_channel.h.
void cgperf_external_count(CGPerfChannel::Counter p_counter) {
	_cgperf.count(p_counter);
}

// The page's performance.now(), not emscripten_get_now() — the two differ by
// performance.timeOrigin on some build configurations and not others, so the
// offset is measured once at install. See CGPerfChannel::time_origin_ms.
static double _cgperf_now_ms() {
	return emscripten_get_now() - _cgperf.time_origin_ms;
}

// Publish the channel object. Called as the very first thing in initialize() so
// that the always-on device-lost / uncaptured-error listeners installed further
// down can find it — those also resolve it lazily, because a device lost during
// a partially-initialized channel is exactly the record worth having.
//
// ⚠ Two formatting traps constrain the JS style below, and both are silent:
//  1. EM_ASM is a preprocessor macro, so its body is split on every top-level
//     comma — parentheses protect one, square brackets and braces do not.
//  2. clang-format formats the body as C++. A JS object literal's `key : value`
//     reads as a label or bitfield and desynchronises its brace tracking, which
//     cascades into reindenting the entire file. (`!==` is worse: it is not a
//     C++ token, so it gets rewritten to `!= =` and the JS stops parsing.)
// Both are avoided by building every object with property assignments instead
// of a literal, which is also why there is not a single `:` below.
static void _cgperf_install() {
	if (_cgperf.installed) {
		return;
	}
	// The clock offset is MEASURED, never assumed.
	//
	// ⚠ emscripten_get_now() has two different definitions in the same toolchain
	// and the build picks one silently (verified in the generated JS of both
	// templates built from this tree, emcc 6.0.8-git, 2026-08-30):
	//     threads=yes   _emscripten_get_now = () => performance.timeOrigin + performance.now()
	//     threads=no    _emscripten_get_now = () => performance.now()
	// Hard-coding either one is wrong on the other target, and wrong by
	// ~performance.timeOrigin — about 1.79e12 ms. That is not a skew, it is a
	// sign flip: every published timestamp goes hugely negative, and any code
	// that guards on one being positive stops running. This measured form is
	// correct under both definitions AND on a worker, whose own performance
	// origin differs from the window's (proxy_to_pthread is off by default here
	// but is one linker flag away).
	//
	// Bracketing the JS read with two C reads charges the boundary-crossing cost
	// to neither side: the midpoint is the C clock's reading at the instant the
	// JS clock was read, to within half a call.
	const double clock_c0 = emscripten_get_now();
	const double clock_js = MAIN_THREAD_EM_ASM_DOUBLE({ return performance.now(); });
	const double clock_c1 = emscripten_get_now();
	_cgperf.time_origin_ms = ((clock_c0 + clock_c1) * 0.5) - clock_js;
	_cgperf.installed = true;

	MAIN_THREAD_EM_ASM({
		var g = (typeof window != 'undefined') ? window : globalThis;
		var framesPtr = $0;
		var countersPtr = $1;
		var headPtr = $2;
		var cap = $3;
		var stride = $4;
		var counterNames = UTF8ToString($5).split('\n');
		var eventCap = $7;
		var tsPtr = $8;
		// Function DECLARATIONS, not `x = function(){}` expressions: clang-format
		// strips the semicolon off an assigned function expression, leaving the JS
		// dependent on automatic semicolon insertion.
		// The JS-side counter write path, for the device listeners installed in
		// initialize() — they fire in JS and never reach C++. `i` is a
		// CGPerfChannel::Counter.
		function cgperfBump(i) { Module['HEAPF64'][(countersPtr >> 3) + i] += 1; }
		// The events write path. C++ sites pass their own `frames_drawn`; the two
		// JS listener closures have no such number and omit it, in which case the
		// frame index is recovered from the last COMPLETED ring row (field 0 is
		// F_FRAME_IDX). A device lost before the first frame closes then honestly
		// reports -1 rather than a fabricated 0.
		// ⚠ `typeof x == 'number'`, not `x !== undefined`: clang-format formats
		// this body as C++ and `!==` is not a C++ token, so it gets rewritten to
		// `!= =` and the JS silently stops parsing.
		//
		// ⚠ Identical records COALESCE into one (`count`, `t_last`, `frame_last`)
		// instead of pushing. Two of the five event types — acquire_fail and
		// resize_skip — can fire on every frame of a bad run, and a 256-cap ring
		// of 256 identical records would evict every other event in the session,
		// i.e. destroy exactly the context that makes the run diagnosable. It also
		// keeps the push O(1) with no array growth in that degenerate state. The
		// counters carry the true totals regardless.
		//
		// ⚠ The comparison window is the last COALESCE_WINDOW records, not just
		// the last one. A single-record window is defeated by ANY interleaving:
		// the 3310 uncaptured_errors of 2026-08-30 arrived as a strictly
		// alternating A,B,A,B pair (a validation error plus the invalid-submit it
		// caused), which never coalesced, so 256 slots held 128 frames of a
		// ~1655-frame burst and every earlier event in the session was evicted.
		// The window is deliberately SMALL: it must cover an interleaved handful,
		// not so many that a genuine per-frame storm of distinct events stops
		// coalescing and starts evicting again. 8 covers the observed pair with
		// room and is still O(1).
		function cgperfPushEvent(type, detail, frame) {
			var fi = -1;
			if (typeof frame == 'number') {
				fi = frame;
			} else {
				var head = Module['HEAPU32'][headPtr >> 2];
				if (head > 0) {
					fi = Module['HEAPF64'][(framesPtr >> 3) + ((head - 1) % cap) * stride];
				}
			}
			var now = performance.now();
			var a = ch.events;
			var lo = a.length - 8;
			if (lo < 0) {
				lo = 0;
			}
			for (var wi = a.length - 1; wi >= lo; wi--) {
				var prev = a[wi];
				if (prev.type == type && prev.detail == detail) {
					prev.count++;
					prev.t_last = now;
					prev.frame_last = fi;
					return;
				}
			}
			var r = {};
			r.t = now;
			r.frame = fi;
			r.type = type;
			r.detail = detail;
			r.count = 1;
			r.t_last = now;
			r.frame_last = fi;
			a.push(r);
			while (a.length > eventCap) {
				a.shift();
			}
		}
		function cgperfReadCounters() {
			var v = Module['HEAPF64'].subarray(countersPtr >> 3, (countersPtr >> 3) + counterNames.length);
			var o = {};
			for (var i = 0; i < counterNames.length; i++) {
				o[counterNames[i]] = v[i];
			}
			return o;
		}
		// GPU timestamp-query state. A getter for the same reason counters is
		// one: `degraded_frames` is bumped by a plain double store from C++ on a
		// path that can run every frame, so nothing may cache what it reads.
		// ⚠ Indices are literal; CGPerfChannel::TS_STAT_COUNT static_asserts
		// against them.
		function cgperfReadTs() {
			var v = Module['HEAPF64'].subarray(tsPtr >> 3, (tsPtr >> 3) + 3);
			var o = {};
			o.supported = (v[0] != 0);
			o.requested = (v[1] != 0);
			o.degraded_frames = v[2];
			return o;
		}
		function cgperfReadFrames() {
			var head = Module['HEAPU32'][headPtr >> 2];
			var n = (head < cap) ? head : cap;
			var f = {};
			f.head = head;
			f.cap = cap;
			f.stride = stride;
			f.count = n;
			f.buf = Module['HEAPF64'].subarray(framesPtr >> 3, (framesPtr >> 3) + cap * stride);
			return f;
		}
		var ch = {};
		ch.version = 1;
		ch.build = null;
		ch.frames_schema = UTF8ToString($6).split('\n');
		ch.frames_schema_note = 'slots 2..6 are driver-local creation counts, not the five PIPELINE_COMPILATIONS monitors (deviation D-3)';
		ch.compiles = [];
		ch.events = [];
		ch._bump = cgperfBump;
		ch._event = cgperfPushEvent;
		// ⚠ Getters, not cached typed-array views: -sALLOW_MEMORY_GROWTH=1
		// detaches any view over the wasm heap when the heap grows, which on a
		// real game happens during world load — i.e. exactly when the interesting
		// stalls happen. Both getters re-derive from Module on every read, and
		// each builds its object once per READ, never per frame.
		var countersDesc = {};
		countersDesc.enumerable = true;
		countersDesc.get = cgperfReadCounters;
		Object.defineProperty(ch, 'counters', countersDesc);
		var framesDesc = {};
		framesDesc.enumerable = true;
		framesDesc.get = cgperfReadFrames;
		Object.defineProperty(ch, 'frames', framesDesc);
		var tsDesc = {};
		tsDesc.enumerable = true;
		tsDesc.get = cgperfReadTs;
		Object.defineProperty(ch, 'ts', tsDesc);
		g.__cgPerf = ch; }, (int)(intptr_t)_cgperf.frames, (int)(intptr_t)_cgperf.counters, (int)(intptr_t)&_cgperf.frame_head, (int)CGPerfChannel::FRAME_CAP, (int)CGPerfChannel::FRAME_STRIDE, CGPERF_COUNTER_NAMES_JOINED, CGPERF_FRAME_SCHEMA_JOINED, (int)CGPerfChannel::EVENT_CAP, (int)(intptr_t)_cgperf.ts);
}

// Push one record onto window.__cgPerf.compiles. Not on the per-frame path: a
// pipeline or module creation is the ms-scale thing being measured, so one
// EM_ASM beside it is free relative to it. ⚠ What this measures is the
// wgpuDevice*Create* call's RETURN, i.e. the synchronous render-thread cost —
// which is exactly what an inline PipelineHashMapRD compile spends inside the
// frame — and NOT the GPU-side compile, which Dawn defers to first draw. A 0.3 ms
// 'render' record does not mean pipeline creation is free.
//
// `p_t0` is the timestamp the creation call STARTED, not the one it returned at,
// so a consumer can line a record up against the beginning of the frame gap it
// caused rather than against its end.
//
// ⚠ `p_ms` and `p_translate_ms` are DIFFERENT measurements and neither contains
// the other. `p_ms` brackets only the wgpuDevice*Create* call, which is what
// this record has always reported and what every existing series is comparable
// against — it is deliberately unchanged. `p_translate_ms` is the SPIR-V→WGSL
// work that runs BEFORE that call and was never measured at all: the SPIR-V
// spec-constant patch, Tint, and every WGSL rewrite pass. Reconciling digest #36
// showed the unmeasured half to be ~23x the measured one, so a plan sized off
// `ms` alone is sized off ~4% of the real synchronous cost. A record whose WGSL
// came from a bake reports a near-zero translate_ms, which is the whole point of
// baking and is now visible per record.
static void _cgperf_push_compile(const char *p_kind, const char *p_label, double p_t0, double p_ms, double p_translate_ms, bool p_baked, uint32_t p_frame) {
	// The monotonic sum is bumped here, beside the record, so the two can never
	// disagree about what was counted. It is what survives COMPILE_CAP.
	if (p_translate_ms > 0.0) {
		_cgperf.add(CGPerfChannel::C_TRANSLATE_MS, p_translate_ms);
	}
	MAIN_THREAD_EM_ASM({
		var g = (typeof window != 'undefined') ? window : globalThis;
		if (!g.__cgPerf) {
			return;
		}
		var r = {};
		r.t = $0;
		r.frame = $1;
		r.kind = UTF8ToString($2);
		r.label = UTF8ToString($3);
		r.ms = $4;
		r.translate_ms = $5;
		r.baked = ($6 != 0);
		var a = g.__cgPerf.compiles;
		a.push(r);
		while (a.length > $7) {
			a.shift();
		} }, p_t0, (int)p_frame, p_kind, p_label, p_ms, p_translate_ms, (int)p_baked, (int)CGPerfChannel::COMPILE_CAP);
}

// Push one record onto window.__cgPerf.events, from C++. The two JS-side event
// sources (device lost, uncaptured error) go through ch._event instead — they
// fire inside listener closures that never reach C++.
//
// ⚠ Every site that calls this ALSO keeps its existing WARN_PRINT_ONCE /
// ERR_PRINT_ONCE. Those are the only signal a session without the in-page
// harness gets; the ring is what makes the second and thousandth occurrence
// countable, which is precisely what *_PRINT_ONCE threw away.
static void _cgperf_push_event(const char *p_type, const char *p_detail, uint32_t p_frame) {
	MAIN_THREAD_EM_ASM({
		var g = (typeof window != 'undefined') ? window : globalThis;
		if (!g.__cgPerf) {
			return;
		}
		g.__cgPerf._event(UTF8ToString($0), UTF8ToString($1), $2); }, p_type, p_detail, (int)p_frame);
}

// Is GPU timestamp-query readback requested for this session?
//
// ⚠ Deliberately OPT-IN, and that is the whole reason the flip ships as its own
// commit. Readback was hard-disabled in the imported driver because a stuck
// mapAsync produces "buffer used in submit while mapped" validation errors that
// corrupt rendering; see _check_capabilities for why that disable is now
// believed to be belt-and-braces over a mitigation that was written alongside
// it. Nothing on that path has ever been exercised, so "the guards work" is a
// reading and not a result — and an instrument does not change a rendering
// decision without being asked to.
//
// The URL flag is the primary gate on purpose: it needs no re-export to try,
// which is the only thing that makes trying it cheap. The project setting is
// the fallback for a run with no query string. ⚠ The setting is registered from
// a web-only driver, so it never appears in the editor's Project Settings
// dialog — write the line into project.godot by hand, or use the URL.
static bool _cgperf_timestamps_requested() {
	const int from_url = MAIN_THREAD_EM_ASM_INT({
		var g = (typeof window != 'undefined') ? window : globalThis;
		if (!g.location || !g.location.search) {
			return 0;
		}
		var p = new URLSearchParams(g.location.search);
		if (p.has('cgperf_ts')) {
			return 1;
		}
		return 0;
	});
	if (from_url != 0) {
		return true;
	}
	return GLOBAL_DEF("rendering/rendering_device/webgpu_timestamps", false);
}

// Is the runtime override-preservation path requested for this session?
//
// When OFF (the default, and today's shipped behavior) every runtime SPIR-V→WGSL
// translation runs `freeze_spec_constant_ops` first, which converts OpSpecConstant*
// to plain constants and STRIPS the SpecId decorations. Tint can then never emit
// `@id(N) override`, `has_override_declarations` is false for every
// runtime-translated shader, and each specialization variant costs a full SPIR-V
// patch plus a Tint translation, per stage — measured at 58% of every shader module
// the driver creates.
//
// When ON, the freeze is skipped, Tint emits overrides, and specialization becomes
// WGPUConstantEntry values at pipeline creation — the entire
// `_create_module_with_spec_constants` fan-out stops existing for those shaders.
//
// ⚠ This is exactly what the shader baker has done in production since 2026-08-11:
// `tint_convert_cli --overrides` skips this ONE pass and runs the identical
// remaining twelve and the identical `tint_wrapper_spirv_to_wgsl`. So "does Tint
// accept live spec constants" is not a question — every WGSL blob in a baked pck
// is the answer. What is genuinely unproven is the runtime path taking it for
// shaders the baker never saw, which is why this ships OFF and behind a flag.
//
// Same two gates as the timestamp flag, and for the same reason: the URL flag needs
// no re-export, which is the only thing that makes an A/B on ONE template cheap.
// ⚠ The project setting is registered from a web-only driver, so it never appears in
// the editor's Project Settings dialog — write it into project.godot by hand.
// Same shape as _webgpu_runtime_overrides_requested: a project setting a web-only driver
// registers (so it never shows in the editor dialog) plus a URL switch for a no-export A/B.
static bool _webgpu_encoder_isolation_requested() {
	const int from_url = MAIN_THREAD_EM_ASM_INT({
		var g = (typeof window != 'undefined') ? window : globalThis;
		if (!g.location || !g.location.search) {
			return 0;
		}
		var p = new URLSearchParams(g.location.search);
		if (p.has('webgpu_encoder_isolation')) {
			return 1;
		}
		return 0;
	});
	if (from_url != 0) {
		return true;
	}
	return GLOBAL_DEF("rendering/rendering_device/webgpu_encoder_isolation", false);
}

static bool _webgpu_runtime_overrides_requested() {
	const int from_url = MAIN_THREAD_EM_ASM_INT({
		var g = (typeof window != 'undefined') ? window : globalThis;
		if (!g.location || !g.location.search) {
			return 0;
		}
		var p = new URLSearchParams(g.location.search);
		if (p.has('webgpu_overrides')) {
			return 1;
		}
		return 0;
	});
	if (from_url != 0) {
		return true;
	}
	return GLOBAL_DEF("rendering/rendering_device/webgpu_runtime_overrides", false);
}

// Session-wide answer to the above, resolved once in initialize(). File scope
// because the two translation helpers below are file-scope statistics, like _cgperf.
// ⚠ Default false: with the flag never set, every path below is byte-identical to
// what shipped before this existed.
static bool _runtime_overrides_enabled = false;

// Forward declaration for timestamp readback callback (defined below command_timestamp_query_pool_reset).
static void _timestamp_readback_callback(WGPUMapAsyncStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2);

// Fence work-done callback: fires when wgpuQueueSubmit work completes on GPU.
// Mirrored from begin_segment() for static callbacks that have no driver instance.
static uint32_t _cgperf_frames_drawn_static = 0;

// Release everything a pipeline wrapper owns and delete it. Shared by pipeline_free() and the
// deferred-creation callback (which owns the delete when the wrapper was freed while pending).
static void _pipeline_wrapper_destroy(WGPipelineWrapper *p_pw) {
	if (p_pw->type == WGPipelineWrapper::RENDER) {
		if (p_pw->render_handle) {
			wgpuRenderPipelineRelease(p_pw->render_handle);
		}
		if (p_pw->render_handle_u16) {
			wgpuRenderPipelineRelease(p_pw->render_handle_u16);
		}
	} else if (p_pw->type == WGPipelineWrapper::COMPUTE && p_pw->compute_handle) {
		wgpuComputePipelineRelease(p_pw->compute_handle);
	}
	for (int i = 0; i < 6; i++) {
		if (p_pw->specialized_modules[i]) {
			wgpuShaderModuleRelease(p_pw->specialized_modules[i]);
		}
	}
	delete p_pw;
}

// wgpuDeviceCreateRenderPipelineAsync completion. userdata2 != nullptr marks the Uint16 strip
// variant. Fires from wgpuInstanceProcessEvents (fence_wait, once per frame) or spontaneously.
static void _render_pipeline_async_callback(WGPUCreatePipelineAsyncStatus p_status, WGPURenderPipeline p_pipeline, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	WGPipelineWrapper *pw = (WGPipelineWrapper *)p_userdata1;
	if (!pw) {
		if (p_pipeline) {
			wgpuRenderPipelineRelease(p_pipeline);
		}
		return;
	}
	const bool is_u16 = p_userdata2 != nullptr;
	pw->pending = pw->pending > 0 ? pw->pending - 1 : 0;
	if (p_status != WGPUCreatePipelineAsyncStatus_Success || !p_pipeline) {
		pw->failed = true;
		ERR_PRINT(vformat("WebGPU: deferred render pipeline creation failed for '%s': %s", String(pw->label.get_data()), String::utf8(p_message.data, p_message.length)));
		if (p_pipeline) {
			wgpuRenderPipelineRelease(p_pipeline);
		}
	} else if (pw->freed) {
		wgpuRenderPipelineRelease(p_pipeline);
	} else if (is_u16) {
		pw->render_handle_u16 = p_pipeline;
	} else {
		pw->render_handle = p_pipeline;
	}
	if (pw->pending == 0) {
		// The wall time from request to usable pipeline — the latency the ubershader covered.
		const double now = _cgperf_now_ms();
		const String ready_label = String(pw->label.get_data()) + ":ready";
		_cgperf_push_compile("render", ready_label.utf8().get_data(), pw->async_t0, now - pw->async_t0, 0.0, pw->used_baked_wgsl, _cgperf_frames_drawn_static);
		if (pw->freed) {
			_pipeline_wrapper_destroy(pw);
		}
	}
}

static void _fence_work_done_callback(WGPUQueueWorkDoneStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	WGFence *fence = (WGFence *)p_userdata1;
	if (!fence) {
		return;
	}

	fence->work_done_pending = false;

	// ⚠ Stamped BEFORE the freed check, which deletes the fence and returns. This
	// is the only moment the driver ever learns that the GPU genuinely finished
	// the submission rather than the CPU giving up on it (see fence_wait).
	fence->signal_time_ms = _cgperf_now_ms();

	// Fence was freed while this callback was in flight — clean up.
	if (fence->freed) {
		delete fence;
		return;
	}

	fence->signaled = true;
}

// Parse "@group(G[u]) @binding(B[u])" from a WGSL string.
// Handles the optional 'u'/'i' suffix that Tint emits for integer literals.
// Returns true and sets r_grp/r_bnd on success.
static bool parse_group_binding(const char *p, unsigned int &r_grp, unsigned int &r_bnd) {
	if (strncmp(p, "@group(", 7) != 0) {
		return false;
	}
	const char *g = p + 7;
	char *end = nullptr;
	unsigned long grp = strtoul(g, &end, 10);
	if (end == g) {
		return false;
	}
	if (*end == 'u' || *end == 'i') {
		end++;
	}
	if (*end != ')') {
		return false;
	}
	end++; // skip ')'
	while (*end == ' ') {
		end++;
	}
	if (strncmp(end, "@binding(", 9) != 0) {
		return false;
	}
	const char *b = end + 9;
	unsigned long bnd = strtoul(b, &end, 10);
	if (end == b) {
		return false;
	}
	if (*end == 'u' || *end == 'i') {
		end++;
	}
	if (*end != ')') {
		return false;
	}
	r_grp = (unsigned int)grp;
	r_bnd = (unsigned int)bnd;
	return true;
}

static bool _is_wgsl_ident_char(char p_c) {
	return (p_c >= 'a' && p_c <= 'z') || (p_c >= 'A' && p_c <= 'Z') || (p_c >= '0' && p_c <= '9') || p_c == '_';
}

// Might a sampler ever be paired with the texture `p_name` in `p_wgsl`?
//
// A sampled-texture binding only has to be filterable when a sampler is statically paired
// with it. WebGPU's format table then decides what can be bound: `float` admits only
// formats whose sample type is float, which excludes every depth format, while
// `unfilterable-float` admits depth formats too (measured against Dawn in Chrome 151 — the
// rejection names the permitted set as `UnfilterableFloat|Depth`). Declaring a
// never-sampled binding `unfilterable-float` is therefore a widening: it accepts strictly
// more textures than `float` did and removes nothing, because a texel fetch takes no
// sampler.
//
// ⚠ This is a **whitelist, and it has to be.** The obvious implementation — look for
// `textureSample*` calls naming this variable — is wrong, and Dawn caught it on the first
// run: `Texture binding (group:0, binding:34) is TextureSampleType::UnfilterableFloat but
// used statically with a sampler (group:1, binding:32) that's SamplerBindingType::Filtering`
// against SceneForwardMobileShaderRD. Godot's scene shader hands textures to helper
// functions, so the sampling call names the *parameter*, not the global, and a
// blacklist sees nothing. The same trap is why RL-027's rewrite tracks function
// parameters.
//
// So: a binding is treated as unsampled only when **every** use of its name is the first
// argument of a builtin that takes no sampler. Anything else — a user function call, a
// later argument position, an alias — answers "sampled" and keeps the strict declaration.
static bool _wgsl_texture_is_sampled(const char *p_wgsl, const char *p_name) {
	const size_t nlen = strlen(p_name);
	if (nlen == 0) {
		return true; // Name unknown — assume the strictest declaration.
	}
	// Builtins that read a texture without a sampler. Deliberately excludes every
	// textureSample*/textureGather* form, which all take one.
	static const char *samplerless_calls[] = {
		"textureLoad", "textureDimensions", "textureNumLevels", "textureNumSamples", "textureNumLayers"
	};

	bool saw_samplerless_use = false;
	const char *p = p_wgsl;
	while ((p = strstr(p, p_name)) != nullptr) {
		// Whole-identifier matches only.
		if ((p != p_wgsl && _is_wgsl_ident_char(p[-1])) || _is_wgsl_ident_char(p[nlen])) {
			p += nlen;
			continue;
		}
		const char *back = p;
		while (back > p_wgsl && (back[-1] == ' ' || back[-1] == '\n' || back[-1] == '\t')) {
			back--;
		}
		// Preceded by the token before it: either a call's open paren, or `var` at the
		// declaration itself.
		const char *tok_end = back;
		if (back > p_wgsl && back[-1] == '(') {
			tok_end = back - 1;
			while (tok_end > p_wgsl && tok_end[-1] == ' ') {
				tok_end--;
			}
			const char *tok_start = tok_end;
			while (tok_start > p_wgsl && _is_wgsl_ident_char(tok_start[-1])) {
				tok_start--;
			}
			const size_t tok_len = (size_t)(tok_end - tok_start);
			bool samplerless = false;
			for (const char *fc : samplerless_calls) {
				if (tok_len == strlen(fc) && strncmp(tok_start, fc, tok_len) == 0) {
					samplerless = true;
					break;
				}
			}
			if (!samplerless) {
				return true; // Some other call takes it — assume a sampler comes with it.
			}
			saw_samplerless_use = true;
			p += nlen;
			continue;
		}
		// The declaration site: `var NAME : texture_…`.
		const char *tok_start = tok_end;
		while (tok_start > p_wgsl && _is_wgsl_ident_char(tok_start[-1])) {
			tok_start--;
		}
		if ((size_t)(tok_end - tok_start) == 3 && strncmp(tok_start, "var", 3) == 0) {
			p += nlen;
			continue;
		}
		return true; // Any other context.
	}
	// A name with no samplerless use at all (unused, or used only in ways not recognized
	// above) keeps the strict declaration.
	return !saw_samplerless_use;
}

// Does the shader reference the module-scope variable declared at `p_decl`
// ("@group(G) @binding(B) var[<...>] NAME : TYPE;") anywhere beyond that
// declaration itself?
//
// WGSL only requires a binding to appear in the pipeline layout when an entry
// point *statically uses* it, but Tint's writer emits every module-scope handle
// the SPIR-V declared, used or not — and glslang does not strip unused uniforms
// out of the SPIR-V either. Forward-mobile's vertex stage therefore declares all
// 18 scene samplers and references none of them, which is enough to blow
// WebGPU's hard cap of 16 samplers per stage (see the visibility narrowing in
// shader_create_from_container).
//
// Counting textual references over-approximates static use, so this errs toward
// keeping a binding visible; it can never hide one the shader actually reads.
static bool _wgsl_binding_is_referenced(const char *p_wgsl, const char *p_decl) {
	const char *semi = strchr(p_decl, ';');
	if (semi == nullptr) {
		return true; // Malformed — assume used; a spare visibility bit is harmless.
	}
	const char *v = strstr(p_decl, " var");
	if (v == nullptr || v > semi) {
		return true;
	}
	const char *n = v + 4;
	if (*n == '<') { // var<storage, read> — skip the template arguments.
		const char *gt = strchr(n, '>');
		if (gt == nullptr || gt > semi) {
			return true;
		}
		n = gt + 1;
	}
	while (*n == ' ' || *n == '\t') {
		n++;
	}
	const char *e = n;
	while (_is_wgsl_ident_char(*e)) {
		e++;
	}
	size_t len = (size_t)(e - n);
	char name[128];
	if (len == 0 || e > semi || len >= sizeof(name)) {
		return true;
	}
	memcpy(name, n, len);
	name[len] = '\0';

	int hits = 0;
	for (const char *q = strstr(p_wgsl, name); q != nullptr; q = strstr(q + len, name)) {
		bool left_ok = (q == p_wgsl) || !_is_wgsl_ident_char(q[-1]);
		if (left_ok && !_is_wgsl_ident_char(q[len]) && ++hits > 1) {
			return true;
		}
	}
	return false;
}

// Rewrite non-comparison samples of depth textures into texel fetches, replacing
// *r_wgsl in place when anything changed.
//
// WebGPU forbids pairing a `depth` texture binding with a `filtering` sampler: only
// comparison or non-filtering samplers may be used. Godot's shadow code does both on
// one texture — `textureSampleCompare(shadow_atlas, shadow_sampler, ...)` for the PCF
// lookup and `textureLod(sampler2D(shadow_atlas, SAMPLER_LINEAR_CLAMP), ...)` for the
// blocker search (`scene_forward_lights_inc.glsl`). The second is what Dawn rejects,
// and no bind-group layout can satisfy both: the atlas is a depth format, so its only
// legal sample types are `depth` and `unfilterable-float`, and neither accepts a
// filtering sampler.
//
// A texel fetch needs no sampler and is legal on a depth texture. It also loses nothing
// real: linear filtering of a 32-bit depth format is not a required Vulkan format
// feature either, so the desktop backends this GLSL was written for are not reliably
// interpolating it in the first place.
//
// The alternative — binding a *non-filtering* sampler for these taps, which is legal on
// a depth texture and would keep textureSampleLevel semantics plus clamp-to-edge for
// free — was evaluated and rejected (RL-031). It costs one more sampler binding, and
// this adapter reports `maxSamplersPerShaderStage` = 16 against a scene shader that
// already declares 18 and only fits because `narrow_visibility()` masks them per stage
// (RL-026). Spending a sampler to save a clamp is the wrong trade on the one resource
// with no headroom.
//
// Both WGSL-producing paths must call this — shader_create_from_container for the
// reflection modules and _create_module_with_spec_constants for the specialized ones.
// Skipping either leaves a module whose bindings disagree with the layout built from
// the other.
static void _rewrite_depth_texture_samples(char **r_wgsl) {
	if (strstr(*r_wgsl, "texture_depth_2d") == nullptr) {
		return;
	}
	String ws(*r_wgsl);
	HashSet<String> depth_names;
	{
		// Collect the names of every `texture_depth_2d` (plain 2D only — array and
		// multisampled variants take different textureLoad signatures) declared either
		// at module scope or as a function parameter.
		int p = 0;
		while ((p = ws.find(": texture_depth_2d", p)) >= 0) {
			int type_end = p + 18;
			if (ws[type_end] == '_') { // _array / _multisampled: leave alone.
				p = type_end;
				continue;
			}
			int name_end = p;
			while (name_end > 0 && ws[name_end - 1] == ' ') {
				name_end--;
			}
			int name_start = name_end;
			while (name_start > 0 && ws[name_start - 1] < 128 && _is_wgsl_ident_char((char)ws[name_start - 1])) {
				name_start--;
			}
			if (name_end > name_start) {
				depth_names.insert(ws.substr(name_start, name_end - name_start));
			}
			p = type_end;
		}
	}
	if (depth_names.is_empty()) {
		return;
	}

	int rewrites = 0;
	// Longest first, so "textureSampleLevel(" is never matched as "textureSample(".
	// Grad and Bias are deliberately absent: their extra operands have no textureLoad
	// equivalent, and no Godot shader takes a gradient or bias off a depth texture.
	struct SampleForm {
		const char *name;
		int argc;
	};
	const SampleForm forms[] = { { "textureSampleLevel(", 4 }, { "textureSample(", 3 } };
	for (const SampleForm &sf : forms) {
		int flen = (int)strlen(sf.name);
		int p = 0;
		while ((p = ws.find(sf.name, p)) >= 0) {
			// Split the call's arguments at paren/bracket depth 0.
			Vector<String> args;
			int depth = 0;
			int arg_start = p + flen;
			int q = arg_start;
			bool closed = false;
			while (q < ws.length()) {
				char32_t c = ws[q];
				if (c == '(' || c == '[') {
					depth++;
				} else if (c == ']') {
					depth--;
				} else if (c == ')') {
					if (depth == 0) {
						args.push_back(ws.substr(arg_start, q - arg_start).strip_edges());
						closed = true;
						break;
					}
					depth--;
				} else if (c == ',' && depth == 0) {
					args.push_back(ws.substr(arg_start, q - arg_start).strip_edges());
					arg_start = q + 1;
				}
				q++;
			}
			if (!closed || args.size() != sf.argc || !depth_names.has(args[0])) {
				p += flen;
				continue;
			}
			const String &tex = args[0];
			const String &coord = args[2];
			String level = sf.argc >= 4 ? args[3] : String("0i");
			// ⚠ The clamp is not cosmetic (RL-031). The call being replaced sampled
			// through SAMPLER_LINEAR_CLAMP, whose clamp-to-edge address mode is
			// load-bearing: Godot's *directional* blocker search adds an unbounded
			// screen-space disk offset directly in UV space
			// (`scene_forward_lights_inc.glsl`), so taps near a PSSM split edge leave
			// [0,1] by construction. `textureLoad` has no address mode and WGSL
			// defines an out-of-range texel address as returning zero, which makes
			// `d > pssm_coord.z` fail and the tap contribute nothing. If every tap
			// leaves bounds, `blocker_count == 0` takes the "no blockers found" branch
			// and the shadow disappears — silently, with no validation error.
			String dims = "vec2<i32>(textureDimensions(" + tex + ", " + level + "))";
			String repl = "textureLoad(" + tex + ", clamp(vec2<i32>((" + coord +
					") * vec2<f32>(textureDimensions(" + tex + ", " + level + "))), vec2<i32>(0), " +
					dims + " - vec2<i32>(1)), " + level + ")";
			ws = ws.substr(0, p) + repl + ws.substr(q + 1);
			p += repl.length();
			rewrites++;
		}
	}

	if (rewrites > 0) {
		WEBGPU_DIAG({ console.log('[DEPTH-FETCH] Rewrote ' + $0 + ' depth-texture sample(s) as textureLoad'); }, rewrites);
		free(*r_wgsl);
		CharString cs = ws.utf8();
		*r_wgsl = (char *)malloc(cs.length() + 1);
		memcpy(*r_wgsl, cs.get_data(), cs.length() + 1);
	}
}

// =============================================================================
// SPIR-V → WGSL conversion (Tint + SPIR-V preprocessing)
// =============================================================================
//
// emdawnwebgpu only accepts WGSL, so every shader stage must be converted from
// SPIR-V. Tint (C++, linked directly into the engine WASM) handles the
// conversion. Twelve SPIR-V preprocessing passes (push constant rewriting,
// sampler splitting, Y-flip, etc.) run before Tint's SpirvToWgsl.
//
// Cache lives for process lifetime — the SPIR-V → WGSL mapping is independent
// of the WebGPU device, and a single process never creates more than ~1k
// distinct shaders, so unbounded growth is fine in practice.
// Uses a 64-bit key (two MurmurHash3 passes with different seeds) to avoid
// birthday-paradox collisions that a 32-bit hash would risk at ~1k entries.
static HashMap<uint64_t, String> _spv_to_wgsl_cache;
// The counters are only read inside WEBGPU_DIAG, which compiles out in
// non-verbose builds — hence maybe_unused.
[[maybe_unused]] static uint32_t _spv_to_wgsl_cache_hits = 0;
[[maybe_unused]] static uint32_t _spv_to_wgsl_cache_misses = 0;

// Run SPIR-V preprocessing passes and translate to WGSL via Tint.
// Returns a malloc'd null-terminated WGSL string, or nullptr on failure.
// ⚠ p_keep_overrides skips freeze_spec_constant_ops and NOTHING else. The pass list
// below is duplicated in drivers/webgpu/tint_cli/main.cpp, whose --overrides mode
// makes the identical single-pass omission; the two must stay in lockstep or a baked
// blob and a runtime translation of the same SPIR-V stop agreeing (RL-027).
static char *_translate_spirv_to_wgsl(const uint8_t *p_spv_ptr, int p_spv_size, bool p_keep_overrides) {
	if (p_spv_size < 20 || (p_spv_size % 4) != 0) {
		return nullptr;
	}

	// Wrap raw bytes in a Vector for the preprocessing API.
	Vector<uint8_t> spv;
	spv.resize(p_spv_size);
	memcpy(spv.ptrw(), p_spv_ptr, p_spv_size);

	// SPIR-V preprocessing pipeline. ⚠ The pass ORDER lives in spirv_preprocess so
	// this path, tint_convert_cli's --overrides path and the Tint worker's wasm
	// entry point cannot drift apart — their WGSL has to be byte-identical or a
	// baked blob, a worker translation and a main-thread translation of the same
	// shader stop agreeing, silently.
	spv = spirv_preprocess::run_translation_passes(spv, p_keep_overrides);

	// Convert to uint32_t words for Tint.
	int word_count = spv.size() / 4;
	std::vector<uint32_t> spirv_words(word_count);
	memcpy(spirv_words.data(), spv.ptr(), spv.size());

	// Call Tint SPIR-V → WGSL via the wrapper (isolates C++20 from Godot's build).
	char *error_msg = nullptr;
	char *out = tint_wrapper_spirv_to_wgsl(spirv_words.data(), spirv_words.size(), &error_msg);
	if (!out) {
		if (error_msg) {
			// Truncate the error message: Tint includes the full SPIR-V disassembly
			// which floods the console. Keep first 1500 chars for diagnostics.
			String err_str = String::utf8(error_msg);
			// Replace newlines with pipes to prevent console splitting.
			err_str = err_str.replace("\n", " | ");
			if (err_str.length() > 1500) {
				err_str = err_str.left(1500) + "... [truncated]";
			}
			ERR_PRINT(vformat("Tint SPIR-V→WGSL failed: %s", err_str));
			free(error_msg);
		} else {
			ERR_PRINT("Tint SPIR-V→WGSL failed (unknown error)");
		}
		return nullptr;
	}
	return out;
}

// =============================================================================
// Persistent WGSL cache — user://wgsl_cache
// =============================================================================
//
// The in-memory cache above lives for the process lifetime, and in a browser the
// TAB is the process: every visit pays Tint again for every shader the export bake
// did not serve. The engine's own user:// shader cache does not close that gap —
// ShaderRD::_save_to_cache stores SPIR-V, so a hit there skips glslang and still
// pays full Tint, on the main thread, inside the frame.
//
// ⚠ No browser caches the TRANSLATION for us — a browser-side WebGPU pipeline cache
// (which Chrome has and the others are not known to) starts after WGSL exists, so it
// can never remove a Tint run. Measured 2026-09-08 on this scene: warm Chrome with
// this cache switched off pays the full cold translation again.
//
// What is stored is the Tint output EXACTLY as _spv_to_wgsl_cached returns it —
// before _apply_common_wgsl_passes, the read_write split and the depth-sample
// rewrite, all of which the two call sites run afterwards on whatever they get.
// Storing anything else would hand a caller a different string on a hit than on a
// miss.
//
// ⚠ Poisoning is the failure mode, so the key carries everything that decides the
// WGSL text byte-for-byte (RL-027): the SPIR-V bytes, the overrides-mode salt the
// in-memory key already applies, the engine commit, and the Tint pipeline id — the
// stamp that already covers the pass list, the preprocessing and the driver source.
// The build half lives in the file NAME as well as the header, so a stale-build
// entry is identified and deleted by the directory listing alone, with no file
// opened, and is re-checked before its bytes are ever used.
//
// ⚠ Deliberately NOT keyed by a directory per build. That is the mistake the
// engine's own shader cache makes: GODOT_VERSION_HASH is a path component of
// user://shader_cache, so every engine rebuild orphans a whole tree that nothing
// ever deletes, inside an IndexedDB whose full-mount reconcile cost scales with it.
// One flat directory, a build tag in the name, and a prune at init cannot do that.

static constexpr uint32_t WGSL_DISK_MAGIC = 0x4C534757; // "WGSL".
static constexpr uint32_t WGSL_DISK_FORMAT_VERSION = 1;
static constexpr uint32_t WGSL_DISK_HEADER_SIZE = 32;
// The entry is a frozen-path translation stored under an overrides-mode key: the
// override-preserving translation failed and _spv_to_wgsl_cached retried frozen.
// ⚠ Recorded so a disk hit can bump override_translate_fallback the way the
// translation that produced it did. Without this the counter reads 0 on every warm
// session while the shaders are still degraded — the exact silence the counter
// exists to break.
static constexpr uint32_t WGSL_DISK_FLAG_FROZEN_FALLBACK = 1;

static constexpr const char *WGSL_DISK_DIR = "user://wgsl_cache";

struct WgslDiskEntry {
	uint32_t bytes = 0; // On-disk size, and part of the file name.
	uint64_t last_use = 0; // Eviction order; see _wgsl_disk_touch.
};

static bool _wgsl_disk_ready = false;
static bool _wgsl_disk_enabled = false;
static uint64_t _wgsl_disk_build_salt = 0;
static uint64_t _wgsl_disk_budget_bytes = 0;
static uint64_t _wgsl_disk_bytes = 0;
static uint64_t _wgsl_disk_clock = 0;
static HashMap<uint64_t, WgslDiskEntry> _wgsl_disk_index;

static String _wgsl_disk_hex(uint64_t p_value, int p_digits) {
	String s = String::num_uint64(p_value, 16);
	while (s.length() < p_digits) {
		s = "0" + s;
	}
	return s;
}

// ⚠ Not String::hex_to_int(): it signals overflow above INT64_MAX and returns 0, so
// every key with the top bit set — half of them — would parse as the same value and
// print an error while doing it. This one is strict about its input instead.
static bool _wgsl_disk_parse_hex(const String &p_text, int p_digits, uint64_t &r_value) {
	if (p_text.length() != p_digits) {
		return false;
	}
	uint64_t value = 0;
	for (int i = 0; i < p_digits; i++) {
		const char32_t c = p_text[i];
		uint64_t digit;
		if (c >= '0' && c <= '9') {
			digit = (uint64_t)(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			digit = (uint64_t)(c - 'a') + 10;
		} else {
			return false;
		}
		value = (value << 4) | digit;
	}
	r_value = value;
	return true;
}

// <build:8><key:16><size:8>.wgsl — every field the init scan needs is in the name,
// so a cold start is one directory listing and opens nothing it is going to delete.
static String _wgsl_disk_name(uint64_t p_key, uint32_t p_bytes) {
	return _wgsl_disk_hex(_wgsl_disk_build_salt & 0xFFFFFFFFULL, 8) + "-" + _wgsl_disk_hex(p_key, 16) + "-" + _wgsl_disk_hex(p_bytes, 8) + ".wgsl";
}

static String _wgsl_disk_path(uint64_t p_key, uint32_t p_bytes) {
	return String(WGSL_DISK_DIR).path_join(_wgsl_disk_name(p_key, p_bytes));
}

// Newest-wins ordering. Entries found by the init scan start at 0, so "not touched
// this session" is the coldest class and is evicted first; within a session the
// order is true LRU. ⚠ Cross-session recency is NOT preserved — nothing on this
// platform can update an access time without rewriting the file, and rewriting one
// per hit would put the whole warm cache back through IndexedDB on every boot.
static void _wgsl_disk_touch(WgslDiskEntry &r_entry) {
	_wgsl_disk_clock++;
	r_entry.last_use = _wgsl_disk_clock;
}

static void _wgsl_disk_erase(uint64_t p_key, uint32_t p_bytes) {
	DirAccess::remove_absolute(_wgsl_disk_path(p_key, p_bytes));
	if (_wgsl_disk_bytes >= p_bytes) {
		_wgsl_disk_bytes -= p_bytes;
	} else {
		_wgsl_disk_bytes = 0;
	}
	_wgsl_disk_index.erase(p_key);
}

// Drop coldest entries until the store is back under the cap. Called only from the
// store path, so it never runs while a lookup holds an entry pointer.
static void _wgsl_disk_evict_to_budget() {
	if (_wgsl_disk_bytes <= _wgsl_disk_budget_bytes) {
		return;
	}
	// Evict to 90% so a cache sitting exactly at the cap does not pay a scan per
	// store for the rest of the session.
	const uint64_t target = (_wgsl_disk_budget_bytes / 10) * 9;
	LocalVector<Pair<uint64_t, uint64_t>> by_age; // (last_use, key)
	by_age.reserve(_wgsl_disk_index.size());
	for (const KeyValue<uint64_t, WgslDiskEntry> &E : _wgsl_disk_index) {
		by_age.push_back(Pair<uint64_t, uint64_t>(E.value.last_use, E.key));
	}
	by_age.sort();
	for (const Pair<uint64_t, uint64_t> &E : by_age) {
		if (_wgsl_disk_bytes <= target) {
			break;
		}
		const WgslDiskEntry *entry = _wgsl_disk_index.getptr(E.second);
		if (entry == nullptr) {
			continue;
		}
		_cgperf.count(CGPerfChannel::C_WGSL_DISK_EVICT);
		_wgsl_disk_erase(E.second, entry->bytes);
	}
}

// Is the persistent WGSL cache switched off for this session? Same two gates as the
// other webgpu_* switches: a URL flag, so an A/B needs no re-export, and a project
// setting. ⚠ Registered from a web-only driver, so it never appears in the editor's
// Project Settings dialog — write the line into project.godot by hand.
static int _wgsl_disk_budget_mb_requested() {
	const int off_from_url = MAIN_THREAD_EM_ASM_INT({
		var g = (typeof window != 'undefined') ? window : globalThis;
		if (!g.location || !g.location.search) {
			return 0;
		}
		var p = new URLSearchParams(g.location.search);
		if (p.has('webgpu_no_wgsl_cache')) {
			return 1;
		}
		return 0;
	});
	if (off_from_url != 0) {
		return 0;
	}
	// 0 disables the cache. The default holds several thousand translated stages of
	// the sizes this engine produces; the game's whole baked WGSL payload compressed
	// to 10.4 MB, and only what the bake MISSES ever reaches this cache.
	const int budget_mb = GLOBAL_DEF("rendering/rendering_device/webgpu_wgsl_cache_size_mb", 64);
	return budget_mb;
}

static void _wgsl_disk_init() {
	_wgsl_disk_ready = true;

	const int budget_mb = _wgsl_disk_budget_mb_requested();
	if (budget_mb <= 0) {
		return;
	}
	_wgsl_disk_budget_bytes = (uint64_t)budget_mb * 1024 * 1024;

	// The build half of the key. TINT_BAKE_PIPELINE_ID already covers the pass list,
	// the preprocessing and this driver's own source (it is a pipeline-id input);
	// GODOT_VERSION_HASH covers everything else the engine can change about the
	// SPIR-V that arrives here.
	const CharString build_tag = (String(GODOT_VERSION_HASH) + "|" + String(TINT_BAKE_PIPELINE_ID)).utf8();
	const uint32_t salt_lo = hash_murmur3_buffer(build_tag.get_data(), build_tag.length());
	const uint32_t salt_hi = hash_murmur3_buffer(build_tag.get_data(), build_tag.length(), 0x9E3779B9);
	_wgsl_disk_build_salt = ((uint64_t)salt_hi << 32) | salt_lo;

	if (DirAccess::make_dir_recursive_absolute(WGSL_DISK_DIR) != OK) {
		WARN_PRINT("WebGPU: could not create user://wgsl_cache; every session will pay a full SPIR-V→WGSL translation.");
		return;
	}

	const String live_prefix = _wgsl_disk_hex(_wgsl_disk_build_salt & 0xFFFFFFFFULL, 8) + "-";
	uint32_t pruned = 0;
	for (const String &file : DirAccess::get_files_at(WGSL_DISK_DIR)) {
		// name = <build:8>-<key:16>-<size:8>.wgsl, so anything that does not parse,
		// or that names another build, is deleted without being opened.
		const Vector<String> parts = file.get_basename().split("-");
		uint64_t key = 0;
		uint64_t bytes = 0;
		const bool parsed = file.ends_with(".wgsl") && parts.size() == 3 && file.begins_with(live_prefix) &&
				_wgsl_disk_parse_hex(parts[1], 16, key) && _wgsl_disk_parse_hex(parts[2], 8, bytes);
		if (!parsed || bytes <= WGSL_DISK_HEADER_SIZE || bytes > _wgsl_disk_budget_bytes) {
			DirAccess::remove_absolute(String(WGSL_DISK_DIR).path_join(file));
			pruned++;
			continue;
		}
		WgslDiskEntry entry;
		entry.bytes = (uint32_t)bytes;
		entry.last_use = 0;
		_wgsl_disk_index[key] = entry;
		_wgsl_disk_bytes += bytes;
	}

	_wgsl_disk_enabled = true;
	_wgsl_disk_evict_to_budget();
	print_verbose(vformat("WebGPU: WGSL cache at %s holds %d entries, %d KiB (cap %d MiB); pruned %d stale file(s).",
			WGSL_DISK_DIR, _wgsl_disk_index.size(), (int)(_wgsl_disk_bytes / 1024), budget_mb, pruned));
}

// Returns a malloc'd null-terminated WGSL string, or nullptr on a miss. Any file
// that fails a check is deleted rather than retried: a cache that can hand back the
// wrong text is worse than no cache, and the cost of being wrong is a shader that
// renders incorrectly with nothing in the console.
static char *_wgsl_disk_load(uint64_t p_key, bool *r_frozen_fallback) {
	*r_frozen_fallback = false;
	if (!_wgsl_disk_enabled) {
		return nullptr;
	}
	WgslDiskEntry *entry = _wgsl_disk_index.getptr(p_key);
	if (entry == nullptr) {
		return nullptr;
	}
	const uint32_t bytes = entry->bytes;
	Ref<FileAccess> f = FileAccess::open(_wgsl_disk_path(p_key, bytes), FileAccess::READ);
	if (f.is_null() || f->get_length() != bytes) {
		_wgsl_disk_erase(p_key, bytes);
		return nullptr;
	}
	const uint32_t magic = f->get_32();
	const uint32_t format_version = f->get_32();
	const uint64_t salt = f->get_64();
	const uint64_t key = f->get_64();
	const uint32_t flags = f->get_32();
	const uint32_t raw_size = f->get_32();
	if (magic != WGSL_DISK_MAGIC || format_version != WGSL_DISK_FORMAT_VERSION || salt != _wgsl_disk_build_salt || key != p_key || raw_size == 0) {
		_wgsl_disk_erase(p_key, bytes);
		return nullptr;
	}

	Vector<uint8_t> compressed;
	compressed.resize(bytes - WGSL_DISK_HEADER_SIZE);
	if (f->get_buffer(compressed.ptrw(), compressed.size()) != (uint64_t)compressed.size()) {
		_wgsl_disk_erase(p_key, bytes);
		return nullptr;
	}

	char *out = (char *)malloc((size_t)raw_size + 1);
	if (out == nullptr) {
		return nullptr;
	}
	const int64_t got = Compression::decompress((uint8_t *)out, raw_size, compressed.ptr(), compressed.size(), Compression::MODE_ZSTD);
	if (got != (int64_t)raw_size) {
		free(out);
		_wgsl_disk_erase(p_key, bytes);
		return nullptr;
	}
	out[raw_size] = 0;
	// ⚠ An embedded NUL would truncate the shader silently at the WGPUStringView the
	// caller builds. Tint never emits one; a corrupt file could.
	if (strlen(out) != (size_t)raw_size) {
		free(out);
		_wgsl_disk_erase(p_key, bytes);
		return nullptr;
	}

	_wgsl_disk_touch(*entry);
	*r_frozen_fallback = (flags & WGSL_DISK_FLAG_FROZEN_FALLBACK) != 0;
	return out;
}

static void _wgsl_disk_store(uint64_t p_key, const char *p_wgsl, bool p_frozen_fallback) {
	if (!_wgsl_disk_enabled || p_wgsl == nullptr) {
		return;
	}
	const size_t raw_size = strlen(p_wgsl);
	if (raw_size == 0 || raw_size > (size_t)UINT32_MAX) {
		return;
	}
	// A single entry larger than the whole budget can never be kept; storing it would
	// evict everything else and then itself.
	Vector<uint8_t> compressed;
	compressed.resize(Compression::get_max_compressed_buffer_size((int64_t)raw_size, Compression::MODE_ZSTD));
	const int64_t comp_size = Compression::compress(compressed.ptrw(), (const uint8_t *)p_wgsl, (int64_t)raw_size, Compression::MODE_ZSTD);
	if (comp_size <= 0) {
		return;
	}
	const uint64_t total = (uint64_t)comp_size + WGSL_DISK_HEADER_SIZE;
	if (total > _wgsl_disk_budget_bytes) {
		return;
	}

	const WgslDiskEntry *existing = _wgsl_disk_index.getptr(p_key);
	if (existing != nullptr) {
		// Same key, different size means the previous file is stale by definition:
		// the key covers the SPIR-V, the mode and the build.
		_wgsl_disk_erase(p_key, existing->bytes);
	}

	Ref<FileAccess> f = FileAccess::open(_wgsl_disk_path(p_key, (uint32_t)total), FileAccess::WRITE);
	if (f.is_null()) {
		// A full or unavailable store is not an error the player can act on, and the
		// translation already succeeded — degrade to the in-memory tier silently.
		_wgsl_disk_enabled = false;
		WARN_PRINT_ONCE("WebGPU: user://wgsl_cache is not writable; SPIR-V→WGSL results will not survive this session.");
		return;
	}
	f->store_32(WGSL_DISK_MAGIC);
	f->store_32(WGSL_DISK_FORMAT_VERSION);
	f->store_64(_wgsl_disk_build_salt);
	f->store_64(p_key);
	f->store_32(p_frozen_fallback ? WGSL_DISK_FLAG_FROZEN_FALLBACK : 0u);
	f->store_32((uint32_t)raw_size);
	f->store_buffer(compressed.ptr(), comp_size);
	f->close();

	WgslDiskEntry entry;
	entry.bytes = (uint32_t)total;
	_wgsl_disk_touch(entry);
	_wgsl_disk_index[p_key] = entry;
	_wgsl_disk_bytes += total;
	_cgperf.count(CGPerfChannel::C_WGSL_DISK_STORE);

	// ⚠ Closing the file is what schedules the IndexedDB reconcile, not writing it:
	// OS_Web::file_access_close_callback flags any closed /userfs write and
	// main_loop_iterate kicks the sync on the next frame. The pagehide listener in
	// library_godot_os.js is what saves the last batch of a compile wave when the tab
	// goes away before that frame runs.

	_wgsl_disk_evict_to_budget();
}

// Distinguishes the two translation modes inside the cache key. XOR of a fixed
// constant is bijective, so it partitions the key space without adding any
// collision risk the two murmur passes did not already have.
// ⚠ The mode MUST be part of the key. The same SPIR-V translates to two different
// WGSL texts under the two modes — one with `@id(N) override` declarations and one
// with them frozen away — and a shared key would serve whichever ran first to
// whoever asked second, silently.
static constexpr uint64_t SPV_WGSL_OVERRIDES_KEY_SALT = 0x9E3779B97F4A7C15ULL;

// Returns a malloc'd null-terminated WGSL string (caller must free), or nullptr on
// failure. Checks: (1) in-memory cache, (2) Tint translation.
static char *_spv_to_wgsl_cached(const uint8_t *p_spv_ptr, int p_spv_size, bool p_keep_overrides) {
	uint32_t hash_lo = hash_murmur3_buffer(p_spv_ptr, p_spv_size);
	uint32_t hash_hi = hash_murmur3_buffer(p_spv_ptr, p_spv_size, 0x9E3779B9);
	uint64_t spv_hash = ((uint64_t)hash_hi << 32) | hash_lo;
	if (p_keep_overrides) {
		spv_hash ^= SPV_WGSL_OVERRIDES_KEY_SALT;
	}

	// 1. Check in-memory cache (hits on repeated calls within same session).
	const String *cached = _spv_to_wgsl_cache.getptr(spv_hash);
	if (cached) {
		_spv_to_wgsl_cache_hits++;
		_cgperf.count(CGPerfChannel::C_SPV_WGSL_CACHE_HIT);
		CharString cs = cached->utf8();
		size_t len = (size_t)cs.length() + 1;
		char *out = (char *)malloc(len);
		if (!out) {
			return nullptr;
		}
		memcpy(out, cs.get_data(), len);
		return out;
	}

	// 2. Check the persistent side cache, which is what makes a SECOND visit cheap.
	// ⚠ A disk hit counts as spv_wgsl_cache_hit as well as wgsl_disk_hit: the two
	// tiers answer the same question — did Tint have to run — and the console line's
	// spv_wgsl=<hit>/<total> ratio would silently lose every shader this tier served.
	// Read wgsl_disk_hit beside it to tell which tier answered.
	if (!_wgsl_disk_ready) {
		_wgsl_disk_init();
	}
	bool disk_frozen_fallback = false;
	char *from_disk = _wgsl_disk_load(spv_hash, &disk_frozen_fallback);
	if (from_disk != nullptr) {
		_spv_to_wgsl_cache_hits++;
		_cgperf.count(CGPerfChannel::C_SPV_WGSL_CACHE_HIT);
		_cgperf.count(CGPerfChannel::C_WGSL_DISK_HIT);
		if (disk_frozen_fallback) {
			// The translation this entry came from degraded, and it still is degraded.
			_cgperf.count(CGPerfChannel::C_OVERRIDE_TRANSLATE_FALLBACK);
			WARN_PRINT_ONCE("WebGPU: a cached override-preserving translation was a frozen-path fallback. See __cgPerf counters.override_translate_fallback for how many.");
		}
		// Promote into the memory tier so the rest of the session never reads the file
		// again — a shader stage is asked for many times per boot.
		_spv_to_wgsl_cache[spv_hash] = String(from_disk);
		return from_disk;
	}

	// 3. Translate with Tint.
	_spv_to_wgsl_cache_misses++;
	_cgperf.count(CGPerfChannel::C_SPV_WGSL_CACHE_MISS);

	char *wgsl_str = _translate_spirv_to_wgsl(p_spv_ptr, p_spv_size, p_keep_overrides);

	// ⚠ Frozen retry. Preserving spec constants is the newer, less-exercised of the
	// two modes, so a shader Tint cannot translate with overrides must still reach
	// the GPU rather than taking the material down — it falls back to exactly the
	// translation this driver has always produced. The result is cached under the
	// OVERRIDES key so the failure is paid once per shader, not once per creation;
	// the counter is how a session says out loud that it silently degraded, because
	// the fallback is otherwise invisible and the shader simply reverts to the
	// per-variant specialization fan-out the flag exists to delete.
	bool frozen_fallback = false;
	if (!wgsl_str && p_keep_overrides) {
		wgsl_str = _translate_spirv_to_wgsl(p_spv_ptr, p_spv_size, false);
		if (wgsl_str) {
			frozen_fallback = true;
			_cgperf.count(CGPerfChannel::C_OVERRIDE_TRANSLATE_FALLBACK);
			WARN_PRINT_ONCE("WebGPU: an override-preserving SPIR-V translation failed and fell back to the frozen path. See __cgPerf counters.override_translate_fallback for how many.");
		}
	}

	if (wgsl_str) {
		_spv_to_wgsl_cache[spv_hash] = String(wgsl_str);
		_wgsl_disk_store(spv_hash, wgsl_str, frozen_fallback);
	}

	WEBGPU_DIAG({
		if ($1 <= 5 || ($1 % 50) === 0) {
			console.log('[SHADER] WGSL stats: cache_hits=' + $0 + ' tint_translations=' + $1);
		} }, _spv_to_wgsl_cache_hits, _spv_to_wgsl_cache_misses);

	return wgsl_str;
}

// =============================================================================
// Storage Texture Format Validation
// =============================================================================

// Returns true if the WebGPU texture format is a depth or depth/stencil format.
static bool _is_depth_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_Depth16Unorm:
		case WGPUTextureFormat_Depth24Plus:
		case WGPUTextureFormat_Depth24PlusStencil8:
		case WGPUTextureFormat_Depth32Float:
		case WGPUTextureFormat_Depth32FloatStencil8:
			return true;
		default:
			return false;
	}
}

// Does this WGSL storage-texture format accept the `read_write` access mode?
//
// ⚠ The readonly_and_readwrite_storage_textures language feature does NOT make every
// storage format read-writable. WebGPU permits `read_write` on r32float, r32uint and
// r32sint only; every other storage format is rejected at bind-group-layout creation with
// "Texture format … does not support storage texture access StorageTextureAccess::ReadWrite",
// feature or no feature. Measured in Chrome 151 on 2026-08-11 against r32float, r32uint,
// r32sint, rgba8unorm, rgba16float and rgba32float. `read` (read-only) has no such
// restriction and works for all of them.
static bool _wgsl_storage_format_supports_read_write(const String &p_wgsl_format) {
	return p_wgsl_format == "r32float" || p_wgsl_format == "r32uint" || p_wgsl_format == "r32sint";
}

// Same rule, keyed on the WGPU format enum rather than the WGSL spelling.
static bool _storage_format_supports_read_write(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_R32Float:
		case WGPUTextureFormat_R32Uint:
		case WGPUTextureFormat_R32Sint:
			return true;
		default:
			return false;
	}
}

// Returns true if the format carries a stencil aspect alongside its depth aspect.
// A view over such a texture must select one aspect before it can be bound as a
// sampled texture; `WGPUTextureAspect_All` is rejected outright.
// Currently has no caller (the aspect-selection sites test formats inline) but
// kept for the next depth-binding fix — hence maybe_unused.
[[maybe_unused]] static bool _is_depth_stencil_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_Depth24PlusStencil8:
		case WGPUTextureFormat_Depth32FloatStencil8:
			return true;
		default:
			return false;
	}
}

// Returns true for 32-bit float formats that require the float32-filterable
// feature for linear sampling (R32Float, RG32Float, RGBA32Float).
static bool _is_float32_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_R32Float:
		case WGPUTextureFormat_RG32Float:
		case WGPUTextureFormat_RGBA32Float:
			return true;
		default:
			return false;
	}
}

// Maps a WGPUTextureFormat to the WGPUTextureSampleType needed for a sampled
// texture BGL entry. Integer formats → Uint/Sint, everything else → UnfilterableFloat.
static WGPUTextureSampleType _texture_sample_type_for_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_R32Uint:
		case WGPUTextureFormat_RGBA8Uint:
		case WGPUTextureFormat_RG32Uint:
		case WGPUTextureFormat_RGBA16Uint:
		case WGPUTextureFormat_RGBA32Uint:
			return WGPUTextureSampleType_Uint;
		case WGPUTextureFormat_R32Sint:
		case WGPUTextureFormat_RGBA8Sint:
		case WGPUTextureFormat_RG32Sint:
		case WGPUTextureFormat_RGBA16Sint:
		case WGPUTextureFormat_RGBA32Sint:
			return WGPUTextureSampleType_Sint;
		default:
			return WGPUTextureSampleType_UnfilterableFloat;
	}
}

// Short name for a WGPUTextureFormat, for diagnostics only. Formats outside the
// handful that reach a fallback substitution print as their numeric enumerator.
static String _format_name(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_Depth16Unorm:
			return "depth16unorm";
		case WGPUTextureFormat_Depth24Plus:
			return "depth24plus";
		case WGPUTextureFormat_Depth24PlusStencil8:
			return "depth24plus-stencil8";
		case WGPUTextureFormat_Depth32Float:
			return "depth32float";
		case WGPUTextureFormat_Depth32FloatStencil8:
			return "depth32float-stencil8";
		case WGPUTextureFormat_R32Float:
			return "r32float";
		case WGPUTextureFormat_RG32Float:
			return "rg32float";
		case WGPUTextureFormat_RGBA32Float:
			return "rgba32float";
		case WGPUTextureFormat_RGBA8Unorm:
			return "rgba8unorm";
		default:
			return "format#" + itos((int)p_format);
	}
}

// Returns a depth-aspect view of a depth or depth/stencil texture, for binding it as a
// sampled texture. Created on first use and cached on the texture; released in
// texture_free.
//
// ⚠ `default_view` cannot be used for this. It has `aspect = All`, and WebGPU rejects a
// multi-aspect view in a texture binding outright — "Multiple aspects (Depth|Stencil)
// selected" — before it ever looks at the sample type. Godot's Mobile depth attachment is
// D24_UNORM_S8_UINT, so this applies to the exact texture WA-18 is about.
//
// ⚠ The descriptor's `format` is deliberately left Undefined. Dawn resolves it to the
// *aspect's* format, and naming the texture's own format instead is an error: "The view
// format (Depth24PlusStencil8) is not compatible with TextureAspect::DepthOnly …
// (Depth24Plus)". Measured in Chrome 151.
static WGPUTextureView _get_sampled_depth_view(WGTexture *p_tex) {
	if (p_tex->sampled_depth_view != nullptr) {
		return p_tex->sampled_depth_view;
	}
	WGPUTextureViewDescriptor vd = {};
	vd.dimension = p_tex->view_dimension;
	vd.baseMipLevel = p_tex->base_mipmap;
	vd.mipLevelCount = p_tex->mipmaps;
	vd.baseArrayLayer = p_tex->base_layer;
	vd.arrayLayerCount = p_tex->layers;
	vd.aspect = WGPUTextureAspect_DepthOnly;
	p_tex->sampled_depth_view = wgpuTextureCreateView(p_tex->gpu_handle(), &vd);
	return p_tex->sampled_depth_view;
}

// Can a depth-format texture be bound to a layout entry declaring this sample type?
// Depth formats advertise `unfilterable-float` and `depth`, and nothing else — Dawn's
// rejection message names that pair verbatim. Measured in Chrome 151 against
// depth16unorm, depth24plus, depth24plus-stencil8, depth32float and
// depth32float-stencil8, multisampled and not.
static bool _sample_type_accepts_depth(WGPUTextureSampleType p_type) {
	return p_type == WGPUTextureSampleType_Depth || p_type == WGPUTextureSampleType_UnfilterableFloat;
}

// The eight places a bind group can substitute a blank fallback texture for the
// resource Godot asked to bind. Each is a *validation* repair: it keeps Dawn from
// rejecting the bind group, at the price of the shader reading zeros.
enum FallbackSubstitutionSite {
	FB_SITE_TEX_DEPTH, // Separate texture, depth format into a Float slot.
	FB_SITE_TEX_FLOAT32, // Separate texture, unfilterable 32F without float32-filterable.
	FB_SITE_TEX_DIM, // Separate texture, view dimension cannot be built.
	FB_SITE_SWT_MSAA, // Combined sampler+texture, sample-count / depth mismatch.
	FB_SITE_SWT_DEPTH, // Combined sampler+texture, depth format into a Float slot.
	FB_SITE_SWT_FLOAT32, // Combined sampler+texture, unfilterable 32F.
	FB_SITE_SWT_DIM, // Combined sampler+texture, view dimension cannot be built.
	FB_SITE_RETARGET_DEPTH, // Uniform set retargeted to a shader whose slot is Float.
};

// ⚠ These substitutions are silent by construction, and that silence has cost real
// time: WA-18 (the Mobile renderer's depth back-buffer copy reading zeros engine-wide,
// so every `hint_depth_texture` shader saw an empty scene) sat behind FB_SITE_SWT_DEPTH
// for the whole port. A shim that hands a data-movement shader an empty texture produces
// a plausible-looking frame and no error anywhere. Warn once per distinct site, format
// and binding so the next instance of this bug class is a console read.
static HashSet<uint64_t> _fallback_substitution_warned;

// Sum of the GPU allocations this driver owns — every buffer, and every texture that owns
// its WGPUTexture (shared and sliced views alias one and are not counted twice). Backs
// get_total_memory_used(), which returned a flat 0 before, so RenderingServer's memory
// figures and the F3 overlay reporting them had nothing to show. WebGPU exposes no
// allocator query, so this is the only number available. File scope rather than a member
// because the deferred buffer-map callback is a free function and frees on its own path.
static uint64_t _tracked_memory_used = 0;

static void _warn_fallback_substitution(FallbackSubstitutionSite p_site, const char *p_why, const String &p_shader_name, WGPUTextureFormat p_format, uint32_t p_set, uint32_t p_binding, uint32_t p_width, uint32_t p_height) {
	const uint64_t key = ((uint64_t)p_site << 48) | ((uint64_t)p_format << 24) | ((uint64_t)(p_set & 0xFFF) << 12) | (uint64_t)(p_binding & 0xFFF);
	if (_fallback_substitution_warned.has(key)) {
		return;
	}
	_fallback_substitution_warned.insert(key);
	// The size is the reader's only cheap way to tell a lost render target from a
	// placeholder: Godot fills unused depth slots with a 4x4 D16_UNORM constant
	// (TextureStorage::DEFAULT_RD_TEXTURE_DEPTH), where substituting a blank costs nothing.
	const bool looks_like_placeholder = (p_width <= 4 && p_height <= 4);
	WARN_PRINT(vformat("WebGPU: substituted a blank fallback texture for a %dx%d %s texture in shader '%s' at set %d binding %d (%s). This binding now reads zeros. %s",
			p_width, p_height, _format_name(p_format), p_shader_name, p_set, p_binding, p_why,
			looks_like_placeholder
					? "At this size it is almost certainly one of Godot's default placeholder textures, so nothing real was lost."
					: "If the shader copies, resolves or otherwise moves data, its output is now empty."));
}

// =============================================================================
// Constructor / Destructor
// =============================================================================

RenderingDeviceDriverWebGPU::RenderingDeviceDriverWebGPU(RenderingContextDriverWebGPU *p_context_driver) {
	context_driver = p_context_driver;
}

RenderingDeviceDriverWebGPU::~RenderingDeviceDriverWebGPU() {
	// Release push constant resources.
	if (push_constant_bind_group) {
		wgpuBindGroupRelease(push_constant_bind_group);
		push_constant_bind_group = nullptr;
	}
	if (push_constant_bind_group_layout) {
		wgpuBindGroupLayoutRelease(push_constant_bind_group_layout);
		push_constant_bind_group_layout = nullptr;
	}
	if (push_constant_ring_buffer) {
		wgpuBufferRelease(push_constant_ring_buffer);
		push_constant_ring_buffer = nullptr;
	}
	if (empty_bind_group) {
		wgpuBindGroupRelease(empty_bind_group);
		empty_bind_group = nullptr;
	}
	if (empty_bind_group_layout) {
		wgpuBindGroupLayoutRelease(empty_bind_group_layout);
		empty_bind_group_layout = nullptr;
	}

	// Release fallback textures and views.
	if (fallback_float_texture_view) {
		wgpuTextureViewRelease(fallback_float_texture_view);
		fallback_float_texture_view = nullptr;
	}
	if (fallback_float_texture) {
		wgpuTextureRelease(fallback_float_texture);
		fallback_float_texture = nullptr;
	}
	if (fallback_cube_texture_view) {
		wgpuTextureViewRelease(fallback_cube_texture_view);
		fallback_cube_texture_view = nullptr;
	}
	if (fallback_cube_texture) {
		wgpuTextureRelease(fallback_cube_texture);
		fallback_cube_texture = nullptr;
	}
	if (fallback_ms_texture_view) {
		wgpuTextureViewRelease(fallback_ms_texture_view);
		fallback_ms_texture_view = nullptr;
	}
	if (fallback_ms_texture) {
		wgpuTextureRelease(fallback_ms_texture);
		fallback_ms_texture = nullptr;
	}

	// Release dummy samplers.
	if (dummy_filtering_sampler) {
		wgpuSamplerRelease(dummy_filtering_sampler);
		dummy_filtering_sampler = nullptr;
	}
	if (dummy_comparison_sampler) {
		wgpuSamplerRelease(dummy_comparison_sampler);
		dummy_comparison_sampler = nullptr;
	}

	// Release aliasing stub buffer.
	if (aliasing_stub_buffer) {
		wgpuBufferRelease(aliasing_stub_buffer);
		aliasing_stub_buffer = nullptr;
	}

	// Clean up readback cache — release persistent staging buffers and shadow memory.
	for (KeyValue<uint64_t, ReadbackEntry *> &kv : _readback_cache) {
		ReadbackEntry *entry = kv.value;
		if (entry->staging) {
			wgpuBufferRelease(entry->staging);
		}
		if (entry->shadow) {
			memfree(entry->shadow);
		}
		memdelete(entry);
	}
	_readback_cache.clear();

	if (shader_container_format) {
		memdelete(shader_container_format);
		shader_container_format = nullptr;
	}
}

// =============================================================================
// GENERIC
// =============================================================================

// The SDR canvas format the browser asked for, resolved once. `getPreferredCanvasFormat()` is a
// static property of the platform, not of a canvas or a device, so caching it is safe and the JS
// crossing is paid once per process instead of once per swap-chain resize.
//
// ⚠ Guessing this wrong is invisible and costs a full-screen conversion on every presented frame:
// the browser accepts either format and silently converts to the one the compositor wants. The
// spec exists precisely so an application does not have to guess. Measured answers, 2026-09-01:
// Chrome on Apple silicon reports `bgra8unorm` (so this changes nothing there — the old hardcoded
// value was already right), Chrome on Android reports `rgba8unorm` (so it was wrong there).
static WGPUTextureFormat _webgpu_preferred_canvas_format() {
	static bool resolved = false;
	static WGPUTextureFormat format = WGPUTextureFormat_BGRA8Unorm;
	if (!resolved) {
		resolved = true;
		format = (godot_js_display_preferred_canvas_format() != 0)
				? WGPUTextureFormat_RGBA8Unorm
				: WGPUTextureFormat_BGRA8Unorm;
	}
	return format;
}

// Fill window.__cgPerf.build and emit the greppable boot line. Called from
// initialize() once the adapter identity and the device listeners are up.
void RenderingDeviceDriverWebGPU::_cgperf_publish_build() {
	const String engine_commit = String(GODOT_VERSION_HASH);
	const String pipeline_id = String(TINT_BAKE_PIPELINE_ID);
#ifdef THREADS_ENABLED
	const int threads = 1;
#else
	const int threads = 0;
#endif
	RenderingContextDriverWebGPU::AdapterIdentity ident;
	if (context_driver != nullptr) {
		ident = context_driver->get_adapter_identity();
	}

	// Which browser this is, from the engine's ONE classifier
	// (GodotOS.browser_id in library_godot_os.js), so a report can be attributed.
	// ⚠ Nothing in this driver may branch a correctness workaround on it.
	char browser_buf[64] = { 0 };
	godot_js_os_browser_id(browser_buf, (int)sizeof(browser_buf));
	const Vector<String> browser_fields = String::utf8(browser_buf).split("|", true);
	const String browser_name = browser_fields.size() > 0 ? browser_fields[0] : String("other");
	const String browser_engine = browser_fields.size() > 1 ? browser_fields[1] : String("other");
	const String browser_version = browser_fields.size() > 2 ? browser_fields[2] : String();

	// ⚠ Whether user:// survives the tab at all. If syncfs(true) failed at boot,
	// GodotFS._idbfs is false, user:// is per-session RAM, and every shader and WGSL
	// cache write is thrown away when the tab closes — a Safari private window is
	// exactly that. Reporting it is the difference between a known no-cache session
	// and a mystery slow one.
	const int userfs_persistent = godot_js_os_fs_is_persistent();
	const int storage_persisted = godot_js_os_fs_storage_persisted();

	// ⚠ Newline-joined into one string: EM_ASM is a macro whose body splits on
	// every top-level comma, and one boundary crossing beats six.
	const String joined = engine_commit + "\n" + pipeline_id + "\n" + ident.vendor + "\n" + ident.architecture + "\n" + ident.device + "\n" + ident.description + "\n" + browser_name + "\n" + browser_engine + "\n" + browser_version;
	const CharString joined_utf8 = joined.utf8();
	MAIN_THREAD_EM_ASM({
		var g = (typeof window != 'undefined') ? window : globalThis;
		if (!g.__cgPerf) {
			return;
		}
		var f = UTF8ToString($0).split('\n');
		var b = {};
		b.engine_commit = f[0];
		b.pipeline_id = f[1];
		b.threads = ($1 != 0);
		b.adapter = {};
		b.adapter.vendor = f[2];
		b.adapter.architecture = f[3];
		b.adapter.device = f[4];
		b.adapter.description = f[5];
		b.browser = {};
		b.browser.name = f[6];
		b.browser.engine = f[7];
		b.browser.version = f[8];
		b.storage = {};
		b.storage.userfs_persistent = ($2 != 0);
		b.storage.persisted = $3;
		b.storage.wgsl_cache_enabled = ($4 != 0);
		b.storage.wgsl_cache_entries = $5;
		b.storage.wgsl_cache_bytes = $6;
		b.storage.wgsl_cache_budget_bytes = $7;
		g.__cgPerf.build = b; }, joined_utf8.get_data(), threads, userfs_persistent, storage_persisted, _wgsl_disk_enabled ? 1 : 0, (int)_wgsl_disk_index.size(), (double)_wgsl_disk_bytes, (double)_wgsl_disk_budget_bytes);

	// The boot line (contract §1). ⚠ Deviation D-1: `baked=` can only be 0/0 here —
	// no shader has loaded at driver init — so a second [CGPERF] line carries the
	// real ratio once boot shader loading has settled (see begin_segment). The
	// build-currency assertion keys on `[CGPERF] build engine=`, which has to exist
	// immediately so a stale template is refused early and so a device lost during
	// boot still leaves provenance behind.
	//
	// ⚠ The second field falls back to `architecture` before "unknown". Chrome
	// leaves GPUAdapterInfo.device empty for fingerprinting reasons on every
	// platform measured (2026-08-30: apple/metal-3 reports vendor and
	// architecture, device and description both ""), so the contract's literal
	// `adapter=<vendor>/<device>` would print `apple/unknown` on the one line
	// that is supposed to identify the machine a report came from. The full four
	// fields are on __cgPerf.build.adapter regardless.
	const String adapter_second = ident.device.is_empty() ? (ident.architecture.is_empty() ? String("unknown") : ident.architecture) : ident.device;
	// canvas_fmt is the browser's own getPreferredCanvasFormat() answer, not the format finally
	// configured: HDR can still promote it to rgba16float at the first swap_chain_resize, which the
	// `reconfigure` event's `fmt=`/`hdr=` fields report. It is on this line because it identifies
	// the machine's presentation path, beside the adapter, and because it is answerable at init.
	//
	// ⚠ browser=, userfs= and wgsl_cache= are APPENDED, never inserted. Every
	// consumer of this line greps `[CGPERF] build engine=` and reads fields by name;
	// a field moved into the middle would still be a change to a release-visible
	// contract. `userfs=session` says the whole user:// tree dies with the tab —
	// a Safari private window — so a no-cache session identifies itself instead of
	// looking like slow hardware.
	const String boot_line = vformat("[CGPERF] build engine=%s pipeline_id=%s baked=0/0 threads=%d adapter=%s/%s canvas_fmt=%s browser=%s/%s/%s userfs=%s persisted=%d wgsl_cache=%d/%dKiB",
			engine_commit.left(12),
			pipeline_id,
			threads,
			ident.vendor.is_empty() ? String("unknown") : ident.vendor,
			adapter_second,
			_webgpu_preferred_canvas_format() == WGPUTextureFormat_RGBA8Unorm ? String("rgba8unorm") : String("bgra8unorm"),
			browser_name,
			browser_engine,
			browser_version.is_empty() ? String("unknown") : browser_version,
			userfs_persistent != 0 ? String("persistent") : String("session"),
			storage_persisted,
			_wgsl_disk_enabled ? (int)_wgsl_disk_index.size() : -1,
			(int)(_wgsl_disk_bytes / 1024));
	const CharString boot_line_utf8 = boot_line.utf8();
	EM_ASM({ console.log(UTF8ToString($0)); }, boot_line_utf8.get_data());
}

Error RenderingDeviceDriverWebGPU::initialize(uint32_t p_device_index, uint32_t p_frame_count) {
	// Publish window.__cgPerf before anything else can want to record on it —
	// in particular the always-on device-lost and uncaptured-error listeners
	// installed further down, and the bind-group-layout creations just below.
	_cgperf_install();

	// Initialize Tint shader compiler (SPIR-V → WGSL).
	tint_wrapper_initialize();

	device = context_driver->get_device();
	queue = context_driver->get_queue();
	ERR_FAIL_COND_V(device == nullptr, ERR_CANT_CREATE);
	ERR_FAIL_COND_V(queue == nullptr, ERR_CANT_CREATE);

	frame_count = p_frame_count;

	// Query device limits.
	_check_capabilities();

	// Create push constant ring buffer.
	{
		WGPUBufferDescriptor desc = {};
		desc.size = PUSH_CONSTANT_RING_SIZE;
		desc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
		desc.mappedAtCreation = false;
		push_constant_ring_buffer = wgpuDeviceCreateBuffer(device, &desc);
		ERR_FAIL_COND_V(push_constant_ring_buffer == nullptr, ERR_CANT_CREATE);
	}

	// Create a universal push constant bind group layout:
	//   PUSH_CONSTANT_RING_BINDING, all stages, uniform buffer with dynamic offset.
	// All shaders with push constants use this same layout for their push
	// constant slot in the pipeline layout (hasDynamicOffset=true allows
	// reusing one bind group with different ring buffer offsets per draw).
	{
		WGPUBindGroupLayoutEntry pc_entry = {};
		pc_entry.binding = PUSH_CONSTANT_RING_BINDING;
		pc_entry.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment | WGPUShaderStage_Compute;
		pc_entry.buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
		pc_entry.buffer.hasDynamicOffset = true;
		pc_entry.buffer.minBindingSize = 0; // Flexible — works for any push constant size.

		WGPUBindGroupLayoutDescriptor layout_desc = {};
		layout_desc.entryCount = 1;
		layout_desc.entries = &pc_entry;
		push_constant_bind_group_layout = wgpuDeviceCreateBindGroupLayout(device, &layout_desc);
		_cgperf.count(CGPerfChannel::C_BINDGROUP_LAYOUTS_CREATED);
		ERR_FAIL_COND_V(push_constant_bind_group_layout == nullptr, ERR_CANT_CREATE);

		// Create the bind group (backed by the ring buffer).
		// Dynamic offset is applied at bind time via SetBindGroup(..., 1, &offset).
		WGPUBindGroupEntry bg_entry = {};
		bg_entry.binding = PUSH_CONSTANT_RING_BINDING;
		bg_entry.buffer = push_constant_ring_buffer;
		bg_entry.offset = 0;
		bg_entry.size = PUSH_CONSTANT_SLOT_ALIGNMENT;

		WGPUBindGroupDescriptor bg_desc = {};
		bg_desc.layout = push_constant_bind_group_layout;
		bg_desc.entryCount = 1;
		bg_desc.entries = &bg_entry;
		push_constant_bind_group = wgpuDeviceCreateBindGroup(device, &bg_desc);
		_cgperf.count(CGPerfChannel::C_BINDGROUPS_CREATED);
		ERR_FAIL_COND_V(push_constant_bind_group == nullptr, ERR_CANT_CREATE);
	}

	// Create a persistent empty bind group for pipeline layout gaps.
	// Firefox/wgpu requires all bind group slots to be set before draw calls,
	// even if the BGL at that slot has zero entries.
	{
		WGPUBindGroupLayoutDescriptor empty_desc = {};
		empty_desc.entryCount = 0;
		empty_bind_group_layout = wgpuDeviceCreateBindGroupLayout(device, &empty_desc);
		_cgperf.count(CGPerfChannel::C_BINDGROUP_LAYOUTS_CREATED);
		ERR_FAIL_COND_V(empty_bind_group_layout == nullptr, ERR_CANT_CREATE);

		WGPUBindGroupDescriptor bg_desc = {};
		bg_desc.layout = empty_bind_group_layout;
		bg_desc.entryCount = 0;
		empty_bind_group = wgpuDeviceCreateBindGroup(device, &bg_desc);
		_cgperf.count(CGPerfChannel::C_BINDGROUPS_CREATED);
		ERR_FAIL_COND_V(empty_bind_group == nullptr, ERR_CANT_CREATE);
	}

	// Create a small fallback float texture (4x4, RGBA8Unorm, all zeros).
	// Used when Godot provides a depth-format fallback texture to a BGL entry
	// that expects Float sample type. WebGPU requires format/sample-type match.
	{
		WGPUTextureDescriptor td = {};
		td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
		td.dimension = WGPUTextureDimension_2D;
		td.size = { 4, 4, 1 };
		td.format = WGPUTextureFormat_RGBA8Unorm;
		td.mipLevelCount = 1;
		td.sampleCount = 1;
		fallback_float_texture = wgpuDeviceCreateTexture(device, &td);
		if (fallback_float_texture) {
			WGPUTextureViewDescriptor vd = {};
			vd.format = WGPUTextureFormat_RGBA8Unorm;
			vd.dimension = WGPUTextureViewDimension_2D;
			vd.mipLevelCount = 1;
			vd.arrayLayerCount = 1;
			vd.aspect = WGPUTextureAspect_All;
			fallback_float_texture_view = wgpuTextureCreateView(fallback_float_texture, &vd);
		}
	}

	// Create fallback cube texture (4x4, 6 layers) for BGL entries expecting Cube views.
	{
		WGPUTextureDescriptor td = {};
		td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
		td.dimension = WGPUTextureDimension_2D;
		td.size = { 4, 4, 6 };
		td.format = WGPUTextureFormat_RGBA8Unorm;
		td.mipLevelCount = 1;
		td.sampleCount = 1;
		fallback_cube_texture = wgpuDeviceCreateTexture(device, &td);
		if (fallback_cube_texture) {
			WGPUTextureViewDescriptor vd = {};
			vd.format = WGPUTextureFormat_RGBA8Unorm;
			vd.dimension = WGPUTextureViewDimension_Cube;
			vd.mipLevelCount = 1;
			vd.arrayLayerCount = 6;
			vd.aspect = WGPUTextureAspect_All;
			fallback_cube_texture_view = wgpuTextureCreateView(fallback_cube_texture, &vd);
		}
	}

	// Create fallback multisampled texture (4x4, 4x MSAA, RenderAttachment usage
	// required for MSAA textures). Used by ResolveRasterShaderRD and similar MSAA
	// depth resolve shaders when the source is a depth format (can't be sampled
	// as UnfilterableFloat in WebGPU). The shader reads zeros but no GPU errors.
	{
		WGPUTextureDescriptor td = {};
		// MSAA textures require RenderAttachment usage; we never render to this
		// texture but the usage flag is still required by the WebGPU spec.
		td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_RenderAttachment;
		td.dimension = WGPUTextureDimension_2D;
		td.size = { 4, 4, 1 };
		td.format = WGPUTextureFormat_R32Float; // Non-filterable float.
		td.mipLevelCount = 1;
		td.sampleCount = 4;
		fallback_ms_texture = wgpuDeviceCreateTexture(device, &td);
		if (fallback_ms_texture) {
			WGPUTextureViewDescriptor vd = {};
			vd.format = WGPUTextureFormat_R32Float;
			vd.dimension = WGPUTextureViewDimension_2D;
			vd.mipLevelCount = 1;
			vd.arrayLayerCount = 1;
			vd.aspect = WGPUTextureAspect_All;
			fallback_ms_texture_view = wgpuTextureCreateView(fallback_ms_texture, &vd);
		}
	}

	// Create dummy samplers for BGL rebinding.
	// When a bind group must be re-created with a different BGL (Comparison↔Filtering),
	// these dummy samplers are substituted for the mismatched entries.
	{
		WGPUSamplerDescriptor sd = {};
		sd.addressModeU = WGPUAddressMode_ClampToEdge;
		sd.addressModeV = WGPUAddressMode_ClampToEdge;
		sd.addressModeW = WGPUAddressMode_ClampToEdge;
		sd.magFilter = WGPUFilterMode_Linear;
		sd.minFilter = WGPUFilterMode_Linear;
		sd.mipmapFilter = WGPUMipmapFilterMode_Linear;
		sd.maxAnisotropy = 1;
		dummy_filtering_sampler = wgpuDeviceCreateSampler(device, &sd);

		WGPUSamplerDescriptor csd = {};
		csd.addressModeU = WGPUAddressMode_ClampToEdge;
		csd.addressModeV = WGPUAddressMode_ClampToEdge;
		csd.addressModeW = WGPUAddressMode_ClampToEdge;
		csd.magFilter = WGPUFilterMode_Linear;
		csd.minFilter = WGPUFilterMode_Linear;
		csd.mipmapFilter = WGPUMipmapFilterMode_Linear;
		csd.maxAnisotropy = 1;
		csd.compare = WGPUCompareFunction_Less;
		dummy_comparison_sampler = wgpuDeviceCreateSampler(device, &csd);
	}

	// Create aliasing stub buffer — substituted for duplicate writable storage buffer bindings
	// in the same uniform set. WebGPU forbids two writable storage bindings that alias the same
	// underlying buffer (Vulkan allows it via barriers). When Godot passes the same buffer for
	// both SourceEmission and DestEmission in the particle compute shader, we redirect the
	// second occurrence to this dummy buffer so the bind group passes validation.
	{
		WGPUBufferDescriptor stub_desc = {};
		stub_desc.size = ALIASING_STUB_BUFFER_SIZE;
		stub_desc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
		aliasing_stub_buffer = wgpuDeviceCreateBuffer(device, &stub_desc);
	}

	// Create shader container format.
	shader_container_format = memnew(RenderingShaderContainerFormatWebGPU);

	// Always-on: uncaptured error listener so WebGPU validation errors appear
	// in the browser console before any abort(). Lightweight — no extra API calls.
	//
	// The two closures also record on window.__cgPerf. ⚠ They resolve the channel
	// lazily rather than capturing it: a device lost while the channel is only
	// half-installed is exactly the record worth keeping, and the console.error
	// lines stay untouched because they are the only signal a session without the
	// in-page harness gets. $0/$1 are CGPerfChannel::Counter indices.
	MAIN_THREAD_EM_ASM({
		var d = Module['preinitializedWebGPUDevice'];
		var cUncaptured = $0;
		var cLost = $1;
		function bump(i) {
			var g = (typeof window != 'undefined') ? window : globalThis;
			if (g.__cgPerf) {
				g.__cgPerf._bump(i);
			}
		}
		function record(type, detail) {
			var g = (typeof window != 'undefined') ? window : globalThis;
			if (g.__cgPerf && g.__cgPerf._event) {
				g.__cgPerf._event(type, detail);
			}
		}
		if (d && !d._uncapturedPatched) {
			d.addEventListener('uncapturederror', function(e) {
				bump(cUncaptured);
				record('uncaptured_error', e.error.constructor.name + ' | ' + e.error.message);
				console.error('[Godot-WebGPU] uncaptured error: ' + e.error.constructor.name + ' | ' + e.error.message);
			});
			d._uncapturedPatched = true;
		}
		if (d && d.lost && !d._lostPatched) {
			d.lost.then(function(info) {
				bump(cLost);
				record('device_lost', info.reason + ' | ' + info.message);
				console.error('[Godot-WebGPU] DEVICE LOST: reason=' + info.reason + ' | ' + info.message);
			});
			d._lostPatched = true;
		} }, (int)CGPerfChannel::C_UNCAPTURED_ERROR, (int)CGPerfChannel::C_DEVICE_LOST);

	// Before the build blob, so it can report what the cache actually got. Doing it
	// here rather than lazily also puts the directory scan at a known point in boot
	// instead of inside the first shader creation.
	if (!_wgsl_disk_ready) {
		_wgsl_disk_init();
	}

	_cgperf_publish_build();

	// Install main-thread JS diagnostic patches early — as soon as the device is
	// ready, before any pipelines are created. This ensures we intercept EVERY
	// createRenderPipeline/createShaderModule/createBindGroupLayout call. We also
	// kick off a parallel createRenderPipelineAsync() to catch validation errors
	// that the error-scope path misses (Dawn may defer validation past popErrorScope).
	//
	// Gated behind WEBGPU_VERBOSE because the parallel async pipeline creation
	// doubles every render-pipeline compile, and the per-module getCompilationInfo()
	// forces a sync compile path. On shiny_gen with ~383 shaders, leaving these on
	// adds ~12s to startup. Re-enable by uncommenting #define WEBGPU_VERBOSE above.
#ifdef WEBGPU_VERBOSE
	MAIN_THREAD_EM_ASM({
		var d = Module['preinitializedWebGPUDevice'];
		if (!d) {
			console.error('[DIAG-PATCH] preinitializedWebGPUDevice missing');
			return;
		}

		// Always-on uncaptured error logger.
		if (!d._uncapturedPatched) {
			d.addEventListener('uncapturederror', function(e) {
				console.error('[Godot] WebGPU uncaptured error: ' + e.error.constructor.name);
				console.error(e.error.message); });
			d._uncapturedPatched = true;
		}

		if (!d._pipelinePatched) {
			var origCreate = d.createRenderPipeline.bind(d);
			var origCreateAsync = d.createRenderPipelineAsync.bind(d);
			var pipeCount = 0;
			d.createRenderPipeline = function(desc) {
				var myId = pipeCount++;
				var label = (desc && desc.label) || '(unlabeled)';
				// Error-scope path (may miss deferred-validation errors).
				d.pushErrorScope('validation');
				var pipeline = origCreate(desc);
				d.popErrorScope().then(function(err) {
					if (err) {
						console.error('[JS-PCREATE-FAIL#' + myId + '] label="' + label + '" | ' + err.message.substring(0, 2000));
					}
				});
				// Parallel async path (authoritative — catches all validation errors).
				origCreateAsync(desc).then(function(_p){
												   // Success — no-op.
										   },
						function(err) {
					var msg = (err && err.message) ? err.message : String(err);
					console.error('[JS-PCREATE-ASYNC-FAIL#' + myId + '] label="' + label + '" | ' + msg.substring(0, 2000)); });
				// Log every ENTER so we can correlate JS IDs with Godot pipe#N.
				console.log('[JS-PCREATE-ENTER#' + myId + '] label="' + label + '"');
				return pipeline;
			}
			d._pipelinePatched = true;
			console.log('[DIAG-PATCH] createRenderPipeline patched on main thread (initialize)');
		}

		if (!d._shaderModPatched) {
			var origCreateMod = d.createShaderModule.bind(d);
			var modCount = 0;
			d.createShaderModule = function(desc) {
				var myId = modCount++;
				var label = (desc && desc.label) || '(unlabeled)';
				d.pushErrorScope('validation');
				var mod = origCreateMod(desc);
				d.popErrorScope().then(function(err) {
					if (err) {
						console.error('[JS-SMCREATE-FAIL#' + myId + '] label="' + label + '" | ' + err.message.substring(0, 2000));
					}
				});
				if (mod && mod.getCompilationInfo) {
					mod.getCompilationInfo().then(function(info) {
						if (!info || !info.messages || info.messages.length == = 0) {
							return;
						}
						for (var i = 0; i < info.messages.length; i++) {
							var m = info.messages[i];
							if (m.type == = 'error') {
								console.error('[JS-SMCOMPILE-ERR#' + myId + '] label="' + label + '" line=' + m.lineNum + ':' + m.linePos + ' | ' + m.message.substring(0, 1200));
							}
						}
					});
				}
				return mod;
			}
			d._shaderModPatched = true;
			console.log('[DIAG-PATCH] createShaderModule patched on main thread (initialize)');
		}

		if (!d._bglPatched) {
			var origBGL = d.createBindGroupLayout.bind(d);
			d.createBindGroupLayout = function(desc) {
				var label = (desc && desc.label) || '(unlabeled)';
				d.pushErrorScope('validation');
				var layout = origBGL(desc);
				d.popErrorScope().then(function(err) {
					if (err) {
						console.error('[JS-BGL-FAIL] label="' + label + '" | ' + err.message.substring(0, 2000));
					}
				});
				return layout;
			}
			d._bglPatched = true;
		}

		if (!d._plytPatched) {
			var origPLYT = d.createPipelineLayout.bind(d);
			d.createPipelineLayout = function(desc) {
				var label = (desc && desc.label) || '(unlabeled)';
				d.pushErrorScope('validation');
				var layout = origPLYT(desc);
				d.popErrorScope().then(function(err) {
					if (err) {
						console.error('[JS-PLYT-FAIL] label="' + label + '" | ' + err.message.substring(0, 2000));
					}
				});
				return layout;
			}
			d._plytPatched = true;
		}
	});
#endif // WEBGPU_VERBOSE

	return OK;
}

void RenderingDeviceDriverWebGPU::_check_capabilities() {
	capabilities.device_family = DEVICE_UNKNOWN;
	capabilities.version_major = 1;
	capabilities.version_minor = 0;

	// Resolve the runtime override-preservation flag once, before any shader can be
	// created. ⚠ It must be answered exactly once per session: the mode is part of
	// the SPIR-V→WGSL cache key, so a value that changed mid-session would partition
	// one shader's translations across two keys and make `has_override_declarations`
	// depend on creation order.
	_runtime_overrides_enabled = _webgpu_runtime_overrides_requested();
	encoder_isolation = _webgpu_encoder_isolation_requested();
	if (_runtime_overrides_enabled) {
		print_line("WebGPU: runtime override preservation ENABLED — spec constants stay as @id(N) overrides instead of being frozen. Check __cgPerf counters.override_translate_fallback for shaders that had to degrade.");
	}

	// Query actual device limits.
	device_limits = WGPU_LIMITS_INIT;
	WGPUStatus status = wgpuDeviceGetLimits(device, &device_limits);
	if (status != WGPUStatus_Success) {
		WARN_PRINT("WebGPU: Failed to query device limits, using spec minimums.");
	}

	// Check for timestamp query support.
	//
	// Timestamp readback used to be hard-disabled here, for this recorded reason:
	// "the async mapAsync on the readback buffer can get permanently stuck in
	// 'mapping pending' state when frames are slow (emdawnwebgpu does not reliably
	// cancel pending maps via wgpuBufferUnmap). This causes 'buffer used in submit
	// while mapped' validation errors that corrupt rendering."
	//
	// That hazard is defended in three independent places, all of which arrived in
	// the same commit as the disable:
	//   1. command_buffer_end drains pending callbacks, tries wgpuBufferUnmap,
	//      drains again, re-checks, and SKIPS this frame's resolve+copy entirely
	//      on a still-stuck buffer — so the copy is never encoded and the
	//      validation error cannot be reached;
	//   2. command_queue_execute_and_present never issues a second mapAsync while
	//      one is outstanding;
	//   3. _timestamp_readback_callback discards stale callbacks by generation and
	//      handles a pool freed while a map was in flight.
	//
	// So the disable is belt-and-braces over a mitigation the same author wrote,
	// not a hazard left unguarded. But none of it has ever been exercised, and a
	// reading of the code is not a result — so the flip is OPT-IN, per session,
	// via `?cgperf_ts` in the URL or the project setting. With it off the driver
	// behaves exactly as it always has and the profiler still reports "gpu=N/A".
	//
	// ⚠ With it ON, read window.__cgPerf.ts.degraded_frames before trusting a
	// single GPU number: it counts the resolves guard 1 had to skip, and while it
	// is climbing the timings are stale, silently. That counter is the instrument
	// that decides whether this flag can ever become the default.
	timestamp_supported = false;
	const bool ts_requested = _cgperf_timestamps_requested();
	_cgperf.ts[CGPerfChannel::TS_REQUESTED] = ts_requested ? 1.0 : 0.0;
	if (wgpuDeviceHasFeature(device, WGPUFeatureName_TimestampQuery)) {
		timestamp_supported = ts_requested;
		if (ts_requested) {
			print_line("WebGPU: Timestamp query readback ENABLED by request — check __cgPerf.ts.degraded_frames before trusting a GPU time.");
		} else {
			print_verbose("WebGPU: Timestamp query feature is available (readback off — pass ?cgperf_ts to enable).");
		}
	} else if (ts_requested) {
		WARN_PRINT("WebGPU: Timestamp queries were requested but this device does not expose the timestamp-query feature.");
	}
	_cgperf.ts[CGPerfChannel::TS_SUPPORTED] = timestamp_supported ? 1.0 : 0.0;

	// float32-filterable: required for linear sampling of R32Float / RG32Float / RGBA32Float.
	// Forward Mobile's HDR post-processing path samples 32F render targets with linear
	// samplers, so without this feature those samplers must fall back to NEAREST.
	//
	// ⚠ These two used to be hardcoded as `(WGPUFeatureName)13` and `14` with a comment
	// claiming the emdawnwebgpu 4.0.10 header lacked the enumerators. Both numbers were
	// wrong against the header we actually build with: Float32Filterable is 0x0E (14) and
	// Float32Blendable is 0x0F (15), while 13 (0x0D) is BGRA8UnormStorage — a feature the
	// JS shell never requests. So filterable read a feature that is always absent and
	// reported NOT available on every adapter, and blendable read *filterable*. Always use
	// the named enumerators: they follow the header across emsdk bumps, and a name that is
	// genuinely missing fails the build instead of silently answering about another
	// feature. See RL-039.
	float32_filterable_supported = wgpuDeviceHasFeature(device, WGPUFeatureName_Float32Filterable);
	if (float32_filterable_supported) {
		print_verbose("WebGPU: float32-filterable feature is available.");
	} else {
		WARN_PRINT("WebGPU: float32-filterable feature NOT available — 32F linear sampling will fall back to nearest.");
	}

	// float32-blendable: required for blending on R32Float / RG32Float / RGBA32Float
	// render targets. Without this, blend operations on float32 targets silently fail
	// (particles, post-processing compositing).
	float32_blendable_supported = wgpuDeviceHasFeature(device, WGPUFeatureName_Float32Blendable);
	if (float32_blendable_supported) {
		print_verbose("WebGPU: float32-blendable feature is available.");
	} else {
		WARN_PRINT("WebGPU: float32-blendable feature NOT available — blend on float32 targets will be disabled.");
	}

	// texture-formats-tier1: adds storage binding support for r8unorm, rg8unorm, etc.
	// The emdawnwebgpu 4.0.10 header lacks the WGPUFeatureName enum value for this
	// feature, so query the JS device object directly.
	has_texture_formats_tier1 = (bool)EM_ASM_INT({
		var d = Module['preinitializedWebGPUDevice'];
		return (d && d.features && d.features.has('texture-formats-tier1')) ? 1 : 0;
	});
	if (has_texture_formats_tier1) {
		print_verbose("WebGPU: texture-formats-tier1 feature is available — r8/rg8 storage formats supported natively.");
	}

	// readonly_and_readwrite_storage_textures: allows `read` and `read_write` access
	// modes on storage textures. Without it, only `write` is valid.
	//
	// ⚠ This is a **WGSL language feature**, not a GPUFeatureName, and it is spelled with
	// underscores. It lives on `navigator.gpu.wgslLanguageFeatures`, never on the adapter's
	// or device's `features` set. The old probe asked `device.features` for the hyphenated
	// name, which is not a member of that enum on any browser, so it answered false
	// everywhere and forever — and the audit that read the adapter's feature list drew the
	// same wrong conclusion from the same wrong place. Measured in Chrome 151 on 2026-08-11:
	// wgslLanguageFeatures.has('readonly_and_readwrite_storage_textures') is true, while
	// adapter.features.has('readonly-and-readwrite-storage-textures') is false. See WA-01.
	has_rw_storage_textures = (bool)EM_ASM_INT({
		return (navigator['gpu'] && navigator['gpu']['wgslLanguageFeatures'] &&
					   navigator['gpu']['wgslLanguageFeatures'].has('readonly_and_readwrite_storage_textures'))
				? 1
				: 0;
	});
	if (has_rw_storage_textures) {
		print_verbose("WebGPU: readonly_and_readwrite_storage_textures WGSL language feature is available.");
	} else {
		WARN_PRINT("WebGPU: readonly_and_readwrite_storage_textures NOT available. read_write storage textures will be split into a write binding plus a never-refreshed shadow copy, which reads zeros for any GPU-produced texture.");
	}

	// Optional texture-compression families. The JS shell opts in to these when
	// the adapter supports them; we must match that here so Godot only advertises
	// the corresponding DataFormats when they'll actually work.
	has_texture_compression_bc = wgpuDeviceHasFeature(device, WGPUFeatureName_TextureCompressionBC);
	has_texture_compression_etc2 = wgpuDeviceHasFeature(device, WGPUFeatureName_TextureCompressionETC2);
	has_texture_compression_astc = wgpuDeviceHasFeature(device, WGPUFeatureName_TextureCompressionASTC);
	if (has_texture_compression_bc) {
		print_verbose("WebGPU: texture-compression-bc feature is available.");
	}
	if (has_texture_compression_etc2) {
		print_verbose("WebGPU: texture-compression-etc2 feature is available.");
	}
	if (has_texture_compression_astc) {
		print_verbose("WebGPU: texture-compression-astc feature is available.");
	}

	// Multiview not supported in WebGPU.
	multiview_capabilities.is_supported = false;

	// Fragment shading rate not supported.
	fsr_capabilities = {};

	// Fragment density map not supported.
	fdm_capabilities = {};
}

// =============================================================================
// BUFFERS
// =============================================================================

RDD::BufferID RenderingDeviceDriverWebGPU::buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) {
	WGBuffer *buf = new WGBuffer();

	// WebGPU buffer sizes must be a multiple of 4.
	uint64_t aligned_size = (p_size + 3) & ~3ULL;

	// Task 7.5: BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT means Godot wants to rotate
	// through `frame_count` slices of this buffer. Each slice must be aligned to
	// the device's minUniformBufferOffsetAlignment (typically 256) because the
	// slice offset is passed as a dynamic offset to wgpuRenderPassEncoderSetBindGroup,
	// and dynamic offsets must be multiples of that alignment. Without this
	// alignment pass, the original Phase 7 commit (8d48436801) would fail validation
	// whenever p_size was not already a 256-multiple.
	const bool is_dynamic_persistent = p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT);
	if (is_dynamic_persistent && frame_count > 1) {
		uint32_t alignment = device_limits.minUniformBufferOffsetAlignment;
		if (alignment == 0 || alignment == WGPU_LIMIT_U32_UNDEFINED) {
			alignment = 256; // WebGPU spec default minimum.
		}
		aligned_size = (aligned_size + alignment - 1) & ~(uint64_t)(alignment - 1);
		buf->per_frame_size = aligned_size;
		aligned_size *= frame_count;
		buf->frame_idx = 0; // Mark as dynamic — first slice is index 0.
	}

	buf->usage = _buffer_usage_to_wgpu(p_usage);
	buf->usage |= WGPUBufferUsage_CopyDst; // Always allow writes.
	buf->size = aligned_size;

	// Don't add MapRead to generic CPU buffers — it conflicts with CopySrc.
	// Compute readback uses buffer_get_data_direct() which creates its own
	// staging buffer with the correct CopyDst|MapRead usage.
	//
	// Task 7.8: Narrow exception — a "CPU + TRANSFER_TO + no TRANSFER_FROM"
	// buffer is a pure GPU→CPU staging buffer (dest-only, never the source of
	// another copy). For these, WebGPU spec permits MapRead (since CopySrc is
	// not present, there's no CopySrc↔MapRead conflict), and the existing
	// buffer_map() async-readback codepath needs MapRead to be valid.
	const bool wants_transfer_to = p_usage.has_flag(BUFFER_USAGE_TRANSFER_TO_BIT);
	const bool wants_transfer_from = p_usage.has_flag(BUFFER_USAGE_TRANSFER_FROM_BIT);
	if (p_allocation_type == MEMORY_ALLOCATION_TYPE_CPU && wants_transfer_to && !wants_transfer_from) {
		buf->is_readback = true;
		buf->usage |= WGPUBufferUsage_MapRead;
		// CopySrc must NOT be set for MapRead to be legal; _buffer_usage_to_wgpu
		// derives CopySrc from TRANSFER_FROM_BIT, which we've just confirmed is off.
	}

	WGPUBufferDescriptor desc = {};
	desc.size = aligned_size;
	desc.usage = buf->usage;
	desc.mappedAtCreation = false;
	// Label = size/usage/persistence so a page-side writeBuffer census can attribute bytes.
	char label_buf[96];
	snprintf(label_buf, sizeof(label_buf), "buf %llu B usage=0x%x%s%s", (unsigned long long)aligned_size, (unsigned)buf->usage, is_dynamic_persistent ? " dyn" : "", buf->is_readback ? " readback" : "");
	desc.label = { label_buf, WGPU_STRLEN };

	buf->handle = wgpuDeviceCreateBuffer(device, &desc);
	if (buf->handle == nullptr) {
		delete buf;
		ERR_FAIL_V(BufferID());
	}

	_tracked_memory_used += buf->size;

	return BufferID(buf);
}

RDD::BufferID RenderingDeviceDriverWebGPU::buffer_create_with_data(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, const uint8_t *p_data, uint64_t p_data_size) {
	WGBuffer *buf = new WGBuffer();

	uint64_t aligned_size = (p_size + 3) & ~3ULL;

	buf->usage = _buffer_usage_to_wgpu(p_usage);
	buf->usage |= WGPUBufferUsage_CopyDst; // Always allow writes.
	buf->size = aligned_size;

	WGPUBufferDescriptor desc = {};
	desc.size = aligned_size;
	desc.usage = buf->usage;
	desc.mappedAtCreation = true;
	char label_buf[96];
	snprintf(label_buf, sizeof(label_buf), "buf %llu B usage=0x%x init", (unsigned long long)aligned_size, (unsigned)buf->usage);
	desc.label = { label_buf, WGPU_STRLEN };

	buf->handle = wgpuDeviceCreateBuffer(device, &desc);
	if (buf->handle == nullptr) {
		delete buf;
		ERR_FAIL_V(BufferID());
	}

	// Write initial data directly into the mapped range — no staging buffer,
	// no wgpuQueueWriteBuffer, no command encoder copy needed.
	void *mapped = wgpuBufferGetMappedRange(buf->handle, 0, aligned_size);
	if (mapped) {
		memcpy(mapped, p_data, p_data_size);
		// Zero-fill any padding between data end and aligned buffer size.
		if (aligned_size > p_data_size) {
			memset((uint8_t *)mapped + p_data_size, 0, aligned_size - p_data_size);
		}
	}
	wgpuBufferUnmap(buf->handle);

	_tracked_memory_used += buf->size;

	return BufferID(buf);
}

bool RenderingDeviceDriverWebGPU::buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) {
	// WebGPU has no texel buffer views. Stub: store format, emulate later if needed.
	return true;
}

void RenderingDeviceDriverWebGPU::buffer_free(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(buf);

	// Drop any readback-cache entry for this buffer.
	uint64_t key = (uint64_t)(uintptr_t)buf;
	if (_readback_cache.has(key)) {
		ReadbackEntry *entry = _readback_cache[key];
		if (!entry->map_complete) {
			entry->cancelled = true;
		} else {
			if (entry->staging) {
				wgpuBufferRelease(entry->staging);
			}
			if (entry->shadow) {
				memfree(entry->shadow);
			}
			memdelete(entry);
		}
		_readback_cache.erase(key);
	}

	// If an async map callback is in flight for this buffer, mark it freed
	// and let the callback handle cleanup (use-after-free prevention).
	if (buf->map_pending) {
		buf->freed = true;
		return;
	}

	if (buf->handle) {
		wgpuBufferRelease(buf->handle);
		_tracked_memory_used -= MIN(_tracked_memory_used, buf->size);
	}
	if (buf->shadow_map) {
		memfree(buf->shadow_map);
	}
	delete buf;
}

uint64_t RenderingDeviceDriverWebGPU::buffer_get_allocation_size(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL_V(buf, 0);
	return buf->size;
}

// Callback for deferred buffer map readback (same signature as _timestamp_readback_callback).
// Copies GPU buffer data into the WGBuffer shadow_map when the async map resolves.
static void _buffer_deferred_map_cb(WGPUMapAsyncStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	WGBuffer *buf = (WGBuffer *)p_userdata1;
	if (!buf) {
		return;
	}

	buf->map_pending = false;

	// Buffer was freed while this async map was in flight.
	if (buf->freed) {
		if (buf->handle) {
			if (p_status == WGPUMapAsyncStatus_Success) {
				wgpuBufferUnmap(buf->handle);
			}
			wgpuBufferRelease(buf->handle);
			_tracked_memory_used -= MIN(_tracked_memory_used, buf->size);
		}
		if (buf->shadow_map) {
			memfree(buf->shadow_map);
		}
		delete buf;
		return;
	}

	if (p_status == WGPUMapAsyncStatus_Success) {
		const void *mapped = wgpuBufferGetConstMappedRange(buf->handle, 0, buf->size);
		if (mapped && buf->shadow_map) {
			memcpy(buf->shadow_map, mapped, buf->size);
		}
		wgpuBufferUnmap(buf->handle);
	} else {
		ERR_PRINT(vformat("WebGPU _buffer_deferred_map_cb: FAILED status=%d", (int)p_status));
	}
	buf->map_complete = true;
}

uint8_t *RenderingDeviceDriverWebGPU::buffer_map(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL_V(buf, nullptr);

	// For readback buffers (staging buffers used by buffer_get_data), perform
	// async map to get actual GPU data.  This is critical for compute shader
	// readback, screenshot capture, and any CPU-side read of GPU results.
	//
	// The pattern: wgpuBufferMapAsync with AllowSpontaneous callback mode,
	// then wgpuQueueSubmit (empty) to flush, followed by polling via
	// wgpuBufferGetMapState until the map completes.
	if (buf->is_readback && buf->handle) {
		// WebGPU async readback: the buffer may have been mapped by
		// buffer_initiate_async_map() (called after GPU submit). We try
		// ProcessEvents to deliver any pending callbacks, and also check the
		// map state directly — if the buffer is Mapped, we can read it now
		// even if the C callback hasn't fired yet.
		if (!buf->shadow_map) {
			buf->shadow_map = (uint8_t *)memalloc(buf->size);
			memset(buf->shadow_map, 0, buf->size);
		}

		// Try to deliver pending callbacks.
		WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
		if (inst) {
			wgpuInstanceProcessEvents(inst);
		}

		// If the callback already fired, shadow has data.
		if (buf->map_complete) {
			buf->map_complete = false;
			return buf->shadow_map;
		}

		// Callback didn't fire, but check if the buffer is mapped anyway.
		// emdawnwebgpu may have completed the map at the JS level even
		// though the C callback hasn't been delivered yet.
		WGPUBufferMapState state = wgpuBufferGetMapState(buf->handle);
		if (state == WGPUBufferMapState_Mapped) {
			const void *mapped = wgpuBufferGetConstMappedRange(buf->handle, 0, buf->size);
			if (mapped) {
				memcpy(buf->shadow_map, mapped, buf->size);
				// Buffer was mapped at JS level before C callback fired.
			}
			wgpuBufferUnmap(buf->handle);
			return buf->shadow_map;
		}

		return buf->shadow_map;
	}

	// For non-readback buffers, use the shadow CPU buffer (for upload staging).
	// Mark dirty so buffer_unmap() will flush to GPU.
	if (!buf->shadow_map) {
		buf->shadow_map = (uint8_t *)memalloc(buf->size);
		memset(buf->shadow_map, 0, buf->size);
	}
	buf->map_dirty = true;
	return buf->shadow_map;
}

void RenderingDeviceDriverWebGPU::buffer_unmap(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(buf);
	if (buf->shadow_map && buf->map_dirty) {
		// Flush only the dirty range if one was set, otherwise fall back to the
		// full buffer. command_copy_buffer_to_texture and command_copy_buffer
		// clear map_dirty after handling the transfer themselves, so in practice
		// this path is only hit for persistent dynamic buffers or unknown callers.
		uint64_t flush_offset = 0;
		uint64_t flush_size = buf->size;
		if (buf->dirty_end > buf->dirty_offset) {
			flush_offset = buf->dirty_offset;
			flush_size = buf->dirty_end - buf->dirty_offset;
		}
		wgpuQueueWriteBuffer(queue, buf->handle, flush_offset, buf->shadow_map + flush_offset, flush_size);
		buf->map_dirty = false;
		buf->dirty_offset = 0;
		buf->dirty_end = 0;
	}
}

uint8_t *RenderingDeviceDriverWebGPU::buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL_V(buf, nullptr);
	if (!buf->shadow_map) {
		buf->shadow_map = (uint8_t *)memalloc(buf->size);
		memset(buf->shadow_map, 0, buf->size);
	}
	// Task 7.5: For dynamic persistent buffers, rotate to the next slice and
	// return a pointer into that slice. Godot writes one frame's worth of data
	// here, and the GPU reads from `frame_idx * per_frame_size` via dynamic offset.
	if (buf->is_dynamic() && buf->per_frame_size > 0 && frame_count > 1) {
		buf->frame_idx = (buf->frame_idx + 1) % frame_count;
		uint64_t slice_offset = (uint64_t)buf->frame_idx * buf->per_frame_size;
		// Set dirty range to just this frame's slice so buffer_flush() only
		// writes per_frame_size bytes instead of the entire multi-frame buffer.
		buf->dirty_offset = slice_offset;
		buf->dirty_end = slice_offset + buf->per_frame_size;
		return buf->shadow_map + slice_offset;
	}
	return buf->shadow_map;
}

uint64_t RenderingDeviceDriverWebGPU::buffer_get_dynamic_offsets(Span<BufferID> p_buffers) {
	// Task 7.5: Standalone path — packs frame_idx for each dynamic buffer into
	// 2-bit shifted slots (matching the Vulkan pattern). Consumed by the render
	// graph for buffers passed to command_render_bind_vertex_buffers (which
	// currently doesn't honor dynamic offsets on WebGPU; harmless to return here).
	uint64_t mask = 0;
	uint64_t shift = 0;
	for (const BufferID &bid : p_buffers) {
		const WGBuffer *buf = (const WGBuffer *)bid.id;
		if (!buf || !buf->is_dynamic()) {
			continue;
		}
		mask |= (uint64_t)buf->frame_idx << shift;
		shift += 2; // Matches Vulkan: frame_count never exceeds 4.
	}
	return mask;
}

void RenderingDeviceDriverWebGPU::buffer_flush(BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	if (!buf || !buf->shadow_map) {
		return;
	}
	// The current frame slice of a dynamic persistent buffer, derived from frame_idx every
	// time. ⚠ Not from dirty_offset/dirty_end: those are cleared by the first flush, and a
	// canvas frame flushes the same buffer once per SubViewport — the second flush used to
	// land at offset p_offset of the WHOLE buffer instead of the slice, so every canvas after
	// the first drew from stale memory (caught by the perf bed's screenshot A/B, 2026-09-01).
	uint64_t slice_begin = 0;
	uint64_t slice_end = buf->size;
	if (buf->is_dynamic() && buf->per_frame_size > 0 && frame_count > 1) {
		slice_begin = (uint64_t)buf->frame_idx * buf->per_frame_size;
		slice_end = slice_begin + buf->per_frame_size;
	}
	uint64_t flush_offset;
	uint64_t flush_size;
	if (p_size > 0) {
		// The caller knows what it wrote (RD::_buffer_update, the canvas and forward-mobile
		// instance uploads): move only that range inside the slice. A canvas that drew 12
		// rects into a 2 MB instance buffer used to upload 2 MB; 40 SubViewports were ~150 MB
		// of wgpuQueueWriteBuffer per frame and half the CPU time of a frame.
		uint64_t begin = slice_begin + p_offset;
		uint64_t end = begin + p_size;
		if (end > slice_end) {
			end = slice_end;
		}
		begin &= ~3ULL; // writeBuffer offsets and sizes are 4-byte quantities.
		end = (end + 3) & ~3ULL;
		if (end > buf->size) {
			end = buf->size;
		}
		if (end <= begin) {
			buf->dirty_offset = 0;
			buf->dirty_end = 0;
			return;
		}
		flush_offset = begin;
		flush_size = end - begin;
	} else if (buf->dirty_end > buf->dirty_offset) {
		// Dirty range set by buffer_persistent_map_advance: the whole current slice.
		flush_offset = buf->dirty_offset;
		flush_size = buf->dirty_end - buf->dirty_offset;
	} else {
		// No range known: the whole slice (the whole buffer when not dynamic).
		flush_offset = slice_begin;
		flush_size = slice_end - slice_begin;
	}
	wgpuQueueWriteBuffer(queue, buf->handle, flush_offset, buf->shadow_map + flush_offset, flush_size);
	buf->dirty_offset = 0;
	buf->dirty_end = 0;
}

void RenderingDeviceDriverWebGPU::buffer_write_direct(BufferID p_buffer, uint64_t p_offset, uint64_t p_size, const void *p_data) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(buf);
	uint64_t aligned_size = (p_size + 3) & ~3ULL;
	wgpuQueueWriteBuffer(queue, buf->handle, p_offset, p_data, aligned_size);
}

uint64_t RenderingDeviceDriverWebGPU::buffer_get_device_address(BufferID p_buffer) {
	return 0; // No device addresses in WebGPU.
}

void RenderingDeviceDriverWebGPU::buffer_initiate_async_map(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	if (!buf || !buf->is_readback || !buf->handle) {
		WARN_PRINT("WebGPU buffer_initiate_async_map: skipped (null/not-readback)");
		return;
	}

	// Consume any completed previous map so shadow_map has its data,
	// then start a fresh map for the data the GPU just wrote.
	if (buf->map_complete) {
		buf->map_complete = false;
	}

	// Only initiate if the buffer isn't already pending a map.
	WGPUBufferMapState state = wgpuBufferGetMapState(buf->handle);
	if (state == WGPUBufferMapState_Unmapped) {
		if (!buf->shadow_map) {
			buf->shadow_map = (uint8_t *)memalloc(buf->size);
			memset(buf->shadow_map, 0, buf->size);
		}
		buf->map_pending = true;
		WGPUBufferMapCallbackInfo cb = {};
		cb.mode = WGPUCallbackMode_AllowSpontaneous;
		cb.callback = _buffer_deferred_map_cb;
		cb.userdata1 = buf;
		wgpuBufferMapAsync(buf->handle, WGPUMapMode_Read, 0, buf->size, cb);
	} else {
		// Buffer already pending or mapped, skip duplicate mapAsync.
	}
}

uint32_t RenderingDeviceDriverWebGPU::texture_get_gpu_pixel_size(TextureID p_texture) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	if (!tex || tex->rd_format == DATA_FORMAT_MAX) {
		return 0;
	}
	uint32_t gpu_size = wgpu_format_pixel_size(tex->format);
	uint32_t rd_size = get_image_format_pixel_size(tex->rd_format);
	return (gpu_size != rd_size) ? gpu_size : 0;
}

void RenderingDeviceDriverWebGPU::texture_readback_convert(TextureID p_texture,
		const uint8_t *p_src, uint32_t p_src_pitch,
		uint8_t *p_dst, uint32_t p_dst_pitch,
		uint32_t p_width, uint32_t p_height) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	if (!tex) {
		return;
	}
	uint32_t gpu_size = wgpu_format_pixel_size(tex->format);
	uint32_t rd_size = get_image_format_pixel_size(tex->rd_format);
	if (gpu_size == rd_size) {
		// No conversion needed — straight copy.
		for (uint32_t y = 0; y < p_height; y++) {
			memcpy(p_dst + y * p_dst_pitch, p_src + y * p_src_pitch, p_width * rd_size);
		}
		return;
	}

	// Float16 → Float32 readback: reverse of the float32→float16 downgrade.
	bool is_f16_to_f32 = false;
	uint32_t f16_channels = 0;
	if (tex->format == WGPUTextureFormat_R16Float &&
			tex->rd_format == DATA_FORMAT_R32_SFLOAT) {
		is_f16_to_f32 = true;
		f16_channels = 1;
	} else if (tex->format == WGPUTextureFormat_RG16Float &&
			tex->rd_format == DATA_FORMAT_R32G32_SFLOAT) {
		is_f16_to_f32 = true;
		f16_channels = 2;
	} else if (tex->format == WGPUTextureFormat_RGBA16Float &&
			tex->rd_format == DATA_FORMAT_R32G32B32A32_SFLOAT) {
		is_f16_to_f32 = true;
		f16_channels = 4;
	}

	if (is_f16_to_f32) {
		for (uint32_t y = 0; y < p_height; y++) {
			const uint16_t *src_row = (const uint16_t *)(p_src + y * p_src_pitch);
			float *dst_row = (float *)(p_dst + y * p_dst_pitch);
			for (uint32_t x = 0; x < p_width; x++) {
				for (uint32_t c = 0; c < f16_channels; c++) {
					dst_row[x * f16_channels + c] = Math::half_to_float(src_row[x * f16_channels + c]);
				}
			}
		}
		return;
	}

	// R8/RG8 promoted to R32Float/RG32Float: convert float [0,1] → uint8 [0,255]
	// R8/RG8 promoted to R32Uint/RG32Uint: convert uint32 → uint8
	uint32_t channels = rd_size; // For R8 = 1 channel, RG8 = 2 channels, etc.
	bool is_float = (tex->format == WGPUTextureFormat_R32Float ||
			tex->format == WGPUTextureFormat_RG32Float);
	bool is_uint = (tex->format == WGPUTextureFormat_R32Uint ||
			tex->format == WGPUTextureFormat_RG32Uint);
	bool is_sint = (tex->format == WGPUTextureFormat_R32Sint ||
			tex->format == WGPUTextureFormat_RG32Sint);

	for (uint32_t y = 0; y < p_height; y++) {
		const uint8_t *src_row = p_src + y * p_src_pitch;
		uint8_t *dst_row = p_dst + y * p_dst_pitch;
		for (uint32_t x = 0; x < p_width; x++) {
			for (uint32_t c = 0; c < channels; c++) {
				uint32_t src_offset = (x * channels + c) * 4; // 4 bytes per component (32-bit)
				uint32_t dst_offset = x * channels + c;
				if (is_float) {
					float f;
					memcpy(&f, src_row + src_offset, 4);
					f = CLAMP(f, 0.0f, 1.0f);
					dst_row[dst_offset] = (uint8_t)(f * 255.0f + 0.5f);
				} else if (is_uint) {
					uint32_t u;
					memcpy(&u, src_row + src_offset, 4);
					dst_row[dst_offset] = (uint8_t)MIN(u, 255u);
				} else if (is_sint) {
					int32_t s;
					memcpy(&s, src_row + src_offset, 4);
					dst_row[dst_offset] = (uint8_t)CLAMP(s, 0, 127);
				}
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::texture_upload_convert(TextureID p_texture,
		const uint8_t *p_src, uint32_t p_src_pitch,
		uint8_t *p_dst, uint32_t p_dst_pitch,
		uint32_t p_width, uint32_t p_height) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	if (!tex) {
		return;
	}
	uint32_t gpu_size = wgpu_format_pixel_size(tex->format);
	uint32_t rd_size = get_image_format_pixel_size(tex->rd_format);
	if (gpu_size == rd_size) {
		for (uint32_t y = 0; y < p_height; y++) {
			memcpy(p_dst + y * p_dst_pitch, p_src + y * p_src_pitch, p_width * rd_size);
		}
		return;
	}

	// Float32 → Float16 downgrade: convert f32 data to f16 for devices
	// lacking float32-filterable (e.g. CurveTextures on Adreno).
	bool is_f32_to_f16 = false;
	uint32_t f16_channels = 0;
	if (tex->format == WGPUTextureFormat_R16Float &&
			tex->rd_format == DATA_FORMAT_R32_SFLOAT) {
		is_f32_to_f16 = true;
		f16_channels = 1;
	} else if (tex->format == WGPUTextureFormat_RG16Float &&
			tex->rd_format == DATA_FORMAT_R32G32_SFLOAT) {
		is_f32_to_f16 = true;
		f16_channels = 2;
	} else if (tex->format == WGPUTextureFormat_RGBA16Float &&
			tex->rd_format == DATA_FORMAT_R32G32B32A32_SFLOAT) {
		is_f32_to_f16 = true;
		f16_channels = 4;
	}

	if (is_f32_to_f16) {
		WEBGPU_DIAG({ console.log('[F32-UPLOAD] f32→f16 ch=' + $0 + ' w=' + $1 + ' h=' + $2 + ' src_pitch=' + $3 + ' dst_pitch=' + $4 + ' gpu_fmt=' + $5 + ' rd_fmt=' + $6); }, (int)f16_channels, (int)p_width, (int)p_height, (int)p_src_pitch, (int)p_dst_pitch, (int)tex->format, (int)tex->rd_format);
		for (uint32_t y = 0; y < p_height; y++) {
			const float *src_row = (const float *)(p_src + y * p_src_pitch);
			uint16_t *dst_row = (uint16_t *)(p_dst + y * p_dst_pitch);
			for (uint32_t x = 0; x < p_width; x++) {
				for (uint32_t c = 0; c < f16_channels; c++) {
					dst_row[x * f16_channels + c] = Math::make_half_float(src_row[x * f16_channels + c]);
				}
			}
		}
		return;
	}

	// Log if we reach here unexpectedly for a format-downgraded texture.
	if (tex->format == WGPUTextureFormat_R16Float || tex->format == WGPUTextureFormat_RG16Float || tex->format == WGPUTextureFormat_RGBA16Float) {
		WEBGPU_DIAG({ console.error('[F32-UPLOAD-MISS] NO conversion for gpu_fmt=' + $0 + ' rd_fmt=' + $1 + ' gpu_size=' + $2 + ' rd_size=' + $3); }, (int)tex->format, (int)tex->rd_format, (int)gpu_size, (int)rd_size);
	}

	// R8/RG8 promoted to R32Float/RG32Float: convert uint8 [0,255] → float [0,1]
	uint32_t channels = rd_size;
	bool is_float = (tex->format == WGPUTextureFormat_R32Float ||
			tex->format == WGPUTextureFormat_RG32Float);
	bool is_uint = (tex->format == WGPUTextureFormat_R32Uint ||
			tex->format == WGPUTextureFormat_RG32Uint);
	bool is_sint = (tex->format == WGPUTextureFormat_R32Sint ||
			tex->format == WGPUTextureFormat_RG32Sint);

	for (uint32_t y = 0; y < p_height; y++) {
		const uint8_t *src_row = p_src + y * p_src_pitch;
		uint8_t *dst_row = p_dst + y * p_dst_pitch;
		for (uint32_t x = 0; x < p_width; x++) {
			for (uint32_t c = 0; c < channels; c++) {
				uint32_t src_offset = x * channels + c;
				uint32_t dst_offset = (x * channels + c) * 4;
				if (is_float) {
					float f = (float)src_row[src_offset] / 255.0f;
					memcpy(dst_row + dst_offset, &f, 4);
				} else if (is_uint) {
					uint32_t u = src_row[src_offset];
					memcpy(dst_row + dst_offset, &u, 4);
				} else if (is_sint) {
					int32_t s = (int32_t)src_row[src_offset];
					memcpy(dst_row + dst_offset, &s, 4);
				}
			}
		}
	}
}

// =============================================================================
// ASYNC BUFFER READBACK (WebGPU-specific)
// =============================================================================

void RenderingDeviceDriverWebGPU::_readback_map_cb(WGPUMapAsyncStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	ReadbackEntry *entry = (ReadbackEntry *)p_userdata1;
	if (!entry) {
		return;
	}

	// Source was freed while the async map was in flight. Clean up the
	// orphaned entry that was kept alive specifically for this callback.
	if (entry->cancelled) {
		if (entry->staging) {
			if (p_status == WGPUMapAsyncStatus_Success) {
				wgpuBufferUnmap(entry->staging);
			}
			wgpuBufferRelease(entry->staging);
		}
		if (entry->shadow) {
			memfree(entry->shadow);
		}
		memdelete(entry);
		return;
	}

	if (!entry->staging) {
		return;
	}

	if (p_status == WGPUMapAsyncStatus_Success) {
		const void *mapped = wgpuBufferGetConstMappedRange(entry->staging, 0, entry->size);
		if (mapped && entry->shadow) {
			memcpy(entry->shadow, mapped, entry->size);
			entry->has_data = true;
		}
		wgpuBufferUnmap(entry->staging);
	}
	entry->map_pending = false;
	entry->map_complete = true;
}

bool RenderingDeviceDriverWebGPU::buffer_get_data_direct(BufferID p_buffer, uint64_t p_offset, uint64_t p_size, Vector<uint8_t> &r_data) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL_V(buf, false);

	uint64_t key = (uint64_t)(uintptr_t)buf;
	ReadbackEntry *entry = nullptr;

	if (_readback_cache.has(key)) {
		entry = _readback_cache[key];
	}

	// If we have completed readback data from a previous frame, return it.
	if (entry && entry->has_data && entry->map_complete) {
		r_data.resize(p_size);
		memcpy(r_data.ptrw(), entry->shadow + p_offset, p_size);

		// Initiate a new readback for this frame's data.
		entry->map_complete = false;
		entry->map_pending = true;
		// Copy GPU buffer → persistent staging buffer.
		WGPUCommandEncoderDescriptor enc_desc = {};
		WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &enc_desc);
		wgpuCommandEncoderCopyBufferToBuffer(encoder, buf->handle, 0, entry->staging, 0, entry->size);
		WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(encoder, nullptr);
		wgpuQueueSubmit(queue, 1, &cmd);
		wgpuCommandBufferRelease(cmd);
		wgpuCommandEncoderRelease(encoder);

		// Initiate async map for next readback.
		WGPUBufferMapCallbackInfo cb = {};
		cb.mode = WGPUCallbackMode_AllowSpontaneous;
		cb.callback = _readback_map_cb;
		cb.userdata1 = entry;
		wgpuBufferMapAsync(entry->staging, WGPUMapMode_Read, 0, entry->size, cb);

		return true;
	}

	// First call for this buffer, or readback not yet complete.
	// Create persistent staging buffer and initiate first readback.
	if (!entry) {
		entry = memnew(ReadbackEntry);
		entry->size = buf->size;
		entry->shadow = (uint8_t *)memalloc(buf->size);
		memset(entry->shadow, 0, buf->size);

		// Create persistent staging buffer with CopyDst + MapRead.
		WGPUBufferDescriptor desc = {};
		desc.size = (buf->size + 3) & ~3ULL;
		desc.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
		entry->staging = wgpuDeviceCreateBuffer(device, &desc);
		if (!entry->staging) {
			memfree(entry->shadow);
			memdelete(entry);
			ERR_FAIL_V_MSG(false, "WebGPU: buffer_get_data_direct: failed to create staging buffer.");
		}
		entry->map_complete = false;
		entry->has_data = false;

		_readback_cache[key] = entry;
	}

	if (!entry->map_complete && !entry->map_pending) {
		// Copy GPU buffer → persistent staging buffer.
		entry->map_pending = true;
		WGPUCommandEncoderDescriptor enc_desc = {};
		WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &enc_desc);
		wgpuCommandEncoderCopyBufferToBuffer(encoder, buf->handle, 0, entry->staging, 0, entry->size);
		WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(encoder, nullptr);
		wgpuQueueSubmit(queue, 1, &cmd);
		wgpuCommandBufferRelease(cmd);
		wgpuCommandEncoderRelease(encoder);

		// Initiate async map.
		WGPUBufferMapCallbackInfo cb = {};
		cb.mode = WGPUCallbackMode_AllowSpontaneous;
		cb.callback = _readback_map_cb;
		cb.userdata1 = entry;
		wgpuBufferMapAsync(entry->staging, WGPUMapMode_Read, 0, entry->size, cb);
	}

	// Return previous frame's data if available, otherwise signal "not ready"
	// by returning empty data (false → caller sees failure, not misleading zeros).
	if (entry->has_data) {
		r_data.resize(p_size);
		memcpy(r_data.ptrw(), entry->shadow + p_offset, p_size);
		return true;
	} else {
		r_data.clear();
		return false; // Not ready — data will be available next frame.
	}
}

WGPUBufferUsage RenderingDeviceDriverWebGPU::_buffer_usage_to_wgpu(BitField<BufferUsageBits> p_usage) const {
	WGPUBufferUsage flags = 0;
	if (p_usage.has_flag(BUFFER_USAGE_TRANSFER_FROM_BIT)) {
		flags |= WGPUBufferUsage_CopySrc;
	}
	if (p_usage.has_flag(BUFFER_USAGE_TRANSFER_TO_BIT)) {
		flags |= WGPUBufferUsage_CopyDst;
	}
	if (p_usage.has_flag(BUFFER_USAGE_UNIFORM_BIT)) {
		flags |= WGPUBufferUsage_Uniform;
	}
	if (p_usage.has_flag(BUFFER_USAGE_STORAGE_BIT) || p_usage.has_flag(BUFFER_USAGE_TEXEL_BIT)) {
		flags |= WGPUBufferUsage_Storage;
	}
	if (p_usage.has_flag(BUFFER_USAGE_INDEX_BIT)) {
		flags |= WGPUBufferUsage_Index;
	}
	if (p_usage.has_flag(BUFFER_USAGE_VERTEX_BIT)) {
		flags |= WGPUBufferUsage_Vertex;
	}
	if (p_usage.has_flag(BUFFER_USAGE_INDIRECT_BIT)) {
		flags |= WGPUBufferUsage_Indirect;
	}
	return flags;
}

// =============================================================================
// TEXTURES
// =============================================================================

// Returns the sRGB counterpart format for view compatibility, or Undefined if none.
static WGPUTextureFormat _get_srgb_view_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_RGBA8Unorm:
			return WGPUTextureFormat_RGBA8UnormSrgb;
		case WGPUTextureFormat_RGBA8UnormSrgb:
			return WGPUTextureFormat_RGBA8Unorm;
		case WGPUTextureFormat_BGRA8Unorm:
			return WGPUTextureFormat_BGRA8UnormSrgb;
		case WGPUTextureFormat_BGRA8UnormSrgb:
			return WGPUTextureFormat_BGRA8Unorm;
		case WGPUTextureFormat_BC1RGBAUnorm:
			return WGPUTextureFormat_BC1RGBAUnormSrgb;
		case WGPUTextureFormat_BC1RGBAUnormSrgb:
			return WGPUTextureFormat_BC1RGBAUnorm;
		case WGPUTextureFormat_BC2RGBAUnorm:
			return WGPUTextureFormat_BC2RGBAUnormSrgb;
		case WGPUTextureFormat_BC2RGBAUnormSrgb:
			return WGPUTextureFormat_BC2RGBAUnorm;
		case WGPUTextureFormat_BC3RGBAUnorm:
			return WGPUTextureFormat_BC3RGBAUnormSrgb;
		case WGPUTextureFormat_BC3RGBAUnormSrgb:
			return WGPUTextureFormat_BC3RGBAUnorm;
		case WGPUTextureFormat_ETC2RGB8Unorm:
			return WGPUTextureFormat_ETC2RGB8UnormSrgb;
		case WGPUTextureFormat_ETC2RGB8UnormSrgb:
			return WGPUTextureFormat_ETC2RGB8Unorm;
		case WGPUTextureFormat_ETC2RGB8A1Unorm:
			return WGPUTextureFormat_ETC2RGB8A1UnormSrgb;
		case WGPUTextureFormat_ETC2RGB8A1UnormSrgb:
			return WGPUTextureFormat_ETC2RGB8A1Unorm;
		case WGPUTextureFormat_ETC2RGBA8Unorm:
			return WGPUTextureFormat_ETC2RGBA8UnormSrgb;
		case WGPUTextureFormat_ETC2RGBA8UnormSrgb:
			return WGPUTextureFormat_ETC2RGBA8Unorm;
		default:
			return WGPUTextureFormat_Undefined;
	}
}

RDD::TextureSamples RenderingDeviceDriverWebGPU::texture_get_nearest_supported_samples(const TextureFormat &p_format) {
	// WebGPU has two sample counts, 1 and 4. Take the highest that is not above the request,
	// which is what the Vulkan driver does with the counts its device reports.
	return p_format.samples >= TEXTURE_SAMPLES_4 ? TEXTURE_SAMPLES_4 : TEXTURE_SAMPLES_1;
}

RDD::TextureID RenderingDeviceDriverWebGPU::texture_create(const TextureFormat &p_format, const TextureView &p_view) {
	WGTexture *tex = new WGTexture();

	tex->format = _data_format_to_wgpu(p_format.format);
	tex->rd_format = p_format.format;
	tex->dimension = _texture_type_to_dimension(p_format.texture_type);
	tex->view_dimension = _texture_type_to_view_dimension(p_format.texture_type);
	tex->width = p_format.width;
	tex->height = p_format.height;
	tex->depth = p_format.depth;
	tex->mipmaps = p_format.mipmaps;
	tex->layers = p_format.array_layers;
	tex->sample_count = 1 << p_format.samples;
	tex->usage = _texture_usage_to_wgpu(p_format.usage_bits);

	// WebGPU does not support R8/RG8/R16/RG16 as storage texel formats.
	// Upgrade to 32-bit equivalents when storage binding is needed.
	if (tex->usage & WGPUTextureUsage_StorageBinding) {
		tex->format = _promote_storage_format(tex->format);
		// When read_write cannot be expressed, read and read_write storage textures are
		// converted to sampled textures in the shader. We need CopySrc (for read_write
		// shadow copies) and TextureBinding (so the texture can be bound as a sampled
		// texture for read-only storage textures converted to texture_2d).
		// ⚠ The language feature alone is not enough to skip this: read_write is confined
		// to r32float/r32uint/r32sint, so any other storage format is still split.
		if (!has_rw_storage_textures || !_storage_format_supports_read_write(tex->format)) {
			tex->usage |= WGPUTextureUsage_CopySrc | WGPUTextureUsage_TextureBinding;
		}
	}

	// When float32-filterable is not supported (e.g. Adreno GPU), float32
	// textures cannot use linear filtering and get substituted with blank
	// fallbacks at bind time, losing all data.  Downgrade to float16 which
	// is universally filterable and preserves the data with sufficient
	// precision.  Only target textures that are not storage/render-attachment/
	// multisampled (those need exact format matching with compute shaders).
	if (!float32_filterable_supported &&
			!(tex->usage & WGPUTextureUsage_StorageBinding) &&
			!(tex->usage & WGPUTextureUsage_RenderAttachment) &&
			tex->sample_count == 1) {
		if (tex->format == WGPUTextureFormat_RGBA32Float) {
			tex->format = WGPUTextureFormat_RGBA16Float;
			WEBGPU_DIAG({ console.log('[F32-DOWNGRADE] RGBA32Float→RGBA16Float size=' + $0 + 'x' + $1 + ' usage=0x' + ($2).toString(16)); }, (int)tex->width, (int)tex->height, (int)tex->usage);
		} else if (tex->format == WGPUTextureFormat_RG32Float) {
			tex->format = WGPUTextureFormat_RG16Float;
			WEBGPU_DIAG({ console.log('[F32-DOWNGRADE] RG32Float→RG16Float size=' + $0 + 'x' + $1 + ' usage=0x' + ($2).toString(16)); }, (int)tex->width, (int)tex->height, (int)tex->usage);
		} else if (tex->format == WGPUTextureFormat_R32Float) {
			tex->format = WGPUTextureFormat_R16Float;
			WEBGPU_DIAG({ console.log('[F32-DOWNGRADE] R32Float→R16Float size=' + $0 + 'x' + $1 + ' usage=0x' + ($2).toString(16)); }, (int)tex->width, (int)tex->height, (int)tex->usage);
		}
	}

	// WebGPU has no texture component swizzle (unlike Vulkan's VkComponentSwizzle).
	// Textures with non-identity swizzles (e.g., R8 with R→all broadcast) must be
	// handled at a higher level. The driver stores the swizzle for potential future
	// use but does NOT promote the format (Godot's upload data wouldn't match).
	// See: servers/rendering/renderer_rd/storage_rd/texture_storage.cpp which
	// handles swizzle emulation for backends that don't support it natively.

	WGPUTextureDescriptor desc = {};
	desc.dimension = tex->dimension;
	desc.format = tex->format;
	desc.size.width = tex->width;
	desc.size.height = tex->height;
	desc.size.depthOrArrayLayers = (tex->dimension == WGPUTextureDimension_3D) ? tex->depth : tex->layers;
	desc.mipLevelCount = tex->mipmaps;
	desc.sampleCount = tex->sample_count;
	desc.usage = tex->usage;

	// Allow reinterpretation between sRGB and linear variants via texture views.
	// sRGB viewFormats are incompatible with StorageBinding in WebGPU/Dawn,
	// so skip adding them for storage textures.
	WGPUTextureFormat srgb_compat = _get_srgb_view_format(tex->format);
	if (srgb_compat != WGPUTextureFormat_Undefined && !(tex->usage & WGPUTextureUsage_StorageBinding)) {
		desc.viewFormatCount = 1;
		desc.viewFormats = &srgb_compat;
	}

	// Set a fallback label in the descriptor BEFORE creation so Dawn's error
	// formatter picks it up — Chrome/Dawn uses descriptor.label at creation time
	// for error messages, NOT the mutable GPUObjectBase.label property that
	// wgpuTextureSetLabel updates. Includes a monotonic counter so separate
	// allocations with identical dimensions are distinguishable in the logs.
	static uint32_t _tex_create_counter = 0;
	uint32_t _tex_id = _tex_create_counter++;
	char _tex_fallback[128];
	snprintf(_tex_fallback, sizeof(_tex_fallback), "unnamed#%u %ux%ux%u mip%u fmt%d usage0x%x",
			_tex_id, tex->width, tex->height, tex->layers, tex->mipmaps, (int)tex->format, (unsigned)tex->usage);
	desc.label = { _tex_fallback, WGPU_STRLEN };

	tex->handle = wgpuDeviceCreateTexture(device, &desc);
	if (tex->handle == nullptr) {
		delete tex;
		ERR_FAIL_V(TextureID());
	}
	tex->view_source = tex->handle; // Always the owning WGPUTexture; inherited by shared/sliced textures.
	tex->debug_create_id = _tex_id;

	// Create default view.
	WGPUTextureViewDescriptor view_desc = {};
	view_desc.format = tex->format;
	view_desc.dimension = tex->view_dimension;
	view_desc.baseMipLevel = 0;
	view_desc.mipLevelCount = tex->mipmaps;
	view_desc.baseArrayLayer = 0;
	view_desc.arrayLayerCount = tex->layers;
	view_desc.aspect = WGPUTextureAspect_All;

	tex->default_view = wgpuTextureCreateView(tex->handle, &view_desc);
	if (tex->default_view == nullptr) {
		wgpuTextureRelease(tex->handle);
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: wgpuTextureCreateView failed for default view.");
	}

	_tracked_memory_used += texture_get_allocation_size(TextureID(tex));

	return TextureID(tex);
}

RDD::TextureID RenderingDeviceDriverWebGPU::texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) {
	// Not supported on web platform.
	ERR_FAIL_V_MSG(TextureID(), "WebGPU: texture_create_from_extension not supported.");
}

// Returns true if the format is an sRGB variant.
static bool _is_srgb_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_RGBA8UnormSrgb:
		case WGPUTextureFormat_BGRA8UnormSrgb:
		case WGPUTextureFormat_BC1RGBAUnormSrgb:
		case WGPUTextureFormat_BC2RGBAUnormSrgb:
		case WGPUTextureFormat_BC3RGBAUnormSrgb:
		case WGPUTextureFormat_ETC2RGB8UnormSrgb:
		case WGPUTextureFormat_ETC2RGB8A1UnormSrgb:
		case WGPUTextureFormat_ETC2RGBA8UnormSrgb:
			return true;
		default:
			return false;
	}
}

RDD::TextureID RenderingDeviceDriverWebGPU::texture_create_shared(TextureID p_original_texture, const TextureView &p_view) {
	WGTexture *orig = (WGTexture *)(p_original_texture.id);
	ERR_FAIL_NULL_V(orig, TextureID());

	WGTexture *tex = new WGTexture();
	*tex = *orig; // Copy base properties.

	// Create a new view with potentially different format.
	WGPUTextureViewDescriptor view_desc = {};
	if (p_view.format != DATA_FORMAT_MAX) {
		view_desc.format = _data_format_to_wgpu(p_view.format);
		tex->format = view_desc.format;
		tex->rd_format = p_view.format;
	} else {
		view_desc.format = orig->format;
	}
	view_desc.dimension = tex->view_dimension;
	view_desc.baseMipLevel = 0;
	view_desc.mipLevelCount = tex->mipmaps;
	view_desc.baseArrayLayer = 0;
	view_desc.arrayLayerCount = tex->layers;
	view_desc.aspect = WGPUTextureAspect_All;

	// sRGB formats are incompatible with StorageBinding in WebGPU.
	// If creating an sRGB view of a storage texture, fall back to linear format.
	if (_is_srgb_format(view_desc.format) && (orig->usage & WGPUTextureUsage_StorageBinding)) {
		view_desc.format = orig->format;
		tex->format = orig->format;
	}

	// view_source was already inherited from orig via *tex = *orig.
	if (tex->view_source == nullptr) {
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: texture_create_shared: original texture has no GPU handle (view_source is null).");
	}
	tex->default_view = wgpuTextureCreateView(tex->view_source, &view_desc);
	if (tex->default_view == nullptr) {
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: wgpuTextureCreateView failed for shared texture view.");
	}
	tex->handle = nullptr; // Shared texture does not own the WGPUTexture.

	return TextureID(tex);
}

RDD::TextureID RenderingDeviceDriverWebGPU::texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) {
	WGTexture *orig = (WGTexture *)(p_original_texture.id);
	ERR_FAIL_NULL_V(orig, TextureID());

	WGTexture *tex = new WGTexture();
	*tex = *orig;

	WGPUTextureViewDescriptor view_desc = {};
	view_desc.format = (p_view.format != DATA_FORMAT_MAX) ? _data_format_to_wgpu(p_view.format) : orig->format;
	if (p_view.format != DATA_FORMAT_MAX) {
		tex->rd_format = p_view.format;
	}
	view_desc.baseMipLevel = p_mipmap;
	view_desc.mipLevelCount = p_mipmaps;
	view_desc.baseArrayLayer = p_layer;
	view_desc.arrayLayerCount = p_layers;
	view_desc.aspect = WGPUTextureAspect_All;

	switch (p_slice_type) {
		case TEXTURE_SLICE_2D:
			view_desc.dimension = WGPUTextureViewDimension_2D;
			break;
		case TEXTURE_SLICE_CUBEMAP:
			view_desc.dimension = WGPUTextureViewDimension_Cube;
			break;
		case TEXTURE_SLICE_3D:
			view_desc.dimension = WGPUTextureViewDimension_3D;
			break;
		case TEXTURE_SLICE_2D_ARRAY:
			view_desc.dimension = WGPUTextureViewDimension_2DArray;
			break;
		default:
			view_desc.dimension = orig->view_dimension;
			break;
	}

	// view_source was already inherited from orig via *tex = *orig.
	if (tex->view_source == nullptr) {
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: texture_create_shared_from_slice: original texture has no GPU handle (view_source is null).");
	}

	// sRGB formats are incompatible with StorageBinding in WebGPU.
	// Fall back to the parent's linear format if sRGB is requested on a storage texture.
	if (_is_srgb_format(view_desc.format) && (orig->usage & WGPUTextureUsage_StorageBinding)) {
		view_desc.format = orig->format;
		tex->format = orig->format;
	}

	tex->default_view = wgpuTextureCreateView(tex->view_source, &view_desc);
	if (tex->default_view == nullptr) {
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: wgpuTextureCreateView failed for sliced texture view.");
	}
	tex->handle = nullptr;
	tex->layers = p_layers;
	tex->mipmaps = p_mipmaps;

	// Update slice-specific metadata so downstream code (uniform set creation,
	// dimension fixups, allocation queries, subresource tracking) sees the
	// correct subresource instead of the parent's full extent.
	//
	// Bug this fixes: without this, tex->view_dimension still says 2DArray
	// (inherited from parent), so uniform_set_create's SAMPLER_WITH_TEXTURE
	// fixup thinks the slice doesn't match shader-expected 2D and re-creates
	// a view from view_source with baseMipLevel=0/baseArrayLayer=0 — i.e.
	// ignoring the slice and sampling the parent's mip 0 layer 0.
	tex->view_dimension = view_desc.dimension;

	// Track the slice's base offset into the parent, so future dimension
	// fixups can create correct subresource views rather than resetting to 0.
	tex->base_mipmap = p_mipmap;
	tex->base_layer = p_layer;

	// Update width/height to the mip level's extent so allocation-size and
	// similar queries return values for the actual subresource.
	for (uint32_t m = 0; m < p_mipmap; m++) {
		tex->width = MAX(1u, tex->width >> 1);
		tex->height = MAX(1u, tex->height >> 1);
		if (tex->depth > 1) {
			tex->depth = MAX(1u, tex->depth >> 1);
		}
	}

	return TextureID(tex);
}

void RenderingDeviceDriverWebGPU::texture_free(TextureID p_texture) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL(tex);

	// Drop any readback-cache entries keyed on this texture before its
	// pointer can be recycled by a future allocation. The cache key is
	// (uintptr_t)tex ^ (layer << 48) — see texture_get_data — so we mask
	// the high 16 bits when comparing to match across all layers.
	// If an async map is still in flight (!map_complete), we can't free the
	// entry here — the callback holds a pointer to it. Instead, mark it
	// cancelled; the callback will release the staging buffer/shadow and
	// delete the entry when it fires.
	{
		const uint64_t LAYER_MASK = 0xFFFF000000000000ULL;
		const uint64_t base = (uint64_t)(uintptr_t)tex;
		LocalVector<uint64_t> to_remove;
		for (KeyValue<uint64_t, ReadbackEntry *> &kv : _readback_cache) {
			if ((kv.key & ~LAYER_MASK) == (base & ~LAYER_MASK)) {
				ReadbackEntry *entry = kv.value;
				if (!entry->map_complete) {
					// Async map still in flight — let the callback clean up.
					entry->cancelled = true;
				} else {
					if (entry->staging) {
						wgpuBufferRelease(entry->staging);
					}
					if (entry->shadow) {
						memfree(entry->shadow);
					}
					memdelete(entry);
				}
				to_remove.push_back(kv.key);
			}
		}
		for (uint64_t k : to_remove) {
			_readback_cache.erase(k);
		}
	}

	// Remove any rw_shadow_copy_map entries keyed on this texture's handle,
	// so stale handles can't match a recycled WGPUTexture later.
	if (tex->handle) {
		rw_shadow_copy_map.erase(tex->handle);
	}

	if (tex->default_view) {
		wgpuTextureViewRelease(tex->default_view);
	}
	if (tex->sampled_depth_view) {
		wgpuTextureViewRelease(tex->sampled_depth_view);
	}
	if (tex->handle && !tex->is_from_swap_chain) {
		wgpuTextureRelease(tex->handle);
		_tracked_memory_used -= MIN(_tracked_memory_used, texture_get_allocation_size(p_texture));
	}
	delete tex;
}

uint64_t RenderingDeviceDriverWebGPU::texture_get_allocation_size(TextureID p_texture) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL_V(tex, 0);
	// Use Godot's format-aware helper (handles compressed block sizes, mipmaps,
	// and per-format bpp). Fall back to a conservative bpp=4 estimate when the
	// rd_format wasn't stored (shared/sliced views, etc.).
	if (tex->rd_format != DATA_FORMAT_MAX) {
		uint64_t layer_size = get_image_format_required_size(tex->rd_format, tex->width, tex->height, tex->depth, tex->mipmaps);
		return layer_size * tex->layers;
	}
	return (uint64_t)tex->width * tex->height * tex->depth * tex->layers * 4;
}

void RenderingDeviceDriverWebGPU::texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL(tex);
	ERR_FAIL_NULL(r_layout);

	uint32_t mip_width = MAX(1u, tex->width >> p_subresource.mipmap);
	uint32_t mip_height = MAX(1u, tex->height >> p_subresource.mipmap);
	uint32_t row_bytes = 0;
	uint32_t rows_for_size = mip_height;

	if (tex->rd_format != DATA_FORMAT_MAX) {
		// Compressed formats (BCn / ETC2 / ASTC) pack their data in fixed-size
		// blocks. Row pitch is (blocks_wide * block_byte_size) and "height" is
		// measured in blocks for the copy layout.
		uint32_t block_w = 1, block_h = 1;
		get_compressed_image_format_block_dimensions(tex->rd_format, block_w, block_h);
		if (block_w > 1 || block_h > 1) {
			uint32_t block_byte_size = get_compressed_image_format_block_byte_size(tex->rd_format);
			uint32_t blocks_wide = (mip_width + block_w - 1) / block_w;
			uint32_t blocks_tall = (mip_height + block_h - 1) / block_h;
			row_bytes = blocks_wide * block_byte_size;
			rows_for_size = blocks_tall;
		} else {
			// Use the actual GPU format's pixel size, not the original rd_format.
			// R8/RG8/R16/RG16 textures with STORAGE usage are promoted to 32-bit
			// equivalents (e.g. R8Unorm → R32Float), so the GPU-side bpp differs.
			row_bytes = mip_width * wgpu_format_pixel_size(tex->format);
		}
	} else {
		row_bytes = mip_width * 4; // Conservative fallback.
	}

	// WebGPU requires 256-byte row alignment for buffer <-> texture copies.
	r_layout->row_pitch = ((row_bytes + 255) / 256) * 256;
	r_layout->size = (uint64_t)r_layout->row_pitch * rows_for_size;
}

Vector<uint8_t> RenderingDeviceDriverWebGPU::texture_get_data(TextureID p_texture, uint32_t p_layer) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL_V(tex, Vector<uint8_t>());

	// Same frame-deferred readback pattern as buffer_get_data_direct.
	// First call: copy texture → staging buffer, initiate async map, return zeros.
	// Subsequent calls: return cached data from completed async map.

	uint64_t key = (uint64_t)(uintptr_t)tex ^ ((uint64_t)p_layer << 48);
	ReadbackEntry *entry = nullptr;

	if (_readback_cache.has(key)) {
		entry = _readback_cache[key];
	}

	// Two pixel sizes: the original Godot format (rd_bpp) for the output
	// Vector, and the actual GPU format (gpu_bpp) for staging buffer sizing
	// and the CopyTextureToBuffer stride. These diverge when the driver
	// promotes storage formats (R8→R32Float) or downgrades float32→float16.
	uint32_t rd_bpp = (tex->rd_format != DATA_FORMAT_MAX) ? get_image_format_pixel_size(tex->rd_format) : 4;
	if (rd_bpp == 0) {
		rd_bpp = 4;
	}
	uint32_t gpu_bpp = wgpu_format_pixel_size(tex->format);
	if (gpu_bpp == 0) {
		gpu_bpp = rd_bpp;
	}
	uint32_t mip_w = tex->width;
	uint32_t mip_h = tex->height;
	uint32_t row_pitch = ((mip_w * gpu_bpp + 255) / 256) * 256; // 256-byte aligned
	uint64_t buffer_size = (uint64_t)row_pitch * mip_h;

	// If a readback is in flight, deliver pending callbacks and then probe the
	// buffer's map state directly. emdawnwebgpu may have completed the map at
	// the JS level even though the C callback hasn't been delivered yet (same
	// trick as buffer_map). If mapped, copy data into shadow and mark complete.
	if (entry && !entry->map_complete && entry->map_pending) {
		WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
		if (inst) {
			wgpuInstanceProcessEvents(inst);
		}
		if (!entry->map_complete) {
			WGPUBufferMapState state = wgpuBufferGetMapState(entry->staging);
			if (state == WGPUBufferMapState_Mapped) {
				const void *mapped = wgpuBufferGetConstMappedRange(entry->staging, 0, entry->size);
				if (mapped && entry->shadow) {
					memcpy(entry->shadow, mapped, entry->size);
					entry->has_data = true;
				}
				wgpuBufferUnmap(entry->staging);
				entry->map_pending = false;
				entry->map_complete = true;
			}
		}
	}

	// Return cached data if previous readback completed.
	if (entry && entry->has_data && entry->map_complete) {
		Vector<uint8_t> result;
		result.resize(mip_w * mip_h * rd_bpp);
		uint8_t *dst = result.ptrw();

		if (gpu_bpp != rd_bpp) {
			// Format was promoted or downgraded — convert GPU data back to
			// the original Godot format (e.g. R32Float→R8, Float16→Float32).
			uint32_t dst_pitch = mip_w * rd_bpp;
			texture_readback_convert(p_texture, entry->shadow, row_pitch,
					dst, dst_pitch, mip_w, mip_h);
		} else {
			// No format divergence — un-pad from staging to tightly packed output.
			uint32_t tight_row = mip_w * rd_bpp;
			for (uint32_t y = 0; y < mip_h; y++) {
				memcpy(dst + y * tight_row, entry->shadow + y * row_pitch, tight_row);
			}
		}

		// Mark consumed; do NOT auto-requeue. Each top-level call (e.g.
		// viewport.get_texture().get_image()) should reflect GPU state at call
		// time, not the previous call's snapshot. The next call to
		// texture_get_data falls through to the queue-fresh-copy path below.
		// For continuous readback the caller can simply call again next frame
		// and will get a fresh capture (one-frame extra latency, but always
		// current). Earlier streaming-style auto-requeue here caused
		// scroll-screenshot to show t_(n-1) on subsequent scrolls because the
		// post-Path-A copy snapshotted the *post-scroll* frame, not the next
		// pre-scroll frame.
		entry->has_data = false;

		return result;
	}

	// First call — create staging buffer and initiate readback.
	if (!entry) {
		entry = memnew(ReadbackEntry);
		entry->size = buffer_size;
		entry->shadow = (uint8_t *)memalloc(buffer_size);
		memset(entry->shadow, 0, buffer_size);

		WGPUBufferDescriptor desc = {};
		desc.size = (buffer_size + 3) & ~3ULL;
		desc.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
		entry->staging = wgpuDeviceCreateBuffer(device, &desc);
		if (!entry->staging) {
			memfree(entry->shadow);
			memdelete(entry);
			ERR_FAIL_V_MSG(Vector<uint8_t>(), "WebGPU: texture_get_data: failed to create staging buffer.");
		}
		entry->map_complete = false;
		entry->has_data = false;

		_readback_cache[key] = entry;
	} else if (!entry->map_complete) {
		// Readback in flight from a previous call. Don't queue another copy /
		// mapAsync — wgpuBufferMapAsync on an already-pending buffer is a
		// validation error. Return empty to signal "not ready" — callers must
		// handle this (null Image) rather than receiving misleading zeros.
		return Vector<uint8_t>();
	}

	// Reaching here means: either a brand-new entry, or an existing entry
	// whose data was just consumed by Path A (has_data=false, map_complete=true).
	// In the latter case we're about to issue a fresh mapAsync, so reset
	// map_complete first — otherwise the next call's in-flight check would
	// see stale state.
	entry->map_complete = false;
	entry->map_pending = true;
	entry->has_data = false;

	// Copy texture to staging buffer.
	WGPUCommandEncoderDescriptor enc_desc = {};
	WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &enc_desc);
	WGPUTexelCopyTextureInfo src_info = {};
	src_info.texture = tex->gpu_handle();
	src_info.mipLevel = 0;
	src_info.origin = { 0, 0, p_layer };
	WGPUTexelCopyBufferInfo dst_info = {};
	dst_info.buffer = entry->staging;
	dst_info.layout.offset = 0;
	dst_info.layout.bytesPerRow = row_pitch;
	dst_info.layout.rowsPerImage = mip_h;
	WGPUExtent3D extent = { mip_w, mip_h, 1 };
	wgpuCommandEncoderCopyTextureToBuffer(encoder, &src_info, &dst_info, &extent);
	WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(encoder, nullptr);
	wgpuQueueSubmit(queue, 1, &cmd);
	wgpuCommandBufferRelease(cmd);
	wgpuCommandEncoderRelease(encoder);

	WGPUBufferMapCallbackInfo cb = {};
	cb.mode = WGPUCallbackMode_AllowSpontaneous;
	cb.callback = _readback_map_cb;
	cb.userdata1 = entry;
	wgpuBufferMapAsync(entry->staging, WGPUMapMode_Read, 0, entry->size, cb);

	// Return empty on first call — signals "not ready" to the caller.
	// Data will be available on the next call after frame_post_draw.
	return Vector<uint8_t>();
}

BitField<RDD::TextureUsageBits> RenderingDeviceDriverWebGPU::texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) {
	// If there's no WebGPU equivalent, the format is unsupported.
	if (_data_format_to_wgpu(p_format) == WGPUTextureFormat_Undefined) {
		return 0;
	}

	// These bits apply to every supported format.
	BitField<TextureUsageBits> flags = TEXTURE_USAGE_SAMPLING_BIT | TEXTURE_USAGE_CAN_UPDATE_BIT | TEXTURE_USAGE_CAN_COPY_FROM_BIT | TEXTURE_USAGE_CAN_COPY_TO_BIT;

	// Classify the format into depth/stencil, compressed, or plain color.
	bool is_depth_stencil = false;
	bool is_compressed = false;
	// Which optional compression family the format belongs to (so we can gate on
	// the corresponding adapter feature). Only meaningful when is_compressed.
	bool needs_bc = false;
	bool needs_etc2 = false;
	bool needs_astc = false;

	switch (p_format) {
		// Depth and depth/stencil formats.
		case DATA_FORMAT_D16_UNORM:
		case DATA_FORMAT_X8_D24_UNORM_PACK32:
		case DATA_FORMAT_D32_SFLOAT:
		case DATA_FORMAT_S8_UINT:
		case DATA_FORMAT_D16_UNORM_S8_UINT:
		case DATA_FORMAT_D24_UNORM_S8_UINT:
		case DATA_FORMAT_D32_SFLOAT_S8_UINT:
			is_depth_stencil = true;
			break;

		// BC compressed formats.
		case DATA_FORMAT_BC1_RGB_UNORM_BLOCK:
		case DATA_FORMAT_BC1_RGB_SRGB_BLOCK:
		case DATA_FORMAT_BC1_RGBA_UNORM_BLOCK:
		case DATA_FORMAT_BC1_RGBA_SRGB_BLOCK:
		case DATA_FORMAT_BC2_UNORM_BLOCK:
		case DATA_FORMAT_BC2_SRGB_BLOCK:
		case DATA_FORMAT_BC3_UNORM_BLOCK:
		case DATA_FORMAT_BC3_SRGB_BLOCK:
		case DATA_FORMAT_BC4_UNORM_BLOCK:
		case DATA_FORMAT_BC4_SNORM_BLOCK:
		case DATA_FORMAT_BC5_UNORM_BLOCK:
		case DATA_FORMAT_BC5_SNORM_BLOCK:
		case DATA_FORMAT_BC6H_UFLOAT_BLOCK:
		case DATA_FORMAT_BC6H_SFLOAT_BLOCK:
		case DATA_FORMAT_BC7_UNORM_BLOCK:
		case DATA_FORMAT_BC7_SRGB_BLOCK:
			is_compressed = true;
			needs_bc = true;
			break;
		// ETC2 compressed formats.
		case DATA_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK:
		case DATA_FORMAT_EAC_R11_UNORM_BLOCK:
		case DATA_FORMAT_EAC_R11_SNORM_BLOCK:
		case DATA_FORMAT_EAC_R11G11_UNORM_BLOCK:
		case DATA_FORMAT_EAC_R11G11_SNORM_BLOCK:
			is_compressed = true;
			needs_etc2 = true;
			break;
		// ASTC compressed formats.
		case DATA_FORMAT_ASTC_4x4_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_4x4_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_5x4_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_5x4_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_5x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_5x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_6x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_6x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_6x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_6x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x8_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x8_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x8_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x8_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x10_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x10_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_12x10_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_12x10_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_12x12_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_12x12_SRGB_BLOCK:
			is_compressed = true;
			needs_astc = true;
			break;

		default:
			break;
	}

	if (is_depth_stencil) {
		flags.set_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
		// Depth textures can't be updated via CAN_UPDATE (CopyDst is not allowed).
		flags.clear_flag(TEXTURE_USAGE_CAN_UPDATE_BIT);
		return flags;
	}

	if (is_compressed) {
		// Gate on the corresponding optional feature — if the device didn't
		// request it, the WGPU format technically exists in the enum but any
		// attempt to create a texture with it will fail validation. Reporting
		// it as unsupported here lets Godot fall back to CPU decompression.
		if ((needs_bc && !has_texture_compression_bc) ||
				(needs_etc2 && !has_texture_compression_etc2) ||
				(needs_astc && !has_texture_compression_astc)) {
			return 0;
		}
		// Compressed textures: sampling + copy only, no render attachment, no
		// storage. CAN_UPDATE stays set — it maps to WGPUTextureUsage_CopyDst,
		// which is valid for compressed textures (uploaded via queue.writeTexture).
		return flags;
	}

	// Plain color format: render attachment is generally supported.
	flags.set_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);

	// Storage binding: only formats explicitly listed in the WebGPU spec support it.
	// See https://gpuweb.github.io/gpuweb/#storage-texel-format-capability-matrix
	// Formats not natively supported (R8, RG8, R16, RG16) are included here because
	// Godot's renderer uses them with storage; they are silently upgraded to 32-bit
	// equivalents at WGPUTexture creation time and in WGSL text.
	switch (p_format) {
		case DATA_FORMAT_R8_UNORM:
		case DATA_FORMAT_R8_SNORM:
		case DATA_FORMAT_R8G8_UNORM:
		case DATA_FORMAT_R8G8_SNORM:
		case DATA_FORMAT_R8G8B8A8_UNORM:
		case DATA_FORMAT_R8G8B8A8_SNORM:
		case DATA_FORMAT_R8G8B8A8_UINT:
		case DATA_FORMAT_R8G8B8A8_SINT:
		case DATA_FORMAT_R16_SFLOAT:
		case DATA_FORMAT_R16_SNORM:
		case DATA_FORMAT_R16_UNORM:
		case DATA_FORMAT_R16G16_SFLOAT:
		case DATA_FORMAT_R16G16_SNORM:
		case DATA_FORMAT_R16G16_UNORM:
		case DATA_FORMAT_R16G16_SINT:
		case DATA_FORMAT_R16G16_UINT:
		case DATA_FORMAT_R16G16B16A16_SFLOAT:
		case DATA_FORMAT_R16G16B16A16_UINT:
		case DATA_FORMAT_R16G16B16A16_SINT:
		case DATA_FORMAT_R32_SFLOAT:
		case DATA_FORMAT_R32_UINT:
		case DATA_FORMAT_R32_SINT:
		case DATA_FORMAT_R32G32_SFLOAT:
		case DATA_FORMAT_R32G32_UINT:
		case DATA_FORMAT_R32G32_SINT:
		case DATA_FORMAT_R32G32B32A32_SFLOAT:
		case DATA_FORMAT_R32G32B32A32_UINT:
		case DATA_FORMAT_R32G32B32A32_SINT:
			flags.set_flag(TEXTURE_USAGE_STORAGE_BIT);
			break;
		default:
			break;
	}

	return flags;
}

bool RenderingDeviceDriverWebGPU::texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) {
	r_raw_reinterpretation = false;
	// TODO: Check WebGPU view format compatibility rules.
	return true;
}

WGPUTextureUsage RenderingDeviceDriverWebGPU::_texture_usage_to_wgpu(BitField<TextureUsageBits> p_usage) const {
	WGPUTextureUsage flags = 0;
	if (p_usage.has_flag(TEXTURE_USAGE_SAMPLING_BIT)) {
		flags |= WGPUTextureUsage_TextureBinding;
	}
	if (p_usage.has_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT) || p_usage.has_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
		flags |= WGPUTextureUsage_RenderAttachment;
	}
	if (p_usage.has_flag(TEXTURE_USAGE_STORAGE_BIT) || p_usage.has_flag(TEXTURE_USAGE_STORAGE_ATOMIC_BIT)) {
		flags |= WGPUTextureUsage_StorageBinding;
	}
	if (p_usage.has_flag(TEXTURE_USAGE_CPU_READ_BIT) || p_usage.has_flag(TEXTURE_USAGE_CAN_COPY_FROM_BIT)) {
		flags |= WGPUTextureUsage_CopySrc;
	}
	if (p_usage.has_flag(TEXTURE_USAGE_CAN_UPDATE_BIT) || p_usage.has_flag(TEXTURE_USAGE_CAN_COPY_TO_BIT)) {
		flags |= WGPUTextureUsage_CopyDst;
	}
	return flags;
}

WGPUTextureDimension RenderingDeviceDriverWebGPU::_texture_type_to_dimension(TextureType p_type) const {
	switch (p_type) {
		case TEXTURE_TYPE_1D:
			return WGPUTextureDimension_1D;
		case TEXTURE_TYPE_3D:
			return WGPUTextureDimension_3D;
		default:
			return WGPUTextureDimension_2D;
	}
}

WGPUTextureViewDimension RenderingDeviceDriverWebGPU::_texture_type_to_view_dimension(TextureType p_type) const {
	switch (p_type) {
		case TEXTURE_TYPE_1D:
			return WGPUTextureViewDimension_1D;
		case TEXTURE_TYPE_2D:
			return WGPUTextureViewDimension_2D;
		case TEXTURE_TYPE_3D:
			return WGPUTextureViewDimension_3D;
		case TEXTURE_TYPE_CUBE:
			return WGPUTextureViewDimension_Cube;
		case TEXTURE_TYPE_2D_ARRAY:
			return WGPUTextureViewDimension_2DArray;
		case TEXTURE_TYPE_CUBE_ARRAY:
			return WGPUTextureViewDimension_CubeArray;
		default:
			return WGPUTextureViewDimension_2D;
	}
}

WGPUTextureFormat RenderingDeviceDriverWebGPU::_data_format_to_wgpu(DataFormat p_format) const {
	// O(1) lookup into the static table from pixel_formats_webgpu.h.
	if ((uint32_t)p_format < (uint32_t)DATA_FORMAT_MAX) {
		WGPUTextureFormat fmt = RD_TO_WGPU_FORMAT[(uint32_t)p_format];
		if (fmt != WGPUTextureFormat_Undefined) {
			return fmt;
		}
		// The table maps some formats to Undefined that we can approximate.
		// Fall through to handle these special cases.
	}

	// Fallback approximations for formats not in the base WebGPU spec.
	switch (p_format) {
		// R16/RG16/RGBA16 Unorm/Snorm: not in emdawnwebgpu 4.0.10, use float fallback.
		case DATA_FORMAT_R16_UNORM:
		case DATA_FORMAT_R16_SNORM:
			return WGPUTextureFormat_R16Float;
		case DATA_FORMAT_R16G16_UNORM:
		case DATA_FORMAT_R16G16_SNORM:
			return WGPUTextureFormat_RG16Float;
		case DATA_FORMAT_R16G16B16A16_UNORM:
		case DATA_FORMAT_R16G16B16A16_SNORM:
			return WGPUTextureFormat_RGBA16Float;
		// No depth16+stencil8 in WebGPU; use depth24plus-stencil8 as nearest approximation.
		case DATA_FORMAT_D16_UNORM_S8_UINT:
			return WGPUTextureFormat_Depth24PlusStencil8;
		// 3-component (RGB) formats don't exist as WebGPU *texture* formats, only as
		// vertex attribute formats (handled by _data_format_to_wgpu_vertex). Return
		// Undefined silently here — texture_get_usages_supported_by_format probes every
		// DataFormat for texture-usage compat, and we don't want to spam warnings for
		// legitimate vertex-only formats.
		case DATA_FORMAT_R32G32B32_UINT:
		case DATA_FORMAT_R32G32B32_SINT:
		case DATA_FORMAT_R32G32B32_SFLOAT:
		case DATA_FORMAT_R16G16B16_UNORM:
		case DATA_FORMAT_R16G16B16_SNORM:
		case DATA_FORMAT_R16G16B16_UINT:
		case DATA_FORMAT_R16G16B16_SINT:
		case DATA_FORMAT_R16G16B16_SFLOAT:
		case DATA_FORMAT_R8G8B8_UNORM:
		case DATA_FORMAT_R8G8B8_SNORM:
		case DATA_FORMAT_R8G8B8_UINT:
		case DATA_FORMAT_R8G8B8_SINT:
			return WGPUTextureFormat_Undefined;
		default: {
			static thread_local LocalVector<int> warned_formats;
			int ifmt = (int)p_format;
			bool already_warned = false;
			for (uint32_t i = 0; i < warned_formats.size(); i++) {
				if (warned_formats[i] == ifmt) {
					already_warned = true;
					break;
				}
			}
			if (!already_warned) {
				warned_formats.push_back(ifmt);
				WARN_PRINT(vformat("WebGPU: Unsupported DataFormat %d (further occurrences suppressed)", ifmt));
			}
			return WGPUTextureFormat_Undefined;
		}
	}
}

// WebGPU does not support R8/RG8/R16/RG16 as storage texel formats. Any texture or
// render target that must carry STORAGE usage has to be created as a 32-bit variant
// instead. This helper centralizes that promotion so texture_create() and
// render_pipeline_create() stay in sync — otherwise a texture upgraded to R32Float
// gets bound to a pipeline that was built for R8Unorm and every submit fails with a
// GPUValidationError. Canvas SDF (R8_UNORM + STORAGE_BIT + COLOR_ATTACHMENT_BIT) is
// the motivating case.
WGPUTextureFormat RenderingDeviceDriverWebGPU::_promote_storage_format(WGPUTextureFormat p_format) const {
	switch (p_format) {
		// 8-bit formats: with texture-formats-tier1, these are valid storage texel
		// formats natively. Keeping the original format preserves blendable/filterable
		// properties (R32Float is not blendable on Adreno without float32-blendable).
		// The WGSL r8/rg8 replacement is also tier1-conditional, so shader and texture
		// formats stay in sync.
		case WGPUTextureFormat_R8Unorm:
		case WGPUTextureFormat_R8Snorm:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_R32Float;
		case WGPUTextureFormat_R8Uint:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_R32Uint;
		case WGPUTextureFormat_R8Sint:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_R32Sint;
		case WGPUTextureFormat_RG8Unorm:
		case WGPUTextureFormat_RG8Snorm:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_RG32Float;
		case WGPUTextureFormat_RG8Uint:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_RG32Uint;
		case WGPUTextureFormat_RG8Sint:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_RG32Sint;
		// 16-bit formats: always promote. Shaders reference the 32-bit version
		// and there is no matching WGSL replacement for these.
		case WGPUTextureFormat_R16Float:
			// R16Snorm/R16Unorm not in base emdawnwebgpu 4.0.10 headers
			return WGPUTextureFormat_R32Float;
		case WGPUTextureFormat_R16Uint:
			return WGPUTextureFormat_R32Uint;
		case WGPUTextureFormat_R16Sint:
			return WGPUTextureFormat_R32Sint;
		case WGPUTextureFormat_RG16Float:
			// RG16Snorm/RG16Unorm not in base emdawnwebgpu 4.0.10 headers
			return WGPUTextureFormat_RG32Float;
		case WGPUTextureFormat_RG16Uint:
			return WGPUTextureFormat_RG32Uint;
		case WGPUTextureFormat_RG16Sint:
			return WGPUTextureFormat_RG32Sint;
		// RGBA16Snorm/RGBA16Unorm not in base emdawnwebgpu 4.0.10 headers
		default:
			return p_format;
	}
}

RDD::DataFormat RenderingDeviceDriverWebGPU::_wgpu_to_data_format(WGPUTextureFormat p_format) const {
	// TODO: Full reverse mapping. For now, handle common cases.
	switch (p_format) {
		case WGPUTextureFormat_BGRA8Unorm:
			return DATA_FORMAT_B8G8R8A8_UNORM;
		case WGPUTextureFormat_RGBA8Unorm:
			return DATA_FORMAT_R8G8B8A8_UNORM;
		case WGPUTextureFormat_RGBA8UnormSrgb:
			return DATA_FORMAT_R8G8B8A8_SRGB;
		case WGPUTextureFormat_BGRA8UnormSrgb:
			return DATA_FORMAT_B8G8R8A8_SRGB;
		// The HDR swap-chain format. Without it the swap chain's render pass describes its
		// attachment as DATA_FORMAT_MAX, the RD layer builds a framebuffer with an empty colour
		// output mask, and every pipeline bound against it is rejected for a mask mismatch.
		case WGPUTextureFormat_RGBA16Float:
			return DATA_FORMAT_R16G16B16A16_SFLOAT;
		default:
			return DATA_FORMAT_MAX;
	}
}

WGPUVertexFormat RenderingDeviceDriverWebGPU::_data_format_to_wgpu_vertex(DataFormat p_format) {
	switch (p_format) {
		case DATA_FORMAT_R32_SFLOAT:
			return WGPUVertexFormat_Float32;
		case DATA_FORMAT_R32G32_SFLOAT:
			return WGPUVertexFormat_Float32x2;
		case DATA_FORMAT_R32G32B32_SFLOAT:
			return WGPUVertexFormat_Float32x3;
		case DATA_FORMAT_R32G32B32A32_SFLOAT:
			return WGPUVertexFormat_Float32x4;
		case DATA_FORMAT_R32_UINT:
			return WGPUVertexFormat_Uint32;
		case DATA_FORMAT_R32G32_UINT:
			return WGPUVertexFormat_Uint32x2;
		case DATA_FORMAT_R32G32B32_UINT:
			return WGPUVertexFormat_Uint32x3;
		case DATA_FORMAT_R32G32B32A32_UINT:
			return WGPUVertexFormat_Uint32x4;
		case DATA_FORMAT_R32_SINT:
			return WGPUVertexFormat_Sint32;
		case DATA_FORMAT_R32G32_SINT:
			return WGPUVertexFormat_Sint32x2;
		case DATA_FORMAT_R32G32B32_SINT:
			return WGPUVertexFormat_Sint32x3;
		case DATA_FORMAT_R32G32B32A32_SINT:
			return WGPUVertexFormat_Sint32x4;
		case DATA_FORMAT_R16G16_SFLOAT:
			return WGPUVertexFormat_Float16x2;
		case DATA_FORMAT_R16G16B16A16_SFLOAT:
			return WGPUVertexFormat_Float16x4;
		case DATA_FORMAT_R16G16_UINT:
			return WGPUVertexFormat_Uint16x2;
		case DATA_FORMAT_R16G16B16A16_UINT:
			return WGPUVertexFormat_Uint16x4;
		case DATA_FORMAT_R16G16_SINT:
			return WGPUVertexFormat_Sint16x2;
		case DATA_FORMAT_R16G16B16A16_SINT:
			return WGPUVertexFormat_Sint16x4;
		case DATA_FORMAT_R16G16_UNORM:
			return WGPUVertexFormat_Unorm16x2;
		case DATA_FORMAT_R16G16B16A16_UNORM:
			return WGPUVertexFormat_Unorm16x4;
		case DATA_FORMAT_R16G16_SNORM:
			return WGPUVertexFormat_Snorm16x2;
		case DATA_FORMAT_R16G16B16A16_SNORM:
			return WGPUVertexFormat_Snorm16x4;
		case DATA_FORMAT_R8G8_UNORM:
			return WGPUVertexFormat_Unorm8x2;
		case DATA_FORMAT_R8G8B8A8_UNORM:
			return WGPUVertexFormat_Unorm8x4;
		case DATA_FORMAT_R8G8_SNORM:
			return WGPUVertexFormat_Snorm8x2;
		case DATA_FORMAT_R8G8B8A8_SNORM:
			return WGPUVertexFormat_Snorm8x4;
		case DATA_FORMAT_R8G8_UINT:
			return WGPUVertexFormat_Uint8x2;
		case DATA_FORMAT_R8G8B8A8_UINT:
			return WGPUVertexFormat_Uint8x4;
		case DATA_FORMAT_R8G8_SINT:
			return WGPUVertexFormat_Sint8x2;
		case DATA_FORMAT_R8G8B8A8_SINT:
			return WGPUVertexFormat_Sint8x4;
		case DATA_FORMAT_A2B10G10R10_UNORM_PACK32:
			return WGPUVertexFormat_Unorm10_10_10_2;
		default:
			WARN_PRINT(vformat("WebGPU: Unsupported vertex DataFormat %d", (int)p_format));
			return (WGPUVertexFormat)0;
	}
}

// =============================================================================
// SAMPLERS
// =============================================================================

RDD::SamplerID RenderingDeviceDriverWebGPU::sampler_create(const SamplerState &p_state) {
	WGPUSamplerDescriptor desc = {};

	auto map_filter = [](SamplerFilter f) -> WGPUFilterMode {
		return (f == SAMPLER_FILTER_LINEAR) ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
	};
	auto map_address = [](SamplerRepeatMode m) -> WGPUAddressMode {
		switch (m) {
			case SAMPLER_REPEAT_MODE_REPEAT:
				return WGPUAddressMode_Repeat;
			case SAMPLER_REPEAT_MODE_MIRRORED_REPEAT:
				return WGPUAddressMode_MirrorRepeat;
			default:
				return WGPUAddressMode_ClampToEdge;
		}
	};
	auto map_compare = [](CompareOperator op) -> WGPUCompareFunction {
		switch (op) {
			case COMPARE_OP_NEVER:
				return WGPUCompareFunction_Never;
			case COMPARE_OP_LESS:
				return WGPUCompareFunction_Less;
			case COMPARE_OP_EQUAL:
				return WGPUCompareFunction_Equal;
			case COMPARE_OP_LESS_OR_EQUAL:
				return WGPUCompareFunction_LessEqual;
			case COMPARE_OP_GREATER:
				return WGPUCompareFunction_Greater;
			case COMPARE_OP_NOT_EQUAL:
				return WGPUCompareFunction_NotEqual;
			case COMPARE_OP_GREATER_OR_EQUAL:
				return WGPUCompareFunction_GreaterEqual;
			case COMPARE_OP_ALWAYS:
				return WGPUCompareFunction_Always;
			default:
				return WGPUCompareFunction_Undefined;
		}
	};

	desc.magFilter = map_filter(p_state.mag_filter);
	desc.minFilter = map_filter(p_state.min_filter);
	desc.mipmapFilter = (p_state.mip_filter == SAMPLER_FILTER_LINEAR) ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
	desc.addressModeU = map_address(p_state.repeat_u);
	desc.addressModeV = map_address(p_state.repeat_v);
	desc.addressModeW = map_address(p_state.repeat_w);
	desc.lodMinClamp = p_state.min_lod;
	desc.lodMaxClamp = p_state.max_lod;

	if (p_state.enable_compare) {
		desc.compare = map_compare(p_state.compare_op);
	}

	if (p_state.use_anisotropy) {
		desc.maxAnisotropy = (uint16_t)p_state.anisotropy_max;
		// WebGPU requires minFilter, magFilter, and mipmapFilter to all be
		// Linear when maxAnisotropy > 1.
		if (desc.maxAnisotropy > 1) {
			desc.minFilter = WGPUFilterMode_Linear;
			desc.magFilter = WGPUFilterMode_Linear;
			desc.mipmapFilter = WGPUMipmapFilterMode_Linear;
		}
	} else {
		desc.maxAnisotropy = 1;
	}

	WGPUSampler sampler = wgpuDeviceCreateSampler(device, &desc);
	ERR_FAIL_COND_V(sampler == nullptr, SamplerID());

	// Store the WGPUSampler handle directly as the ID (no wrapper struct needed).
	return SamplerID((uint64_t)sampler);
}

void RenderingDeviceDriverWebGPU::sampler_free(SamplerID p_sampler) {
	WGPUSampler sampler = (WGPUSampler)(p_sampler.id);
	if (sampler) {
		wgpuSamplerRelease(sampler);
	}
}

bool RenderingDeviceDriverWebGPU::sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) {
	if (p_filter == SAMPLER_FILTER_NEAREST) {
		return true; // All formats support nearest filtering.
	}
	// Linear filtering rules on WebGPU:
	//   - 32-bit float formats (R32F / RG32F / RGBA32F) require the "float32-filterable"
	//     optional feature. Without it the sampler must use NEAREST.
	//   - Integer formats (UINT / SINT) are never filterable in any API.
	//   - All other formats (8/16-bit normalized, 16F, SRGB, BCn/ETC2/ASTC, depth) are
	//     filterable on any spec-compliant WebGPU implementation.
	switch (p_format) {
		// 32-bit float formats — gated on the float32-filterable optional feature.
		case DATA_FORMAT_R32_SFLOAT:
		case DATA_FORMAT_R32G32_SFLOAT:
		case DATA_FORMAT_R32G32B32_SFLOAT:
		case DATA_FORMAT_R32G32B32A32_SFLOAT:
			return float32_filterable_supported;

		// Integer formats — never filterable.
		case DATA_FORMAT_R8_UINT:
		case DATA_FORMAT_R8_SINT:
		case DATA_FORMAT_R8G8_UINT:
		case DATA_FORMAT_R8G8_SINT:
		case DATA_FORMAT_R8G8B8A8_UINT:
		case DATA_FORMAT_R8G8B8A8_SINT:
		case DATA_FORMAT_R16_UINT:
		case DATA_FORMAT_R16_SINT:
		case DATA_FORMAT_R16G16_UINT:
		case DATA_FORMAT_R16G16_SINT:
		case DATA_FORMAT_R16G16B16A16_UINT:
		case DATA_FORMAT_R16G16B16A16_SINT:
		case DATA_FORMAT_R32_UINT:
		case DATA_FORMAT_R32_SINT:
		case DATA_FORMAT_R32G32_UINT:
		case DATA_FORMAT_R32G32_SINT:
		case DATA_FORMAT_R32G32B32A32_UINT:
		case DATA_FORMAT_R32G32B32A32_SINT:
			return false;

		default:
			return true;
	}
}

// =============================================================================
// VERTEX FORMAT
// =============================================================================

RDD::VertexFormatID RenderingDeviceDriverWebGPU::vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) {
	WGVertexFormat *vf = new WGVertexFormat();

	// Build attribute list.
	for (uint32_t i = 0; i < p_vertex_attribs.size(); i++) {
		const VertexAttribute &va = p_vertex_attribs[i];
		WGVertexFormat::Attribute attr;
		attr.location = va.location;
		attr.format = _data_format_to_wgpu_vertex(va.format);
		attr.offset = va.offset;
		attr.binding = (va.binding == UINT32_MAX) ? i : va.binding;
		vf->attributes.push_back(attr);
	}

	// Build binding list from p_vertex_bindings map.
	if (!p_vertex_bindings.is_empty()) {
		uint32_t max_binding = 0;
		for (const KeyValue<uint32_t, VertexAttributeBinding> &kv : p_vertex_bindings) {
			max_binding = MAX(max_binding, kv.key);
		}
		vf->bindings.resize(max_binding + 1);
		for (const KeyValue<uint32_t, VertexAttributeBinding> &kv : p_vertex_bindings) {
			vf->bindings[kv.key].stride = kv.value.stride;
			vf->bindings[kv.key].step_mode = (kv.value.frequency == VERTEX_FREQUENCY_INSTANCE)
					? WGPUVertexStepMode_Instance
					: WGPUVertexStepMode_Vertex;
		}
	} else {
		// Build bindings from vertex attribute data (stride/frequency stored per-attribute in older API).
		HashMap<uint32_t, bool> seen;
		for (uint32_t i = 0; i < p_vertex_attribs.size(); i++) {
			const VertexAttribute &va = p_vertex_attribs[i];
			uint32_t binding = (va.binding == UINT32_MAX) ? i : va.binding;
			if (!seen.has(binding)) {
				if (vf->bindings.size() <= binding) {
					vf->bindings.resize(binding + 1);
				}
				vf->bindings[binding].stride = va.stride;
				vf->bindings[binding].step_mode = (va.frequency == VERTEX_FREQUENCY_INSTANCE)
						? WGPUVertexStepMode_Instance
						: WGPUVertexStepMode_Vertex;
				seen[binding] = true;
			}
		}
	}

	return VertexFormatID(vf);
}

void RenderingDeviceDriverWebGPU::vertex_format_free(VertexFormatID p_vertex_format) {
	WGVertexFormat *vf = (WGVertexFormat *)(p_vertex_format.id);
	delete vf;
}

// =============================================================================
// BARRIERS (ALL NO-OPS)
// =============================================================================

void RenderingDeviceDriverWebGPU::command_pipeline_barrier(
		CommandBufferID p_cmd_buffer,
		BitField<PipelineStageBits> p_src_stages,
		BitField<PipelineStageBits> p_dst_stages,
		VectorView<MemoryAccessBarrier> p_memory_barriers,
		VectorView<BufferBarrier> p_buffer_barriers,
		VectorView<TextureBarrier> p_texture_barriers,
		VectorView<AccelerationStructureBarrier> p_acceleration_structure_barriers) {
	// No-op: WebGPU handles synchronization automatically.
	// The acceleration-structure barriers 4.7.1 added are always empty here —
	// WebGPU has no raytracing, so nothing ever creates one.
}

// =============================================================================
// FENCES
// =============================================================================

RDD::FenceID RenderingDeviceDriverWebGPU::fence_create() {
	WGFence *fence = new WGFence();
	return FenceID(fence);
}

Error RenderingDeviceDriverWebGPU::fence_wait(FenceID p_fence) {
	WGFence *fence = (WGFence *)(p_fence.id);
	ERR_FAIL_NULL_V(fence, ERR_INVALID_PARAMETER);

	// In the browser's single-threaded model, GPU work submitted via
	// wgpuQueueSubmit completes asynchronously.  The emdawnwebgpu
	// implementation resolves AllowSpontaneous callbacks during
	// wgpuInstanceProcessEvents.  Poll the instance to allow the
	// work-done callback (registered in command_queue_execute_and_present)
	// to fire and set fence->signaled = true.
	WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
	if (inst) {
		wgpuInstanceProcessEvents(inst);
	}

	// On single-threaded WASM, the callback may not fire until the next
	// browser event loop tick. Between frames the GPU typically completes
	// the previous frame's work, so the callback fires during processEvents
	// above. If it hasn't fired yet, we force-signal to avoid deadlock —
	// the engine calls fence_wait at frame start for the *previous* frame's
	// fence, so the GPU has had a full frame duration to finish.
	//
	// ⚠ The force-signal is the single strongest suspect for "120 fps that feels
	// bad": it means the driver reports GPU completion it never observed, so the
	// CPU can run arbitrarily far ahead of the GPU with nothing recording by how
	// much. Measuring that is in scope here; changing it is NOT — the branch
	// below is byte-identical in behavior, and the only additions are two loads
	// and a store into the frame's fence_lag slot.
	//
	// Sign convention (see CGPerfChannel::F_FENCE_LAG): positive is a real
	// GPU-completion measurement, negative is how far past the submit the CPU had
	// already run when it gave up waiting.
	if (fence->submit_stamped) {
		if (fence->signaled) {
			cgperf_frame_fence_lag = fence->signal_time_ms - fence->submit_time_ms;
		} else {
			cgperf_frame_fence_lag = -(_cgperf_now_ms() - fence->submit_time_ms);
		}
	}
	if (!fence->signaled) {
		fence->signaled = true;
	}
	return OK;
}

void RenderingDeviceDriverWebGPU::fence_free(FenceID p_fence) {
	WGFence *fence = (WGFence *)(p_fence.id);
	if (!fence) {
		return;
	}

	// If an async work-done callback is in flight, mark freed and let
	// the callback handle deletion (use-after-free prevention).
	if (fence->work_done_pending) {
		fence->freed = true;
		return;
	}

	delete fence;
}

// =============================================================================
// SEMAPHORES (NO-OPS - single queue)
// =============================================================================

RDD::SemaphoreID RenderingDeviceDriverWebGPU::semaphore_create() {
	WGSemaphore *sem = new WGSemaphore();
	return SemaphoreID(sem);
}

void RenderingDeviceDriverWebGPU::semaphore_free(SemaphoreID p_semaphore) {
	WGSemaphore *sem = (WGSemaphore *)(p_semaphore.id);
	delete sem;
}

// =============================================================================
// COMMAND BUFFERS
// =============================================================================

RDD::CommandQueueFamilyID RenderingDeviceDriverWebGPU::command_queue_family_get(BitField<CommandQueueFamilyBits> p_cmd_queue_family_bits, RenderingContextDriver::SurfaceID p_surface) {
	return CommandQueueFamilyID(1); // Single family that supports everything.
}

RDD::CommandQueueID RenderingDeviceDriverWebGPU::command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue) {
	WGCommandQueue *cq = new WGCommandQueue();
	cq->queue = queue; // Share the single device queue.
	return CommandQueueID(cq);
}

Error RenderingDeviceDriverWebGPU::command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_semaphores, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_semaphores, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	// Submit all command buffers.
	LocalVector<WGPUCommandBuffer> wgpu_cmd_buffers;
	for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
		WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffers[i].id);
		if (cmd && cmd->finished_buffer) {
			wgpu_cmd_buffers.push_back(cmd->finished_buffer);
		}
	}

	if (wgpu_cmd_buffers.size() > 0) {
		// Flush batched push constant data to GPU before submitting command buffers.
		if (push_constant_shadow_dirty_start < push_constant_shadow_dirty_end) {
			wgpuQueueWriteBuffer(queue, push_constant_ring_buffer, push_constant_shadow_dirty_start,
					push_constant_shadow + push_constant_shadow_dirty_start,
					push_constant_shadow_dirty_end - push_constant_shadow_dirty_start);
			push_constant_shadow_dirty_start = UINT32_MAX;
			push_constant_shadow_dirty_end = 0;
		}

		// submit_ms: the synchronous cost of handing this frame's command buffers
		// to the browser. Two wasm→JS imports per frame, no EM_ASM.
		const double submit_t0 = _cgperf_now_ms();
		wgpuQueueSubmit(queue, wgpu_cmd_buffers.size(), wgpu_cmd_buffers.ptr());
		cgperf_frame_submit_ms += _cgperf_now_ms() - submit_t0;
		// Diagnostic: log submit count for the first few frames.
#ifdef WEBGPU_VERBOSE
		static int _submit_log = 0;
		if (_submit_log < 10) {
			EM_ASM({ console.log('[DIAG-SUBMIT] frame=' + $0 + ' cmds=' + $1); }, _submit_log, (int)wgpu_cmd_buffers.size());
			_submit_log++;
		}
#endif // WEBGPU_VERBOSE
	}

	// Signal fence when GPU work completes via async callback.
	if (p_cmd_fence) {
		WGFence *fence = (WGFence *)(p_cmd_fence.id);
		if (fence) {
			fence->signaled = false;
			// Paired with signal_time_ms in _fence_work_done_callback; consumed by
			// fence_wait to produce the signed fence_lag column.
			fence->submit_time_ms = _cgperf_now_ms();
			fence->submit_stamped = true;
			fence->signal_time_ms = 0.0;
			fence->work_done_pending = true;
			WGPUQueueWorkDoneCallbackInfo cb = {};
			cb.mode = WGPUCallbackMode_AllowSpontaneous;
			cb.callback = _fence_work_done_callback;
			cb.userdata1 = fence;
			cb.userdata2 = nullptr;
			wgpuQueueOnSubmittedWorkDone(queue, cb);
		}
	}

	// Present swap chains.
	for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
		WGSwapChain *sc = (WGSwapChain *)(p_swap_chains[i].id);
		if (sc && sc->surface) {
#ifndef __EMSCRIPTEN__
			wgpuSurfacePresent(sc->surface);
#endif
			// Post-submit diagnostic clear DISABLED — only pre-submit CYAN is active.
			// This lets us see if Godot's submit overwrites the cyan.

			// Release the surface texture and view so the browser can composite the
			// frame within this requestAnimationFrame callback. If we hold onto the
			// texture reference until next frame's acquire, the browser won't present
			// the rendered content.
			if (sc->current_view) {
				wgpuTextureViewRelease(sc->current_view);
				sc->current_view = nullptr;
			}
			if (sc->current_texture) {
				wgpuTextureRelease(sc->current_texture);
				sc->current_texture = nullptr;
			}
		}
	}

	// Clear finished command buffers (they are consumed by submit).
	for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
		WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffers[i].id);
		if (cmd) {
			// Trigger async readback for any query pools that had timestamps resolved.
			for (uint32_t j = 0; j < cmd->written_query_pools.size(); j++) {
				WGQueryPool *pool = cmd->written_query_pools[j];
				if (pool->readback_pending && pool->readback_buffer) {
					// Only issue mapAsync if the buffer is actually in Unmapped state.
					// If a previous map is still pending (GPU hasn't completed), skip.
					WGPUBufferMapState state = wgpuBufferGetMapState(pool->readback_buffer);
					if (state != WGPUBufferMapState_Unmapped) {
						continue;
					}
					pool->map_generation++;
					WGPUBufferMapCallbackInfo cb_info = {};
					cb_info.mode = WGPUCallbackMode_AllowSpontaneous;
					cb_info.callback = _timestamp_readback_callback;
					cb_info.userdata1 = pool;
					cb_info.userdata2 = (void *)(uintptr_t)pool->map_generation;
					wgpuBufferMapAsync(pool->readback_buffer, WGPUMapMode_Read, 0, sizeof(uint64_t) * pool->count, cb_info);
				}
			}
			cmd->written_query_pools.clear();
			cmd->finished_buffer = nullptr;
		}
	}

	return OK;
}

void RenderingDeviceDriverWebGPU::command_queue_free(CommandQueueID p_cmd_queue) {
	WGCommandQueue *cq = (WGCommandQueue *)(p_cmd_queue.id);
	delete cq;
}

RDD::CommandPoolID RenderingDeviceDriverWebGPU::command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) {
	WGCommandPool *pool = new WGCommandPool();
	pool->buffer_type = p_cmd_buffer_type;
	return CommandPoolID(pool);
}

bool RenderingDeviceDriverWebGPU::command_pool_reset(CommandPoolID p_cmd_pool) {
	// Nothing to reset — each command buffer creates its own encoder.
	return true;
}

void RenderingDeviceDriverWebGPU::command_pool_free(CommandPoolID p_cmd_pool) {
	WGCommandPool *pool = (WGCommandPool *)(p_cmd_pool.id);
	delete pool;
}

RDD::CommandBufferID RenderingDeviceDriverWebGPU::command_buffer_create(CommandPoolID p_cmd_pool) {
	WGCommandBuffer *cmd = new WGCommandBuffer();
	return CommandBufferID(cmd);
}

bool RenderingDeviceDriverWebGPU::command_buffer_begin(CommandBufferID p_cmd_buffer) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL_V(cmd, false);

	WGPUCommandEncoderDescriptor desc = {};
	cmd->encoder = wgpuDeviceCreateCommandEncoder(device, &desc);
	ERR_FAIL_COND_V(cmd->encoder == nullptr, false);

	cmd->active_encoder = WGCommandBuffer::NONE;
	cmd->push_constants_dirty = false;
	cmd->push_constant_data_len = 0;

	return true;
}

bool RenderingDeviceDriverWebGPU::command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) {
	// WebGPU has no secondary command buffers. Treat as primary.
	return command_buffer_begin(p_cmd_buffer);
}

void RenderingDeviceDriverWebGPU::command_buffer_end(CommandBufferID p_cmd_buffer) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	// End any active render/compute pass.
	cmd->end_active_encoder();

	// Resolve any query pools that had timestamps written during this command buffer.
	for (uint32_t i = 0; i < cmd->written_query_pools.size(); i++) {
		WGQueryPool *pool = cmd->written_query_pools[i];
		if (!pool->readback_buffer) {
			continue;
		}

		// Ensure the readback buffer is in Unmapped state before encoding a copy to it.
		// The previous frame's mapAsync may still be pending if the GPU hasn't completed.
		// emdawnwebgpu does not reliably cancel pending maps via wgpuBufferUnmap, so we
		// check the actual state and skip this frame's resolve+copy if the buffer is stuck.
		WGPUBufferMapState map_state = wgpuBufferGetMapState(pool->readback_buffer);
		if (map_state != WGPUBufferMapState_Unmapped) {
			// Try to drain pending callbacks first.
			WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
			if (inst) {
				wgpuInstanceProcessEvents(inst);
			}
			map_state = wgpuBufferGetMapState(pool->readback_buffer);

			if (map_state != WGPUBufferMapState_Unmapped) {
				wgpuBufferUnmap(pool->readback_buffer);
				if (inst) {
					wgpuInstanceProcessEvents(inst);
				}
				map_state = wgpuBufferGetMapState(pool->readback_buffer);
			}

			if (map_state != WGPUBufferMapState_Unmapped) {
				// Buffer is permanently stuck — skip resolve+copy to avoid validation error.
				//
				// ⚠ This is the silent-degradation path, and until now it left no
				// trace at all: rendering stays correct, the run keeps going, and
				// the GPU timings simply stop advancing. Count it so a consumer can
				// tell "the GPU was fast" from "the driver stopped measuring", and
				// say so once — a stuck buffer costs an extra
				// wgpuInstanceProcessEvents per pool per frame for the rest of the
				// session, which is the one real cost of the opt-in flip.
				_cgperf.ts[CGPerfChannel::TS_DEGRADED_FRAMES] += 1.0;
				WARN_PRINT_ONCE("WebGPU: timestamp readback buffer stuck mapped — resolves are being skipped and GPU timings are incomplete (see __cgPerf.ts.degraded_frames).");
				pool->readback_pending = false;
				continue;
			}
		}
		pool->readback_pending = false;

		wgpuCommandEncoderResolveQuerySet(cmd->encoder, pool->handle, 0, pool->count, pool->resolve_buffer, 0);
		uint64_t byte_size = sizeof(uint64_t) * pool->count;
		wgpuCommandEncoderCopyBufferToBuffer(cmd->encoder, pool->resolve_buffer, 0, pool->readback_buffer, 0, byte_size);
		pool->readback_pending = true;
	}

	// Finish the command encoder.
	if (cmd->encoder) {
		cmd->finished_buffer = wgpuCommandEncoderFinish(cmd->encoder, nullptr);
		wgpuCommandEncoderRelease(cmd->encoder);
		cmd->encoder = nullptr;
	}
}

void RenderingDeviceDriverWebGPU::command_buffer_execute_secondary(CommandBufferID p_cmd_buffer, VectorView<CommandBufferID> p_secondary_cmd_buffers) {
	// No-op: WebGPU has no secondary command buffers.
}

// =============================================================================
// SWAP CHAIN
// =============================================================================

// RGBA16Float is the only swap-chain format here that can carry a colour component above 1.0, so
// it is what "HDR enabled" means concretely. The browser's preferred canvas format stays the SDR
// resting state: 8-bit UNORM cannot express an extended value, which is why chaining `extended`
// tone mapping unconditionally at surface creation is inert until this flips.
WGPUTextureFormat RenderingDeviceDriverWebGPU::_swap_chain_pick_format(RenderingContextDriver::SurfaceID p_surface) const {
	const bool hdr_requested = context_driver->surface_get_hdr_output_enabled(p_surface);
	if (hdr_requested && godot_js_display_hdr_supported() != 0) {
		return WGPUTextureFormat_RGBA16Float;
	}
	// ⚠ Both branches below reach _wgpu_to_data_format(), which the swap chain's render pass
	// attachment and swap_chain_get_format() are derived from — so the RD layer builds every
	// pipeline against whichever of the two was chosen. Adding a format here without a
	// _wgpu_to_data_format() case makes the attachment DATA_FORMAT_MAX and rejects every pipeline.
	return _webgpu_preferred_canvas_format();
}

RDD::SwapChainID RenderingDeviceDriverWebGPU::swap_chain_create(RenderingContextDriver::SurfaceID p_surface) {
	WGSwapChain *sc = new WGSwapChain();
	sc->surface = context_driver->surface_get_handle(p_surface);
	sc->surface_id = p_surface;
	sc->format = _swap_chain_pick_format(p_surface);

	// Create a render pass descriptor for this swap chain.
	// Used by swap_chain_get_render_pass() so the RD layer can create compatible pipelines.
	WGRenderPass *rp = new WGRenderPass();
	RDD::Attachment att;
	att.format = _wgpu_to_data_format(sc->format);
	att.samples = TEXTURE_SAMPLES_1;
	att.load_op = ATTACHMENT_LOAD_OP_CLEAR;
	att.store_op = ATTACHMENT_STORE_OP_STORE;
	att.stencil_load_op = ATTACHMENT_LOAD_OP_DONT_CARE;
	att.stencil_store_op = ATTACHMENT_STORE_OP_DONT_CARE;
	att.initial_layout = TEXTURE_LAYOUT_UNDEFINED;
	att.final_layout = TEXTURE_LAYOUT_UNDEFINED;
	rp->attachments.push_back(att);

	WGRenderPass::SubpassInfo subpass;
	RDD::AttachmentReference color_ref;
	color_ref.attachment = 0;
	color_ref.layout = TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	subpass.color_references.push_back(color_ref);
	rp->subpasses.push_back(subpass);
	rp->is_swap_chain_pass = true;
	sc->render_pass = rp;

	return SwapChainID(sc);
}

Error RenderingDeviceDriverWebGPU::swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL_V(sc, ERR_INVALID_PARAMETER);
	ERR_FAIL_COND_V(sc->surface == nullptr, ERR_INVALID_PARAMETER);

	uint32_t width = context_driver->surface_get_width(sc->surface_id);
	uint32_t height = context_driver->surface_get_height(sc->surface_id);
	if (width == 0 || height == 0) {
		// ⚠ The one frame-drop path with no diagnostic of any kind: RenderingDevice
		// has already run _flush_and_stall_for_all_frames() to get here, and the
		// frame is then discarded silently. The counter and the event are the only
		// trace. 0x0 is the only reachable cause — both dimensions come straight
		// from the canvas.
		_cgperf.count(CGPerfChannel::C_RESIZE_SKIP);
		_cgperf_push_event("resize_skip", "0x0", frames_drawn);
		return ERR_SKIP; // Canvas not yet sized.
	}

	// If previously configured, unconfigure first to reconfigure with new dimensions.
	if (sc->configured) {
		wgpuSurfaceUnconfigure(sc->surface);
		sc->configured = false;
	}

	// HDR is a swap-chain format flip, not a surface recreate: the colour-management chain is
	// creation-time only and is always requested (see RenderingContextDriverWebGPU::surface_create),
	// so "HDR on" means an RGBA16Float swap chain that can carry values above 1.0 and "HDR off"
	// means the 8-bit UNORM one that structurally cannot. The render pass this swap chain hands the
	// RD layer has to move with it or every pipeline built against it is format-incompatible.
	const WGPUTextureFormat wanted_format = _swap_chain_pick_format(sc->surface_id);
	if (wanted_format != sc->format) {
		sc->format = wanted_format;
		if (sc->render_pass != nullptr && !sc->render_pass->attachments.is_empty()) {
			sc->render_pass->attachments[0].format = _wgpu_to_data_format(wanted_format);
		}
	}

	WGPUSurfaceConfiguration config = {};
	config.device = device;
	config.format = sc->format;
	config.usage = WGPUTextureUsage_RenderAttachment;
	config.alphaMode = WGPUCompositeAlphaMode_Opaque;
	config.presentMode = WGPUPresentMode_Fifo; // Browser always vsyncs via requestAnimationFrame.
	config.width = width;
	config.height = height;

	// Extended-range tone mapping is a CONFIGURATION-time property of the canvas, not a
	// creation-time one: `wgpuInstanceCreateSurface` in emdawnwebgpu accepts exactly one chained
	// struct -- the canvas selector -- and asserts on anything else, while `wgpuSurfaceConfigure`
	// is what forwards WGPUSurfaceColorManagement into `GPUCanvasConfiguration.toneMapping`. That
	// matches the JS API, where `toneMapping` has always lived on configure(). It also means HDR
	// needs no surface recreation at all: format and tone mapping flip together, here.
	//
	// sRGB primaries, not Display P3: Godot renders Rec.709, and a P3 canvas would reinterpret
	// those primaries as P3 and oversaturate everything on screen. Correct P3 output needs a gamut
	// conversion in the final blit and buys nothing until Godot authors wide-gamut content.
	//
	// ⚠ The chain is left off entirely in SDR so the canvas keeps its default `standard` tone
	// mapping, which is what every frame before this feature existed was drawn with.
	WGPUSurfaceColorManagement color_management = {};
	if (sc->format == WGPUTextureFormat_RGBA16Float) {
		color_management.chain.sType = WGPUSType_SurfaceColorManagement;
		color_management.chain.next = nullptr; // emdawnwebgpu asserts this link is the last one.
		color_management.colorSpace = WGPUPredefinedColorSpace_SRGB;
		color_management.toneMappingMode = WGPUToneMappingMode_Extended;
		config.nextInChain = (WGPUChainedStruct *)&color_management;
	}

	wgpuSurfaceConfigure(sc->surface, &config);

	// Uncaptured error listener + monkey patches are installed in initialize().

	sc->width = width;
	sc->height = height;
	sc->configured = true;
	_cgperf.count(CGPerfChannel::C_RECONFIGURE);
	// The detail carries the format too, because an HDR flip reconfigures with an
	// identical w×h and would otherwise be indistinguishable from a no-op resize.
	{
		const String reconfigure_detail = vformat("%dx%d fmt=%d hdr=%d",
				(int)width, (int)height, (int)sc->format,
				sc->format == WGPUTextureFormat_RGBA16Float ? 1 : 0);
		const CharString reconfigure_detail_utf8 = reconfigure_detail.utf8();
		_cgperf_push_event("reconfigure", reconfigure_detail_utf8.get_data(), frames_drawn);
	}
	// Clear the needs_resize flag so swap_chain_acquire_framebuffer doesn't
	context_driver->surface_set_needs_resize(sc->surface_id, false);
	return OK;
}

RDD::FramebufferID RenderingDeviceDriverWebGPU::swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL_V(sc, FramebufferID());
	if (!sc->configured || context_driver->surface_get_needs_resize(sc->surface_id)) {
		// Not yet sized or surface dimensions changed — request a resize.
		if (!sc->configured) {
			print_verbose("WebGPU: swap_chain_acquire_framebuffer: not configured, requesting resize");
		}
		r_resize_required = true;
		return FramebufferID();
	}

	// Release resources from the previous frame.
	if (sc->current_framebuffer) {
		delete sc->current_framebuffer;
		sc->current_framebuffer = nullptr;
	}
	if (sc->current_view) {
		wgpuTextureViewRelease(sc->current_view);
		sc->current_view = nullptr;
	}
	if (sc->current_texture) {
		wgpuTextureRelease(sc->current_texture);
		sc->current_texture = nullptr;
	}

	// Acquire the next swap chain texture.
	WGPUSurfaceTexture surface_texture = {};
	wgpuSurfaceGetCurrentTexture(sc->surface, &surface_texture);

	// Diagnostic: log surface texture status for the first few frames.
	static int _st_log = 0;
	if (_st_log < 10) {
		WEBGPU_DIAG({ console.log('[SURFACE] status=' + $0 + ' texture=' + ($1 ? 'valid' : 'NULL')); }, (int)surface_texture.status, (int)(surface_texture.texture != nullptr));
		_st_log++;
	}

	// ⚠ All three failure branches print ONCE, so a run of them after the first is
	// completely silent — and a run of frames that acquire nothing leaves stale
	// canvas content on screen. The counter is what makes the run countable.
	if (surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_Lost) {
		_cgperf.count(CGPerfChannel::C_ACQUIRE_FAIL);
		_cgperf_push_event("acquire_fail", "lost", frames_drawn);
		ERR_PRINT_ONCE("WebGPU: surface lost — device or surface is no longer usable.");
		return FramebufferID();
	}

	if (surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal ||
			surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_Outdated) {
		_cgperf.count(CGPerfChannel::C_ACQUIRE_FAIL);
		{
			const String suboptimal_detail = vformat("suboptimal:%d", (int)surface_texture.status);
			const CharString suboptimal_detail_utf8 = suboptimal_detail.utf8();
			_cgperf_push_event("acquire_fail", suboptimal_detail_utf8.get_data(), frames_drawn);
		}
		WARN_PRINT_ONCE(vformat("WebGPU: wgpuSurfaceGetCurrentTexture: resize-needed status=%d", (int)surface_texture.status));
		r_resize_required = true;
		return FramebufferID();
	}
	if (surface_texture.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal) {
		_cgperf.count(CGPerfChannel::C_ACQUIRE_FAIL);
		{
			const String status_detail = vformat("status:%d", (int)surface_texture.status);
			const CharString status_detail_utf8 = status_detail.utf8();
			_cgperf_push_event("acquire_fail", status_detail_utf8.get_data(), frames_drawn);
		}
		WARN_PRINT_ONCE(vformat("WebGPU: wgpuSurfaceGetCurrentTexture: unexpected status=%d", (int)surface_texture.status));
		return FramebufferID();
	}

	sc->current_texture = surface_texture.texture;

	// Get actual surface texture dimensions. On web, wgpuSurfaceConfigure may be called
	// with OS physical-pixel dimensions (e.g. 1152×648 on HiDPI), but the browser canvas
	// may be CSS-sized (e.g. 756×417). wgpuTextureGetWidth gives the real GPU texture size.
	uint32_t actual_w = wgpuTextureGetWidth(sc->current_texture);
	uint32_t actual_h = wgpuTextureGetHeight(sc->current_texture);
	if (actual_w != sc->width || actual_h != sc->height) {
		WARN_PRINT_ONCE(vformat("WebGPU: surface texture (%d x %d) differs from configured (%d x %d) — using actual size",
				actual_w, actual_h, sc->width, sc->height));
		sc->width = actual_w;
		sc->height = actual_h;
		// Sync the context driver's stored surface dimensions so that screen_get_width/height
		// (used by the blit dst_rect normalization) returns the actual canvas size, not the
		// configured HiDPI physical-pixel size. Without this, the blit only covers a fraction
		// of the swap chain surface.
		context_driver->surface_set_size(sc->surface_id, actual_w, actual_h);
	}

	// Create a view for this frame's swap chain texture.
	WGPUTextureViewDescriptor view_desc = {};
	view_desc.format = sc->format;
	view_desc.dimension = WGPUTextureViewDimension_2D;
	view_desc.baseMipLevel = 0;
	view_desc.mipLevelCount = 1;
	view_desc.baseArrayLayer = 0;
	view_desc.arrayLayerCount = 1;
	view_desc.aspect = WGPUTextureAspect_All;
	sc->current_view = wgpuTextureCreateView(sc->current_texture, &view_desc);
	ERR_FAIL_COND_V(sc->current_view == nullptr, FramebufferID());

	// Wrap in a WGFramebuffer. The WGTexture pointer is null since we manage
	// the texture lifetime through the swap chain, not the framebuffer.
	WGFramebuffer *fb = new WGFramebuffer();
	fb->render_pass = sc->render_pass;
	fb->width = sc->width;
	fb->height = sc->height;
	fb->attachments.push_back(nullptr);
	fb->attachment_views.push_back(sc->current_view);
	sc->current_framebuffer = fb;

	r_resize_required = false;
	return FramebufferID(fb);
}

RDD::RenderPassID RenderingDeviceDriverWebGPU::swap_chain_get_render_pass(SwapChainID p_swap_chain) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL_V(sc, RenderPassID());
	return RenderPassID(sc->render_pass);
}

RDD::DataFormat RenderingDeviceDriverWebGPU::swap_chain_get_format(SwapChainID p_swap_chain) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL_V(sc, DATA_FORMAT_MAX);
	return _wgpu_to_data_format(sc->format);
}

RDD::ColorSpace RenderingDeviceDriverWebGPU::swap_chain_get_color_space(SwapChainID p_swap_chain) {
	// Always nonlinear sRGB, HDR or not. There is no linear canvas colour space on the web --
	// `PredefinedColorSpace` is `srgb` or `display-p3` and nothing else -- and the engine's LINEAR
	// branch assumes an OS compositor contract the browser hides. Staying on the nonlinear branch
	// costs nothing: `linear_to_srgb` in blit.glsl encodes without a clamp and extends past 1.0
	// through its `pow` branch, which is exactly the extended-sRGB encoding the canvas decodes.
	return COLOR_SPACE_REC709_NONLINEAR_SRGB;
}

// Two independent signals, both required. The spec says `getConfiguration()` echoes the dictionary
// that was requested, while Chrome and WebKit document normalizing it to what was actually
// granted; on a spec-conformant-but-unnormalising browser the tone-mapping check alone would
// report HDR on an SDR panel. Pairing it with the media query keeps that from happening.
bool RenderingDeviceDriverWebGPU::swap_chain_get_hdr_output_supported(SwapChainID p_swap_chain) {
	return godot_js_display_hdr_supported() != 0;
}

void RenderingDeviceDriverWebGPU::swap_chain_free(SwapChainID p_swap_chain) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL(sc);
	if (sc->current_framebuffer) {
		delete sc->current_framebuffer;
	}
	if (sc->current_view) {
		wgpuTextureViewRelease(sc->current_view);
	}
	if (sc->current_texture) {
		wgpuTextureRelease(sc->current_texture);
	}
	if (sc->render_pass) {
		delete sc->render_pass;
	}
	if (sc->surface && sc->configured) {
		wgpuSurfaceUnconfigure(sc->surface);
	}
	delete sc;
}

// =============================================================================
// FRAMEBUFFER
// =============================================================================

RDD::FramebufferID RenderingDeviceDriverWebGPU::framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height) {
	WGFramebuffer *fb = new WGFramebuffer();
	fb->render_pass = (WGRenderPass *)(p_render_pass.id);
	fb->width = p_width;
	fb->height = p_height;

	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		WGTexture *tex = (WGTexture *)(p_attachments[i].id);
		fb->attachments.push_back(tex);
		fb->attachment_views.push_back(tex ? tex->default_view : nullptr);
	}

	return FramebufferID(fb);
}

void RenderingDeviceDriverWebGPU::framebuffer_free(FramebufferID p_framebuffer) {
	WGFramebuffer *fb = (WGFramebuffer *)(p_framebuffer.id);
	delete fb;
}

// =============================================================================
// SHADER
// =============================================================================

// Helper: map Godot stage mask bits to WGPUShaderStage visibility flags.
// After Tint processing (comparison splitting, type changes), the WGSL shader
// may reference bindings in stages not predicted by the original SPIR-V reflection.
// To avoid visibility mismatches, OR in both Vertex and Fragment for any render
// shader that uses either stage. Compute stays separate.
static WGPUShaderStage _stages_to_wgpu_visibility(uint32_t p_stage_mask) {
	WGPUShaderStage vis = WGPUShaderStage_None;
	bool has_render = (p_stage_mask & ((1u << RDD::SHADER_STAGE_VERTEX) | (1u << RDD::SHADER_STAGE_FRAGMENT) | (1u << RDD::SHADER_STAGE_TESSELATION_CONTROL) | (1u << RDD::SHADER_STAGE_TESSELATION_EVALUATION))) != 0;
	if (has_render) {
		vis = (WGPUShaderStage)(WGPUShaderStage_Vertex | WGPUShaderStage_Fragment);
	}
	if (p_stage_mask & (1u << RDD::SHADER_STAGE_COMPUTE)) {
		vis = (WGPUShaderStage)(vis | WGPUShaderStage_Compute);
	}
	return vis;
}

void RenderingDeviceDriverWebGPU::_apply_common_wgsl_passes(char **r_wgsl, ShaderStage p_stage) {
	// Every WGSL rewrite that BOTH module-producing paths need lives here.
	//
	// ⚠ There are two paths that turn SPIR-V into a WGSL shader module:
	// shader_create_from_container() for the reflection modules, and
	// _create_module_with_spec_constants() for the specialized ones. They must
	// produce textually equivalent WGSL for the same input, because the bind group
	// layout is built from the first and validated against the second. That used to
	// be a convention -- the second path's comment literally read "must match
	// shader_create_from_container" -- and it broke exactly as you would expect:
	// adding the depth-sample rewrite to one path only produced
	// "Entry point's stage (ShaderStage::Fragment) is not in the binding visibility
	// in the layout (ShaderStage::None)", because the layout came from rewritten
	// WGSL where a sampler had become unused while the specialized module still
	// sampled with it. See RL-027.
	//
	// Add any new shared WGSL pass HERE, not at a call site. Passes that depend on
	// reflection state (the read_write storage-texture split, the read-only storage
	// -> sampled conversion) necessarily stay in shader_create_from_container,
	// because they produce binding side-tables the specialized path does not build.
	// _rewrite_depth_texture_samples() is likewise NOT folded in here: in
	// shader_create_from_container it must run AFTER those reflection-dependent
	// passes, so both paths call it explicitly as their last step.
	char *wgsl_str = *r_wgsl;

	// Remap unsupported 8-bit storage texture format names in WGSL.
	// r8* and rg8* are not valid base WebGPU storage texel formats — remap to
	// 32-bit equivalents. With texture-formats-tier1 these formats are valid
	// natively, so skip the remap to preserve blendable/filterable properties.
	if (!has_texture_formats_tier1 &&
			(strstr(wgsl_str, "r8unorm") || strstr(wgsl_str, "r8snorm") ||
					strstr(wgsl_str, "r8uint") || strstr(wgsl_str, "r8sint") ||
					strstr(wgsl_str, "rg8unorm") || strstr(wgsl_str, "rg8snorm") ||
					strstr(wgsl_str, "rg8uint") || strstr(wgsl_str, "rg8sint"))) {
		String ws(wgsl_str);
		ws = ws.replace("rg8unorm", "rg32float");
		ws = ws.replace("rg8snorm", "rg32float");
		ws = ws.replace("rg8uint", "rg32uint");
		ws = ws.replace("rg8sint", "rg32sint");
		ws = ws.replace("r8unorm", "r32float");
		ws = ws.replace("r8snorm", "r32float");
		ws = ws.replace("r8uint", "r32uint");
		ws = ws.replace("r8sint", "r32sint");
		free(wgsl_str);
		CharString cs = ws.utf8();
		wgsl_str = (char *)malloc(cs.length() + 1);
		memcpy(wgsl_str, cs.get_data(), cs.length() + 1);
	}

	// If texture-formats-tier1 is not available, remap 16-bit SNORM/UNORM storage
	// texture format names to their float equivalents in the WGSL text. The format
	// string lengths are preserved (pad with spaces) so scan offsets remain valid.
	// r16snorm  → r16float  (same 8 chars)
	// r16unorm  → r16float  (same 8 chars)
	// rg16snorm → rg16float (same 9 chars — "rg16float" is 9 chars, perfect)
	// rg16unorm → rg16float (same 9 chars)
	// rgba16snorm → rgba16float (11 vs 11 — perfect)
	// rgba16unorm → rgba16float (11 vs 11 — perfect)
	if (!has_texture_formats_tier1) {
		char *q = wgsl_str;
		while (*q) {
			if (strncmp(q, "rgba16snorm", 11) == 0) {
				memcpy(q, "rgba16float", 11);
				q += 11;
			} else if (strncmp(q, "rgba16unorm", 11) == 0) {
				memcpy(q, "rgba16float", 11);
				q += 11;
			} else if (strncmp(q, "rg16snorm", 9) == 0) {
				memcpy(q, "rg16float", 9);
				q += 9;
			} else if (strncmp(q, "rg16unorm", 9) == 0) {
				memcpy(q, "rg16float", 9);
				q += 9;
			} else if (strncmp(q, "r16snorm", 8) == 0) {
				memcpy(q, "r16float", 8);
				q += 8;
			} else if (strncmp(q, "r16unorm", 8) == 0) {
				memcpy(q, "r16float", 8);
				q += 8;
			} else {
				q++;
			}
		}
	}

	// WebGPU only supports a limited set of storage texel formats (see spec §26.1.1).
	// 16-bit single/dual-channel formats (r16*, rg16*) are NOT valid for storage.
	// Remap them to 32-bit equivalents. Also handles rgba16snorm/unorm → rgba32float.
	// Format names only appear in texture_storage_*<format, access> declarations in WGSL.
	// All replacements preserve string length (in-place memcpy).
	{
		char *q = wgsl_str;
		while (*q) {
			// RGBA16 snorm/unorm → rgba16float (rgba16float IS a valid storage format)
			if (strncmp(q, "rgba16snorm", 11) == 0) {
				memcpy(q, "rgba16float", 11);
				q += 11;
			} else if (strncmp(q, "rgba16unorm", 11) == 0) {
				memcpy(q, "rgba16float", 11);
				q += 11;
			}
			// RG16 all variants → rg32 equivalents
			else if (strncmp(q, "rg16float", 9) == 0) {
				memcpy(q, "rg32float", 9);
				q += 9;
			} else if (strncmp(q, "rg16snorm", 9) == 0) {
				memcpy(q, "rg32float", 9);
				q += 9;
			} else if (strncmp(q, "rg16unorm", 9) == 0) {
				memcpy(q, "rg32float", 9);
				q += 9;
			} else if (strncmp(q, "rg16uint", 8) == 0) {
				memcpy(q, "rg32uint", 8);
				q += 8;
			} else if (strncmp(q, "rg16sint", 8) == 0) {
				memcpy(q, "rg32sint", 8);
				q += 8;
			}
			// R16 all variants → r32 equivalents
			else if (strncmp(q, "r16float", 8) == 0) {
				memcpy(q, "r32float", 8);
				q += 8;
			} else if (strncmp(q, "r16snorm", 8) == 0) {
				memcpy(q, "r32float", 8);
				q += 8;
			} else if (strncmp(q, "r16unorm", 8) == 0) {
				memcpy(q, "r32float", 8);
				q += 8;
			} else if (strncmp(q, "r16uint", 7) == 0) {
				memcpy(q, "r32uint", 7);
				q += 7;
			} else if (strncmp(q, "r16sint", 7) == 0) {
				memcpy(q, "r32sint", 7);
				q += 7;
			} else {
				q++;
			}
		}
	}

	// WebGPU restriction: Storage buffers with read_write access cannot be used in vertex shaders.
	// Tint generates var<storage, read_write> for any SSBO without NonWritable decoration.
	// For render stages (vertex + fragment), demote all read_write storage to read (in-place,
	// same string length). This ensures the BGL can use ReadOnlyStorage with Vertex|Fragment
	// visibility. Compute stages keep read_write for actual writes.
	if (p_stage == RDD::SHADER_STAGE_VERTEX || p_stage == RDD::SHADER_STAGE_FRAGMENT) {
		char *q = wgsl_str;
		while ((q = strstr(q, "var<storage, read_write>")) != nullptr) {
			// "var<storage, read_write>" = 24 chars → "var<storage, read>      " = 24 chars
			memcpy(q, "var<storage, read>      ", 24);
			q += 24;
		}
	}

	// Chrome doesn't support the 'sized_binding_array' WGSL language feature.
	// Tint converts GLSL sampler arrays like "sampler2DArray tex[N]" to
	// "binding_array<texture_2d_array<f32>, N>" in WGSL. Fix: replace
	// "binding_array<T, N>" with just "T", and fix "varname[expr]" → "varname".
	// For N>1 (e.g. lightmap_textures[16]), this degrades to single-element
	// access — acceptable on web where multi-lightmap scenes are rare.
	if (strstr(wgsl_str, "binding_array<")) {
		String ws(wgsl_str);
		Vector<String> binding_array_vars;
		int64_t search_from = 0;
		while (true) {
			int64_t ba_pos = ws.find(": binding_array<", search_from);
			if (ba_pos == -1) {
				break;
			}
			int64_t inner_start = ba_pos + (int64_t)strlen(": binding_array<");
			int depth = 1;
			int64_t p = inner_start;
			int64_t ws_len = (int64_t)ws.length();
			while (p < ws_len && depth > 0) {
				char32_t c = ws[p];
				if (c == '<') {
					depth++;
				} else if (c == '>') {
					depth--;
				}
				p++;
			}
			// ws[inner_start .. p-2] = "TYPE, COUNT"
			String inner = ws.substr(inner_start, p - 1 - inner_start);
			int64_t last_comma = inner.rfind(",");
			if (last_comma == -1) {
				search_from = p;
				continue;
			}
			String type_part = inner.substr(0, last_comma).strip_edges();
			{
				// Extract variable name (identifier immediately before the ':')
				int64_t name_end = ba_pos;
				while (name_end > 0 && ws[name_end - 1] == ' ') {
					name_end--;
				}
				int64_t name_start = name_end;
				while (name_start > 0) {
					char32_t c = ws[name_start - 1];
					if (c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
						name_start--;
					} else {
						break;
					}
				}
				String var_name = ws.substr(name_start, name_end - name_start);
				if (!var_name.is_empty()) {
					binding_array_vars.push_back(var_name);
				}
				// Replace ": binding_array<TYPE, N>" with ": TYPE"
				String new_type = ": " + type_part;
				ws = ws.substr(0, ba_pos) + new_type + ws.substr(p);
				search_from = ba_pos + (int64_t)new_type.length();
			}
		}
		// Replace VAR_NAME[any_expr] with VAR_NAME for all unwrapped binding arrays.
		// Tint may use a variable index (e.g. varname[_e889]) not just varname[0].
		for (const String &var : binding_array_vars) {
			int64_t vlen = (int64_t)var.length();
			int64_t search_pos = 0;
			while (true) {
				String needle = var + "[";
				int64_t idx_pos = ws.find(needle, search_pos);
				if (idx_pos == -1) {
					break;
				}
				// Ensure 'var' is not a suffix of a longer identifier
				if (idx_pos > 0) {
					char32_t before = ws[idx_pos - 1];
					if (before == '_' || (before >= 'a' && before <= 'z') || (before >= 'A' && before <= 'Z') || (before >= '0' && before <= '9')) {
						search_pos = idx_pos + 1;
						continue;
					}
				}
				// Scan past the matching ']'
				int64_t p = idx_pos + vlen + 1; // skip var + '['
				int depth = 1;
				int64_t ws_len2 = (int64_t)ws.length();
				while (p < ws_len2 && depth > 0) {
					if (ws[p] == '[') {
						depth++;
					} else if (ws[p] == ']') {
						depth--;
					}
					p++;
				}
				ws = ws.substr(0, idx_pos) + var + ws.substr(p);
				search_pos = idx_pos + vlen;
			}
		}
		free(wgsl_str);
		CharString cs = ws.utf8();
		wgsl_str = (char *)malloc(cs.length() + 1);
		memcpy(wgsl_str, cs.get_data(), cs.length() + 1);
	}

	*r_wgsl = wgsl_str;
}

RDD::ShaderID RenderingDeviceDriverWebGPU::shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) {
	// ⚠ Tripwire. Every caller is gated to the render thread (RL-043, RL-063). A call from a pool
	// thread aborts the tab in emdawnwebgpu's getJsObject(), because a worker has no GPUDevice.
	// Fail the one shader in place of that: ShaderRD then compiles it again and makes it on the
	// render thread. That shader loses its bake, and the error says that a new caller exists.
	ERR_FAIL_COND_V_MSG(!Thread::is_main_thread(), ShaderID(), "WebGPU: shader_create_from_container() ran on a worker thread. Only the main thread has the GPUDevice (RL-043).");
	ERR_FAIL_COND_V(p_shader_container.is_null(), ShaderID());

	Ref<RenderingShaderContainerWebGPU> wg_container = p_shader_container;
	ERR_FAIL_COND_V(wg_container.is_null(), ShaderID());

	RenderingDeviceCommons::ShaderReflection shader_refl = p_shader_container->get_shader_reflection();

	WGShader *shader = new WGShader();
	shader->name = String(p_shader_container->shader_name.ptr());
	shader->push_constant_bind_group = wg_container->get_push_constant_bind_group();
	shader->push_constant_binding = wg_container->get_push_constant_binding();
	shader->push_constant_size = shader_refl.push_constant_size;

	print_verbose(vformat("WebGPU: shader_create_from_container '%s' (%d stages, push_const_size=%d)", shader->name, (int)p_shader_container->shaders.size(), (int)shader_refl.push_constant_size));

	String error_text;

	// Maps (set_index << 16 | binding) to the WGSL texture view dimension detected from Tint output.
	// Used so SAMPLER_WITH_TEXTURE and TEXTURE BGL entries get the correct viewDimension.
	HashMap<uint32_t, WGPUTextureViewDimension> wgsl_tex_dims;

	// Maps (set_index << 16 | binding) → true if the WGSL storage buffer is read-only (var<storage, read>),
	// false if read-write (var<storage, read_write>). Used to correctly set BGL buffer type for SSBOs.
	HashMap<uint32_t, bool> wgsl_ssbo_readonly;

	// Maps (set_index << 16 | binding) → the OR of the WGPUShaderStage bits whose WGSL
	// actually *references* that binding, as opposed to merely declaring it. Filled per
	// stage by the reference scan below and used to narrow sampler/texture BGL visibility.
	HashMap<uint32_t, uint32_t> wgsl_binding_stages;
	// False if no stage was scannable (unknown stage kinds), in which case visibility
	// falls back to the blanket mask rather than narrowing everything to nothing.
	bool wgsl_binding_use_scanned = false;

	// Maps (set_index << 16 | binding) → storage texture access mode detected from Tint WGSL output.
	// Tint emits: texture_storage_2d<format, write/read/read_write>. Used for IMAGE BGL entries.
	HashMap<uint32_t, WGPUStorageTextureAccess> wgsl_storage_tex_access;

	// Maps (set_index << 16 | binding) → storage texture format (from WGSL scan). Used for IMAGE BGL entries.
	HashMap<uint32_t, WGPUTextureFormat> wgsl_storage_tex_format;

	// Maps (set_index << 16 | binding) → true if Tint output has var<uniform> (e.g. for texture buffers).
	HashMap<uint32_t, bool> wgsl_is_uniform;

	// Maps (set_index << 16 | binding) → true if the WGSL has texture_depth_* at this binding.
	HashMap<uint32_t, bool> wgsl_is_depth_texture;

	// Maps (set_index << 16 | binding) → true if the WGSL has sampler_comparison at this binding.
	HashMap<uint32_t, bool> wgsl_is_comparison_sampler;

	// Maps (set_index << 16 | binding) → true if the WGSL has texture_multisampled_*
	// or texture_depth_multisampled_* at this binding. Used so BGL entries set
	// texture.multisampled=true to match sampler2DMS (GLSL) bindings.
	HashMap<uint32_t, bool> wgsl_is_multisampled_texture;
	// Texture bindings the WGSL declares, and whether any of them is statically paired
	// with a sampler. Absent means "not a sampled-texture declaration"; false means the
	// binding is only ever texel-fetched, which lets the BGL entry widen to
	// unfilterable-float and accept a depth format (see _wgsl_texture_is_sampled).
	HashMap<uint32_t, bool> wgsl_texture_sampled;

	// Read-write storage texture splits: maps (set << 16 | write_binding) → shadow_read_binding.
	// Populated when readonly-and-readwrite-storage-textures is unavailable.
	HashMap<uint32_t, uint32_t> wgsl_rw_storage_splits;

	// Read-only storage texture → sampled texture conversions.
	// Set of (set << 16 | binding) keys for read-only storage textures converted to texture_2d.
	HashSet<uint32_t> wgsl_read_storage_to_sampled;

	// --- Baked WGSL (shader baker step 2) ---
	// All-or-nothing per shader: use baked WGSL only when every stage decompresses,
	// so the BGLs and modules always come from textually consistent WGSL (RL-027)
	// and constants are never silently frozen on a subset of stages. Any failure
	// falls back to live translation from the container's SPIR-V for all stages.
	Vector<RenderingShaderContainer::Shader> &stage_shaders = p_shader_container->shaders;
	LocalVector<char *> baked_wgsl;
	bool use_baked_wgsl = wg_container->has_baked_wgsl();
	if (!use_baked_wgsl) {
		// Counted once per SHADER, matching the print_verbose evidence line below.
		_cgperf.count(CGPerfChannel::C_BAKED_WGSL_MISS);
	}
	if (use_baked_wgsl) {
		baked_wgsl.resize(stage_shaders.size());
		for (int i = 0; i < stage_shaders.size(); i++) {
			baked_wgsl[i] = wg_container->get_stage_wgsl_alloc(i);
			if (baked_wgsl[i] == nullptr) {
				use_baked_wgsl = false;
			}
		}
		if (!use_baked_wgsl) {
			// The decompress-failure downgrade: the flag was set, the bake is not
			// usable, and the runtime pays Tint anyway. Counted as a miss.
			_cgperf.count(CGPerfChannel::C_BAKED_WGSL_MISS);
			WARN_PRINT(vformat("WebGPU: shader '%s' has a baked WGSL flag but a stage failed to decompress; translating live instead.", shader->name));
			for (uint32_t i = 0; i < baked_wgsl.size(); i++) {
				free(baked_wgsl[i]);
				baked_wgsl[i] = nullptr;
			}
		} else {
			// Countable evidence line for the bake gate: a fully baked project
			// must log one of these per shader and zero tint_translations. The
			// counter is the release-visible form of the same evidence —
			// print_verbose only reaches a --verbose run.
			_cgperf.count(CGPerfChannel::C_BAKED_WGSL_HIT);
			print_verbose(vformat("WebGPU: shader '%s' using baked WGSL (%d stages).", shader->name, (int)stage_shaders.size()));
		}
	}
	// Carried onto the shader so every pipeline built from it can report which
	// side of the baked/unbaked A/B its compile record belongs to.
	shader->used_baked_wgsl = use_baked_wgsl;

	// --- Create one WGPUShaderModule per stage ---
	bool detected_override_declarations = false;
	for (int i = 0; i < stage_shaders.size(); i++) {
		const RenderingShaderContainer::Shader &s = stage_shaders[i];

		// WGShader's stage arrays hold the classic pipeline stages only; the 4.7
		// raytracing stages (SHADER_STAGE_RAYGEN and up) would index past them, and
		// has_feature() reports raytracing unsupported — review-ledger RL-045.
		if ((uint32_t)s.shader_stage >= WGShader::STAGE_SLOTS) {
			error_text = vformat("WebGPU: unsupported shader stage %d.", (int)s.shader_stage);
			break;
		}

		// The code_compressed_bytes holds raw SPIR-V (no compression — code_decompressed_size == 0).
		const PackedByteArray &spv_bytes = s.code_compressed_bytes;
		if (spv_bytes.is_empty()) {
			// ⚠ A WGSL-only container (FLAG_WGSL_ONLY) deliberately ships no SPIR-V: its
			// baked WGSL is the whole shader. Empty is then correct, and `use_baked_wgsl`
			// must be true — if the baked text failed to decompress above, this container
			// has nothing left to fall back to and the shader cannot be created at all.
			if (!use_baked_wgsl) {
				error_text = wg_container->is_wgsl_only()
						? "WebGPU: a WGSL-only shader container's baked WGSL could not be used, and it carries no SPIR-V to fall back to."
						: "WebGPU: empty SPIR-V for shader stage.";
				break;
			}
		} else if (spv_bytes.size() % 4 != 0) {
			error_text = "WebGPU: SPIR-V size must be a multiple of 4.";
			break;
		}

		// Store raw SPIR-V for potential re-conversion with specialization constants.
		// ⚠ Empty for a WGSL-only container. Its only consumer is
		// _create_module_with_spec_constants, guarded by an is_empty() check at each of
		// its three call sites — and a baked shader never reaches that path anyway,
		// because `--overrides` WGSL sets has_override_declarations and specialization
		// becomes WGPUConstantEntry values at pipeline creation.
		shader->stage_spirv[(int)s.shader_stage] = spv_bytes;

		// emdawnwebgpu does NOT support WGPUShaderSourceSPIRV — it's a thin wrapper
		// around the browser's WebGPU API which only accepts WGSL.
		// Baked containers carry export-time WGSL (override-constant form), which
		// skips the preprocess+Tint translation entirely; otherwise we convert
		// SPIR-V → WGSL at runtime using Tint (C++, linked directly).
		// Many shader stages share SPIR-V bytes; _spv_to_wgsl_cached looks up a
		// process-lifetime cache before invoking Tint (see helper definition).
		//
		// ⚠ The translation clock starts HERE, not at the createShaderModule call
		// ~500 lines below. Everything between the two — Tint, the common WGSL
		// passes, the read_write storage split, the read-storage-to-sampled
		// rewrite and the depth-sample rewrite — is synchronous render-thread work
		// that the compile record used to omit entirely. Baked WGSL skips only the
		// Tint half, so a baked record reports a near-zero (not exactly zero)
		// translate_ms: the shared rewrites still run over the baked text.
		const double _translate_t0 = _cgperf_now_ms();
		char *wgsl_str;
		if (use_baked_wgsl) {
			wgsl_str = baked_wgsl[i];
			baked_wgsl[i] = nullptr; // Ownership moves to the malloc'd-string pipeline below.
		} else {
			wgsl_str = _spv_to_wgsl_cached(spv_bytes.ptr(), (int)spv_bytes.size(), _runtime_overrides_enabled);
		}

		if (wgsl_str == nullptr) {
			error_text = vformat("WebGPU: SPIR-V→WGSL conversion failed for stage %d.", (int)s.shader_stage);
			break;
		}

		_apply_common_wgsl_passes(&wgsl_str, (ShaderStage)s.shader_stage);

		// Split read_write storage textures into separate write + read (shadow) bindings
		// wherever `read_write` cannot be expressed. Safari rejects read_write storage
		// texture access at BGL validation, and even where the language feature is present
		// the access mode is confined to r32float/r32uint/r32sint — so this is decided per
		// declaration, on the format, not once on the capability.
		// The shadow read binding uses the odd slot (B+1) which is free for IMAGE
		// types due to preprocessing's binding doubling (even=resource, odd=sampler for combined).
		//
		// ⚠ The split is lossy and always has been: the shadow texture is never refreshed
		// for a GPU-produced texture (uniform_set_create declines the copy explicitly, and
		// the only refresh sites are CPU upload paths), so the read half returns zeros. It
		// is a way to keep a pipeline valid, not a way to keep it correct.
		if (strstr(wgsl_str, "read_write>")) {
			struct RWSplitInfo {
				uint32_t grp, bnd;
				String var_name, dim_type, fmt;
			};
			LocalVector<RWSplitInfo> rw_infos;

			// Scan for texture_storage_*<fmt,read_write> declarations.
			{
				const char *p = wgsl_str;
				while ((p = strstr(p, "@group(")) != nullptr) {
					unsigned int grp = 0, bnd = 0;
					if (!parse_group_binding(p, grp, bnd)) {
						p++;
						continue;
					}
					const char *semi = strchr(p, ';');
					if (!semi) {
						p++;
						continue;
					}
					const char *rw = strstr(p, "read_write>");
					if (!rw || rw >= semi) {
						p = semi;
						continue;
					}
					const char *ts = strstr(p, "texture_storage_");
					if (!ts || ts >= semi) {
						p = semi;
						continue;
					}
					// Variable name: "var NAME:"
					const char *vp = strstr(p, "var ");
					if (!vp || vp > ts) {
						p = semi;
						continue;
					}
					vp += 4;
					const char *colon = strchr(vp, ':');
					if (!colon || colon > ts) {
						p = semi;
						continue;
					}
					const char *ne = colon;
					while (ne > vp && (*(ne - 1) == ' ' || *(ne - 1) == '\t')) {
						ne--;
					}
					if (ne <= vp) {
						p = semi;
						continue;
					}
					// Dim type: texture_storage_Xd
					const char *lt = strchr(ts, '<');
					if (!lt || lt > rw) {
						p = semi;
						continue;
					}
					// Format: between < and , before read_write
					const char *comma = strchr(lt + 1, ',');
					if (!comma || comma >= rw) {
						p = semi;
						continue;
					}
					int fmt_len = (int)(comma - lt - 1);
					if (fmt_len <= 0 || fmt_len >= 64) {
						p = semi;
						continue;
					}

					RWSplitInfo info;
					info.grp = grp;
					info.bnd = bnd;
					{
						char buf[256];
						int len = (int)(ne - vp);
						if (len > 255) {
							len = 255;
						}
						memcpy(buf, vp, len);
						buf[len] = '\0';
						info.var_name = buf;
					}
					{
						char buf[256];
						int len = (int)(lt - ts);
						if (len > 255) {
							len = 255;
						}
						memcpy(buf, ts, len);
						buf[len] = '\0';
						info.dim_type = buf;
					}
					{
						char buf[64];
						if (fmt_len > 63) {
							fmt_len = 63;
						}
						memcpy(buf, lt + 1, fmt_len);
						buf[fmt_len] = '\0';
						info.fmt = String(buf).strip_edges();
					}
					// Leave the declaration alone when read_write is legal for it — the
					// shader then reads the live texture instead of a stale shadow.
					if (has_rw_storage_textures && _wgsl_storage_format_supports_read_write(info.fmt)) {
						p = semi;
						continue;
					}
					rw_infos.push_back(info);
					p = semi;
				}
			}

			if (rw_infos.size() > 0) {
				String ws(wgsl_str);
				for (const RWSplitInfo &info : rw_infos) {
					uint32_t shadow_bnd = info.bnd + 1;
					String shadow_name = info.var_name + "_rw_in";

					// 1. Replace read_write with write in the declaration.
					ws = ws.replace(
							info.dim_type + "<" + info.fmt + ",read_write>",
							info.dim_type + "<" + info.fmt + ",write>");
					ws = ws.replace(
							info.dim_type + "<" + info.fmt + ", read_write>",
							info.dim_type + "<" + info.fmt + ", write>");

					// 2. Insert shadow read binding as a sampled texture (not storage).
					// ReadOnly storage textures require the readonly-and-readwrite-storage-textures
					// feature which Firefox lacks. A regular sampled texture works everywhere.
					String write_pat = info.dim_type + "<" + info.fmt + ",write>;";
					int64_t wt_pos = ws.find(write_pat);
					if (wt_pos == -1) {
						write_pat = info.dim_type + "<" + info.fmt + ", write>;";
						wt_pos = ws.find(write_pat);
					}
					if (wt_pos != -1) {
						int64_t insert_pos = wt_pos + write_pat.length();
						// Map texture_storage_Xd → texture_Xd and determine component type.
						String sampled_dim = info.dim_type.replace("texture_storage_", "texture_");
						String comp_type = "f32";
						if (info.fmt.find("uint") != -1) {
							comp_type = "u32";
						} else if (info.fmt.find("sint") != -1) {
							comp_type = "i32";
						}
						String shadow_decl = "\n@group(" + itos(info.grp) + ") @binding(" + itos(shadow_bnd) + ") \nvar " + shadow_name + ": " + sampled_dim + "<" + comp_type + ">;";
						ws = ws.substr(0, insert_pos) + shadow_decl + ws.substr(insert_pos);
					}

					// 3. Redirect textureLoad to the shadow (not textureStore).
					ws = ws.replace("textureLoad(" + info.var_name + ",", "textureLoad(" + shadow_name + ",");
					ws = ws.replace("textureLoad(" + info.var_name + ")", "textureLoad(" + shadow_name + ")");

					// 4. Sampled textures need a mip level parameter in textureLoad.
					// textureLoad(shadow, coords) → textureLoad(shadow, coords, 0)
					{
						String search = "textureLoad(" + shadow_name;
						int64_t pos = 0;
						while ((pos = ws.find(search, pos)) != -1) {
							int64_t paren_start = pos + String("textureLoad").length();
							int depth = 0;
							int64_t insert_mip = -1;
							for (int64_t k = paren_start; k < ws.length(); k++) {
								if (ws[k] == '(') {
									depth++;
								} else if (ws[k] == ')') {
									depth--;
									if (depth == 0) {
										insert_mip = k;
										break;
									}
								}
							}
							if (insert_mip != -1) {
								ws = ws.substr(0, insert_mip) + ", 0" + ws.substr(insert_mip);
								pos = insert_mip + 3;
							} else {
								pos += search.length();
							}
						}
					}

					// Record the split for BGL/bind-group creation.
					uint32_t key = ((uint32_t)info.grp << 16) | info.bnd;
					wgsl_rw_storage_splits[key] = shadow_bnd;
				}
				// ⚠ WARN, not WEBGPU_DIAG. WEBGPU_DIAG compiles to ((void)0) in every normal
				// build, so this transform — which silently turns a read_write texture into
				// one that reads zeros — announced itself only in a diagnostic build nobody
				// ships. That is how WA-01's jump-flood outline read an empty buffer on every
				// pass with nothing in the console to say so.
				WARN_PRINT_ONCE(vformat("WebGPU: shader '%s' has %d read_write storage texture(s) this device cannot express; each was split into a write binding plus a shadow read binding. WARNING: the shadow is never refreshed from a GPU-produced texture, so the read half returns zeros.",
						shader->name, (int)rw_infos.size()));
				WEBGPU_DIAG({ console.log('[RW-SPLIT] Split ' + $0 + ' read_write storage texture(s)'); }, (int)rw_infos.size());
				print_verbose("WebGPU rw_storage split WGSL:\n" + ws);

				free(wgsl_str);
				CharString cs = ws.utf8();
				wgsl_str = (char *)malloc(cs.length() + 1);
				memcpy(wgsl_str, cs.get_data(), cs.length() + 1);
			}
		}

		// When readonly-and-readwrite-storage-textures is not available, convert
		// read-only storage textures to sampled textures. Firefox/wgpu rejects
		// texture_storage_*<fmt, read> without the feature.
		if (!has_rw_storage_textures && (strstr(wgsl_str, ", read>") || strstr(wgsl_str, ",read>"))) {
			struct ReadOnlyInfo {
				uint32_t grp, bnd;
				String var_name, dim_type, fmt;
			};
			LocalVector<ReadOnlyInfo> ro_infos;

			// Scan for texture_storage_*<fmt, read> declarations.
			{
				const char *p = wgsl_str;
				while ((p = strstr(p, "@group(")) != nullptr) {
					unsigned int grp = 0, bnd = 0;
					if (!parse_group_binding(p, grp, bnd)) {
						p++;
						continue;
					}
					const char *semi = strchr(p, ';');
					if (!semi) {
						p++;
						continue;
					}
					// Look for ", read>" or ",read>" but NOT "read_write>"
					const char *rd = strstr(p, ",read>");
					if (!rd || rd >= semi) {
						rd = strstr(p, ", read>");
					}
					if (!rd || rd >= semi) {
						p = semi;
						continue;
					}
					// Make sure it's not read_write (already handled above).
					if (rd > wgsl_str && *(rd - 1) == '_') {
						p = semi;
						continue;
					} // part of "read_write"
					// Check for "read_write>" pattern — skip if found.
					const char *rw_check = strstr(p, "read_write>");
					if (rw_check && rw_check < semi && rw_check < rd) {
						p = semi;
						continue;
					}

					const char *ts = strstr(p, "texture_storage_");
					if (!ts || ts >= semi) {
						p = semi;
						continue;
					}
					// Variable name: "var NAME:"
					const char *vp = strstr(p, "var ");
					if (!vp || vp > ts) {
						p = semi;
						continue;
					}
					vp += 4;
					const char *colon = strchr(vp, ':');
					if (!colon || colon > ts) {
						p = semi;
						continue;
					}
					const char *ne = colon;
					while (ne > vp && (*(ne - 1) == ' ' || *(ne - 1) == '\t')) {
						ne--;
					}
					if (ne <= vp) {
						p = semi;
						continue;
					}
					// Dim type: texture_storage_Xd
					const char *lt = strchr(ts, '<');
					if (!lt || lt > rd) {
						p = semi;
						continue;
					}
					// Format: between < and , before read
					// Note: rd points to ",read>" (includes comma) so comma == rd is expected.
					// Use > not >= so the format-access separator comma is correctly accepted.
					const char *comma = strchr(lt + 1, ',');
					if (!comma || comma > rd) {
						p = semi;
						continue;
					}
					int fmt_len = (int)(comma - lt - 1);
					if (fmt_len <= 0 || fmt_len >= 64) {
						p = semi;
						continue;
					}

					ReadOnlyInfo info;
					info.grp = grp;
					info.bnd = bnd;
					{
						char buf[256];
						int len = (int)(ne - vp);
						if (len > 255) {
							len = 255;
						}
						memcpy(buf, vp, len);
						buf[len] = '\0';
						info.var_name = buf;
					}
					{
						char buf[256];
						int len = (int)(lt - ts);
						if (len > 255) {
							len = 255;
						}
						memcpy(buf, ts, len);
						buf[len] = '\0';
						info.dim_type = buf;
					}
					{
						char buf[64];
						if (fmt_len > 63) {
							fmt_len = 63;
						}
						memcpy(buf, lt + 1, fmt_len);
						buf[fmt_len] = '\0';
						info.fmt = String(buf).strip_edges();
					}
					ro_infos.push_back(info);
					p = semi;
				}
			}

			if (ro_infos.size() > 0) {
				String ws(wgsl_str);
				for (const ReadOnlyInfo &info : ro_infos) {
					// Map texture_storage_Xd → texture_Xd and determine component type.
					String sampled_dim = info.dim_type.replace("texture_storage_", "texture_");
					String comp_type = "f32";
					if (info.fmt.find("uint") != -1) {
						comp_type = "u32";
					} else if (info.fmt.find("sint") != -1) {
						comp_type = "i32";
					}

					// Replace the full declaration:
					//   texture_storage_Xd<fmt, read> → texture_Xd<comp_type>
					// Try both spacing variants.
					String old_decl = info.dim_type + "<" + info.fmt + ", read>";
					String new_decl = sampled_dim + "<" + comp_type + ">";
					ws = ws.replace(old_decl, new_decl);
					old_decl = info.dim_type + "<" + info.fmt + ",read>";
					ws = ws.replace(old_decl, new_decl);

					// Add mip level parameter to textureLoad calls for this variable.
					// textureLoad(var, coords) → textureLoad(var, coords, 0)
					{
						String search = "textureLoad(" + info.var_name;
						int64_t pos = 0;
						while ((pos = ws.find(search, pos)) != -1) {
							int64_t paren_start = pos + String("textureLoad").length();
							int depth = 0;
							int64_t insert_mip = -1;
							for (int64_t k = paren_start; k < ws.length(); k++) {
								if (ws[k] == '(') {
									depth++;
								} else if (ws[k] == ')') {
									depth--;
									if (depth == 0) {
										insert_mip = k;
										break;
									}
								}
							}
							if (insert_mip != -1) {
								ws = ws.substr(0, insert_mip) + ", 0" + ws.substr(insert_mip);
								pos = insert_mip + 3;
							} else {
								pos += search.length();
							}
						}
					}

					// Record the conversion for BGL creation and populate the
					// format map so the BGL entry gets the correct sample type.
					// The WGSL declaration is about to be removed, so the later
					// format-scanning pass won't find it — we must record it now.
					uint32_t key = ((uint32_t)info.grp << 16) | info.bnd;
					wgsl_read_storage_to_sampled.insert(key);
					{
						WGPUTextureFormat tf = WGPUTextureFormat_RGBA8Unorm; // fallback
						if (info.fmt == "rgba8unorm") {
							tf = WGPUTextureFormat_RGBA8Unorm;
						} else if (info.fmt == "rgba8snorm") {
							tf = WGPUTextureFormat_RGBA8Snorm;
						} else if (info.fmt == "rgba8uint") {
							tf = WGPUTextureFormat_RGBA8Uint;
						} else if (info.fmt == "rgba8sint") {
							tf = WGPUTextureFormat_RGBA8Sint;
						} else if (info.fmt == "rgba16float") {
							tf = WGPUTextureFormat_RGBA16Float;
						} else if (info.fmt == "rgba16uint") {
							tf = WGPUTextureFormat_RGBA16Uint;
						} else if (info.fmt == "rgba16sint") {
							tf = WGPUTextureFormat_RGBA16Sint;
						} else if (info.fmt == "rgba32float") {
							tf = WGPUTextureFormat_RGBA32Float;
						} else if (info.fmt == "rgba32uint") {
							tf = WGPUTextureFormat_RGBA32Uint;
						} else if (info.fmt == "rgba32sint") {
							tf = WGPUTextureFormat_RGBA32Sint;
						} else if (info.fmt == "rg32float") {
							tf = WGPUTextureFormat_RG32Float;
						} else if (info.fmt == "rg32uint") {
							tf = WGPUTextureFormat_RG32Uint;
						} else if (info.fmt == "rg32sint") {
							tf = WGPUTextureFormat_RG32Sint;
						} else if (info.fmt == "r32float") {
							tf = WGPUTextureFormat_R32Float;
						} else if (info.fmt == "r32uint") {
							tf = WGPUTextureFormat_R32Uint;
						} else if (info.fmt == "r32sint") {
							tf = WGPUTextureFormat_R32Sint;
						} else if (info.fmt == "r8unorm") {
							tf = WGPUTextureFormat_R8Unorm;
						} else if (info.fmt == "r8snorm") {
							tf = WGPUTextureFormat_R8Snorm;
						} else if (info.fmt == "r8uint") {
							tf = WGPUTextureFormat_R8Uint;
						} else if (info.fmt == "r8sint") {
							tf = WGPUTextureFormat_R8Sint;
						} else if (info.fmt == "rg8unorm") {
							tf = WGPUTextureFormat_RG8Unorm;
						} else if (info.fmt == "rg8snorm") {
							tf = WGPUTextureFormat_RG8Snorm;
						} else if (info.fmt == "rg8uint") {
							tf = WGPUTextureFormat_RG8Uint;
						} else if (info.fmt == "rg8sint") {
							tf = WGPUTextureFormat_RG8Sint;
						} else if (info.fmt == "bgra8unorm") {
							tf = WGPUTextureFormat_BGRA8Unorm;
						}
						wgsl_storage_tex_format[key] = tf;
					}
				}
				WEBGPU_DIAG({ console.log('[READ-CONVERT] Converted ' + $0 + ' read-only storage texture(s) to sampled'); }, (int)ro_infos.size());
				print_verbose("WebGPU read_storage→sampled WGSL:\n" + ws);

				free(wgsl_str);
				CharString cs = ws.utf8();
				wgsl_str = (char *)malloc(cs.length() + 1);
				memcpy(wgsl_str, cs.get_data(), cs.length() + 1);
			}
		}

		_rewrite_depth_texture_samples(&wgsl_str);

		// End of the translation window opened at the top of this stage's block.
		const double _translate_ms = _cgperf_now_ms() - _translate_t0;

		WGPUShaderSourceWGSL wgsl_source = {};
		wgsl_source.chain.sType = WGPUSType_ShaderSourceWGSL;
		wgsl_source.code = WGPUStringView{ wgsl_str, WGPU_STRLEN };

		WGPUShaderModuleDescriptor mod_desc = {};
		mod_desc.nextInChain = (WGPUChainedStruct *)&wgsl_source;

		// Label the module so Dawn error messages (and JS-side patch logs) identify it.
		String _mod_label = "mod:" + shader->name + ":stg" + itos((int)s.shader_stage);
		CharString _mod_label_cs = _mod_label.utf8();
		mod_desc.label = { _mod_label_cs.get_data(), WGPU_STRLEN };

		const double _mod_t0 = _cgperf_now_ms();
		WGPUShaderModule mod = wgpuDeviceCreateShaderModule(device, &mod_desc);
		_cgperf.count(CGPerfChannel::C_SHADER_MODULES_CREATED);
		_cgperf_push_compile("module", _mod_label_cs.get_data(), _mod_t0, _cgperf_now_ms() - _mod_t0, _translate_ms, use_baked_wgsl, frames_drawn);

		// Scan WGSL for texture dimension declarations so the BGL uses the right viewDimension.
		// Tint format: "@group(G) @binding(B) var NAME: texture_TYPE<...>;"
		// Also detects sampler / sampler_comparison types.
		{
			const char *p = wgsl_str;
			while ((p = strstr(p, "@group(")) != nullptr) {
				unsigned int grp = 0, bnd = 0;
				if (parse_group_binding(p, grp, bnd)) {
					// Find the ':' that separates the variable name from the type.
					// This avoids matching "sampler" in variable names like "shadow_sampler".
					const char *colon = strchr(p, ':');
					const char *semi = strchr(p, ';');
					if (!semi) {
						p++;
						continue;
					}
					const char *type_start = colon && colon < semi ? colon + 1 : p;
					const char *limit = semi; // scan up to the semicolon

					const char *fwd = type_start;
					const char *tp = nullptr;
					const char *sp = nullptr; // sampler type position
					while (fwd < limit && *fwd) {
						if (!tp && strncmp(fwd, "texture_", 8) == 0) {
							tp = fwd;
							break;
						}
						if (!sp && strncmp(fwd, "sampler_comparison", 18) == 0) {
							sp = fwd;
							break;
						}
						if (!sp && strncmp(fwd, "sampler", 7) == 0 && fwd[7] != '_') {
							sp = fwd;
							break;
						}
						fwd++;
					}
					// Check for comparison sampler (sampler_comparison type).
					if (sp && strncmp(sp, "sampler_comparison", 18) == 0) {
						uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
						wgsl_is_comparison_sampler[key] = true;
					}
					if (tp) {
						WGPUTextureViewDimension dim = WGPUTextureViewDimension_Undefined;
						// Multisampled variants first (must precede plain texture_2d / texture_depth_2d).
						if (strncmp(tp, "texture_depth_multisampled_2d", 29) == 0) {
							dim = WGPUTextureViewDimension_2D;
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_is_multisampled_texture[key] = true;
						} else if (strncmp(tp, "texture_multisampled_2d", 23) == 0) {
							dim = WGPUTextureViewDimension_2D;
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_is_multisampled_texture[key] = true;
						} else if (strncmp(tp, "texture_depth_2d_array", 22) == 0) {
							dim = WGPUTextureViewDimension_2DArray;
						} else if (strncmp(tp, "texture_depth_cube_array", 24) == 0) {
							dim = WGPUTextureViewDimension_CubeArray;
						} else if (strncmp(tp, "texture_depth_cube", 18) == 0) {
							dim = WGPUTextureViewDimension_Cube;
						} else if (strncmp(tp, "texture_depth_2d", 16) == 0) {
							dim = WGPUTextureViewDimension_2D;
						} else if (strncmp(tp, "texture_2d_array", 16) == 0) {
							dim = WGPUTextureViewDimension_2DArray;
						} else if (strncmp(tp, "texture_cube_array", 18) == 0) {
							dim = WGPUTextureViewDimension_CubeArray;
						} else if (strncmp(tp, "texture_cube", 12) == 0) {
							dim = WGPUTextureViewDimension_Cube;
						} else if (strncmp(tp, "texture_3d", 10) == 0) {
							dim = WGPUTextureViewDimension_3D;
						} else if (strncmp(tp, "texture_2d", 10) == 0) {
							dim = WGPUTextureViewDimension_2D;
						} else if (strncmp(tp, "texture_1d", 10) == 0) {
							dim = WGPUTextureViewDimension_1D;
						} else if (strncmp(tp, "texture_storage_2d_array", 24) == 0) {
							dim = WGPUTextureViewDimension_2DArray;
						} else if (strncmp(tp, "texture_storage_cube_array", 26) == 0) {
							dim = WGPUTextureViewDimension_CubeArray;
						} else if (strncmp(tp, "texture_storage_2d", 18) == 0) {
							dim = WGPUTextureViewDimension_2D;
						} else if (strncmp(tp, "texture_storage_3d", 18) == 0) {
							dim = WGPUTextureViewDimension_3D;
						}
						if (dim != WGPUTextureViewDimension_Undefined) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							if (!wgsl_tex_dims.has(key)) {
								wgsl_tex_dims[key] = dim;
							} else if (wgsl_tex_dims[key] != dim) {
								// Different stages have different types for the same binding — use the later stage value.
								wgsl_tex_dims[key] = dim;
							}
						}
						// Check if this is a depth texture (texture_depth_*).
						if (tp && strncmp(tp, "texture_depth_", 14) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_is_depth_texture[key] = true;
						}
						// Record whether any sampler is statically paired with this
						// texture, so a binding that is only ever texel-fetched can be
						// declared unfilterable-float and accept a depth format.
						// Storage textures have no sample type and are skipped.
						if (colon && colon < semi && strncmp(tp, "texture_storage_", 16) != 0) {
							// The variable name is the identifier just before the colon.
							const char *name_end = colon;
							while (name_end > p && (name_end[-1] == ' ' || name_end[-1] == '\t')) {
								name_end--;
							}
							const char *name_start = name_end;
							while (name_start > p && _is_wgsl_ident_char(name_start[-1])) {
								name_start--;
							}
							if (name_end > name_start) {
								const String var_name = String::utf8(name_start, (int)(name_end - name_start));
								const CharString var_name_cs = var_name.utf8();
								const bool sampled = _wgsl_texture_is_sampled(wgsl_str, var_name_cs.get_data());
								uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
								// One stage sampling it is enough — never downgrade.
								if (!wgsl_texture_sampled.has(key) || sampled) {
									wgsl_texture_sampled[key] = sampled;
								}
							}
						}
					}
				}
				p++;
			}
		}

		// Record which bindings this stage's WGSL actually *references*, so BGL entries
		// can carry per-stage visibility instead of a blanket Vertex|Fragment mask.
		// WebGPU caps samplers at 16 per shader stage and counts every BGL entry that is
		// visible to that stage whether the shader reads it or not — and forward-mobile
		// declares 18 (16 at 4.6.2, plus the two area-light LTC LUTs 4.7.1 added) while
		// its vertex stage references none of them. See _wgsl_binding_is_referenced.
		{
			WGPUShaderStage current_wgpu_stage = WGPUShaderStage_None;
			if (s.shader_stage == RDD::SHADER_STAGE_VERTEX) {
				current_wgpu_stage = WGPUShaderStage_Vertex;
			} else if (s.shader_stage == RDD::SHADER_STAGE_FRAGMENT) {
				current_wgpu_stage = WGPUShaderStage_Fragment;
			} else if (s.shader_stage == RDD::SHADER_STAGE_COMPUTE) {
				current_wgpu_stage = WGPUShaderStage_Compute;
			}

			if (current_wgpu_stage != WGPUShaderStage_None) {
				wgsl_binding_use_scanned = true;
				const char *p = wgsl_str;
				while ((p = strstr(p, "@group(")) != nullptr) {
					unsigned int grp = 0, bnd = 0;
					if (parse_group_binding(p, grp, bnd) && _wgsl_binding_is_referenced(wgsl_str, p)) {
						uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
						uint32_t prev = wgsl_binding_stages.has(key) ? wgsl_binding_stages[key] : 0u;
						wgsl_binding_stages[key] = prev | (uint32_t)current_wgpu_stage;
					}
					p++;
				}
			}
		}

		// Scan WGSL for storage buffer access modes and uniform bindings.
		// Tint actual output formats:
		//   - Read-write: "var<storage, read_write>"  (space after comma)
		//   - Read-only:  "var<storage>"              (NO access modifier — Tint omits "read" for LOAD-only)
		{
			const char *p = wgsl_str;
			while ((p = strstr(p, "@group(")) != nullptr) {
				unsigned int grp = 0, bnd = 0;
				if (parse_group_binding(p, grp, bnd)) {
					const char *fwd = p;
					const char *limit = fwd + 256;
					while (fwd < limit && *fwd && *fwd != ';') {
						if (strncmp(fwd, "var<storage, read_write>", 24) == 0 ||
								strncmp(fwd, "var<storage,read_write>", 23) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_ssbo_readonly[key] = false;
							break;
						} else if (strncmp(fwd, "var<storage, read>", 18) == 0 ||
								strncmp(fwd, "var<storage,read>", 17) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_ssbo_readonly[key] = true;
							break;
						} else if (strncmp(fwd, "var<storage>", 12) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_ssbo_readonly[key] = true;
							break;
						} else if (strncmp(fwd, "var<uniform", 11) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_is_uniform[key] = true;
							break;
						}
						fwd++;
					}
				}
				p++;
			}
		}

		// Scan WGSL for storage texture access mode and format.
		// Tint format: "@group(G) @binding(B) var name: texture_storage_*<format, access>;"
		{
			const char *p = wgsl_str;
			while ((p = strstr(p, "@group(")) != nullptr) {
				unsigned int grp = 0, bnd = 0;
				if (parse_group_binding(p, grp, bnd)) {
					const char *fwd = p;
					const char *limit = fwd + 300;
					while (fwd < limit && *fwd && *fwd != ';') {
						if (strncmp(fwd, "texture_storage_", 16) == 0) {
							const char *lt = strchr(fwd, '<');
							if (lt && lt < limit) {
								// Extract format (between < and ,)
								const char *comma = strchr(lt + 1, ',');
								if (comma && comma < limit) {
									uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
									// Parse format name
									const char *fmt = lt + 1;
									WGPUTextureFormat tf = WGPUTextureFormat_RGBA8Unorm; // fallback
									if (strncmp(fmt, "rgba8unorm,", 11) == 0) {
										tf = WGPUTextureFormat_RGBA8Unorm;
									} else if (strncmp(fmt, "rgba8snorm,", 11) == 0) {
										tf = WGPUTextureFormat_RGBA8Snorm;
									} else if (strncmp(fmt, "rgba8uint,", 10) == 0) {
										tf = WGPUTextureFormat_RGBA8Uint;
									} else if (strncmp(fmt, "rgba8sint,", 10) == 0) {
										tf = WGPUTextureFormat_RGBA8Sint;
									} else if (strncmp(fmt, "rgba16float,", 12) == 0) {
										tf = WGPUTextureFormat_RGBA16Float;
									} else if (strncmp(fmt, "rgba16uint,", 11) == 0) {
										tf = WGPUTextureFormat_RGBA16Uint;
									} else if (strncmp(fmt, "rgba16sint,", 11) == 0) {
										tf = WGPUTextureFormat_RGBA16Sint;
									} else if (strncmp(fmt, "rgba32float,", 12) == 0) {
										tf = WGPUTextureFormat_RGBA32Float;
									} else if (strncmp(fmt, "rgba32uint,", 11) == 0) {
										tf = WGPUTextureFormat_RGBA32Uint;
									} else if (strncmp(fmt, "rgba32sint,", 11) == 0) {
										tf = WGPUTextureFormat_RGBA32Sint;
									} else if (strncmp(fmt, "rg32float,", 10) == 0) {
										tf = WGPUTextureFormat_RG32Float;
									} else if (strncmp(fmt, "rg32uint,", 9) == 0) {
										tf = WGPUTextureFormat_RG32Uint;
									} else if (strncmp(fmt, "rg32sint,", 9) == 0) {
										tf = WGPUTextureFormat_RG32Sint;
									} else if (strncmp(fmt, "r32float,", 9) == 0) {
										tf = WGPUTextureFormat_R32Float;
									} else if (strncmp(fmt, "r32uint,", 8) == 0) {
										tf = WGPUTextureFormat_R32Uint;
									} else if (strncmp(fmt, "r32sint,", 8) == 0) {
										tf = WGPUTextureFormat_R32Sint;
									} else if (strncmp(fmt, "r16float,", 9) == 0) {
										tf = WGPUTextureFormat_R16Float;
									} else if (strncmp(fmt, "r16uint,", 8) == 0) {
										tf = WGPUTextureFormat_R16Uint;
									} else if (strncmp(fmt, "r16sint,", 8) == 0) {
										tf = WGPUTextureFormat_R16Sint;
									} else if (strncmp(fmt, "r16snorm,", 9) == 0) {
										tf = WGPUTextureFormat_R16Float; // Fallback
									} else if (strncmp(fmt, "r16unorm,", 9) == 0) {
										tf = WGPUTextureFormat_R16Float; // Fallback
									} else if (strncmp(fmt, "r8unorm,", 8) == 0) {
										tf = WGPUTextureFormat_R8Unorm;
									} else if (strncmp(fmt, "r8snorm,", 8) == 0) {
										tf = WGPUTextureFormat_R8Snorm;
									} else if (strncmp(fmt, "r8uint,", 7) == 0) {
										tf = WGPUTextureFormat_R8Uint;
									} else if (strncmp(fmt, "r8sint,", 7) == 0) {
										tf = WGPUTextureFormat_R8Sint;
									} else if (strncmp(fmt, "rg8unorm,", 9) == 0) {
										tf = WGPUTextureFormat_RG8Unorm;
									} else if (strncmp(fmt, "rg8snorm,", 9) == 0) {
										tf = WGPUTextureFormat_RG8Snorm;
									} else if (strncmp(fmt, "rg8uint,", 8) == 0) {
										tf = WGPUTextureFormat_RG8Uint;
									} else if (strncmp(fmt, "rg8sint,", 8) == 0) {
										tf = WGPUTextureFormat_RG8Sint;
									} else if (strncmp(fmt, "rg16float,", 10) == 0) {
										tf = WGPUTextureFormat_RG16Float;
									} else if (strncmp(fmt, "rg16uint,", 9) == 0) {
										tf = WGPUTextureFormat_RG16Uint;
									} else if (strncmp(fmt, "rg16sint,", 9) == 0) {
										tf = WGPUTextureFormat_RG16Sint;
									} else if (strncmp(fmt, "rg16snorm,", 10) == 0) {
										tf = WGPUTextureFormat_RG16Float; // Fallback
									} else if (strncmp(fmt, "rg16unorm,", 10) == 0) {
										tf = WGPUTextureFormat_RG16Float; // Fallback
									} else if (strncmp(fmt, "rgba16snorm,", 12) == 0) {
										tf = WGPUTextureFormat_RGBA16Float; // Fallback
									} else if (strncmp(fmt, "rgba16unorm,", 12) == 0) {
										tf = WGPUTextureFormat_RGBA16Float; // Fallback
									} else if (strncmp(fmt, "bgra8unorm,", 11) == 0) {
										tf = WGPUTextureFormat_BGRA8Unorm;
									}
									wgsl_storage_tex_format[key] = tf;
									// Parse access mode (after comma, skip space)
									const char *acc = comma + 1;
									while (*acc == ' ') {
										acc++;
									}
									WGPUStorageTextureAccess access = WGPUStorageTextureAccess_Undefined;
									if (strncmp(acc, "read_write>", 11) == 0) {
										access = WGPUStorageTextureAccess_ReadWrite;
									} else if (strncmp(acc, "write>", 6) == 0) {
										access = WGPUStorageTextureAccess_WriteOnly;
									} else if (strncmp(acc, "read>", 5) == 0) {
										access = WGPUStorageTextureAccess_ReadOnly;
									}
									if (access != WGPUStorageTextureAccess_Undefined) {
										wgsl_storage_tex_access[key] = access;
									}
								}
							}
							break;
						}
						fwd++;
					}
				}
				p++;
			}
		}

		// Extract per-stage override constant IDs from WGSL (@id(N) override ...).
		// These are present when Tint preserved specialization constants as overrides.
		// Only include overrides whose variable is actually referenced in the shader
		// body (beyond the declaration line). Safari's WebGPU WGSL→MSL compiler
		// crashes when pipeline constants are passed for unreferenced overrides.
		{
			const char *scan = wgsl_str;
			while ((scan = strstr(scan, "@id(")) != nullptr) {
				scan += 4; // skip "@id("
				uint32_t oid = 0;
				bool has_digits = false;
				while (*scan >= '0' && *scan <= '9') {
					oid = oid * 10 + (*scan - '0');
					scan++;
					has_digits = true;
				}
				if (has_digits && *scan == ')') {
					detected_override_declarations = true;
					// Extract variable name: skip ") override " then read name up to ":".
					const char *p = scan + 1; // skip ')'
					while (*p == ' ' || *p == '\t' || *p == '\n') {
						p++;
					}
					if (strncmp(p, "override", 8) == 0) {
						p += 8;
						while (*p == ' ' || *p == '\t') {
							p++;
						}
						const char *name_start = p;
						while (*p != ':' && *p != '\0' && *p != ' ' && *p != '\n') {
							p++;
						}
						int name_len = (int)(p - name_start);
						if (name_len > 0 && name_len < 256) {
							// Copy the variable name to a null-terminated buffer for strstr.
							char name_buf[256];
							memcpy(name_buf, name_start, name_len);
							name_buf[name_len] = '\0';
							// Check if this variable name is referenced beyond its declaration.
							// Search from after the declaration line (past the ';').
							const char *decl_end = p;
							while (*decl_end && *decl_end != '\n') {
								decl_end++;
							}
							bool found_usage = false;
							const char *search = decl_end;
							while ((search = strstr(search, name_buf)) != nullptr) {
								// Verify it's a whole-word match (not a substring of another identifier).
								if (search + name_len <= wgsl_str + strlen(wgsl_str)) {
									char before = (search > wgsl_str) ? *(search - 1) : ' ';
									char after = *(search + name_len);
									bool boundary_before = !(before >= 'a' && before <= 'z') && !(before >= 'A' && before <= 'Z') && !(before >= '0' && before <= '9') && before != '_';
									bool boundary_after = !(after >= 'a' && after <= 'z') && !(after >= 'A' && after <= 'Z') && !(after >= '0' && after <= '9') && after != '_';
									if (boundary_before && boundary_after) {
										found_usage = true;
										break;
									}
								}
								search++;
							}
							if (found_usage) {
								shader->stage_override_ids[s.shader_stage].insert(oid);
							}
						} else {
							// Fallback: couldn't parse name, include the override to be safe.
							shader->stage_override_ids[s.shader_stage].insert(oid);
						}
					} else {
						// Not followed by "override" keyword — include to be safe.
						shader->stage_override_ids[s.shader_stage].insert(oid);
					}
				}
			}
		}

		free(wgsl_str); // Free the EM_ASM-allocated string.
		if (mod == nullptr) {
			error_text = vformat("WebGPU: wgpuDeviceCreateShaderModule failed for stage %d.", (int)s.shader_stage);
			break;
		}

		if (s.shader_stage < WGShader::STAGE_SLOTS) {
			shader->stage_modules[s.shader_stage] = mod;
		}
		// Set the legacy module alias to the first created module.
		if (!shader->module) {
			shader->module = mod;
		}
	}

	// Free any baked stage strings not consumed by the loop (error break paths).
	for (uint32_t bi = 0; bi < baked_wgsl.size(); bi++) {
		free(baked_wgsl[bi]);
	}

	shader->has_override_declarations = detected_override_declarations;
	if (detected_override_declarations) {
		print_verbose(vformat("WebGPU: shader '%s' has override declarations — will use pipeline constants for specialization.", shader->name));
	}

	if (!error_text.is_empty()) {
		goto cleanup;
	}

	{ // Block scope: variables here (LocalVector, String) have non-trivial
	  // destructors and must not be jumped over by goto.

		// Narrow BGL entry visibility to the stages whose WGSL actually references the
		// binding, replacing the blanket Vertex|Fragment mask from _stages_to_wgpu_visibility.
		//
		// WebGPU caps several binding classes per shader stage and counts every entry a stage
		// can see, referenced or not. On the Metal adapters Chrome exposes here that is 16
		// samplers, 48 sampled textures, 10 storage buffers and 12 uniform buffers per stage;
		// forward-mobile overruns the sampler cap at 18 and the storage-buffer cap at 11 from
		// its vertex stage alone, which references none of the former and one of the latter.
		//
		// Bindings that no stage references end up with visibility 0, which is legal and
		// consumes no per-stage slot. This can only remove bits, never add them, so a binding
		// a shader really does read stays visible; and because reference counting
		// over-approximates static use (see _wgsl_binding_is_referenced), a mistake would
		// surface at pipeline creation rather than as a silently wrong render.
		auto narrow_visibility = [&](LocalVector<WGPUBindGroupLayoutEntry> &p_entries, uint32_t p_set) {
			if (!wgsl_binding_use_scanned) {
				return;
			}
			for (WGPUBindGroupLayoutEntry &e : p_entries) {
				uint32_t key = (p_set << 16) | (uint32_t)e.binding;
				uint32_t used = wgsl_binding_stages.has(key) ? wgsl_binding_stages[key] : 0u;
				e.visibility = (WGPUShaderStage)((uint32_t)e.visibility & used);
			}
		};

		// --- Build WGPUBindGroupLayout for each descriptor set ---
		const uint32_t set_count = (uint32_t)shader_refl.uniform_sets.size();
		shader->bind_group_infos.resize(set_count);
		shader->bind_group_layouts.resize(set_count);

		for (uint32_t set = 0; set < set_count; set++) {
			const Vector<RenderingDeviceCommons::ShaderUniform> &set_uniforms = shader_refl.uniform_sets[set];

			// Count entries — combined sampler+texture expands to 2 entries each.
			uint32_t entry_count = 0;
			for (int i = 0; i < set_uniforms.size(); i++) {
				if (set_uniforms[i].type == RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE) {
					entry_count += 2; // Sampler + texture.
				} else {
					entry_count += 1;
				}
			}

			LocalVector<WGPUBindGroupLayoutEntry> entries;
			entries.resize(entry_count);

			WGShader::BindGroupInfo &bgi = shader->bind_group_infos[set];
			bgi.entries.resize(set_uniforms.size());

			uint32_t e_idx = 0;
			for (int u_idx = 0; u_idx < set_uniforms.size(); u_idx++) {
				const RenderingDeviceCommons::ShaderUniform &u = set_uniforms[u_idx];
				WGShader::BindGroupEntry &bge = bgi.entries[u_idx];
				WGPUShaderStage vis = _stages_to_wgpu_visibility((uint32_t)u.stages);

				bge.godot_type = u.type;

				switch (u.type) {
					case RDD::UNIFORM_TYPE_SAMPLER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						// FLATTEN-BA pass removes all binding_array<T,N> from WGSL,
						// so layout entries are always non-array (no bindingArraySize).
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
							entry.sampler.type = (wgsl_is_comparison_sampler.has(k) && wgsl_is_comparison_sampler[k])
									? WGPUSamplerBindingType_Comparison
									: WGPUSamplerBindingType_Filtering;
						}
						bge.layout_entry = entry;
						bge.array_length = 1;
					} break;

					case RDD::UNIFORM_TYPE_TEXTURE:
					case RDD::UNIFORM_TYPE_INPUT_ATTACHMENT: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						// FLATTEN-BA pass removes all binding_array<T,N> from WGSL,
						// so layout entries are always non-array (no bindingArraySize).
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
							bool is_ms = wgsl_is_multisampled_texture.has(k) && wgsl_is_multisampled_texture[k];
							bool is_depth = wgsl_is_depth_texture.has(k) && wgsl_is_depth_texture[k];
							// Multisampled float textures must use UnfilterableFloat, not Float
							// (filtering is illegal for MSAA textures in WebGPU). A binding no
							// sampler is paired with widens the same way, and gains the ability
							// to accept a depth format — see WA-18 and _wgsl_texture_is_sampled.
							bool never_sampled = wgsl_texture_sampled.has(k) && !wgsl_texture_sampled[k];
							entry.texture.sampleType = is_depth
									? WGPUTextureSampleType_Depth
									: ((is_ms || never_sampled) ? WGPUTextureSampleType_UnfilterableFloat : WGPUTextureSampleType_Float);
							entry.texture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
							entry.texture.multisampled = is_ms;
						}
						bge.layout_entry = entry;
						bge.array_length = 1;
					} break;

					case RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
						// Combined sampler+texture split by our SPIR-V preprocessor:
						// Sampler at binding*2+0, texture at binding*2+1 in the modified SPIR-V → matches Tint WGSL output.
						WGPUBindGroupLayoutEntry &samp_entry = entries[e_idx++];
						samp_entry = {};
						samp_entry.binding = u.binding * 2 + 0;
						samp_entry.visibility = vis;
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2 + 0);
							samp_entry.sampler.type = (wgsl_is_comparison_sampler.has(k) && wgsl_is_comparison_sampler[k])
									? WGPUSamplerBindingType_Comparison
									: WGPUSamplerBindingType_Filtering;
						}

						WGPUBindGroupLayoutEntry &tex_entry = entries[e_idx++];
						tex_entry = {};
						tex_entry.binding = u.binding * 2 + 1;
						tex_entry.visibility = vis;
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2 + 1);
							bool is_ms = wgsl_is_multisampled_texture.has(k) && wgsl_is_multisampled_texture[k];
							bool is_depth = wgsl_is_depth_texture.has(k) && wgsl_is_depth_texture[k];
							// Multisampled float textures must use UnfilterableFloat
							// (filtering is illegal for MSAA textures in WebGPU). A binding no
							// sampler is paired with widens the same way, and gains the ability
							// to accept a depth format — see WA-18 and _wgsl_texture_is_sampled.
							// Godot pairs a sampler with every combined binding whether or not
							// the shader uses it for filtering: `resolve_raster.glsl` declares
							// `sampler2DMS source_depth` and only ever texelFetches it.
							bool never_sampled = wgsl_texture_sampled.has(k) && !wgsl_texture_sampled[k];
							tex_entry.texture.sampleType = is_depth
									? WGPUTextureSampleType_Depth
									: ((is_ms || never_sampled) ? WGPUTextureSampleType_UnfilterableFloat : WGPUTextureSampleType_Float);
							tex_entry.texture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
							tex_entry.texture.multisampled = is_ms;
							// MSAA texture bindings with UnfilterableFloat require a NonFiltering sampler —
							// override the sampler for this combined binding.
							//
							// ⚠ Deliberately NOT done for `never_sampled`. Dawn only rejects a
							// filtering sampler paired with an unfilterable texture when the two
							// are used *together* in a sampling call, and by construction they are
							// not — whereas a NonFiltering layout entry would reject the linear
							// sampler Godot binds by default, turning a working bind group into a
							// validation error.
							if (is_ms && !is_depth) {
								samp_entry.sampler.type = WGPUSamplerBindingType_NonFiltering;
							}
						}

						bge.layout_entry = tex_entry; // Store texture entry as the primary.
					} break;

					case RDD::UNIFORM_TYPE_IMAGE: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
						if (wgsl_read_storage_to_sampled.has(k)) {
							// Read-only storage texture was converted to sampled texture_2d.
							// Create a sampled texture BGL entry instead of storage.
							WGPUTextureFormat fmt = wgsl_storage_tex_format.has(k) ? wgsl_storage_tex_format[k] : WGPUTextureFormat_RGBA8Unorm;
							entry.texture.sampleType = _texture_sample_type_for_format(fmt);
							entry.texture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
							entry.texture.multisampled = false;
						} else {
							WGPUTextureFormat fmt = wgsl_storage_tex_format.has(k) ? wgsl_storage_tex_format[k] : WGPUTextureFormat_RGBA8Unorm;
							WGPUStorageTextureAccess access = wgsl_storage_tex_access.has(k)
									? wgsl_storage_tex_access[k]
									: (u.writable ? WGPUStorageTextureAccess_WriteOnly : WGPUStorageTextureAccess_ReadOnly);
							entry.storageTexture.access = access;
							entry.storageTexture.format = fmt;
							entry.storageTexture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
						}
						bge.layout_entry = entry;
					} break;

					case RDD::UNIFORM_TYPE_UNIFORM_BUFFER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						entry.buffer.type = WGPUBufferBindingType_Uniform;
						entry.buffer.hasDynamicOffset = false;
						entry.buffer.minBindingSize = 0;
						bge.layout_entry = entry;
					} break;

					case RDD::UNIFORM_TYPE_STORAGE_BUFFER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
						// Check if WGSL scan shows this is actually a storage texture.
						if (wgsl_storage_tex_format.has(k)) {
							WGPUTextureFormat fmt = wgsl_storage_tex_format[k];
							WGPUStorageTextureAccess access = wgsl_storage_tex_access.has(k)
									? wgsl_storage_tex_access[k]
									: (u.writable ? WGPUStorageTextureAccess_WriteOnly : WGPUStorageTextureAccess_ReadOnly);
							entry.storageTexture.access = access;
							entry.storageTexture.format = fmt;
							entry.storageTexture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;

						} else if (wgsl_is_uniform.has(k) && wgsl_is_uniform[k]) {
							// Tint emitted var<uniform> for this binding.
							entry.buffer.type = WGPUBufferBindingType_Uniform;
						} else {
							bool is_readonly = wgsl_ssbo_readonly.has(k) ? wgsl_ssbo_readonly[k] : !u.writable;
							entry.buffer.type = is_readonly ? WGPUBufferBindingType_ReadOnlyStorage : WGPUBufferBindingType_Storage;
						}
						bge.layout_entry = entry;
					} break;

					// Task 7.5: Dynamic variants — hasDynamicOffset=true allows the
					// bind group to be set with per-frame offsets via wgpuRenderPassEncoderSetBindGroup.
					case RDD::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						entry.buffer.type = WGPUBufferBindingType_Uniform;
						entry.buffer.hasDynamicOffset = true;
						entry.buffer.minBindingSize = 0;
						bge.layout_entry = entry;
					} break;

					case RDD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						bool is_storage_tex = false;
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
							if (wgsl_storage_tex_format.has(k)) {
								is_storage_tex = true;
								WGPUTextureFormat fmt = wgsl_storage_tex_format[k];
								WGPUStorageTextureAccess access = wgsl_storage_tex_access.has(k)
										? wgsl_storage_tex_access[k]
										: (u.writable ? WGPUStorageTextureAccess_WriteOnly : WGPUStorageTextureAccess_ReadOnly);
								entry.storageTexture.access = access;
								entry.storageTexture.format = fmt;
								entry.storageTexture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
							} else if (wgsl_is_uniform.has(k) && wgsl_is_uniform[k]) {
								entry.buffer.type = WGPUBufferBindingType_Uniform;
							} else {
								bool is_readonly = wgsl_ssbo_readonly.has(k) ? wgsl_ssbo_readonly[k] : !u.writable;
								entry.buffer.type = is_readonly ? WGPUBufferBindingType_ReadOnlyStorage : WGPUBufferBindingType_Storage;
							}
						}
						// Only buffer bindings support dynamic offsets; storage textures must not set it.
						entry.buffer.hasDynamicOffset = !is_storage_tex;
						entry.buffer.minBindingSize = 0;
						bge.layout_entry = entry;
					} break;

					// WebGPU has no texel buffers (TBOs); emulate as uniform or storage buffers based on WGSL.
					case RDD::UNIFORM_TYPE_TEXTURE_BUFFER:
					case RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						// Tint may convert TBOs to var<uniform> or var<storage,read> depending on usage.
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
							if (wgsl_is_uniform.has(k) && wgsl_is_uniform[k]) {
								entry.buffer.type = WGPUBufferBindingType_Uniform;
							} else if (wgsl_ssbo_readonly.has(k)) {
								entry.buffer.type = wgsl_ssbo_readonly[k] ? WGPUBufferBindingType_ReadOnlyStorage : WGPUBufferBindingType_Storage;
							} else {
								entry.buffer.type = WGPUBufferBindingType_ReadOnlyStorage; // default fallback
							}
						}
						entry.buffer.hasDynamicOffset = false;
						entry.buffer.minBindingSize = 0;
						bge.layout_entry = entry;
					} break;

					case RDD::UNIFORM_TYPE_IMAGE_BUFFER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
						// Tint may convert image buffers to texture_storage_*.
						if (wgsl_storage_tex_format.has(k)) {
							WGPUTextureFormat fmt = wgsl_storage_tex_format[k];
							WGPUStorageTextureAccess access = wgsl_storage_tex_access.has(k)
									? wgsl_storage_tex_access[k]
									: (u.writable ? WGPUStorageTextureAccess_WriteOnly : WGPUStorageTextureAccess_ReadOnly);
							entry.storageTexture.access = access;
							entry.storageTexture.format = fmt;
							entry.storageTexture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
						} else {
							entry.buffer.type = WGPUBufferBindingType_Storage;
							entry.buffer.hasDynamicOffset = false;
							entry.buffer.minBindingSize = 0;
						}
						bge.layout_entry = entry;
					} break;

					default:
						WARN_PRINT_ONCE(vformat("WebGPU: unhandled uniform type %d in bind group layout.", (int)u.type));
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						entry.buffer.type = WGPUBufferBindingType_Uniform;
						bge.layout_entry = entry;
						break;
				}
			}

			// Add BGL entries for read_write storage texture shadow read bindings.
			// Each shadow is a sampled texture at (write_binding + 1), NOT a ReadOnly
			// storage texture, because ReadOnly access requires the
			// readonly-and-readwrite-storage-textures feature which Firefox lacks.
			for (const KeyValue<uint32_t, uint32_t> &kv : wgsl_rw_storage_splits) {
				uint32_t write_key = kv.key;
				uint32_t shadow_bnd = kv.value;
				uint32_t split_grp = write_key >> 16;
				if (split_grp != set) {
					continue;
				}
				uint32_t shadow_key = ((uint32_t)split_grp << 16) | shadow_bnd;
				WGPUTextureFormat shadow_fmt = wgsl_storage_tex_format.has(shadow_key) ? wgsl_storage_tex_format[shadow_key] : WGPUTextureFormat_RGBA8Unorm;
				WGPUBindGroupLayoutEntry shadow_entry = {};
				shadow_entry.binding = shadow_bnd;
				shadow_entry.visibility = WGPUShaderStage_Compute;
				shadow_entry.texture.sampleType = _texture_sample_type_for_format(shadow_fmt);
				shadow_entry.texture.viewDimension = wgsl_tex_dims.has(shadow_key) ? wgsl_tex_dims[shadow_key] : WGPUTextureViewDimension_2D;
				shadow_entry.texture.multisampled = false;
				entries.push_back(shadow_entry);
			}

			narrow_visibility(entries, set);

			// Log any duplicate binding indices for debugging.
			for (uint32_t a = 0; a < entries.size(); a++) {
				for (uint32_t b = a + 1; b < entries.size(); b++) {
					if (entries[a].binding == entries[b].binding) {
						WEBGPU_DIAG({ console.error('[BGL-DUP] set=' + $0 + ' binding=' + $1 + ' idx_a=' + $2 + ' idx_b=' + $3); }, (int)set, (int)entries[a].binding, (int)a, (int)b);
					}
				}
			}

			WGPUBindGroupLayoutDescriptor layout_desc = {};
			layout_desc.entryCount = entries.size();
			layout_desc.entries = entries.size() > 0 ? entries.ptr() : nullptr;

			// Label the BGL so JS-side patch logs identify it.
			String _bgl_label = "bgl:" + shader->name + ":set" + itos((int)set);
			CharString _bgl_label_cs = _bgl_label.utf8();
			layout_desc.label = { _bgl_label_cs.get_data(), WGPU_STRLEN };

			shader->bind_group_layouts[set] = wgpuDeviceCreateBindGroupLayout(device, &layout_desc);
			_cgperf.count(CGPerfChannel::C_BINDGROUP_LAYOUTS_CREATED);
			if (shader->bind_group_layouts[set] == nullptr) {
				error_text = "WebGPU: wgpuDeviceCreateBindGroupLayout failed.";
				goto cleanup;
			}
		}

		// Store read_write storage texture splits for bind group creation.
		shader->rw_storage_splits = wgsl_rw_storage_splits;
		shader->read_storage_to_sampled = wgsl_read_storage_to_sampled;

		// --- Build WGPUPipelineLayout ---
		// The number of bind groups in the pipeline layout must cover:
		//   - All descriptor sets (0 .. set_count - 1)
		//   - The push constant bind group slot (if any)
		const bool has_pc = wg_container->has_push_constants();
		const uint32_t pc_group = has_pc ? wg_container->get_push_constant_bind_group() : UINT32_MAX;
		const uint32_t total_groups = has_pc ? MAX(set_count, pc_group + 1) : set_count;

		LocalVector<WGPUBindGroupLayout> all_layouts;
		all_layouts.resize(total_groups);

		// Use the persistent empty layout for gap slots between sets and push constant slot.

		for (uint32_t i = 0; i < total_groups; i++) {
			if (has_pc && i == pc_group) {
				// Build a merged layout: the shader's own group entries (material uniforms,
				// textures, etc.) PLUS the PC ring-buffer entry at binding 0 with hasDynamicOffset.
				// This is needed because calling setBindGroup() twice for the same group index
				// overrides the first binding — we must combine both into one layout/bind group.
				bool has_existing = (i < set_count && i < (uint32_t)shader->bind_group_infos.size() &&
						!shader->bind_group_infos[i].entries.is_empty());
				if (has_existing) {
					// Rebuild all layout entries for this group (both sampler AND texture for
					// combined types — bge.layout_entry only stores the texture entry).
					LocalVector<WGPUBindGroupLayoutEntry> merged_entries;
					const Vector<RenderingDeviceCommons::ShaderUniform> &pc_uniforms = shader_refl.uniform_sets[i];
					for (int u_idx2 = 0; u_idx2 < pc_uniforms.size(); u_idx2++) {
						const RenderingDeviceCommons::ShaderUniform &pu = pc_uniforms[u_idx2];
						WGPUShaderStage pvis = _stages_to_wgpu_visibility((uint32_t)pu.stages);
						if (pu.type == RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE) {
							WGPUBindGroupLayoutEntry se = {}, te = {};
							se.binding = pu.binding * 2 + 0;
							se.visibility = pvis;
							{
								uint32_t k = ((uint32_t)i << 16) | (pu.binding * 2 + 0);
								se.sampler.type = (wgsl_is_comparison_sampler.has(k) && wgsl_is_comparison_sampler[k])
										? WGPUSamplerBindingType_Comparison
										: WGPUSamplerBindingType_Filtering;
							}
							te.binding = pu.binding * 2 + 1;
							te.visibility = pvis;
							{
								uint32_t k = ((uint32_t)i << 16) | (pu.binding * 2 + 1);
								bool is_ms = wgsl_is_multisampled_texture.has(k) && wgsl_is_multisampled_texture[k];
								bool is_depth = wgsl_is_depth_texture.has(k) && wgsl_is_depth_texture[k];
								te.texture.sampleType = is_depth
										? WGPUTextureSampleType_Depth
										: (is_ms ? WGPUTextureSampleType_UnfilterableFloat : WGPUTextureSampleType_Float);
								te.texture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
								te.texture.multisampled = is_ms;
								if (is_ms && !is_depth) {
									se.sampler.type = WGPUSamplerBindingType_NonFiltering;
								}
							}
							merged_entries.push_back(se);
							merged_entries.push_back(te);
						} else {
							// For all other types, just copy the existing bge.layout_entry.
							merged_entries.push_back(shader->bind_group_infos[i].entries[u_idx2].layout_entry);
						}
					}
					// Add the PC ring-buffer entry: PUSH_CONSTANT_RING_BINDING, uniform, hasDynamicOffset=true.
					// Safety: skip if any existing entry is already at PUSH_CONSTANT_RING_BINDING.
					bool has_pc_binding = false;
					for (const auto &me : merged_entries) {
						if (me.binding == PUSH_CONSTANT_RING_BINDING) {
							has_pc_binding = true;
							break;
						}
					}
					WGPUBindGroupLayoutEntry pc_entry = {};
					pc_entry.binding = PUSH_CONSTANT_RING_BINDING;
					pc_entry.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment | WGPUShaderStage_Compute;
					pc_entry.buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
					pc_entry.buffer.hasDynamicOffset = true;
					pc_entry.buffer.minBindingSize = 0;
					if (!has_pc_binding) {
						merged_entries.push_back(pc_entry);
					}

					// Add rw_storage split entries to the merged layout (sampled texture, not ReadOnly storage).
					for (const KeyValue<uint32_t, uint32_t> &kv : wgsl_rw_storage_splits) {
						uint32_t split_grp = kv.key >> 16;
						uint32_t shadow_bnd = kv.value;
						if (split_grp != i) {
							continue;
						}
						uint32_t shadow_key = ((uint32_t)split_grp << 16) | shadow_bnd;
						WGPUTextureFormat shadow_fmt = wgsl_storage_tex_format.has(shadow_key) ? wgsl_storage_tex_format[shadow_key] : WGPUTextureFormat_RGBA8Unorm;
						WGPUBindGroupLayoutEntry se = {};
						se.binding = shadow_bnd;
						se.visibility = WGPUShaderStage_Compute;
						se.texture.sampleType = _texture_sample_type_for_format(shadow_fmt);
						se.texture.viewDimension = wgsl_tex_dims.has(shadow_key) ? wgsl_tex_dims[shadow_key] : WGPUTextureViewDimension_2D;
						se.texture.multisampled = false;
						merged_entries.push_back(se);
					}

					narrow_visibility(merged_entries, i);

					WGPUBindGroupLayoutDescriptor merged_desc = {};
					merged_desc.entryCount = merged_entries.size();
					merged_desc.entries = merged_entries.ptr();
					shader->merged_pc_group_layout = wgpuDeviceCreateBindGroupLayout(device, &merged_desc);
					_cgperf.count(CGPerfChannel::C_BINDGROUP_LAYOUTS_CREATED);
					if (!shader->merged_pc_group_layout) {
						error_text = "WebGPU: failed to create merged PC+material bind group layout.";
						goto cleanup;
					}
					all_layouts[i] = shader->merged_pc_group_layout;
				} else {
					// No material uniforms at this group — use the universal PC-only layout.
					all_layouts[i] = push_constant_bind_group_layout;
				}
			} else if (i < set_count) {
				// Check if this set is empty (no uniforms defined in GLSL).
				// E.g., CanvasShaderRD has sets 0, 2, 3 but no set 1.
				bool is_empty_set = (i >= (uint32_t)shader->bind_group_infos.size() ||
						shader->bind_group_infos[i].entries.is_empty());
				if (is_empty_set) {
					all_layouts[i] = empty_bind_group_layout;
					shader->gap_bind_group_indices.push_back(i);
				} else {
					all_layouts[i] = shader->bind_group_layouts[i];
				}
			} else {
				// Gap slot — use empty layout and record for pre-binding at draw time.
				all_layouts[i] = empty_bind_group_layout;
				shader->gap_bind_group_indices.push_back(i);
			}
		}

		WGPUPipelineLayoutDescriptor pl_desc = {};
		pl_desc.bindGroupLayoutCount = total_groups;
		pl_desc.bindGroupLayouts = all_layouts.size() > 0 ? all_layouts.ptr() : nullptr;

		// Label the pipeline layout for JS-side patch logs.
		String _pl_label = "plyt:" + shader->name;
		CharString _pl_label_cs = _pl_label.utf8();
		pl_desc.label = { _pl_label_cs.get_data(), WGPU_STRLEN };

		shader->pipeline_layout = wgpuDeviceCreatePipelineLayout(device, &pl_desc);
		if (shader->pipeline_layout == nullptr) {
			error_text = "WebGPU: wgpuDeviceCreatePipelineLayout failed.";
			goto cleanup;
		}

		// Register the shader's identity. Every uniform set built against it
		// records this generation, and _resolve_source_shader refuses to
		// dereference a back-reference whose generation no longer matches — which
		// is the only thing that distinguishes "still the same shader" from "a
		// different shader that the allocator put at the same address".
		shader->generation = ++shader_generation_counter;
		live_shader_generations[shader] = shader->generation;

		return ShaderID(shader);

	} // End block scope.

cleanup:
	// Clean up partially-constructed shader (mirrors shader_free).
	for (int i = 0; i < 6; i++) {
		if (shader->stage_modules[i]) {
			wgpuShaderModuleRelease(shader->stage_modules[i]);
		}
	}
	if (shader->pipeline_layout) {
		wgpuPipelineLayoutRelease(shader->pipeline_layout);
	}
	for (WGPUBindGroupLayout &layout : shader->bind_group_layouts) {
		if (layout) {
			wgpuBindGroupLayoutRelease(layout);
		}
	}
	if (shader->merged_pc_group_layout) {
		wgpuBindGroupLayoutRelease(shader->merged_pc_group_layout);
	}
	delete shader;
	ERR_FAIL_V_MSG(ShaderID(), error_text);
}

uint32_t RenderingDeviceDriverWebGPU::shader_get_layout_hash(ShaderID p_shader) {
	WGShader *shader = (WGShader *)(p_shader.id);
	if (!shader) {
		return 0;
	}
	// Use the pipeline layout pointer as a cheap hash identifier.
	return (uint32_t)(uint64_t)(void *)(shader->pipeline_layout);
}

void RenderingDeviceDriverWebGPU::shader_free(ShaderID p_shader) {
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_NULL(shader);
	// Retire the identity BEFORE the delete, and bump the epoch so every uniform
	// set holding a weak back-reference to this shader re-validates on its next
	// use instead of trusting a pointer this function is about to invalidate.
	// ⚠ Erase by address AND bump: the erase alone would be defeated the moment
	// `new` returns this address again, which is exactly the case the generation
	// stored in the map exists to catch.
	live_shader_generations.erase(shader);
	shader_free_epoch++;
	for (int i = 0; i < 6; i++) {
		if (shader->stage_modules[i]) {
			wgpuShaderModuleRelease(shader->stage_modules[i]);
			shader->stage_modules[i] = nullptr;
		}
	}
	if (shader->pipeline_layout) {
		wgpuPipelineLayoutRelease(shader->pipeline_layout);
	}
	for (WGPUBindGroupLayout &layout : shader->bind_group_layouts) {
		if (layout) {
			wgpuBindGroupLayoutRelease(layout);
		}
	}
	if (shader->merged_pc_group_layout) {
		wgpuBindGroupLayoutRelease(shader->merged_pc_group_layout);
	}
	delete shader;
}

void RenderingDeviceDriverWebGPU::shader_destroy_modules(ShaderID p_shader) {
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_NULL(shader);
	for (int i = 0; i < 6; i++) {
		if (shader->stage_modules[i]) {
			wgpuShaderModuleRelease(shader->stage_modules[i]);
			shader->stage_modules[i] = nullptr;
		}
	}
	shader->module = nullptr;
}

// =============================================================================
// UNIFORM SET
// =============================================================================

// =============================================================================
// Content-addressed bind group cache
// =============================================================================
//
// A WGPUBindGroup is immutable, so two of them built from the same layout and the
// same entry list are indistinguishable to every consumer — and CommonGrounds
// creates tens of thousands per minute, most of them duplicates (the same material
// UBO + the same textures + the same samplers, once per instance, per frame, per
// SubViewport). `wgpuDeviceCreateBindGroup` is a WASM→JS→GPU-process crossing plus
// a JS object allocation, which is the cost model this backend exists to fight.
//
// ⚠ The bytes are the key, and they are only a valid key because the slot RETAINS
// every handle it names (see WGBindGroupCacheSlot). Handles are addresses; an
// address released to zero references can be recycled by emdawnwebgpu's object
// table, and a byte compare against a recycled address is an ABA test. Retaining
// makes it an identity test.
//
// ⚠ Entries are compared in ORDER, not as a set. WebGPU treats them as a set, so
// two differently-ordered but equivalent lists miss each other. That costs a
// creation, never a wrong group, and uniform_set_create builds its list in a fixed
// order for a given shader anyway.
static uint32_t _bind_group_content_hash(WGPUBindGroupLayout p_layout, const LocalVector<WGPUBindGroupEntry> &p_entries) {
	uint32_t h = hash_murmur3_buffer(&p_layout, (int)sizeof(p_layout));
	if (!p_entries.is_empty()) {
		// Every WGPUBindGroupEntry in uniform_set_create is `= {}`-initialized, so
		// the padding is zero and a raw-bytes hash (and the memcmp below) are exact.
		h = hash_murmur3_buffer(p_entries.ptr(), (int)(p_entries.size() * sizeof(WGPUBindGroupEntry)), h);
	}
	return hash_fmix32(h ^ (uint32_t)p_entries.size());
}

static bool _bind_group_content_equal(const WGBindGroupCacheSlot *p_slot, WGPUBindGroupLayout p_layout, const LocalVector<WGPUBindGroupEntry> &p_entries) {
	if (p_slot->layout != p_layout || p_slot->entries.size() != p_entries.size()) {
		return false;
	}
	if (p_entries.is_empty()) {
		return true;
	}
	return memcmp(p_slot->entries.ptr(), p_entries.ptr(), p_entries.size() * sizeof(WGPUBindGroupEntry)) == 0;
}

WGPUBindGroup RenderingDeviceDriverWebGPU::_bind_group_shared_acquire(WGPUBindGroupLayout p_layout, const LocalVector<WGPUBindGroupEntry> &p_entries, WGBindGroupCacheSlot **r_slot) {
	*r_slot = nullptr;
	const uint32_t key = _bind_group_content_hash(p_layout, p_entries);

	HashMap<uint32_t, LocalVector<WGBindGroupCacheSlot *>>::Iterator bucket = bind_group_content_cache.find(key);
	if (bucket != bind_group_content_cache.end()) {
		for (WGBindGroupCacheSlot *slot : bucket->value) {
			if (_bind_group_content_equal(slot, p_layout, p_entries)) {
				// One reference per sharer, on top of the slot's own.
				wgpuBindGroupAddRef(slot->handle);
				slot->share_count++;
				_cgperf.count(CGPerfChannel::C_BINDGROUPS_SHARED);
				*r_slot = slot;
				return slot->handle;
			}
		}
	}

	WGPUBindGroupDescriptor bg_desc = {};
	bg_desc.layout = p_layout;
	bg_desc.entryCount = p_entries.size();
	bg_desc.entries = p_entries.is_empty() ? nullptr : p_entries.ptr();
	WGPUBindGroup bg = wgpuDeviceCreateBindGroup(device, &bg_desc);
	// ⚠ Only real creations are counted, so a consumer watching bindgroups_created
	// sees the cache's win directly; the hits are counted separately above.
	_cgperf.count(CGPerfChannel::C_BINDGROUPS_CREATED);
	if (bg == nullptr) {
		return nullptr;
	}

	WGBindGroupCacheSlot *slot = memnew(WGBindGroupCacheSlot);
	slot->key = key;
	slot->layout = p_layout;
	slot->entries = p_entries;
	slot->handle = bg;
	slot->share_count = 1;
	// Retain everything the key names — the whole reason the byte compare is sound.
	wgpuBindGroupLayoutAddRef(p_layout);
	for (const WGPUBindGroupEntry &e : slot->entries) {
		if (e.buffer != nullptr) {
			wgpuBufferAddRef(e.buffer);
		}
		if (e.sampler != nullptr) {
			wgpuSamplerAddRef(e.sampler);
		}
		if (e.textureView != nullptr) {
			wgpuTextureViewAddRef(e.textureView);
		}
	}
	wgpuBindGroupAddRef(bg); // The slot's own reference; the create's goes to the caller.
	bind_group_content_cache[key].push_back(slot);
	*r_slot = slot;
	return bg;
}

void RenderingDeviceDriverWebGPU::_bind_group_shared_release(WGBindGroupCacheSlot *p_slot) {
	if (p_slot == nullptr) {
		return;
	}
	ERR_FAIL_COND(p_slot->share_count == 0);
	p_slot->share_count--;
	if (p_slot->share_count > 0) {
		return;
	}

	HashMap<uint32_t, LocalVector<WGBindGroupCacheSlot *>>::Iterator bucket = bind_group_content_cache.find(p_slot->key);
	if (bucket != bind_group_content_cache.end()) {
		for (uint32_t i = 0; i < bucket->value.size(); i++) {
			if (bucket->value[i] == p_slot) {
				bucket->value.remove_at(i);
				break;
			}
		}
		if (bucket->value.is_empty()) {
			bind_group_content_cache.remove(bucket);
		}
	}

	for (const WGPUBindGroupEntry &e : p_slot->entries) {
		if (e.buffer != nullptr) {
			wgpuBufferRelease(e.buffer);
		}
		if (e.sampler != nullptr) {
			wgpuSamplerRelease(e.sampler);
		}
		if (e.textureView != nullptr) {
			wgpuTextureViewRelease(e.textureView);
		}
	}
	wgpuBindGroupLayoutRelease(p_slot->layout);
	wgpuBindGroupRelease(p_slot->handle);
	memdelete(p_slot);
}

RDD::UniformSetID RenderingDeviceDriverWebGPU::uniform_set_create(VectorView<BoundUniform> p_uniforms, ShaderID p_shader, uint32_t p_set_index, int p_linear_pool_index) {
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_NULL_V(shader, UniformSetID());
	ERR_FAIL_COND_V(p_set_index >= (uint32_t)shader->bind_group_layouts.size(), UniformSetID());

	WGPUBindGroupLayout layout = shader->bind_group_layouts[p_set_index];
	ERR_FAIL_NULL_V(layout, UniformSetID());

	// If this set is also the push constant group AND the shader has a merged layout
	// (PC ring buffer + material uniforms combined), switch to the merged layout.
	// We will also inject a PC ring buffer entry into the entries array below.
	const bool is_pc_group = (shader->push_constant_size > 0 &&
			p_set_index == shader->push_constant_bind_group &&
			shader->merged_pc_group_layout != nullptr);
	if (is_pc_group) {
		layout = shader->merged_pc_group_layout;
	}

	// Each BoundUniform may expand to one or two WGPUBindGroupEntry items.
	LocalVector<WGPUBindGroupEntry> entries;
	entries.reserve(p_uniforms.size() * 2);

	// Allocate the uniform set early so texture handlers can store temp views.
	WGUniformSet *us = new WGUniformSet();
	us->set_index = p_set_index;

	// Track WGPUBuffer handles that have already been bound as STORAGE_BUFFER in this set.
	// WebGPU forbids aliased writable storage buffer bindings in a single dispatch
	// (Vulkan allows this via barriers). When the same buffer appears a second time,
	// redirect it to aliasing_stub_buffer so the bind group passes validation.
	HashMap<WGPUBuffer, uint32_t> dup_storage_seen; // buffer handle → first uniform index

	for (uint32_t i = 0; i < p_uniforms.size(); i++) {
		const BoundUniform &uniform = p_uniforms[i];
		// WebGPU has no immutable sampler concept — always provide the sampler
		// in the bind group (unlike Vulkan where it's baked into the pipeline layout).

		switch (uniform.type) {
			case UNIFORM_TYPE_SAMPLER: {
				// Tint flattens binding arrays to single resources, so only provide
				// the first sampler. Multiple IDs at the same binding means a
				// binding array which is reduced to 1 element.
				if (uniform.ids.size() > 0) {
					WGPUBindGroupEntry entry = {};
					entry.binding = uniform.binding * 2;
					entry.sampler = (WGPUSampler)(uniform.ids[0].id);
					entries.push_back(entry);
				}
			} break;

			case UNIFORM_TYPE_TEXTURE:
			case UNIFORM_TYPE_INPUT_ATTACHMENT: {
				// Tint flattens binding arrays to single resources.
				// Only provide the first texture for array bindings.
				WGPUTextureViewDimension expected_dim = WGPUTextureViewDimension_Undefined;
				WGPUTextureSampleType expected_sample = WGPUTextureSampleType_Undefined;
				if (p_set_index < (uint32_t)shader->bind_group_infos.size()) {
					for (const auto &bge : shader->bind_group_infos[p_set_index].entries) {
						if (bge.layout_entry.binding == uniform.binding * 2) {
							expected_dim = bge.layout_entry.texture.viewDimension;
							expected_sample = bge.layout_entry.texture.sampleType;
							break;
						}
					}
				}
				if (uniform.ids.size() > 0) {
					WGTexture *tex = (WGTexture *)(uniform.ids[0].id);
					if (tex != nullptr) {
						WGPUBindGroupEntry entry = {};
						entry.binding = uniform.binding * 2;

						// A depth texture the layout can actually take: bind its depth
						// aspect. The default view is multi-aspect and would be rejected.
						// Otherwise fix the depth/float mismatch: a layout expecting Float
						// can hold no depth format at all, so substitute a float fallback.
						WGPUTextureView depth_aspect_view = (_is_depth_format(tex->format) && _sample_type_accepts_depth(expected_sample))
								? _get_sampled_depth_view(tex)
								: nullptr;
						if (depth_aspect_view != nullptr) {
							entry.textureView = depth_aspect_view;
						} else if (expected_sample == WGPUTextureSampleType_Float &&
								_is_depth_format(tex->format) &&
								fallback_float_texture_view != nullptr) {
							_warn_fallback_substitution(FB_SITE_TEX_DEPTH, "the shader declares this binding as a filterable float texture, which no depth format can satisfy", shader->name, tex->format, p_set_index, entry.binding, tex->width, tex->height);
							// Also check if we need cube dimension for the depth fallback.
							if (expected_dim == WGPUTextureViewDimension_Cube && fallback_cube_texture_view != nullptr) {
								entry.textureView = fallback_cube_texture_view;
							} else {
								entry.textureView = fallback_float_texture_view;
							}
						} else if (expected_sample == WGPUTextureSampleType_Float &&
								!float32_filterable_supported &&
								_is_float32_format(tex->format) &&
								fallback_float_texture_view != nullptr) {
							// R32Float/RG32Float/RGBA32Float textures are unfilterable
							// without the float32-filterable feature (e.g., Android Chrome
							// on Adreno). Substitute a filterable RGBA8 fallback to avoid
							// validation errors. The texture data is lost but rendering
							// continues without GPU errors.
							_warn_fallback_substitution(FB_SITE_TEX_FLOAT32, "this adapter lacks float32-filterable and the shader wants a filterable float texture", shader->name, tex->format, p_set_index, entry.binding, tex->width, tex->height);
							if (expected_dim == WGPUTextureViewDimension_Cube && fallback_cube_texture_view != nullptr) {
								entry.textureView = fallback_cube_texture_view;
							} else {
								entry.textureView = fallback_float_texture_view;
							}
						} else if (expected_dim != WGPUTextureViewDimension_Undefined &&
								expected_dim != tex->view_dimension) {
							// Fix dimension mismatch: if the layout expects a different dimension
							// than the texture's default view (e.g., 2D vs Cube), create a
							// compatible view or use a fallback texture.
							if (expected_dim == WGPUTextureViewDimension_Cube && tex->layers < 6 &&
									fallback_cube_texture_view != nullptr) {
								// Can't create a cube view from a texture with < 6 layers.
								_warn_fallback_substitution(FB_SITE_TEX_DIM, "the shader wants a cube view and the texture has fewer than 6 layers", shader->name, tex->format, p_set_index, entry.binding, tex->width, tex->height);
								entry.textureView = fallback_cube_texture_view;
							} else if (tex->view_source != nullptr) {
								// Use slice base offsets so slice views don't
								// silently remap to mip 0 / layer 0 of the parent.
								WGPUTextureViewDescriptor vd = {};
								vd.format = tex->format;
								vd.dimension = expected_dim;
								vd.baseMipLevel = tex->base_mipmap;
								vd.mipLevelCount = tex->mipmaps;
								vd.baseArrayLayer = tex->base_layer;
								vd.arrayLayerCount = (expected_dim == WGPUTextureViewDimension_2D) ? 1 : tex->layers;
								vd.aspect = WGPUTextureAspect_All;
								WGPUTextureView fixed_view = wgpuTextureCreateView(tex->view_source, &vd);
								if (fixed_view) {
									entry.textureView = fixed_view;
									us->temp_views.push_back(fixed_view);
								} else {
									entry.textureView = tex->default_view;
								}
							} else {
								entry.textureView = tex->default_view;
							}
						} else {
							entry.textureView = tex->default_view;
						}
						us->bound_textures[entry.binding] = tex;
						entries.push_back(entry);
					}
				}
			} break;

			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
				// Godot pairs sampler+texture as ids[j*2] / ids[j*2+1].
				// WebGPU needs separate sampler and texture entries.
				// Sampler at binding*2+j*2+0, texture at binding*2+j*2+1 (matches layout and SPIR-V preprocessor).
				// Look up expected texture dimension and sample type from the shader layout.
				WGPUTextureViewDimension swt_expected_dim = WGPUTextureViewDimension_Undefined;
				bool swt_expected_ms = false;
				WGPUTextureSampleType swt_expected_sample = WGPUTextureSampleType_Undefined;
				if (p_set_index < (uint32_t)shader->bind_group_infos.size()) {
					uint32_t tex_binding = uniform.binding * 2 + 1;
					for (const auto &bge : shader->bind_group_infos[p_set_index].entries) {
						if (bge.layout_entry.binding == tex_binding) {
							swt_expected_dim = bge.layout_entry.texture.viewDimension;
							swt_expected_ms = (bool)bge.layout_entry.texture.multisampled;
							swt_expected_sample = bge.layout_entry.texture.sampleType;
							break;
						}
					}
				}
				for (uint32_t j = 0; j < uniform.ids.size() / 2; j++) {
					WGPUSampler sampler = (WGPUSampler)(uniform.ids[j * 2 + 0].id);
					WGTexture *tex = (WGTexture *)(uniform.ids[j * 2 + 1].id);
					if (sampler) {
						WGPUBindGroupEntry se = {};
						se.binding = uniform.binding * 2 + j * 2 + 0;
						se.sampler = sampler;
						entries.push_back(se);
					}
					if (tex && tex->default_view) {
						WGPUBindGroupEntry te = {};
						te.binding = uniform.binding * 2 + j * 2 + 1;
						// Check sample-count mismatch first: if the BGL expects a multisampled
						// texture but the bound texture isn't multisampled (or vice versa),
						// we can't use either the real texture or a non-MS fallback. Substitute
						// the MSAA fallback for this case. This handles ResolveRasterShaderRD
						// which binds an MSAA depth texture into a float MSAA slot (WebGPU
						// forbids sampling depth as float, so the MSAA fallback is used).
						bool tex_is_ms = (tex->sample_count > 1);
						// A depth texture the layout can actually take — bind its depth
						// aspect rather than a blank fallback. This is the WA-18 repair:
						// `resolve_raster.glsl` (MSAA) and the non-MSAA depth back-buffer
						// copy both reach here with the real depth attachment, and both used
						// to get zeros. The layout only accepts it when no sampler is
						// statically paired with the binding, which is why the shader half of
						// the fix makes that copy a texel fetch.
						WGPUTextureView swt_depth_view = (_is_depth_format(tex->format) &&
																 _sample_type_accepts_depth(swt_expected_sample) &&
																 swt_expected_ms == tex_is_ms)
								? _get_sampled_depth_view(tex)
								: nullptr;
						if (swt_depth_view != nullptr) {
							te.textureView = swt_depth_view;
						} else if (swt_expected_ms && (!tex_is_ms || _is_depth_format(tex->format)) &&
								fallback_ms_texture_view != nullptr) {
							_warn_fallback_substitution(FB_SITE_SWT_MSAA, tex_is_ms ? "the shader declares a multisampled float texture, which no depth format can satisfy" : "the shader declares a multisampled texture and the bound texture has one sample", shader->name, tex->format, p_set_index, te.binding, tex->width, tex->height);
							te.textureView = fallback_ms_texture_view;
						} else if (_is_depth_format(tex->format) && fallback_float_texture_view != nullptr) {
							// Fix depth/float mismatch: combined sampler+texture bindings
							// are always Float. If a depth fallback texture is provided,
							// substitute a float fallback.
							_warn_fallback_substitution(FB_SITE_SWT_DEPTH, "the shader samples this binding through a filtering sampler, which no depth format can satisfy", shader->name, tex->format, p_set_index, te.binding, tex->width, tex->height);
							if (swt_expected_dim == WGPUTextureViewDimension_Cube && fallback_cube_texture_view != nullptr) {
								te.textureView = fallback_cube_texture_view;
							} else {
								te.textureView = fallback_float_texture_view;
							}
						} else if (!float32_filterable_supported &&
								_is_float32_format(tex->format) &&
								fallback_float_texture_view != nullptr) {
							// R32Float/RG32Float/RGBA32Float unfilterable without feature.
							_warn_fallback_substitution(FB_SITE_SWT_FLOAT32, "this adapter lacks float32-filterable and the shader samples through a filtering sampler", shader->name, tex->format, p_set_index, te.binding, tex->width, tex->height);
							if (swt_expected_dim == WGPUTextureViewDimension_Cube && fallback_cube_texture_view != nullptr) {
								te.textureView = fallback_cube_texture_view;
							} else {
								te.textureView = fallback_float_texture_view;
							}
						} else if (swt_expected_dim != WGPUTextureViewDimension_Undefined &&
								swt_expected_dim != tex->view_dimension) {
							// Fix dimension mismatch (e.g., Cube↔2D with fallback textures).
							if (swt_expected_dim == WGPUTextureViewDimension_Cube && tex->layers < 6 &&
									fallback_cube_texture_view != nullptr) {
								_warn_fallback_substitution(FB_SITE_SWT_DIM, "the shader wants a cube view and the texture has fewer than 6 layers", shader->name, tex->format, p_set_index, te.binding, tex->width, tex->height);
								te.textureView = fallback_cube_texture_view;
							} else if (tex->view_source != nullptr) {
								// Use slice base offsets so slice views don't
								// silently remap to mip 0 / layer 0 of the parent.
								WGPUTextureViewDescriptor vd = {};
								vd.format = tex->format;
								vd.dimension = swt_expected_dim;
								vd.baseMipLevel = tex->base_mipmap;
								vd.mipLevelCount = tex->mipmaps;
								vd.baseArrayLayer = tex->base_layer;
								vd.arrayLayerCount = (swt_expected_dim == WGPUTextureViewDimension_2D) ? 1 : tex->layers;
								vd.aspect = WGPUTextureAspect_All;
								WGPUTextureView fixed_view = wgpuTextureCreateView(tex->view_source, &vd);
								if (fixed_view) {
									te.textureView = fixed_view;
									us->temp_views.push_back(fixed_view);
								} else {
									te.textureView = tex->default_view;
								}
							} else {
								te.textureView = tex->default_view;
							}
						} else {
							te.textureView = tex->default_view;
						}
						us->bound_textures[te.binding] = tex;
						entries.push_back(te);
					}
				}
			} break;

			case UNIFORM_TYPE_IMAGE: {
				// Tint flattens binding arrays to single resources.
				// Only provide the first image for array bindings.
				if (uniform.ids.size() > 0) {
					WGTexture *tex = (WGTexture *)(uniform.ids[0].id);
					if (tex != nullptr) {
						WGPUBindGroupEntry entry = {};
						entry.binding = uniform.binding * 2;
						entry.textureView = tex->default_view;
						us->bound_textures[entry.binding] = tex;
						entries.push_back(entry);
					}
				}
			} break;

			case UNIFORM_TYPE_UNIFORM_BUFFER: {
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in uniform set.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2; // Preprocessing doubles all non-combined bindings.
				entry.buffer = buf->handle;
				entry.offset = 0;
				entry.size = buf->size;
				entries.push_back(entry);
			} break;

			case UNIFORM_TYPE_STORAGE_BUFFER: {
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in storage uniform.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2; // Preprocessing doubles all non-combined bindings.
				entry.offset = 0;
				// Alias detection: if this exact WGPUBuffer handle was already added as a
				// storage binding in this set, redirect the duplicate to the stub buffer.
				// This avoids the WebGPU "writable storage buffer aliasing" validation error
				// that fires when e.g. the particle system passes the same buffer for both
				// SourceEmission (binding 2) and DestEmission (binding 3).
				if (aliasing_stub_buffer && dup_storage_seen.has(buf->handle)) {
					static bool alias_stub_logged = false;
					if (!alias_stub_logged) {
						alias_stub_logged = true;
						WEBGPU_DIAG({ console.warn('[ALIAS-STUB] Writable storage buffer aliasing at set=' + $0 + ' binding=' + $1 + ', redirected to stub buffer'); }, (int)p_set_index, (int)uniform.binding);
					}
					entry.buffer = aliasing_stub_buffer;
					entry.size = ALIASING_STUB_BUFFER_SIZE;
				} else {
					dup_storage_seen[buf->handle] = i;
					entry.buffer = buf->handle;
					entry.size = buf->size;
				}
				entries.push_back(entry);
			} break;

			case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC:
			case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in dynamic uniform.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2;
				entry.buffer = buf->handle;
				entry.offset = 0;
				// Task 7.5: For dynamic persistent buffers, bind ONE slice (per_frame_size),
				// not the full physical allocation. The rest of the buffer holds the other
				// frames' slices, reached via the dynamic offset at bind time.
				if (buf->is_dynamic() && buf->per_frame_size > 0) {
					entry.size = buf->per_frame_size;
					us->dynamic_buffers.push_back(buf);
				} else {
					entry.size = buf->size;
				}
				entries.push_back(entry);
			} break;

			case UNIFORM_TYPE_TEXTURE_BUFFER:
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
				// Tint converts texture buffers to uniform/storage buffers. Bind as buffer.
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in texture buffer uniform.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2;
				entry.buffer = buf->handle;
				entry.offset = 0;
				entry.size = buf->size;
				entries.push_back(entry);
			} break;

			case UNIFORM_TYPE_IMAGE_BUFFER: {
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in image buffer uniform.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2;
				entry.buffer = buf->handle;
				entry.offset = 0;
				entry.size = buf->size;
				entries.push_back(entry);
			} break;

			default: {
				WARN_PRINT_ONCE(vformat("WebGPU: unhandled uniform type %d in uniform_set_create.", (int)uniform.type));
			} break;
		}
	}

	// Add shadow read bindings for read_write storage texture splits.
	// For each split, create a GPU copy of the original texture and bind it
	// at the shadow read slot (write_binding + 1).
	for (const KeyValue<uint32_t, uint32_t> &kv : shader->rw_storage_splits) {
		uint32_t split_grp = kv.key >> 16;
		uint32_t write_bnd = kv.key & 0xFFFF;
		uint32_t shadow_bnd = kv.value;
		if (split_grp != p_set_index) {
			continue;
		}
		// Find the original texture from the write binding.
		WGTexture *orig_tex = nullptr;
		if (us->bound_textures.has(write_bnd)) {
			orig_tex = us->bound_textures[write_bnd];
		}
		if (!orig_tex) {
			continue;
		}
		// ⚠ The shadow is only ever refreshed from a CPU upload (texture_update →
		// command_copy_buffer_to_texture). A texture the GPU writes — a render target or a
		// storage-bound texture that never receives a CopyDst upload — has no path to the
		// shadow at all, so the shader's read half returns zeros for the life of the set.
		// That is WA-01 cause A: CommonGrounds' jump-flood outline seeds from a
		// render-attachment texture and read an empty buffer on every pass.
		if ((orig_tex->usage & (WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_StorageBinding)) &&
				!(orig_tex->usage & WGPUTextureUsage_CopyDst)) {
			WARN_PRINT_ONCE(vformat("WebGPU: shader '%s' set %d binding %d reads a split read_write storage texture (%s, usage 0x%x) that the GPU produces and the CPU never uploads. Nothing can refresh its shadow copy, so this binding reads zeros every frame.",
					shader->name, (int)p_set_index, (int)write_bnd, _format_name(orig_tex->format), (unsigned)orig_tex->usage));
		}
		// Create a shadow texture with the same format and size.
		WGPUTextureDescriptor shadow_desc = {};
		shadow_desc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
		shadow_desc.dimension = orig_tex->dimension;
		shadow_desc.size = { orig_tex->width, orig_tex->height, orig_tex->depth };
		shadow_desc.format = orig_tex->format;
		shadow_desc.mipLevelCount = orig_tex->mipmaps;
		shadow_desc.sampleCount = orig_tex->sample_count;
		WGPUTexture shadow_tex = wgpuDeviceCreateTexture(device, &shadow_desc);
		if (!shadow_tex) {
			WARN_PRINT("WebGPU: failed to create shadow read texture for rw_storage split.");
			continue;
		}
		// NOTE: We intentionally do NOT copy original→shadow here.
		// The shadow will be populated by command_copy_buffer_to_texture
		// (called from texture_update) before any compute dispatch reads it.
		// An eager copy here races with later wgpuQueueWriteTexture on
		// Firefox/wgpu, overwriting shadow data with zeros.
		// Create a view and bind it at the shadow slot.
		WGPUTextureViewDescriptor vd = {};
		vd.format = orig_tex->format;
		vd.dimension = orig_tex->view_dimension;
		vd.baseMipLevel = 0;
		vd.mipLevelCount = orig_tex->mipmaps;
		vd.baseArrayLayer = 0;
		vd.arrayLayerCount = orig_tex->layers;
		vd.aspect = WGPUTextureAspect_All;
		WGPUTextureView shadow_view = wgpuTextureCreateView(shadow_tex, &vd);
		if (shadow_view) {
			WGPUBindGroupEntry shadow_entry = {};
			shadow_entry.binding = shadow_bnd;
			shadow_entry.textureView = shadow_view;
			entries.push_back(shadow_entry);
			us->rw_shadow_textures.push_back(shadow_tex);
			us->rw_shadow_views.push_back(shadow_view);
			// Register in the driver-level map so future texture_update calls
			// on the source also copy to this shadow.
			rw_shadow_copy_map[orig_tex->gpu_handle()].push_back(shadow_tex);
			us->rw_shadow_registrations.push_back({ orig_tex->gpu_handle(), shadow_tex });
		} else {
			wgpuTextureRelease(shadow_tex);
		}
	}

	// If this is the merged PC group, inject the push constant ring buffer at PUSH_CONSTANT_RING_BINDING.
	// Dynamic offset is 0 here; _flush_push_constants will rebind with the correct offset.
	if (is_pc_group) {
		WGPUBindGroupEntry pc_entry = {};
		pc_entry.binding = PUSH_CONSTANT_RING_BINDING;
		pc_entry.buffer = push_constant_ring_buffer;
		pc_entry.offset = 0;
		pc_entry.size = PUSH_CONSTANT_SLOT_ALIGNMENT;
		entries.push_back(pc_entry);
	}

	// Log any duplicate binding indices in bind group entries.
	for (uint32_t a = 0; a < entries.size(); a++) {
		for (uint32_t b = a + 1; b < entries.size(); b++) {
			if (entries[a].binding == entries[b].binding) {
				WEBGPU_DIAG({ console.error('[BG-DUP] set=' + $0 + ' binding=' + $1 + ' idx_a=' + $2 + ' idx_b=' + $3); }, (int)p_set_index, (int)entries[a].binding, (int)a, (int)b);
			}
		}
	}

	// ⚠ Content cache, not a create. `entries` is finished at this point and is the
	// whole identity of the bind group, so an identical (layout, entries) pair reuses
	// the group another uniform set already built. Everything else on WGUniformSet —
	// cached_entries, bound_textures, dynamic_buffers, source_shader, rebind_cache —
	// stays per-set and is untouched by the sharing.
	WGBindGroupCacheSlot *shared_slot = nullptr;
	WGPUBindGroup bg = _bind_group_shared_acquire(layout, entries, &shared_slot);
	if (bg == nullptr) {
		delete us;
		ERR_FAIL_V_MSG(UniformSetID(), "WebGPU: wgpuDeviceCreateBindGroup failed.");
	}

	us->handle = bg;
	us->shared_slot = shared_slot;
	// Cache entries and source shader for potential BGL rebinding.
	us->cached_entries.resize(entries.size());
	for (uint32_t i = 0; i < entries.size(); i++) {
		us->cached_entries[i] = entries[i];
	}
	us->source_shader = shader;
	us->source_shader_generation = shader->generation;
	// Validated by construction at this instant; the stamp is what lets
	// _resolve_source_shader skip the map lookup until the next shader_free.
	us->source_shader_checked_epoch = shader_free_epoch;
	return UniformSetID(us);
}

WGShader *RenderingDeviceDriverWebGPU::_resolve_source_shader(WGUniformSet *p_us) {
	if (!p_us->source_shader) {
		return nullptr;
	}
	if (p_us->source_shader_checked_epoch == shader_free_epoch) {
		// No shader has been freed since this was last proven live.
		return p_us->source_shader;
	}
	HashMap<WGShader *, uint64_t>::ConstIterator it = live_shader_generations.find(p_us->source_shader);
	if (it == live_shader_generations.end() || it->value != p_us->source_shader_generation) {
		// The shader is gone — or, worse, a different shader now occupies the
		// address. Either way this uniform set has no source shader any more.
		// Forgetting it is correct and total: every consumer below is written to
		// degrade to "no source information" rather than to guess.
		p_us->source_shader = nullptr;
		p_us->source_shader_generation = 0;
		p_us->source_shader_checked_epoch = shader_free_epoch;
		return nullptr;
	}
	p_us->source_shader_checked_epoch = shader_free_epoch;
	return p_us->source_shader;
}

// Returns a bind group valid against p_target_shader's BGL for p_set_idx, or
// NULLPTR when none can be produced. ⚠ A nullptr return is a contract with the
// caller: SKIP the set. It must never be turned back into p_us->handle.
//
// ⚠ Why there is no "did the create fail" check worth the name. emdawnwebgpu's
// `wgpuDeviceCreateBindGroup` allocates its wrapper first and only then calls
// `device.createBindGroup()` (library_webgpu.js), so it returns non-null
// unconditionally; and WebGPU's contagious-invalidity model means a validation
// failure yields a live-looking but internally invalid object rather than an
// error. The `if (!bg)` below is therefore effectively dead and is kept only as
// belt-and-braces. Error scopes cannot close the gap either: `popErrorScope`
// resolves through a JS promise, which cannot run while wasm holds the stack
// (the same constraint that rules out async pipeline creation here), so the
// answer would arrive frames late — and worse, pushing an error scope would
// CAPTURE the very validation error the `uncaptured_error` counter is the gate
// for, turning a regression into a silent pass.
//
// So the failure is detected BEFORE the create instead, structurally: WebGPU
// requires a bind group's entries to correspond exactly to its layout's, so a
// filtered entry list that does not cover every binding the target layout
// declares cannot produce a valid bind group. That check is synchronous, exact
// in the direction that matters, and cannot produce a false positive — it only
// ever fires where `wgpuDeviceCreateBindGroup` was already going to fail.
WGPUBindGroup RenderingDeviceDriverWebGPU::_get_compatible_bind_group(WGUniformSet *p_us, WGShader *p_target_shader, uint32_t p_set_idx) {
	// ⚠ Resolve BEFORE the identity comparison below. Comparing a raw
	// source_shader against a live target is an ABA test, not an identity test:
	// a freed shader's address can be reissued to the very shader being compared
	// against, and the fast path would then hand back a bind group built for a
	// dead layout.
	WGShader *source_shader = _resolve_source_shader(p_us);

	// Fast path: same shader or no shader info.
	if (!p_target_shader || source_shader == p_target_shader) {
		return p_us->handle;
	}
	if (p_set_idx >= (uint32_t)p_target_shader->bind_group_layouts.size()) {
		return p_us->handle;
	}

	// Check if the pipeline shader uses the same BGL or a merged PC layout.
	WGPUBindGroupLayout target_layout = p_target_shader->bind_group_layouts[p_set_idx];
	if (p_target_shader->merged_pc_group_layout && p_set_idx == p_target_shader->push_constant_bind_group) {
		target_layout = p_target_shader->merged_pc_group_layout;
	}

	// If source shader uses the same BGL, no rebind needed.
	WGPUBindGroupLayout source_layout = nullptr;
	if (source_shader && p_set_idx < (uint32_t)source_shader->bind_group_layouts.size()) {
		source_layout = source_shader->bind_group_layouts[p_set_idx];
		if (source_shader->merged_pc_group_layout && p_set_idx == source_shader->push_constant_bind_group) {
			source_layout = source_shader->merged_pc_group_layout;
		}
	}
	if (source_layout == target_layout) {
		return p_us->handle;
	}

	// Check rebind cache. ⚠ Only successful rebinds are ever cached, so a hit is
	// always a usable bind group; and the key holds a reference to its layout, so
	// the address cannot be recycled under the map.
	if (p_us->rebind_cache.has(target_layout)) {
		return p_us->rebind_cache[target_layout];
	}

	// --- Which bindings the target layout declares -------------------------
	// Computed before any adaptation work because it is also the pre-flight
	// check, and a set that cannot be adapted should cost nothing to reject.
	// The target BGL includes entries from bind_group_infos (reflecting Godot
	// uniforms) plus rw-storage shadow reads and potentially a push constant
	// entry — mirror shader_create_from_container's construction exactly.
	HashSet<uint32_t> target_bindings;
	if (p_set_idx < (uint32_t)p_target_shader->bind_group_infos.size()) {
		for (const auto &bge : p_target_shader->bind_group_infos[p_set_idx].entries) {
			target_bindings.insert(bge.layout_entry.binding);
			// For SWT, the layout_entry stores the texture binding; the sampler is at binding-1.
			if (bge.godot_type == RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE) {
				target_bindings.insert(bge.layout_entry.binding - 1); // Sampler binding.
			}
		}
	}
	// Add rw_storage shadow read bindings.
	for (const KeyValue<uint32_t, uint32_t> &kv : p_target_shader->rw_storage_splits) {
		uint32_t split_grp = kv.key >> 16;
		if (split_grp == p_set_idx) {
			target_bindings.insert(kv.value);
		}
	}
	// Add push constant ring buffer binding if this is the PC group.
	if (p_target_shader->merged_pc_group_layout && p_set_idx == p_target_shader->push_constant_bind_group) {
		target_bindings.insert(PUSH_CONSTANT_RING_BINDING);
	}

	// --- Pre-flight: can this uniform set cover that layout at all? ---------
	// Adaptation rewrites resources, never bindings, so the answer is decidable
	// from the cached entries alone. A binding the layout requires and the set
	// does not supply is an unconditional createBindGroup failure.
	{
		HashSet<uint32_t> supplied;
		for (const WGPUBindGroupEntry &e : p_us->cached_entries) {
			if (target_bindings.has(e.binding)) {
				supplied.insert(e.binding);
			}
		}
		if (supplied.size() != target_bindings.size()) {
			// ⚠ Deliberately NOT cached, in either direction. Caching the failure
			// is what turned one bad adaptation into ~1655 consecutive frames whose
			// command buffers were rejected at submit, because every later frame
			// took the poisoned hit and rebound the wrong-layout original. The
			// re-check costs two small hash sets and only runs while the set is
			// genuinely unusable against this pipeline.
			_cgperf.count(CGPerfChannel::C_BINDGROUP_REBIND_FAIL);
			const String _detail = "set=" + itos((int)p_set_idx) +
					" src=" + (source_shader ? source_shader->name : String("<freed>")) +
					" tgt=" + p_target_shader->name +
					" have=" + itos((int)supplied.size()) + "/" + itos((int)target_bindings.size());
			const CharString _detail_cs = _detail.utf8();
			_cgperf_push_event("bindgroup_rebind_fail", _detail_cs.get_data(), frames_drawn);
			WARN_PRINT_ONCE("WebGPU: a uniform set could not be adapted to the bound pipeline's bind group layout; the set is being SKIPPED. See __cgPerf counters.bindgroup_rebind_fail and the bindgroup_rebind_fail events for the shader pair and set index.");
			return nullptr;
		}
	}

	// Build adapted entries: copy cached entries and fix sampler type mismatches.
	LocalVector<WGPUBindGroupEntry> adapted;
	adapted.resize(p_us->cached_entries.size());
	for (uint32_t i = 0; i < p_us->cached_entries.size(); i++) {
		adapted[i] = p_us->cached_entries[i];
	}

	// Check sampler and texture entries for type mismatches between source and target BGLs.
	if (p_set_idx < (uint32_t)p_target_shader->bind_group_infos.size()) {
		for (auto &entry : adapted) {
			// --- Sampler adaptation ---
			if (entry.sampler != nullptr) {
				WGPUSamplerBindingType target_samp_type = WGPUSamplerBindingType_BindingNotUsed;
				for (const auto &bge : p_target_shader->bind_group_infos[p_set_idx].entries) {
					if (bge.layout_entry.binding == entry.binding &&
							bge.layout_entry.sampler.type != WGPUSamplerBindingType_BindingNotUsed) {
						target_samp_type = bge.layout_entry.sampler.type;
						break;
					}
				}
				// Fallback: check source shader for SWT sampler info.
				if (target_samp_type == WGPUSamplerBindingType_BindingNotUsed &&
						source_shader && p_set_idx < (uint32_t)source_shader->bind_group_infos.size()) {
					for (const auto &bge : source_shader->bind_group_infos[p_set_idx].entries) {
						if (bge.layout_entry.binding == entry.binding &&
								bge.layout_entry.sampler.type != WGPUSamplerBindingType_BindingNotUsed) {
							target_samp_type = bge.layout_entry.sampler.type;
							break;
						}
					}
				}

				WGPUSamplerBindingType source_samp_type = WGPUSamplerBindingType_BindingNotUsed;
				if (source_shader && p_set_idx < (uint32_t)source_shader->bind_group_infos.size()) {
					for (const auto &bge : source_shader->bind_group_infos[p_set_idx].entries) {
						if (bge.layout_entry.binding == entry.binding &&
								bge.layout_entry.sampler.type != WGPUSamplerBindingType_BindingNotUsed) {
							source_samp_type = bge.layout_entry.sampler.type;
							break;
						}
					}
				}

				if ((target_samp_type == WGPUSamplerBindingType_Filtering ||
							target_samp_type == WGPUSamplerBindingType_NonFiltering) &&
						source_samp_type == WGPUSamplerBindingType_Comparison && dummy_filtering_sampler) {
					entry.sampler = dummy_filtering_sampler;
				} else if (target_samp_type == WGPUSamplerBindingType_Comparison &&
						source_samp_type != WGPUSamplerBindingType_Comparison && dummy_comparison_sampler) {
					entry.sampler = dummy_comparison_sampler;
				}
			}

			// --- Texture view adaptation ---
			// If the target BGL expects Float but the entry has a depth-format texture view,
			// substitute the fallback float texture view.
			if (entry.textureView != nullptr) {
				WGPUTextureSampleType target_tex_sample = WGPUTextureSampleType_BindingNotUsed;
				for (const auto &bge : p_target_shader->bind_group_infos[p_set_idx].entries) {
					if (bge.layout_entry.binding == entry.binding &&
							bge.layout_entry.texture.sampleType != WGPUTextureSampleType_BindingNotUsed) {
						target_tex_sample = bge.layout_entry.texture.sampleType;
						break;
					}
				}
				// Check source BGL to detect if the texture was originally depth.
				WGPUTextureSampleType source_tex_sample = WGPUTextureSampleType_BindingNotUsed;
				if (source_shader && p_set_idx < (uint32_t)source_shader->bind_group_infos.size()) {
					for (const auto &bge : source_shader->bind_group_infos[p_set_idx].entries) {
						if (bge.layout_entry.binding == entry.binding &&
								bge.layout_entry.texture.sampleType != WGPUTextureSampleType_BindingNotUsed) {
							source_tex_sample = bge.layout_entry.texture.sampleType;
							break;
						}
					}
				}
				// Source was Depth, target expects Float → substitute fallback.
				if (source_tex_sample == WGPUTextureSampleType_Depth &&
						target_tex_sample == WGPUTextureSampleType_Float &&
						fallback_float_texture_view != nullptr) {
					WGTexture *src_tex = p_us->bound_textures.has(entry.binding) ? p_us->bound_textures[entry.binding] : nullptr;
					WGPUTextureFormat src_fmt = src_tex ? src_tex->format : WGPUTextureFormat_Undefined;
					_warn_fallback_substitution(FB_SITE_RETARGET_DEPTH, "a uniform set built for a depth binding was rebound to a shader that declares it as a filterable float texture", p_target_shader->name, src_fmt, p_set_idx, entry.binding, src_tex ? src_tex->width : 0, src_tex ? src_tex->height : 0);
					entry.textureView = fallback_float_texture_view;
				}

				// --- Texture view dimension adaptation ---
				// If the target BGL expects a different dimension (e.g. 2D vs Cube),
				// create a compatible view from the original texture.
				WGPUTextureViewDimension target_dim = WGPUTextureViewDimension_Undefined;
				for (const auto &bge : p_target_shader->bind_group_infos[p_set_idx].entries) {
					if (bge.layout_entry.binding == entry.binding &&
							bge.layout_entry.texture.viewDimension != WGPUTextureViewDimension_Undefined) {
						target_dim = bge.layout_entry.texture.viewDimension;
						break;
					}
				}
				if (target_dim != WGPUTextureViewDimension_Undefined &&
						p_us->bound_textures.has(entry.binding)) {
					WGTexture *tex = p_us->bound_textures[entry.binding];
					if (tex && tex->view_dimension != target_dim && tex->view_source) {
						// Use slice base offsets so slice views don't
						// silently remap to mip 0 / layer 0 of the parent.
						WGPUTextureViewDescriptor vd = {};
						vd.format = tex->format;
						vd.dimension = target_dim;
						vd.baseMipLevel = tex->base_mipmap;
						vd.mipLevelCount = tex->mipmaps;
						vd.baseArrayLayer = tex->base_layer;
						vd.arrayLayerCount = (target_dim == WGPUTextureViewDimension_2D) ? 1 : tex->layers;
						vd.aspect = WGPUTextureAspect_All;
						WGPUTextureView fixed = wgpuTextureCreateView(tex->view_source, &vd);
						if (fixed) {
							entry.textureView = fixed;
							p_us->temp_views.push_back(fixed);
						}
					}
				}
			}
		}
	}

	// Filter adapted entries: only keep entries whose binding exists in the target
	// BGL. `target_bindings` was computed above, before the adaptation work, so it
	// could double as the pre-flight check — adaptation rewrites resources, never
	// bindings, so filtering here is guaranteed to yield exactly the bindings the
	// pre-flight already proved present.
	LocalVector<WGPUBindGroupEntry> filtered;
	for (const auto &e : adapted) {
		if (target_bindings.has(e.binding)) {
			filtered.push_back(e);
		}
	}

	// Create re-bound bind group with target layout.
	perf.bind_group_cache_misses++;
	WGPUBindGroupDescriptor desc = {};
	desc.layout = target_layout;
	desc.entryCount = filtered.size();
	desc.entries = filtered.size() > 0 ? filtered.ptr() : nullptr;
	WGPUBindGroup bg = wgpuDeviceCreateBindGroup(device, &desc);
	_cgperf.count(CGPerfChannel::C_BINDGROUPS_CREATED);
	if (!bg) {
		// ⚠ Effectively unreachable on emdawnwebgpu (see the function header) —
		// kept so a backend that DOES return null cannot fall through into caching
		// a null and binding the wrong-layout original, which is what this branch
		// used to do.
		_cgperf.count(CGPerfChannel::C_BINDGROUP_REBIND_FAIL);
		const String _detail = "set=" + itos((int)p_set_idx) +
				" src=" + (source_shader ? source_shader->name : String("<freed>")) +
				" tgt=" + p_target_shader->name +
				" entries=" + itos((int)filtered.size()) + " create=null";
		const CharString _detail_cs = _detail.utf8();
		_cgperf_push_event("bindgroup_rebind_fail", _detail_cs.get_data(), frames_drawn);
		WARN_PRINT_ONCE(vformat("WebGPU: wgpuDeviceCreateBindGroup returned null while rebinding set=%d src=%s tgt=%s; the set is being SKIPPED.",
				(int)p_set_idx,
				source_shader ? source_shader->name : String("<freed>"),
				p_target_shader->name));
		return nullptr; // ⚠ Never p_us->handle: its layout is the WRONG one.
	}
	// ⚠ Retain the key. The layout belongs to p_target_shader, which can be freed
	// while this uniform set lives on; without the reference the address can be
	// recycled and a later lookup returns a bind group built for a dead layout.
	// Released in uniform_set_free beside the bind group it keys.
	wgpuBindGroupLayoutAddRef(target_layout);
	p_us->rebind_cache[target_layout] = bg; // ⚠ Successes only — never a failure.
	return bg;
}

void RenderingDeviceDriverWebGPU::uniform_set_free(UniformSetID p_uniform_set) {
	WGUniformSet *us = (WGUniformSet *)(p_uniform_set.id);
	ERR_FAIL_NULL(us);
	for (WGPUTextureView v : us->temp_views) {
		if (v) {
			wgpuTextureViewRelease(v);
		}
	}
	// Release shadow read textures/views from read_write storage splits.
	for (WGPUTextureView v : us->rw_shadow_views) {
		if (v) {
			wgpuTextureViewRelease(v);
		}
	}
	for (WGPUTexture t : us->rw_shadow_textures) {
		if (t) {
			wgpuTextureRelease(t);
		}
	}
	// Deregister shadow copy targets from the driver-level map.
	for (const WGUniformSet::RWShadowRegistration &reg : us->rw_shadow_registrations) {
		if (rw_shadow_copy_map.has(reg.source)) {
			LocalVector<WGPUTexture> &shadows = rw_shadow_copy_map[reg.source];
			for (int i = (int)shadows.size() - 1; i >= 0; i--) {
				if (shadows[i] == reg.shadow) {
					shadows.remove_at(i);
					break;
				}
			}
			if (shadows.is_empty()) {
				rw_shadow_copy_map.erase(reg.source);
			}
		}
	}
	// Release cached rebind bind groups AND the layouts they are keyed on — the
	// key holds a reference taken at insert time so the address could not be
	// recycled beneath the map. Only successful rebinds are ever cached, so both
	// halves are non-null; the guards are cheap insurance, not an expectation.
	for (const KeyValue<WGPUBindGroupLayout, WGPUBindGroup> &kv : us->rebind_cache) {
		if (kv.value) {
			wgpuBindGroupRelease(kv.value);
		}
		if (kv.key) {
			wgpuBindGroupLayoutRelease(kv.key);
		}
	}
	if (us->handle) {
		wgpuBindGroupRelease(us->handle);
	}
	// ⚠ After the handle release, and unconditionally: the slot holds its own
	// reference plus one per sharer, so a shared group outlives whichever set is
	// freed first and dies only with the last one.
	_bind_group_shared_release(us->shared_slot);
	delete us;
}

uint32_t RenderingDeviceDriverWebGPU::uniform_sets_get_dynamic_offsets(VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count) const {
	// Task 7.5: Pack frame_idx for every dynamic buffer across the given sets into
	// 4-bit slots of a single uint32_t mask. Matches the Vulkan driver's encoding —
	// command_bind_*_uniform_sets reads the same mask and unpacks (frame_idx & 0xF).
	uint32_t mask = 0;
	uint32_t shift = 0;
	for (uint32_t i = 0; i < p_set_count; i++) {
		const WGUniformSet *us = (const WGUniformSet *)p_uniform_sets[i].id;
		if (!us) {
			continue;
		}
		for (const WGBuffer *buf : us->dynamic_buffers) {
			if (!buf) {
				continue;
			}
			mask |= (buf->frame_idx & 0xFu) << shift;
			shift += 4u;
		}
	}
	return mask;
}

void RenderingDeviceDriverWebGPU::command_uniform_set_prepare_for_use(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
	// No-op: WebGPU doesn't need explicit preparation.
}

// =============================================================================
// TRANSFER
// =============================================================================

void RenderingDeviceDriverWebGPU::command_clear_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(buf);

	cmd->end_active_encoder();

	uint64_t size = (p_size == BUFFER_WHOLE_SIZE) ? (buf->size - p_offset) : p_size;
	size = (size + 3) & ~3ULL; // Must be multiple of 4.
	wgpuCommandEncoderClearBuffer(cmd->encoder, buf->handle, p_offset, size);
}

void RenderingDeviceDriverWebGPU::command_copy_buffer(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, BufferID p_dst_buffer, VectorView<BufferCopyRegion> p_regions) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *src = (WGBuffer *)(p_src_buffer.id);
	WGBuffer *dst = (WGBuffer *)(p_dst_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	// If the source buffer has a shadow map (CPU-side staging buffer), flush
	// the shadow map to the staging buffer's GPU handle first via the queue,
	// then use the command encoder to copy staging→dst.  We must NOT write
	// directly to dst via wgpuQueueWriteBuffer because writeBuffer calls are
	// NOT ordered relative to draw commands within the same submission — they
	// all take effect before any draw, so every canvas in the frame would see
	// the last-written value rather than the per-canvas value.  Using the
	// encoder copy preserves the staging→dst copy order relative to draws.
	if (src->shadow_map) {
		for (uint32_t i = 0; i < p_regions.size(); i++) {
			const BufferCopyRegion &region = p_regions[i];
			uint64_t size = (region.size + 3) & ~3ULL;
			wgpuQueueWriteBuffer(queue, src->handle, region.src_offset, src->shadow_map + region.src_offset, size);
		}
		// The specific regions have been flushed above. Clear map_dirty so the
		// subsequent buffer_unmap() doesn't redundantly flush the entire buffer.
		src->map_dirty = false;
		// Fall through to encoder copy below.
	}

	cmd->end_active_encoder();

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		const BufferCopyRegion &region = p_regions[i];
		uint64_t size = (region.size + 3) & ~3ULL;
		wgpuCommandEncoderCopyBufferToBuffer(cmd->encoder, src->handle, region.src_offset, dst->handle, region.dst_offset, size);
	}
}

void RenderingDeviceDriverWebGPU::command_copy_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<TextureCopyRegion> p_regions) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGTexture *src = (WGTexture *)(p_src_texture.id);
	WGTexture *dst = (WGTexture *)(p_dst_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	cmd->end_active_encoder();

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		const TextureCopyRegion &region = p_regions[i];

		WGPUTexelCopyTextureInfo src_copy = {};
		src_copy.texture = src->gpu_handle();
		src_copy.mipLevel = region.src_subresources.mipmap;
		src_copy.origin = { (uint32_t)region.src_offset.x, (uint32_t)region.src_offset.y, region.src_subresources.base_layer };
		src_copy.aspect = WGPUTextureAspect_All;

		WGPUTexelCopyTextureInfo dst_copy = {};
		dst_copy.texture = dst->gpu_handle();
		dst_copy.mipLevel = region.dst_subresources.mipmap;
		dst_copy.origin = { (uint32_t)region.dst_offset.x, (uint32_t)region.dst_offset.y, region.dst_subresources.base_layer };
		dst_copy.aspect = WGPUTextureAspect_All;

		WGPUExtent3D extent = { (uint32_t)region.size.x, (uint32_t)region.size.y, (uint32_t)region.size.z };

		wgpuCommandEncoderCopyTextureToTexture(cmd->encoder, &src_copy, &dst_copy, &extent);
	}
}

void RenderingDeviceDriverWebGPU::command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	// TODO: Create a minimal render pass with MSAA texture as color attachment
	// and the resolve target as resolveTarget. Begin and immediately end the pass.
	WARN_PRINT_ONCE("WebGPU: command_resolve_texture not yet implemented.");
}

// Return the byte size of a single texel for a given WGPUTextureFormat.
// Returns 0 for compressed or unknown formats.
static uint32_t _wgpu_format_byte_size(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_R8Unorm:
		case WGPUTextureFormat_R8Snorm:
		case WGPUTextureFormat_R8Uint:
		case WGPUTextureFormat_R8Sint:
			return 1;
		case WGPUTextureFormat_R16Uint:
		case WGPUTextureFormat_R16Sint:
		case WGPUTextureFormat_R16Float:
		case WGPUTextureFormat_RG8Unorm:
		case WGPUTextureFormat_RG8Snorm:
		case WGPUTextureFormat_RG8Uint:
		case WGPUTextureFormat_RG8Sint:
			return 2;
		case WGPUTextureFormat_R32Float:
		case WGPUTextureFormat_R32Uint:
		case WGPUTextureFormat_R32Sint:
		case WGPUTextureFormat_RG16Uint:
		case WGPUTextureFormat_RG16Sint:
		case WGPUTextureFormat_RG16Float:
		case WGPUTextureFormat_RGBA8Unorm:
		case WGPUTextureFormat_RGBA8UnormSrgb:
		case WGPUTextureFormat_RGBA8Snorm:
		case WGPUTextureFormat_RGBA8Uint:
		case WGPUTextureFormat_RGBA8Sint:
		case WGPUTextureFormat_BGRA8Unorm:
		case WGPUTextureFormat_BGRA8UnormSrgb:
		case WGPUTextureFormat_RGB10A2Unorm:
		case WGPUTextureFormat_RG11B10Ufloat:
			return 4;
		case WGPUTextureFormat_RG32Float:
		case WGPUTextureFormat_RG32Uint:
		case WGPUTextureFormat_RG32Sint:
		case WGPUTextureFormat_RGBA16Uint:
		case WGPUTextureFormat_RGBA16Sint:
		case WGPUTextureFormat_RGBA16Float:
			return 8;
		case WGPUTextureFormat_RGBA32Float:
		case WGPUTextureFormat_RGBA32Uint:
		case WGPUTextureFormat_RGBA32Sint:
			return 16;
		default:
			return 0;
	}
}

// Encode a clear Color into the raw texel bytes for a given WGPUTextureFormat.
// r_texel must point to at least 16 bytes and be pre-zeroed.
static void _encode_clear_texel(WGPUTextureFormat p_format, const Color &p_color, uint8_t *r_texel) {
	switch (p_format) {
		// Float32 formats.
		case WGPUTextureFormat_R32Float: {
			float v = p_color.r;
			memcpy(r_texel, &v, 4);
		} break;
		case WGPUTextureFormat_RG32Float: {
			float v[2] = { p_color.r, p_color.g };
			memcpy(r_texel, v, 8);
		} break;
		case WGPUTextureFormat_RGBA32Float: {
			float v[4] = { p_color.r, p_color.g, p_color.b, p_color.a };
			memcpy(r_texel, v, 16);
		} break;

		// Uint32 formats.
		case WGPUTextureFormat_R32Uint: {
			uint32_t v = (uint32_t)p_color.r;
			memcpy(r_texel, &v, 4);
		} break;
		case WGPUTextureFormat_RG32Uint: {
			uint32_t v[2] = { (uint32_t)p_color.r, (uint32_t)p_color.g };
			memcpy(r_texel, v, 8);
		} break;
		case WGPUTextureFormat_RGBA32Uint: {
			uint32_t v[4] = { (uint32_t)p_color.r, (uint32_t)p_color.g, (uint32_t)p_color.b, (uint32_t)p_color.a };
			memcpy(r_texel, v, 16);
		} break;

		// Sint32 formats.
		case WGPUTextureFormat_R32Sint: {
			int32_t v = (int32_t)p_color.r;
			memcpy(r_texel, &v, 4);
		} break;
		case WGPUTextureFormat_RG32Sint: {
			int32_t v[2] = { (int32_t)p_color.r, (int32_t)p_color.g };
			memcpy(r_texel, v, 8);
		} break;
		case WGPUTextureFormat_RGBA32Sint: {
			int32_t v[4] = { (int32_t)p_color.r, (int32_t)p_color.g, (int32_t)p_color.b, (int32_t)p_color.a };
			memcpy(r_texel, v, 16);
		} break;

		// Unorm8 formats.
		case WGPUTextureFormat_R8Unorm: {
			r_texel[0] = (uint8_t)CLAMP(p_color.r * 255.0f, 0.0f, 255.0f);
		} break;
		case WGPUTextureFormat_RG8Unorm: {
			r_texel[0] = (uint8_t)CLAMP(p_color.r * 255.0f, 0.0f, 255.0f);
			r_texel[1] = (uint8_t)CLAMP(p_color.g * 255.0f, 0.0f, 255.0f);
		} break;
		case WGPUTextureFormat_RGBA8Unorm:
		case WGPUTextureFormat_RGBA8UnormSrgb: {
			r_texel[0] = (uint8_t)CLAMP(p_color.r * 255.0f, 0.0f, 255.0f);
			r_texel[1] = (uint8_t)CLAMP(p_color.g * 255.0f, 0.0f, 255.0f);
			r_texel[2] = (uint8_t)CLAMP(p_color.b * 255.0f, 0.0f, 255.0f);
			r_texel[3] = (uint8_t)CLAMP(p_color.a * 255.0f, 0.0f, 255.0f);
		} break;
		case WGPUTextureFormat_BGRA8Unorm:
		case WGPUTextureFormat_BGRA8UnormSrgb: {
			r_texel[0] = (uint8_t)CLAMP(p_color.b * 255.0f, 0.0f, 255.0f);
			r_texel[1] = (uint8_t)CLAMP(p_color.g * 255.0f, 0.0f, 255.0f);
			r_texel[2] = (uint8_t)CLAMP(p_color.r * 255.0f, 0.0f, 255.0f);
			r_texel[3] = (uint8_t)CLAMP(p_color.a * 255.0f, 0.0f, 255.0f);
		} break;

		// Float16 formats.
		case WGPUTextureFormat_R16Float: {
			uint16_t v = Math::make_half_float(p_color.r);
			memcpy(r_texel, &v, 2);
		} break;
		case WGPUTextureFormat_RG16Float: {
			uint16_t v[2] = { Math::make_half_float(p_color.r), Math::make_half_float(p_color.g) };
			memcpy(r_texel, v, 4);
		} break;
		case WGPUTextureFormat_RGBA16Float: {
			uint16_t v[4] = { Math::make_half_float(p_color.r), Math::make_half_float(p_color.g),
				Math::make_half_float(p_color.b), Math::make_half_float(p_color.a) };
			memcpy(r_texel, v, 8);
		} break;

		// Uint16 formats.
		case WGPUTextureFormat_R16Uint: {
			uint16_t v = (uint16_t)p_color.r;
			memcpy(r_texel, &v, 2);
		} break;
		case WGPUTextureFormat_RG16Uint: {
			uint16_t v[2] = { (uint16_t)p_color.r, (uint16_t)p_color.g };
			memcpy(r_texel, v, 4);
		} break;
		case WGPUTextureFormat_RGBA16Uint: {
			uint16_t v[4] = { (uint16_t)p_color.r, (uint16_t)p_color.g,
				(uint16_t)p_color.b, (uint16_t)p_color.a };
			memcpy(r_texel, v, 8);
		} break;

		default:
			// Zero-fill for unhandled formats (already zeroed).
			break;
	}
}

void RenderingDeviceDriverWebGPU::command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(tex);

	cmd->end_active_encoder();

	if (tex->usage & WGPUTextureUsage_RenderAttachment) {
		// Fast path: clear via a zero-draw render pass (requires RenderAttachment usage).
		for (uint32_t mip = p_subresources.base_mipmap; mip < p_subresources.base_mipmap + p_subresources.mipmap_count; mip++) {
			for (uint32_t layer = p_subresources.base_layer; layer < p_subresources.base_layer + p_subresources.layer_count; layer++) {
				WGPUTextureViewDescriptor view_desc = {};
				view_desc.format = tex->format;
				view_desc.dimension = WGPUTextureViewDimension_2D;
				view_desc.baseMipLevel = mip;
				view_desc.mipLevelCount = 1;
				view_desc.baseArrayLayer = layer;
				view_desc.arrayLayerCount = 1;
				view_desc.aspect = WGPUTextureAspect_All;

				WGPUTextureView view = wgpuTextureCreateView(tex->view_source, &view_desc);

				WGPURenderPassColorAttachment color_att = {};
				color_att.view = view;
				color_att.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
				color_att.loadOp = WGPULoadOp_Clear;
				color_att.storeOp = WGPUStoreOp_Store;
				color_att.clearValue = { p_color.r, p_color.g, p_color.b, p_color.a };

				WGPURenderPassDescriptor rp_desc = {};
				rp_desc.colorAttachmentCount = 1;
				rp_desc.colorAttachments = &color_att;

				WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &rp_desc);
				wgpuRenderPassEncoderEnd(pass);
				wgpuRenderPassEncoderRelease(pass);
				wgpuTextureViewRelease(view);
			}
		}
	} else {
		// Fallback for textures without RenderAttachment usage (e.g. storage-only
		// compute textures). Uses wgpuQueueWriteTexture to fill with the clear color.
		ERR_FAIL_COND_MSG(!(tex->usage & WGPUTextureUsage_CopyDst),
				"Cannot clear texture: texture has neither RenderAttachment nor CopyDst usage.");

		uint32_t bpp = _wgpu_format_byte_size(tex->format);
		ERR_FAIL_COND_MSG(bpp == 0,
				"Cannot clear texture via writeTexture: unsupported format.");

		bool is_zero = (p_color.r == 0.0f && p_color.g == 0.0f && p_color.b == 0.0f && p_color.a == 0.0f);

		// Encode one texel of the clear color.
		uint8_t texel[16] = {};
		if (!is_zero) {
			_encode_clear_texel(tex->format, p_color, texel);
		}

		for (uint32_t mip = p_subresources.base_mipmap; mip < p_subresources.base_mipmap + p_subresources.mipmap_count; mip++) {
			for (uint32_t layer = p_subresources.base_layer; layer < p_subresources.base_layer + p_subresources.layer_count; layer++) {
				uint32_t w = MAX(1u, tex->width >> mip);
				uint32_t h = MAX(1u, tex->height >> mip);
				uint32_t row_bytes = w * bpp;

				// Fill a CPU buffer with the clear texel pattern.
				Vector<uint8_t> data;
				data.resize(row_bytes * h);
				uint8_t *ptr = data.ptrw();

				if (is_zero) {
					memset(ptr, 0, data.size());
				} else {
					for (uint32_t y = 0; y < h; y++) {
						for (uint32_t x = 0; x < w; x++) {
							memcpy(ptr + y * row_bytes + x * bpp, texel, bpp);
						}
					}
				}

				WGPUTexelCopyTextureInfo dst = {};
				dst.texture = tex->gpu_handle();
				dst.mipLevel = mip;
				dst.origin = { 0, 0, layer };
				dst.aspect = WGPUTextureAspect_All;

				WGPUTexelCopyBufferLayout layout = {};
				layout.offset = 0;
				layout.bytesPerRow = row_bytes;
				layout.rowsPerImage = h;

				WGPUExtent3D extent = { w, h, 1 };

				wgpuQueueWriteTexture(queue, &dst, ptr, data.size(), &layout, &extent);
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(tex);

	cmd->end_active_encoder();

	bool has_depth = is_depth_format_wgpu(tex->format);
	bool has_stencil = has_stencil_wgpu(tex->format);

	for (uint32_t mip = p_subresources.base_mipmap; mip < p_subresources.base_mipmap + p_subresources.mipmap_count; mip++) {
		for (uint32_t layer = p_subresources.base_layer; layer < p_subresources.base_layer + p_subresources.layer_count; layer++) {
			WGPUTextureViewDescriptor view_desc = {};
			view_desc.format = tex->format;
			view_desc.dimension = WGPUTextureViewDimension_2D;
			view_desc.baseMipLevel = mip;
			view_desc.mipLevelCount = 1;
			view_desc.baseArrayLayer = layer;
			view_desc.arrayLayerCount = 1;
			view_desc.aspect = WGPUTextureAspect_All;

			WGPUTextureView view = wgpuTextureCreateView(tex->view_source, &view_desc);

			WGPURenderPassDepthStencilAttachment ds_att = {};
			ds_att.view = view;
			if (has_depth) {
				ds_att.depthLoadOp = WGPULoadOp_Clear;
				ds_att.depthStoreOp = WGPUStoreOp_Store;
				ds_att.depthClearValue = p_depth;
			} else {
				ds_att.depthLoadOp = WGPULoadOp_Undefined;
				ds_att.depthStoreOp = WGPUStoreOp_Undefined;
				ds_att.depthReadOnly = true;
			}
			if (has_stencil) {
				ds_att.stencilLoadOp = WGPULoadOp_Clear;
				ds_att.stencilStoreOp = WGPUStoreOp_Store;
				ds_att.stencilClearValue = p_stencil;
			} else {
				ds_att.stencilLoadOp = WGPULoadOp_Undefined;
				ds_att.stencilStoreOp = WGPUStoreOp_Undefined;
				ds_att.stencilReadOnly = true;
			}

			WGPURenderPassDescriptor rp_desc = {};
			rp_desc.depthStencilAttachment = &ds_att;

			WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &rp_desc);
			wgpuRenderPassEncoderEnd(pass);
			wgpuRenderPassEncoderRelease(pass);
			wgpuTextureViewRelease(view);
		}
	}
}

void RenderingDeviceDriverWebGPU::command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *src = (WGBuffer *)(p_src_buffer.id);
	WGTexture *dst = (WGTexture *)(p_dst_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	cmd->end_active_encoder();

	// Compressed formats must pass a block-aligned copy extent. For mip levels
	// smaller than the block size (e.g. a 2x2 mip of a BC3 texture), the physical
	// size is the next block multiple, and WebGPU rejects non-multiple extents.
	uint32_t block_w = 1, block_h = 1;
	if (dst->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(dst->rd_format, block_w, block_h);
	}

	// When the source buffer has a CPU shadow_map (WebGPU staging buffers),
	// use wgpuQueueWriteTexture to upload data directly from CPU memory
	// to the GPU texture. This bypasses the GPU staging buffer entirely,
	// avoiding the need to flush shadow_map → GPU buffer first.
	const bool use_write_texture = (src->shadow_map != nullptr);

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		const BufferTextureCopyRegion &region = p_regions[i];

		uint32_t copy_w = (uint32_t)region.texture_region_size.x;
		uint32_t copy_h = (uint32_t)region.texture_region_size.y;
		if (block_w > 1 || block_h > 1) {
			copy_w = ((copy_w + block_w - 1) / block_w) * block_w;
			copy_h = ((copy_h + block_h - 1) / block_h) * block_h;
		}

		WGPUTexelCopyTextureInfo dst_copy = {};
		dst_copy.texture = dst->gpu_handle();
		dst_copy.mipLevel = region.texture_subresource.mipmap;
		dst_copy.origin = { (uint32_t)region.texture_offset.x, (uint32_t)region.texture_offset.y, region.texture_subresource.layer };
		dst_copy.aspect = WGPUTextureAspect_All;

		WGPUExtent3D extent = { copy_w, copy_h, (uint32_t)region.texture_region_size.z };

		uint32_t aligned_bpr = ((region.row_pitch + 255) / 256) * 256; // 256-byte aligned.
		uint32_t rows_per_image = (block_h > 1) ? (copy_h / block_h) : copy_h;

		if (use_write_texture) {
			// Direct CPU→GPU upload via queue.writeTexture — no GPU staging buffer needed.
			WGPUTexelCopyBufferLayout layout = {};
			layout.offset = 0; // Data pointer already points to the right offset.
			layout.bytesPerRow = aligned_bpr;
			layout.rowsPerImage = rows_per_image;

			const uint8_t *data_ptr = src->shadow_map + region.buffer_offset;
			uint64_t data_size = (uint64_t)aligned_bpr * rows_per_image;

			wgpuQueueWriteTexture(queue, &dst_copy, data_ptr, data_size, &layout, &extent);
		} else {
			// Standard path: copy from GPU buffer to texture.
			WGPUTexelCopyBufferInfo src_info = {};
			src_info.buffer = src->handle;
			src_info.layout.offset = region.buffer_offset;
			src_info.layout.bytesPerRow = aligned_bpr;
			src_info.layout.rowsPerImage = rows_per_image;

			wgpuCommandEncoderCopyBufferToTexture(cmd->encoder, &src_info, &dst_copy, &extent);
		}
	}

	// When we used the writeTexture path, data went directly from the shadow_map
	// to the GPU texture — the staging buffer's GPU-side copy was never involved.
	// Clear map_dirty so the subsequent buffer_unmap() is a no-op instead of
	// redundantly flushing the entire staging buffer (often 32MB) to the GPU.
	if (use_write_texture) {
		src->map_dirty = false;
	}

	// If the destination texture has read_write storage shadow copies,
	// replay the same writeTexture data to each shadow. This is more
	// reliable than texture-to-texture copy on Firefox/wgpu, which can
	// race with the preceding writeTexture on some implementations.
	WGPUTexture dst_handle = dst->gpu_handle();
	if (use_write_texture && rw_shadow_copy_map.has(dst_handle)) {
		const LocalVector<WGPUTexture> &shadows = rw_shadow_copy_map[dst_handle];
		static int _shadow_write_log = 0;
		if (_shadow_write_log < 10) {
			WEBGPU_DIAG({ console.log('[SHADOW-WRITE] shadow_count=' + $0 + ' regions=' + $1); }, (int)shadows.size(), (int)p_regions.size());
			_shadow_write_log++;
		}
		for (WGPUTexture shadow : shadows) {
			for (uint32_t i = 0; i < p_regions.size(); i++) {
				const BufferTextureCopyRegion &region = p_regions[i];

				uint32_t s_copy_w = (uint32_t)region.texture_region_size.x;
				uint32_t s_copy_h = (uint32_t)region.texture_region_size.y;
				if (block_w > 1 || block_h > 1) {
					s_copy_w = ((s_copy_w + block_w - 1) / block_w) * block_w;
					s_copy_h = ((s_copy_h + block_h - 1) / block_h) * block_h;
				}

				WGPUTexelCopyTextureInfo shd_copy = {};
				shd_copy.texture = shadow;
				shd_copy.mipLevel = region.texture_subresource.mipmap;
				shd_copy.origin = { (uint32_t)region.texture_offset.x, (uint32_t)region.texture_offset.y, region.texture_subresource.layer };
				shd_copy.aspect = WGPUTextureAspect_All;

				uint32_t s_aligned_bpr = ((region.row_pitch + 255) / 256) * 256;
				uint32_t s_rows = (block_h > 1) ? (s_copy_h / block_h) : s_copy_h;

				WGPUTexelCopyBufferLayout shd_layout = {};
				shd_layout.offset = 0;
				shd_layout.bytesPerRow = s_aligned_bpr;
				shd_layout.rowsPerImage = s_rows;

				const uint8_t *data_ptr = src->shadow_map + region.buffer_offset;
				uint64_t data_size = (uint64_t)s_aligned_bpr * s_rows;

				WGPUExtent3D shd_extent = { s_copy_w, s_copy_h, (uint32_t)region.texture_region_size.z };
				wgpuQueueWriteTexture(queue, &shd_copy, data_ptr, data_size, &shd_layout, &shd_extent);
			}
		}
	} else if (!use_write_texture && rw_shadow_copy_map.has(dst_handle)) {
		// GPU buffer path: record shadow copies on the same command encoder so
		// they execute after the preceding buffer-to-texture copy.
		const LocalVector<WGPUTexture> &shadows = rw_shadow_copy_map[dst_handle];
		for (WGPUTexture shadow : shadows) {
			WGPUTexelCopyTextureInfo shd_src = {};
			shd_src.texture = dst_handle;
			shd_src.mipLevel = 0;
			shd_src.origin = { 0, 0, 0 };
			shd_src.aspect = WGPUTextureAspect_All;
			WGPUTexelCopyTextureInfo shd_dst = {};
			shd_dst.texture = shadow;
			shd_dst.mipLevel = 0;
			shd_dst.origin = { 0, 0, 0 };
			shd_dst.aspect = WGPUTextureAspect_All;
			WGPUExtent3D shd_extent = { dst->width, dst->height, dst->depth };
			wgpuCommandEncoderCopyTextureToTexture(cmd->encoder, &shd_src, &shd_dst, &shd_extent);
		}
	}
}

// Single-call multi-layer buffer→texture upload. The WGSL queue.writeTexture
// API supports `extent.depthOrArrayLayers > 1` for 2D-array textures, with
// consecutive layers laid out at `rowsPerImage * bytesPerRow` byte stride
// in the source buffer. The engine packs all N layers contiguously in the
// staging buffer, so we issue a single wgpuQueueWriteTexture covering
// [layer .. layer+N) instead of looping. Each wgpuQueueWriteTexture call
// crosses wasm→JS→WebGPU and incurs ~9-11 ms fixed overhead, so this saves
// (N-1) × ~10 ms during initial Texture2DArray uploads.
void RenderingDeviceDriverWebGPU::command_copy_buffer_to_texture_layered(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, const BufferTextureCopyRegion &p_base_region, uint32_t p_layer_count, uint64_t p_per_layer_byte_stride) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *src = (WGBuffer *)(p_src_buffer.id);
	WGTexture *dst = (WGTexture *)(p_dst_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	if (p_layer_count == 0) {
		return;
	}

	cmd->end_active_encoder();

	// Block-aligned copy extent (matches command_copy_buffer_to_texture).
	uint32_t block_w = 1, block_h = 1;
	if (dst->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(dst->rd_format, block_w, block_h);
	}

	uint32_t copy_w = (uint32_t)p_base_region.texture_region_size.x;
	uint32_t copy_h = (uint32_t)p_base_region.texture_region_size.y;
	if (block_w > 1 || block_h > 1) {
		copy_w = ((copy_w + block_w - 1) / block_w) * block_w;
		copy_h = ((copy_h + block_h - 1) / block_h) * block_h;
	}

	WGPUTexelCopyTextureInfo dst_copy = {};
	dst_copy.texture = dst->gpu_handle();
	dst_copy.mipLevel = p_base_region.texture_subresource.mipmap;
	// .origin.z is the starting array layer; extent.depthOrArrayLayers covers N.
	dst_copy.origin = { (uint32_t)p_base_region.texture_offset.x, (uint32_t)p_base_region.texture_offset.y, p_base_region.texture_subresource.layer };
	dst_copy.aspect = WGPUTextureAspect_All;

	WGPUExtent3D extent = { copy_w, copy_h, p_layer_count };

	uint32_t aligned_bpr = ((p_base_region.row_pitch + 255) / 256) * 256; // 256-byte aligned per WebGPU spec.
	uint32_t rows_per_image = (block_h > 1) ? (copy_h / block_h) : copy_h;

	// Sanity check: layer stride must match aligned_bpr * rows_per_image, else
	// consecutive layers in staging won't be at the offsets WebGPU expects.
	// _texture_initialize_layered packs with this exact stride.
	const uint64_t expected_stride = (uint64_t)aligned_bpr * rows_per_image;
	if (p_per_layer_byte_stride != expected_stride) {
		// Fall back to the per-layer default behavior — preserves correctness
		// at the cost of the optimization. Should not happen with our caller.
		for (uint32_t i = 0; i < p_layer_count; i++) {
			BufferTextureCopyRegion r = p_base_region;
			r.texture_subresource.layer += i;
			r.buffer_offset += i * p_per_layer_byte_stride;
			command_copy_buffer_to_texture(p_cmd_buffer, p_src_buffer, p_dst_texture, p_dst_texture_layout, r);
		}
		return;
	}

	const bool use_write_texture = (src->shadow_map != nullptr);

	if (use_write_texture) {
		// Direct CPU→GPU upload via queue.writeTexture covering all N layers.
		WGPUTexelCopyBufferLayout layout = {};
		layout.offset = 0;
		layout.bytesPerRow = aligned_bpr;
		layout.rowsPerImage = rows_per_image;

		const uint8_t *data_ptr = src->shadow_map + p_base_region.buffer_offset;
		uint64_t data_size = expected_stride * (uint64_t)p_layer_count;

		wgpuQueueWriteTexture(queue, &dst_copy, data_ptr, data_size, &layout, &extent);

		// Data went directly from shadow_map → GPU texture. Clear map_dirty so
		// buffer_unmap() doesn't redundantly flush the entire staging buffer.
		src->map_dirty = false;
	} else {
		// Standard path: GPU buffer → texture, single command covering N layers.
		WGPUTexelCopyBufferInfo src_info = {};
		src_info.buffer = src->handle;
		src_info.layout.offset = p_base_region.buffer_offset;
		src_info.layout.bytesPerRow = aligned_bpr;
		src_info.layout.rowsPerImage = rows_per_image;

		wgpuCommandEncoderCopyBufferToTexture(cmd->encoder, &src_info, &dst_copy, &extent);
	}
}

// Direct CPU->GPU multi-layer texture write. Mirrors the writeTexture branch
// of command_copy_buffer_to_texture_layered, but takes a CPU pointer directly
// instead of going through a transfer worker's GPU staging buffer + shadow_map.
//
// Save vs transfer-worker path on tier 1024 (75 layers, 300 MB total):
//   - 1x wgpuDeviceCreateBuffer(300 MB) eliminated (peak VRAM -300 MB)
//   - 1x command encoder begin/end eliminated
//   - 1x pipeline-barrier no-op eliminated
//   - The single multi-layer wgpuQueueWriteTexture is the same as before.
void RenderingDeviceDriverWebGPU::texture_initialize_direct_layered(TextureID p_dst_texture, TextureLayout p_dst_layout, const uint8_t *p_cpu_data, uint64_t p_total_size, uint32_t p_aligned_bpr, uint32_t p_rows_per_image, uint32_t p_width, uint32_t p_height, uint32_t p_layer_count, uint32_t p_base_layer, uint32_t p_mip_level) {
	WGTexture *dst = (WGTexture *)(p_dst_texture.id);
	ERR_FAIL_NULL(dst);
	ERR_FAIL_NULL(p_cpu_data);
	if (p_layer_count == 0 || p_total_size == 0) {
		return;
	}

	// Block-aligned copy extent (matches command_copy_buffer_to_texture).
	uint32_t block_w = 1, block_h = 1;
	if (dst->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(dst->rd_format, block_w, block_h);
	}
	uint32_t copy_w = p_width;
	uint32_t copy_h = p_height;
	if (block_w > 1 || block_h > 1) {
		copy_w = ((copy_w + block_w - 1) / block_w) * block_w;
		copy_h = ((copy_h + block_h - 1) / block_h) * block_h;
	}

	WGPUTexelCopyTextureInfo dst_copy = {};
	dst_copy.texture = dst->gpu_handle();
	dst_copy.mipLevel = p_mip_level;
	dst_copy.origin = { 0, 0, p_base_layer };
	dst_copy.aspect = WGPUTextureAspect_All;

	WGPUExtent3D extent = { copy_w, copy_h, p_layer_count };

	WGPUTexelCopyBufferLayout layout = {};
	layout.offset = 0;
	layout.bytesPerRow = p_aligned_bpr;
	layout.rowsPerImage = p_rows_per_image;

	wgpuQueueWriteTexture(queue, &dst_copy, p_cpu_data, p_total_size, &layout, &extent);
}

void RenderingDeviceDriverWebGPU::command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_dst_buffer, VectorView<BufferTextureCopyRegion> p_regions) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGTexture *src = (WGTexture *)(p_src_texture.id);
	WGBuffer *dst = (WGBuffer *)(p_dst_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	cmd->end_active_encoder();

	// Block-alignment: see command_copy_buffer_to_texture for the rationale.
	uint32_t block_w = 1, block_h = 1;
	if (src->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(src->rd_format, block_w, block_h);
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		const BufferTextureCopyRegion &region = p_regions[i];

		uint32_t copy_w = (uint32_t)region.texture_region_size.x;
		uint32_t copy_h = (uint32_t)region.texture_region_size.y;
		if (block_w > 1 || block_h > 1) {
			copy_w = ((copy_w + block_w - 1) / block_w) * block_w;
			copy_h = ((copy_h + block_h - 1) / block_h) * block_h;
		}

		WGPUTexelCopyTextureInfo src_copy = {};
		src_copy.texture = src->gpu_handle();
		src_copy.mipLevel = region.texture_subresource.mipmap;
		src_copy.origin = { (uint32_t)region.texture_offset.x, (uint32_t)region.texture_offset.y, region.texture_subresource.layer };
		src_copy.aspect = WGPUTextureAspect_All;

		// WGPUTexelCopyBufferInfo combines the buffer handle + layout (Dawn API)
		// Use the actual GPU texture's pixel size for bytesPerRow — promoted
		// formats (R8→R32Float etc.) have a different bpp than the engine expects.
		uint32_t gpu_bpp = wgpu_format_pixel_size(src->format);
		uint32_t actual_row_bytes = copy_w * gpu_bpp;
		WGPUTexelCopyBufferInfo dst_info = {};
		dst_info.buffer = dst->handle;
		dst_info.layout.offset = region.buffer_offset;
		dst_info.layout.bytesPerRow = ((actual_row_bytes + 255) / 256) * 256;
		dst_info.layout.rowsPerImage = (block_h > 1) ? (copy_h / block_h) : copy_h;

		WGPUExtent3D extent = { copy_w, copy_h, (uint32_t)region.texture_region_size.z };

		wgpuCommandEncoderCopyTextureToBuffer(cmd->encoder, &src_copy, &dst_info, &extent);
	}
}

// =============================================================================
// PIPELINE
// =============================================================================

void RenderingDeviceDriverWebGPU::pipeline_free(PipelineID p_pipeline) {
	WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_pipeline.id);
	ERR_FAIL_NULL(pw);
	if (pw->pending > 0) {
		// Deferred creation in flight: the last callback releases and deletes.
		pw->freed = true;
		return;
	}
	_pipeline_wrapper_destroy(pw);
}

void RenderingDeviceDriverWebGPU::pipeline_creation_set_deferred(bool p_deferred) {
	deferred_pipeline_creation = p_deferred;
}

bool RenderingDeviceDriverWebGPU::pipeline_is_ready(PipelineID p_pipeline) {
	WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_pipeline.id);
	ERR_FAIL_NULL_V(pw, true);
	// Completions are delivered by the per-frame wgpuInstanceProcessEvents in fence_wait (and
	// spontaneously); polling here would add a JS call per draw while anything is pending.
	return pw->pending == 0;
}

void RenderingDeviceDriverWebGPU::command_bind_push_constants(CommandBufferID p_cmd_buffer, ShaderID p_shader, uint32_t p_first_index, VectorView<uint32_t> p_data) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	uint32_t offset = p_first_index * sizeof(uint32_t);
	uint32_t size = p_data.size() * sizeof(uint32_t);
	ERR_FAIL_COND(offset + size > WGCommandBuffer::MAX_PUSH_CONSTANT_SIZE);

	memcpy(cmd->push_constant_data + offset, &p_data[0], size);
	cmd->push_constant_data_len = MAX(cmd->push_constant_data_len, offset + size);
	cmd->push_constants_dirty = true;
}

void RenderingDeviceDriverWebGPU::_flush_push_constants(WGCommandBuffer *p_cmd_buf, WGShader *p_shader) {
	if (!p_cmd_buf->push_constants_dirty || p_cmd_buf->push_constant_data_len == 0 || !p_shader) {
		perf.push_constant_skipped++;
		return;
	}
	if (p_shader->push_constant_bind_group == UINT32_MAX || !push_constant_bind_group) {
		p_cmd_buf->push_constants_dirty = false;
		perf.push_constant_skipped++;
		return; // Shader has no push constants.
	}

	perf.push_constant_writes++;

	// Write push constant data to CPU shadow buffer (batched GPU write at submit time).
	uint32_t aligned_size = (p_cmd_buf->push_constant_data_len + PUSH_CONSTANT_SLOT_ALIGNMENT - 1) & ~(PUSH_CONSTANT_SLOT_ALIGNMENT - 1);

	if (push_constant_ring_offset + aligned_size > PUSH_CONSTANT_RING_SIZE) {
		// Ring overflow: flush + submit to freeze all prior dispatches/draws' data, then reset.
		// This guarantees earlier work in the submitted command buffer sees correct push
		// constant values (wgpuQueueWriteBuffer is ordered-before submit).
		perf.ring_overflows++;

		// Remember which encoder type was active so we can restart the correct one.
		const bool was_render = (p_cmd_buf->render_encoder != nullptr);
		const bool was_compute = (p_cmd_buf->compute_encoder != nullptr);

		// 1. Flush any dirty shadow data.
		if (push_constant_shadow_dirty_start < push_constant_shadow_dirty_end) {
			wgpuQueueWriteBuffer(queue, push_constant_ring_buffer, push_constant_shadow_dirty_start,
					push_constant_shadow + push_constant_shadow_dirty_start,
					push_constant_shadow_dirty_end - push_constant_shadow_dirty_start);
			push_constant_shadow_dirty_start = UINT32_MAX;
			push_constant_shadow_dirty_end = 0;
		}

		// 2. End current pass (render or compute) before finishing encoder.
		if (p_cmd_buf->render_encoder) {
			wgpuRenderPassEncoderEnd(p_cmd_buf->render_encoder);
			wgpuRenderPassEncoderRelease(p_cmd_buf->render_encoder);
			p_cmd_buf->render_encoder = nullptr;
		}
		if (p_cmd_buf->compute_encoder) {
			wgpuComputePassEncoderEnd(p_cmd_buf->compute_encoder);
			wgpuComputePassEncoderRelease(p_cmd_buf->compute_encoder);
			p_cmd_buf->compute_encoder = nullptr;
		}

		// 3. Finish + submit the current command buffer (non-blocking).
		if (p_cmd_buf->encoder) {
			WGPUCommandBuffer finished = wgpuCommandEncoderFinish(p_cmd_buf->encoder, nullptr);
			if (finished) {
				wgpuQueueSubmit(queue, 1, &finished);
				wgpuCommandBufferRelease(finished);
			}
			wgpuCommandEncoderRelease(p_cmd_buf->encoder);
			p_cmd_buf->encoder = nullptr;
		}

		// 4. Reset ring offset — submitted data is frozen by queue ordering.
		push_constant_ring_offset = 0;

		// 5. Create fresh encoder.
		p_cmd_buf->encoder = wgpuDeviceCreateCommandEncoder(device, nullptr);

		if (was_compute) {
			// 6a. Restart compute pass and rebind state.
			WGPUComputePassDescriptor cp_desc = {};
			p_cmd_buf->compute_encoder = wgpuCommandEncoderBeginComputePass(p_cmd_buf->encoder, &cp_desc);
			p_cmd_buf->active_encoder = WGCommandBuffer::COMPUTE;

			// Rebind compute pipeline.
			WGPipelineWrapper *pw = p_cmd_buf->render_state.current_pipeline;
			if (pw) {
				wgpuComputePassEncoderSetPipeline(p_cmd_buf->compute_encoder, pw->compute_handle);
				if (pw->shader) {
					for (uint32_t gap_idx : pw->shader->gap_bind_group_indices) {
						wgpuComputePassEncoderSetBindGroup(p_cmd_buf->compute_encoder, gap_idx, empty_bind_group, 0, nullptr);
					}
				}
			}

			// Rebind all bind groups from saved state.
			for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
				const auto &bs = p_cmd_buf->last_bound_state[i];
				if (bs.group) {
					wgpuComputePassEncoderSetBindGroup(p_cmd_buf->compute_encoder, i, bs.group, bs.dynamic_offset_count, bs.dynamic_offsets);
				}
			}

			// Invalidate redundancy caches.
			for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
				p_cmd_buf->bound_bind_groups[i] = nullptr;
			}
		} else if (was_render) {
			// 6b. Restart render pass with LoadOp::Load to preserve framebuffer content.
			WGRenderPass *rp = p_cmd_buf->render_state.render_pass;
			WGFramebuffer *fb = p_cmd_buf->render_state.framebuffer;
			if (rp && fb) {
				const WGRenderPass::SubpassInfo &subpass = rp->subpasses[p_cmd_buf->render_state.current_subpass];

				LocalVector<WGPURenderPassColorAttachment> color_attachments;
				for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
					const RDD::AttachmentReference &ref = subpass.color_references[i];
					WGPURenderPassColorAttachment att = {};
					att.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;

					if (ref.attachment == RDD::AttachmentReference::UNUSED) {
						att.view = nullptr;
						att.loadOp = WGPULoadOp_Load;
						att.storeOp = WGPUStoreOp_Discard;
						color_attachments.push_back(att);
						continue;
					}

					if (ref.attachment < fb->attachment_views.size()) {
						att.view = fb->attachment_views[ref.attachment];
					}
					if (i < subpass.resolve_references.size()) {
						const RDD::AttachmentReference &res_ref = subpass.resolve_references[i];
						if (res_ref.attachment != RDD::AttachmentReference::UNUSED &&
								res_ref.attachment < fb->attachment_views.size()) {
							att.resolveTarget = fb->attachment_views[res_ref.attachment];
						}
					}
					att.loadOp = WGPULoadOp_Load;
					att.storeOp = WGPUStoreOp_Store;
					color_attachments.push_back(att);
				}

				WGPURenderPassDepthStencilAttachment ds_att = {};
				WGPURenderPassDepthStencilAttachment *ds_att_ptr = nullptr;
				const RDD::AttachmentReference &ds_ref = subpass.depth_stencil_reference;
				if (ds_ref.attachment != RDD::AttachmentReference::UNUSED &&
						ds_ref.attachment < fb->attachment_views.size()) {
					ds_att.view = fb->attachment_views[ds_ref.attachment];
					if (ds_ref.attachment < rp->attachments.size()) {
						WGPUTextureFormat wgpu_fmt = _data_format_to_wgpu(rp->attachments[ds_ref.attachment].format);
						bool has_depth = is_depth_format_wgpu(wgpu_fmt);
						bool has_stencil = has_stencil_wgpu(wgpu_fmt);
						if (has_depth) {
							ds_att.depthLoadOp = WGPULoadOp_Load;
							ds_att.depthStoreOp = WGPUStoreOp_Store;
						} else {
							ds_att.depthLoadOp = WGPULoadOp_Undefined;
							ds_att.depthStoreOp = WGPUStoreOp_Undefined;
							ds_att.depthReadOnly = true;
						}
						if (has_stencil) {
							ds_att.stencilLoadOp = WGPULoadOp_Load;
							ds_att.stencilStoreOp = WGPUStoreOp_Store;
						} else {
							ds_att.stencilLoadOp = WGPULoadOp_Undefined;
							ds_att.stencilStoreOp = WGPUStoreOp_Undefined;
							ds_att.stencilReadOnly = true;
						}
					} else {
						ds_att.depthLoadOp = WGPULoadOp_Load;
						ds_att.depthStoreOp = WGPUStoreOp_Store;
						ds_att.depthClearValue = 1.0f;
						ds_att.stencilLoadOp = WGPULoadOp_Load;
						ds_att.stencilStoreOp = WGPUStoreOp_Store;
					}
					ds_att_ptr = &ds_att;
				}

				WGPURenderPassDescriptor pass_desc = {};
				pass_desc.colorAttachmentCount = color_attachments.size();
				pass_desc.colorAttachments = color_attachments.ptr();
				pass_desc.depthStencilAttachment = ds_att_ptr;

				p_cmd_buf->render_encoder = wgpuCommandEncoderBeginRenderPass(p_cmd_buf->encoder, &pass_desc);
				p_cmd_buf->active_encoder = WGCommandBuffer::RENDER;

				// ⚠ A new encoder means a default viewport and scissor and no pipeline. Nothing
				// below restores the viewport or the scissor, so the caches must be dropped or
				// the next set_viewport/set_scissor would be skipped as redundant and the rest
				// of the pass would draw at the full-attachment extents.
				p_cmd_buf->render_state.reset_encoder_redundancy();

				// Rebind render pipeline.
				WGPipelineWrapper *pw = p_cmd_buf->render_state.current_pipeline;
				if (pw) {
					wgpuRenderPassEncoderSetPipeline(p_cmd_buf->render_encoder, pw->render_handle);
					// ⚠ The BASE handle, never the Uint16 strip variant: a strip draw after this
					// restart must re-select its variant, and this is what makes it do so.
					p_cmd_buf->render_state.last_set_pipeline = pw->render_handle;
					wgpuRenderPassEncoderSetStencilReference(p_cmd_buf->render_encoder, pw->stencil_reference);
					if (pw->shader) {
						for (uint32_t gap_idx : pw->shader->gap_bind_group_indices) {
							wgpuRenderPassEncoderSetBindGroup(p_cmd_buf->render_encoder, gap_idx, empty_bind_group, 0, nullptr);
						}
					}
				}

				// Rebind all bind groups from saved state.
				for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
					const auto &bs = p_cmd_buf->last_bound_state[i];
					if (bs.group) {
						wgpuRenderPassEncoderSetBindGroup(p_cmd_buf->render_encoder, i, bs.group, bs.dynamic_offset_count, bs.dynamic_offsets);
					}
				}

				// Rebind vertex buffers.
				for (uint32_t i = 0; i < WGCommandBuffer::RenderState::MAX_VERTEX_BINDINGS; i++) {
					if (p_cmd_buf->render_state.current_vertex_buffers[i]) {
						wgpuRenderPassEncoderSetVertexBuffer(p_cmd_buf->render_encoder, i,
								p_cmd_buf->render_state.current_vertex_buffers[i],
								p_cmd_buf->render_state.current_vertex_offsets[i], WGPU_WHOLE_SIZE);
					}
				}

				// Rebind index buffer.
				if (p_cmd_buf->render_state.current_index_buffer) {
					wgpuRenderPassEncoderSetIndexBuffer(p_cmd_buf->render_encoder,
							p_cmd_buf->render_state.current_index_buffer,
							p_cmd_buf->render_state.current_index_format,
							p_cmd_buf->render_state.current_index_offset, WGPU_WHOLE_SIZE);
				}

				// Invalidate redundancy caches (state was just rebound fresh).
				for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
					p_cmd_buf->bound_bind_groups[i] = nullptr;
				}
			}
		}
	}

	memcpy(push_constant_shadow + push_constant_ring_offset, p_cmd_buf->push_constant_data, p_cmd_buf->push_constant_data_len);

	// Track dirty range for batched flush.
	if (push_constant_ring_offset < push_constant_shadow_dirty_start) {
		push_constant_shadow_dirty_start = push_constant_ring_offset;
	}
	uint32_t end = push_constant_ring_offset + aligned_size;
	if (end > push_constant_shadow_dirty_end) {
		push_constant_shadow_dirty_end = end;
	}

	uint32_t dynamic_offset = push_constant_ring_offset;

	// Choose which bind group to rebind at the PC group:
	// - If the shader has a merged layout (material + PC) AND the material uniform set
	//   was previously bound, use that combined bind group.
	// - Otherwise, fall back to the universal PC-only bind group.
	WGPUBindGroup pc_bind_group_to_use;
	bool use_merged = (p_shader->merged_pc_group_layout && p_cmd_buf->current_pc_bind_group != nullptr);
	if (use_merged) {
		pc_bind_group_to_use = p_cmd_buf->current_pc_bind_group;
	} else {
		pc_bind_group_to_use = push_constant_bind_group;
	}

	// Task 7.5: If the merged PC group also contains material dynamic-offset UBOs,
	// we need to preserve those offsets while patching in the new PC ring offset.
	// command_bind_*_uniform_sets saved the material offsets in
	// pc_group_material_dyn_offsets[] in binding order; the PC ring's own dynamic
	// offset is appended last (the PC ring binding is always the highest binding
	// in the merged group — see rendering_shader_container_webgpu.cpp).
	uint32_t dyn_offsets[WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN + 1];
	uint32_t num_dyn_offsets;
	if (use_merged && p_cmd_buf->pc_group_material_dyn_count > 0) {
		uint32_t mat_count = p_cmd_buf->pc_group_material_dyn_count;
		if (mat_count > WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN) {
			mat_count = WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN;
		}
		for (uint32_t j = 0; j < mat_count; j++) {
			dyn_offsets[j] = p_cmd_buf->pc_group_material_dyn_offsets[j];
		}
		dyn_offsets[mat_count] = dynamic_offset;
		num_dyn_offsets = mat_count + 1;
	} else {
		dyn_offsets[0] = dynamic_offset;
		num_dyn_offsets = 1;
	}

	// Bind the push constant ring buffer bind group with the assembled dynamic offsets.
	if (p_cmd_buf->render_encoder) {
		wgpuRenderPassEncoderSetBindGroup(p_cmd_buf->render_encoder, p_shader->push_constant_bind_group, pc_bind_group_to_use, num_dyn_offsets, dyn_offsets);
	} else if (p_cmd_buf->compute_encoder) {
		wgpuComputePassEncoderSetBindGroup(p_cmd_buf->compute_encoder, p_shader->push_constant_bind_group, pc_bind_group_to_use, num_dyn_offsets, dyn_offsets);
	}

	p_cmd_buf->last_flushed_pc_offset = push_constant_ring_offset;
	push_constant_ring_offset += aligned_size;
	p_cmd_buf->push_constants_dirty = false;
}

bool RenderingDeviceDriverWebGPU::pipeline_cache_create(const Vector<uint8_t> &p_data) {
	return true; // No-op.
}

void RenderingDeviceDriverWebGPU::pipeline_cache_free() {
	// No-op.
}

size_t RenderingDeviceDriverWebGPU::pipeline_cache_query_size() {
	// We don't implement a pipeline cache, but must return non-zero so
	// RenderingDevice::update_pipeline_cache() doesn't emit an error every frame.
	return 1;
}

Vector<uint8_t> RenderingDeviceDriverWebGPU::pipeline_cache_serialize() {
	return Vector<uint8_t>();
}

// =============================================================================
// RENDERING
// =============================================================================

RDD::RenderPassID RenderingDeviceDriverWebGPU::render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) {
	WGRenderPass *rp = new WGRenderPass();
	rp->view_count = p_view_count;

	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		rp->attachments.push_back(p_attachments[i]);
	}

	for (uint32_t i = 0; i < p_subpasses.size(); i++) {
		WGRenderPass::SubpassInfo sp;
		sp.color_references = p_subpasses[i].color_references;
		sp.input_references = p_subpasses[i].input_references;
		sp.depth_stencil_reference = p_subpasses[i].depth_stencil_reference;
		sp.resolve_references = p_subpasses[i].resolve_references;
		rp->subpasses.push_back(sp);
	}

	return RenderPassID(rp);
}

void RenderingDeviceDriverWebGPU::render_pass_free(RenderPassID p_render_pass) {
	WGRenderPass *rp = (WGRenderPass *)(p_render_pass.id);
	delete rp;
}

void RenderingDeviceDriverWebGPU::command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_clear_values) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGRenderPass *rp = (WGRenderPass *)(p_render_pass.id);
	WGFramebuffer *fb = (WGFramebuffer *)(p_framebuffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(rp);
	ERR_FAIL_NULL(fb);

	perf.render_passes++;

	// End any active encoder.
	cmd->end_active_encoder();

	// Invalidate bind group state tracking (new encoder = clean state).
	cmd->invalidate_bind_groups();

	// Store render state.
	cmd->render_state.render_pass = rp;
	cmd->render_state.framebuffer = fb;
	cmd->render_state.current_subpass = 0;
	cmd->render_state.render_area_width = p_rect.size.x > 0 ? (uint32_t)p_rect.size.x : fb->width;
	cmd->render_state.render_area_height = p_rect.size.y > 0 ? (uint32_t)p_rect.size.y : fb->height;
	// The render area's ORIGIN is load-bearing, not just its size: a shadow-atlas pass renders
	// into one sub-rect of a shared texture and its scissor arrives in absolute attachment
	// coordinates. Without the origin, command_render_set_scissor() has nothing to compare an
	// absolute x against but a width, and every off-origin pass is scissored away. See RL-048.
	cmd->render_state.render_area_x = p_rect.position.x > 0 ? (uint32_t)p_rect.position.x : 0;
	cmd->render_state.render_area_y = p_rect.position.y > 0 ? (uint32_t)p_rect.position.y : 0;

	ERR_FAIL_COND(rp->subpasses.size() == 0);
	const WGRenderPass::SubpassInfo &subpass = rp->subpasses[0];

	// Track ONLY subpass-referenced attachments for intra-pass conflict detection.
	// Only textures in the actual render pass descriptor create sync scope constraints.
	cmd->render_state.reset_current_pass_attachments();
	for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
		uint32_t att_idx = subpass.color_references[i].attachment;
		if (att_idx != RDD::AttachmentReference::UNUSED && att_idx < fb->attachments.size()) {
			WGTexture *tex = fb->attachments[att_idx];
			if (tex) {
				cmd->render_state.add_current_pass_attachment(tex->gpu_handle());
			}
		}
	}
	if (subpass.depth_stencil_reference.attachment != RDD::AttachmentReference::UNUSED &&
			subpass.depth_stencil_reference.attachment < fb->attachments.size()) {
		WGTexture *tex = fb->attachments[subpass.depth_stencil_reference.attachment];
		if (tex) {
			cmd->render_state.add_current_pass_attachment(tex->gpu_handle());
		}
	}

	// Proactive encoder isolation: if any current-pass attachment has BOTH
	// TextureBinding and RenderAttachment usage, this pass may cause an
	// intra-pass sync scope conflict. Split the encoder BEFORE the pass so
	// previous rendering work is preserved even if this pass's command
	// buffer gets invalidated by the conflict.
	{
		bool has_dual_usage = false;
		for (uint32_t i = 0; i < cmd->render_state.current_pass_attachment_count; i++) {
			// We don't have the WGTexture* for current_pass_attachments (only WGPUTexture),
			// so check the framebuffer's attachments for usage bits.
			for (uint32_t j = 0; j < fb->attachments.size(); j++) {
				WGTexture *tex = fb->attachments[j];
				if (tex) {
					WGPUTexture gpu_tex = tex->gpu_handle();
					if (gpu_tex == cmd->render_state.current_pass_attachments[i] &&
							(tex->usage & WGPUTextureUsage_TextureBinding) &&
							(tex->usage & WGPUTextureUsage_RenderAttachment)) {
						has_dual_usage = true;
						break;
					}
				}
			}
			if (has_dual_usage) {
				break;
			}
		}
		if (encoder_isolation && has_dual_usage && cmd->encoder) {
			// Flush push constant ring buffer before mid-frame submit.
			if (push_constant_shadow_dirty_start < push_constant_shadow_dirty_end) {
				wgpuQueueWriteBuffer(queue, push_constant_ring_buffer, push_constant_shadow_dirty_start,
						push_constant_shadow + push_constant_shadow_dirty_start,
						push_constant_shadow_dirty_end - push_constant_shadow_dirty_start);
				push_constant_shadow_dirty_start = UINT32_MAX;
				push_constant_shadow_dirty_end = 0;
			}
			// Split: submit everything so far, start a fresh encoder.
			// Counted and timed: mid-frame submits were invisible outside
			// WEBGPU_VERBOSE's [DIAG-SUBMIT], and they are a frame-pacing suspect.
			_cgperf.count(CGPerfChannel::C_ENCODER_SPLITS);
			WGPUCommandBuffer finished = wgpuCommandEncoderFinish(cmd->encoder, nullptr);
			if (finished) {
				const double split_submit_t0 = _cgperf_now_ms();
				wgpuQueueSubmit(queue, 1, &finished);
				cgperf_frame_submit_ms += _cgperf_now_ms() - split_submit_t0;
				wgpuCommandBufferRelease(finished);
			}
			wgpuCommandEncoderRelease(cmd->encoder);
			cmd->encoder = wgpuDeviceCreateCommandEncoder(device, nullptr);
			cmd->invalidate_bind_groups();
		}
	}

	// --- Helper lambdas for op mapping ---
	auto map_load_op = [](AttachmentLoadOp op) -> WGPULoadOp {
		switch (op) {
			case ATTACHMENT_LOAD_OP_LOAD:
				return WGPULoadOp_Load;
			case ATTACHMENT_LOAD_OP_CLEAR:
				return WGPULoadOp_Clear;
			default:
				return WGPULoadOp_Clear; // DONT_CARE → Clear (WebGPU has no DONT_CARE; Clear is safest)
		}
	};
	auto map_store_op = [](AttachmentStoreOp op) -> WGPUStoreOp {
		switch (op) {
			case ATTACHMENT_STORE_OP_STORE:
				return WGPUStoreOp_Store;
			default:
				return WGPUStoreOp_Discard; // DONT_CARE
		}
	};

	// --- Build color attachments ---
	// clear_values is indexed by attachment index, matching Vulkan/Godot convention.
	LocalVector<WGPURenderPassColorAttachment> color_attachments;
	for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
		const RDD::AttachmentReference &ref = subpass.color_references[i];

		WGPURenderPassColorAttachment att = {};
		att.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;

		if (ref.attachment == RDD::AttachmentReference::UNUSED) {
			// Unused attachment slot: provide a dummy null entry.
			att.view = nullptr;
			att.loadOp = WGPULoadOp_Load;
			att.storeOp = WGPUStoreOp_Discard;
			color_attachments.push_back(att);
			continue;
		}

		// Attachment view from framebuffer.
		if (ref.attachment < fb->attachment_views.size()) {
			att.view = fb->attachment_views[ref.attachment];
		}

		// Resolve target (MSAA).
		if (i < subpass.resolve_references.size()) {
			const RDD::AttachmentReference &res_ref = subpass.resolve_references[i];
			if (res_ref.attachment != RDD::AttachmentReference::UNUSED &&
					res_ref.attachment < fb->attachment_views.size()) {
				att.resolveTarget = fb->attachment_views[res_ref.attachment];
			}
		}

		// Load/store ops and clear value from attachment description.
		if (ref.attachment < rp->attachments.size()) {
			const RDD::Attachment &attach_desc = rp->attachments[ref.attachment];
			att.loadOp = map_load_op(attach_desc.load_op);
			// WebGPU emulates Vulkan subpasses as separate render passes.
			// For the first subpass in a multi-subpass pass, force Store to
			// preserve MSAA data for subsequent subpasses (e.g. transparent pass).
			if (rp->subpasses.size() > 1) {
				att.storeOp = WGPUStoreOp_Store;
			} else {
				att.storeOp = map_store_op(attach_desc.store_op);
			}

			if (att.loadOp == WGPULoadOp_Clear && ref.attachment < p_clear_values.size()) {
				const Color &c = p_clear_values[ref.attachment].color;
				att.clearValue = { c.r, c.g, c.b, c.a };
			}

			// WebGPU swap chain textures have undefined content each frame.
			// Force LOAD→CLEAR so the alpha channel starts at 1.0 (opaque).
			if (rp->is_swap_chain_pass && att.loadOp == WGPULoadOp_Load) {
				att.loadOp = WGPULoadOp_Clear;
				att.clearValue = { 0.0, 0.0, 0.0, 1.0 };
			}
		} else {
			att.loadOp = WGPULoadOp_Load;
			att.storeOp = WGPUStoreOp_Store;
		}

		color_attachments.push_back(att);
	}

	// --- Build depth/stencil attachment ---
	WGPURenderPassDepthStencilAttachment ds_att = {};
	WGPURenderPassDepthStencilAttachment *ds_att_ptr = nullptr;

	const RDD::AttachmentReference &ds_ref = subpass.depth_stencil_reference;
	if (ds_ref.attachment != RDD::AttachmentReference::UNUSED &&
			ds_ref.attachment < fb->attachment_views.size()) {
		ds_att.view = fb->attachment_views[ds_ref.attachment];

		if (ds_ref.attachment < rp->attachments.size()) {
			const RDD::Attachment &attach_desc = rp->attachments[ds_ref.attachment];
			WGPUTextureFormat wgpu_fmt = _data_format_to_wgpu(attach_desc.format);
			bool has_depth = is_depth_format_wgpu(wgpu_fmt);
			bool has_stencil = has_stencil_wgpu(wgpu_fmt);

			if (has_depth) {
				ds_att.depthLoadOp = map_load_op(attach_desc.load_op);
				// Force Store for multi-subpass passes (see color attachment comment).
				if (rp->subpasses.size() > 1) {
					ds_att.depthStoreOp = WGPUStoreOp_Store;
				} else {
					ds_att.depthStoreOp = map_store_op(attach_desc.store_op);
				}
				if (ds_att.depthLoadOp == WGPULoadOp_Clear && ds_ref.attachment < p_clear_values.size()) {
					ds_att.depthClearValue = p_clear_values[ds_ref.attachment].depth;
				} else {
					ds_att.depthClearValue = 1.0f;
				}
			} else {
				ds_att.depthLoadOp = WGPULoadOp_Undefined;
				ds_att.depthStoreOp = WGPUStoreOp_Undefined;
				ds_att.depthReadOnly = true;
			}

			if (has_stencil) {
				ds_att.stencilLoadOp = map_load_op(attach_desc.stencil_load_op);
				// Force Store for multi-subpass passes (see color attachment comment).
				if (rp->subpasses.size() > 1) {
					ds_att.stencilStoreOp = WGPUStoreOp_Store;
				} else {
					ds_att.stencilStoreOp = map_store_op(attach_desc.stencil_store_op);
				}
				if (ds_att.stencilLoadOp == WGPULoadOp_Clear && ds_ref.attachment < p_clear_values.size()) {
					ds_att.stencilClearValue = p_clear_values[ds_ref.attachment].stencil;
				}
			} else {
				ds_att.stencilLoadOp = WGPULoadOp_Undefined;
				ds_att.stencilStoreOp = WGPUStoreOp_Undefined;
				ds_att.stencilReadOnly = true;
			}
		} else {
			// Fallback: load and store everything.
			ds_att.depthLoadOp = WGPULoadOp_Load;
			ds_att.depthStoreOp = WGPUStoreOp_Store;
			ds_att.depthClearValue = 1.0f;
			ds_att.stencilLoadOp = WGPULoadOp_Load;
			ds_att.stencilStoreOp = WGPUStoreOp_Store;
		}
		ds_att_ptr = &ds_att;
	}

	// --- Begin render pass ---
	// --- Diagnostic: verify swap chain view maps to correct JS object ---
#ifdef WEBGPU_VERBOSE
	if (rp->is_swap_chain_pass && color_attachments.size() > 0) {
		static int _sc_view_log = 0;
		if (_sc_view_log < 5) {
			WGPUTextureView view = color_attachments[0].view;
			int load_op_int = (int)color_attachments[0].loadOp;
			int store_op_int = (int)color_attachments[0].storeOp;
			EM_ASM({
				var viewPtr = $0;
				var jsView = WebGPU.getJsObject(viewPtr);
				var viewType = jsView ? jsView.constructor.name : 'null';
				var viewLabel = jsView ? jsView.label : 'N/A';
				console.log('[SC-VIEW#' + $3 + '] viewPtr=' + viewPtr +
					' jsType=' + viewType +
					' label=' + viewLabel +
					' loadOp=' + $1 + ' storeOp=' + $2);
				// Check if the view's texture matches the canvas surface texture.
				var canvas = document.querySelector('#canvas');
				if (canvas) {
					var ctx = canvas.getContext('webgpu');
					if (ctx) {
						try {
							var surfTex = ctx.getCurrentTexture();
							var surfView = surfTex.createView();
							console.log('[SC-VIEW#' + $3 + '] surfaceTex=' + surfTex.width + 'x' + surfTex.height +
								' fmt=' + surfTex.format + ' usage=' + surfTex.usage);
						} catch (e) {
							console.log('[SC-VIEW#' + $3 + '] getCurrentTexture error: ' + e.message);
						}
					}
				} }, (int)(uintptr_t)view, load_op_int, store_op_int, _sc_view_log);
			_sc_view_log++;
		}
	}
#endif // WEBGPU_VERBOSE

	WGPURenderPassDescriptor pass_desc = {};
	pass_desc.colorAttachmentCount = color_attachments.size();
	pass_desc.colorAttachments = color_attachments.ptr();
	pass_desc.depthStencilAttachment = ds_att_ptr;

	cmd->render_encoder = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &pass_desc);
	cmd->active_encoder = WGCommandBuffer::RENDER;

	// Reset cached state — new render pass requires binding everything fresh.
	cmd->render_state.reset_encoder_redundancy();
	cmd->render_state.current_pipeline = nullptr;
	cmd->render_state.pipeline_unavailable = false;
	cmd->render_state.current_index_buffer = nullptr;
	cmd->render_state.current_index_offset = 0;
	memset(cmd->render_state.current_vertex_buffers, 0, sizeof(cmd->render_state.current_vertex_buffers));
	memset(cmd->render_state.current_vertex_offsets, 0, sizeof(cmd->render_state.current_vertex_offsets));
}

void RenderingDeviceDriverWebGPU::command_end_render_pass(CommandBufferID p_cmd_buffer) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	// Temporary: log render pass ends to track pass boundaries.
	static int _rp_end_log = 0;
	if (_rp_end_log < 30) {
		WEBGPU_DIAG({ console.log('[RP-END#' + $0 + '] ' + $1 + 'x' + $2); }, _rp_end_log, cmd->render_state.render_area_width, cmd->render_state.render_area_height);
		_rp_end_log++;
	}

	if (cmd->render_encoder) {
		wgpuRenderPassEncoderEnd(cmd->render_encoder);
		wgpuRenderPassEncoderRelease(cmd->render_encoder);
		cmd->render_encoder = nullptr;
	}
	cmd->active_encoder = WGCommandBuffer::NONE;
	cmd->render_state = {};
}

void RenderingDeviceDriverWebGPU::command_next_render_subpass(CommandBufferID p_cmd_buffer, CommandBufferType p_cmd_buffer_type) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	// End current render pass encoder.
	if (cmd->render_encoder) {
		wgpuRenderPassEncoderEnd(cmd->render_encoder);
		wgpuRenderPassEncoderRelease(cmd->render_encoder);
		cmd->render_encoder = nullptr;
	}

	// Advance to next subpass.
	cmd->render_state.current_subpass++;

	WGRenderPass *rp = cmd->render_state.render_pass;
	WGFramebuffer *fb = cmd->render_state.framebuffer;
	ERR_FAIL_NULL(rp);
	ERR_FAIL_NULL(fb);
	ERR_FAIL_COND(cmd->render_state.current_subpass >= rp->subpasses.size());

	const WGRenderPass::SubpassInfo &subpass = rp->subpasses[cmd->render_state.current_subpass];

	// --- Build color attachments for the new subpass ---
	// For subsequent subpasses, we LOAD (not clear) color/depth since we want to preserve
	// what was drawn in previous subpasses on shared attachments.
	LocalVector<WGPURenderPassColorAttachment> color_attachments;
	for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
		const RDD::AttachmentReference &ref = subpass.color_references[i];

		WGPURenderPassColorAttachment att = {};
		att.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;

		if (ref.attachment == RDD::AttachmentReference::UNUSED) {
			att.view = nullptr;
			att.loadOp = WGPULoadOp_Load;
			att.storeOp = WGPUStoreOp_Discard;
			color_attachments.push_back(att);
			continue;
		}

		if (ref.attachment < fb->attachment_views.size()) {
			att.view = fb->attachment_views[ref.attachment];
		}

		// Resolve target (MSAA).
		if (i < subpass.resolve_references.size()) {
			const RDD::AttachmentReference &res_ref = subpass.resolve_references[i];
			if (res_ref.attachment != RDD::AttachmentReference::UNUSED &&
					res_ref.attachment < fb->attachment_views.size()) {
				att.resolveTarget = fb->attachment_views[res_ref.attachment];
			}
		}

		// Load from previous subpass output, store for next use.
		att.loadOp = WGPULoadOp_Load;
		att.storeOp = WGPUStoreOp_Store;

		color_attachments.push_back(att);
	}

	// --- Build depth/stencil attachment ---
	WGPURenderPassDepthStencilAttachment ds_att = {};
	WGPURenderPassDepthStencilAttachment *ds_att_ptr = nullptr;

	const RDD::AttachmentReference &ds_ref = subpass.depth_stencil_reference;
	if (ds_ref.attachment != RDD::AttachmentReference::UNUSED &&
			ds_ref.attachment < fb->attachment_views.size()) {
		ds_att.view = fb->attachment_views[ds_ref.attachment];

		if (ds_ref.attachment < rp->attachments.size()) {
			const RDD::Attachment &attach_desc = rp->attachments[ds_ref.attachment];
			WGPUTextureFormat wgpu_fmt = _data_format_to_wgpu(attach_desc.format);
			bool has_depth = is_depth_format_wgpu(wgpu_fmt);
			bool has_stencil = has_stencil_wgpu(wgpu_fmt);

			if (has_depth) {
				ds_att.depthLoadOp = WGPULoadOp_Load;
				ds_att.depthStoreOp = WGPUStoreOp_Store;
				ds_att.depthClearValue = 0.0f;
			} else {
				ds_att.depthLoadOp = WGPULoadOp_Undefined;
				ds_att.depthStoreOp = WGPUStoreOp_Undefined;
				ds_att.depthReadOnly = true;
			}

			if (has_stencil) {
				ds_att.stencilLoadOp = WGPULoadOp_Load;
				ds_att.stencilStoreOp = WGPUStoreOp_Store;
			} else {
				ds_att.stencilLoadOp = WGPULoadOp_Undefined;
				ds_att.stencilStoreOp = WGPUStoreOp_Undefined;
				ds_att.stencilReadOnly = true;
			}
		} else {
			ds_att.depthLoadOp = WGPULoadOp_Load;
			ds_att.depthStoreOp = WGPUStoreOp_Store;
			ds_att.depthClearValue = 1.0f;
			ds_att.stencilLoadOp = WGPULoadOp_Load;
			ds_att.stencilStoreOp = WGPUStoreOp_Store;
		}
		ds_att_ptr = &ds_att;
	}

	// --- Begin new render pass for this subpass ---
	WGPURenderPassDescriptor pass_desc = {};
	pass_desc.colorAttachmentCount = color_attachments.size();
	pass_desc.colorAttachments = color_attachments.ptr();
	pass_desc.depthStencilAttachment = ds_att_ptr;

	cmd->render_encoder = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &pass_desc);
	cmd->active_encoder = WGCommandBuffer::RENDER;

	// Reset pipeline state — new render pass requires re-binding everything.
	cmd->render_state.reset_encoder_redundancy();
	cmd->render_state.current_pipeline = nullptr;
	cmd->render_state.pipeline_unavailable = false;
	cmd->render_state.current_index_buffer = nullptr;
	cmd->render_state.current_index_offset = 0;
	memset(cmd->render_state.current_vertex_buffers, 0, sizeof(cmd->render_state.current_vertex_buffers));
	memset(cmd->render_state.current_vertex_offsets, 0, sizeof(cmd->render_state.current_vertex_offsets));
}

void RenderingDeviceDriverWebGPU::command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	if (p_viewports.size() > 0) {
		const Rect2i &vp = p_viewports[0]; // WebGPU supports only one viewport.
		// Redundant setViewport is a wasted WASM→JS→GPU-process crossing, and the engine
		// re-issues the same rect for every draw list on a render target. The cache is
		// per-ENCODER (see WGCommandBuffer::RenderState) — dropped whenever a new render pass
		// or a mid-pass restart begins, because those reset the viewport to the attachment.
		WGCommandBuffer::RenderState &rs = cmd->render_state;
		if (rs.has_last_viewport &&
				rs.last_viewport[0] == vp.position.x && rs.last_viewport[1] == vp.position.y &&
				rs.last_viewport[2] == vp.size.x && rs.last_viewport[3] == vp.size.y) {
			return;
		}
		wgpuRenderPassEncoderSetViewport(cmd->render_encoder, (float)vp.position.x, (float)vp.position.y, (float)vp.size.x, (float)vp.size.y, 0.0f, 1.0f);
		rs.has_last_viewport = true;
		rs.last_viewport[0] = vp.position.x;
		rs.last_viewport[1] = vp.position.y;
		rs.last_viewport[2] = vp.size.x;
		rs.last_viewport[3] = vp.size.y;
	}
}

void RenderingDeviceDriverWebGPU::command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	if (p_scissors.size() > 0) {
		const Rect2i &sr = p_scissors[0];
		uint32_t x = MAX(sr.position.x, 0);
		uint32_t y = MAX(sr.position.y, 0);
		uint32_t w = MAX(sr.size.x, 0);
		uint32_t h = MAX(sr.size.y, 0);
		// Clamp scissor to the SMALLER of (render area) and (actual framebuffer size).
		// WebGPU requires scissor to fit within attachment dimensions.
		//
		// ⚠ Both limits are RIGHT/BOTTOM EDGES in attachment coordinates, never extents. The
		// render area is a sub-rect of the attachment, so its edge is origin + size; comparing an
		// absolute scissor x against the bare width scissored every off-origin pass down to
		// nothing and silently dropped all positional shadows (RL-048).
		uint32_t clamp_w = 0;
		uint32_t clamp_h = 0;
		if (cmd->render_state.render_area_width > 0) {
			clamp_w = cmd->render_state.render_area_x + cmd->render_state.render_area_width;
			clamp_h = cmd->render_state.render_area_y + cmd->render_state.render_area_height;
		}
		if (cmd->render_state.framebuffer) {
			uint32_t fb_w = cmd->render_state.framebuffer->width;
			uint32_t fb_h = cmd->render_state.framebuffer->height;
			// Use actual attachment texture dimensions when available — fb->width/height
			// may reflect the Godot-level render-area (window size) rather than the GPU
			// texture size, which is what WebGPU validates the scissor rect against.
			const WGFramebuffer *wgfb = cmd->render_state.framebuffer;
			if (!wgfb->attachments.is_empty() && wgfb->attachments[0] != nullptr) {
				fb_w = wgfb->attachments[0]->width;
				fb_h = wgfb->attachments[0]->height;
			}
			clamp_w = clamp_w > 0 ? MIN(clamp_w, fb_w) : fb_w;
			clamp_h = clamp_h > 0 ? MIN(clamp_h, fb_h) : fb_h;
		}
		if (clamp_w > 0 && clamp_h > 0) {
			if (x >= clamp_w || y >= clamp_h) {
				w = 0;
				h = 0;
				x = 0;
				y = 0;
			} else {
				w = MIN(w, clamp_w - x);
				h = MIN(h, clamp_h - y);
			}
		}
		// ⚠ The cache compares the CLAMPED values, i.e. what was actually passed — the same
		// unclamped request against a different render area is a different scissor. Per encoder,
		// for the same reason as the viewport above.
		WGCommandBuffer::RenderState &rs = cmd->render_state;
		if (rs.has_last_scissor &&
				rs.last_scissor[0] == x && rs.last_scissor[1] == y &&
				rs.last_scissor[2] == w && rs.last_scissor[3] == h) {
			return;
		}
		wgpuRenderPassEncoderSetScissorRect(cmd->render_encoder, x, y, w, h);
		rs.has_last_scissor = true;
		rs.last_scissor[0] = x;
		rs.last_scissor[1] = y;
		rs.last_scissor[2] = w;
		rs.last_scissor[3] = h;
	}
}

void RenderingDeviceDriverWebGPU::command_render_clear_attachments(CommandBufferID p_cmd_buffer, VectorView<AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) {
	// WebGPU has no mid-pass clear. Options:
	// (a) End pass, do a clear pass, restart — simplest.
	// (b) Draw full-screen quad with clear color.
	// TODO: Implement option (a).
	WARN_PRINT_ONCE("WebGPU: command_render_clear_attachments not yet implemented.");
}

void RenderingDeviceDriverWebGPU::command_bind_render_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_pipeline.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(pw);
	ERR_FAIL_COND(!cmd->render_encoder);

	if (cmd->render_state.current_pipeline == pw) {
		return; // Pipeline already bound, skip redundant call.
	}
	if (pw->render_handle == nullptr) {
		// Deferred creation still in flight, or failed. Callers poll pipeline_is_ready() before
		// binding, so reaching this means a blocking request met a deferred pipeline; drop this
		// pipeline's draws for the frame rather than hand Dawn a null object.
		ERR_PRINT_ONCE(vformat("WebGPU: pipeline '%s' bound before its deferred creation completed; its draws are skipped until it is ready.", String(pw->label.get_data())));
		cmd->render_state.current_pipeline = nullptr;
		cmd->render_state.pipeline_unavailable = true;
		return;
	}
	cmd->render_state.pipeline_unavailable = false;

	wgpuRenderPassEncoderSetPipeline(cmd->render_encoder, pw->render_handle);
	wgpuRenderPassEncoderSetStencilReference(cmd->render_encoder, pw->stencil_reference);
	cmd->render_state.current_pipeline = pw;
	cmd->render_state.last_set_pipeline = pw->render_handle;
	perf.set_pipeline_calls++;

	// Pre-bind empty bind groups at pipeline layout gap slots.
	// Firefox/wgpu requires all bind group indices to be set before draw calls.
	if (pw->shader) {
		for (uint32_t gap_idx : pw->shader->gap_bind_group_indices) {
			wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, gap_idx, empty_bind_group, 0, nullptr);
			perf.gap_bind_group_calls++;
		}
	}
}

void RenderingDeviceDriverWebGPU::command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	WGShader *pipeline_shader = cmd->render_state.current_pipeline ? cmd->render_state.current_pipeline->shader : nullptr;

	// Diagnostic: log texture bindings and push constant info on swap chain pass.
	// Invalidate bind group tracking if the pipeline shader changed.
	if (pipeline_shader != cmd->bound_shader) {
		cmd->invalidate_bind_groups();
		cmd->bound_shader = pipeline_shader;
	}

	// Task 7.5: Unpack 4-bit frame indices from p_dynamic_offsets as we walk the sets.
	// Every set with `us->dynamic_buffers.size()` entries consumes that many 4-bit
	// slots in the mask (in binding order, matching uniform_sets_get_dynamic_offsets).
	static constexpr uint32_t MAX_DYNAMIC_BUFFERS = 8;
	uint32_t dyn_shift = 0;

	for (uint32_t i = 0; i < p_set_count; i++) {
		WGUniformSet *us = (WGUniformSet *)(p_uniform_sets[i].id);
		if (us && us->handle) {
			uint32_t set_idx = p_first_set_index + i;

			// Get a bind group compatible with the current pipeline's BGL.
			WGPUBindGroup bg_to_bind = _get_compatible_bind_group(us, pipeline_shader, set_idx);

			// Unpack dynamic offsets for this set's material dynamic buffers, in binding order.
			uint32_t set_dyn_offsets[MAX_DYNAMIC_BUFFERS] = {};
			uint32_t num_dyn = us->dynamic_buffers.size();
			if (num_dyn > MAX_DYNAMIC_BUFFERS) {
				num_dyn = MAX_DYNAMIC_BUFFERS;
			}
			for (uint32_t j = 0; j < num_dyn; j++) {
				uint32_t frame_idx = (p_dynamic_offsets >> dyn_shift) & 0xFu;
				dyn_shift += 4u;
				const WGBuffer *dbuf = us->dynamic_buffers[j];
				set_dyn_offsets[j] = (uint32_t)(frame_idx * (dbuf ? dbuf->per_frame_size : 0));
			}

			// ⚠ No compatible bind group exists for this pipeline. Skip the set
			// rather than bind one built for a different layout: that is the
			// mistake this path used to make, and Dawn answers it by invalidating
			// the ENTIRE command buffer at submit, so one bad set stops the frame
			// from rendering at all. Skipping leaves whatever was bound at this
			// index — also wrong, but locally wrong and diagnosable. The counter
			// and the bindgroup_rebind_fail event were already pushed inside
			// _get_compatible_bind_group. ⚠ The dynamic-offset unpack above must
			// still have run, or every LATER set in this call reads the wrong
			// 4-bit slot out of the mask.
			if (!bg_to_bind) {
				continue;
			}

			const bool is_pc_merged = (pipeline_shader && pipeline_shader->push_constant_size > 0 &&
					set_idx == pipeline_shader->push_constant_bind_group &&
					pipeline_shader->merged_pc_group_layout != nullptr);

			if (is_pc_merged) {
				// PC ring buffer is at PUSH_CONSTANT_RING_BINDING (120) — the highest
				// binding in the merged group, so its dynamic offset is appended last.
				// Save the material offsets so _flush_push_constants can preserve them
				// while patching in the real PC ring offset before each draw.
				cmd->pc_group_material_dyn_count = num_dyn;
				for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN; j++) {
					cmd->pc_group_material_dyn_offsets[j] = set_dyn_offsets[j];
				}
				// Append last-flushed PC ring offset so the draw is correct even if
				// _flush_push_constants doesn't fire (e.g. firstInstance optimization).
				if (num_dyn < MAX_DYNAMIC_BUFFERS) {
					set_dyn_offsets[num_dyn] = cmd->last_flushed_pc_offset;
					num_dyn++;
				}
				cmd->current_pc_bind_group = bg_to_bind;
				wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, set_idx, bg_to_bind, num_dyn, set_dyn_offsets);
				perf.set_bind_group_calls++;
				// Save full state for mid-pass restart.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					auto &bs = cmd->last_bound_state[set_idx];
					bs.group = bg_to_bind;
					bs.dynamic_offset_count = num_dyn;
					for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_BIND_GROUP_DYN_OFFSETS; j++) {
						bs.dynamic_offsets[j] = set_dyn_offsets[j];
					}
				}
				// PC group always rebinds per draw (via _flush_push_constants); don't cache.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					cmd->bound_bind_groups[set_idx] = nullptr;
				}
			} else if (pipeline_shader && pipeline_shader->push_constant_size > 0 &&
					set_idx == pipeline_shader->push_constant_bind_group) {
				// PC group, but shader has no merged layout → just clear the PC pointer.
				cmd->current_pc_bind_group = nullptr;
				cmd->pc_group_material_dyn_count = 0;
				wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, set_idx, bg_to_bind, num_dyn, num_dyn ? set_dyn_offsets : nullptr);
				perf.set_bind_group_calls++;
				// Save full state for mid-pass restart.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					auto &bs = cmd->last_bound_state[set_idx];
					bs.group = bg_to_bind;
					bs.dynamic_offset_count = num_dyn;
					for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_BIND_GROUP_DYN_OFFSETS; j++) {
						bs.dynamic_offsets[j] = set_dyn_offsets[j];
					}
					cmd->bound_bind_groups[set_idx] = num_dyn > 0 ? nullptr : bg_to_bind;
				}
			} else if (num_dyn > 0) {
				// Non-PC set with material dynamic buffers. The frame_idx rotates once per
				// frame, not per draw, so "same group, same offsets" as the last bind at this
				// index is a redundant call — consecutive draws sharing a material used to
				// rebind it every time. last_bound_state is reset with the encoder state.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					// bound_bind_groups is what a new pass encoder clears (invalidate_bind_groups);
					// last_bound_state deliberately survives it for the mid-pass restart path, so
					// it cannot be the sole witness.
					const auto &prev = cmd->last_bound_state[set_idx];
					if (cmd->bound_bind_groups[set_idx] == bg_to_bind && prev.group == bg_to_bind && prev.dynamic_offset_count == num_dyn && num_dyn <= WGCommandBuffer::MAX_BIND_GROUP_DYN_OFFSETS) {
						bool same = true;
						for (uint32_t j = 0; j < num_dyn; j++) {
							if (prev.dynamic_offsets[j] != set_dyn_offsets[j]) {
								same = false;
								break;
							}
						}
						if (same) {
							continue;
						}
					}
				}
				wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, set_idx, bg_to_bind, num_dyn, set_dyn_offsets);
				perf.set_bind_group_calls++;
				// Save full state for mid-pass restart.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					auto &bs = cmd->last_bound_state[set_idx];
					bs.group = bg_to_bind;
					bs.dynamic_offset_count = num_dyn;
					for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_BIND_GROUP_DYN_OFFSETS; j++) {
						bs.dynamic_offsets[j] = set_dyn_offsets[j];
					}
					cmd->bound_bind_groups[set_idx] = bg_to_bind;
				}
			} else {
				// Static non-PC set — skip if already bound.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS && cmd->bound_bind_groups[set_idx] == bg_to_bind) {
					continue;
				}
				wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, set_idx, bg_to_bind, 0, nullptr);
				perf.set_bind_group_calls++;
				// Save full state for mid-pass restart.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					auto &bs = cmd->last_bound_state[set_idx];
					bs.group = bg_to_bind;
					bs.dynamic_offset_count = 0;
					cmd->bound_bind_groups[set_idx] = bg_to_bind;
				}
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::command_render_draw(CommandBufferID p_cmd_buffer, uint32_t p_vertex_count, uint32_t p_instance_count, uint32_t p_base_vertex, uint32_t p_first_instance) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);
	if (cmd->render_state.pipeline_unavailable) {
		return; // See command_bind_render_pipeline.
	}

	if (cmd->render_state.current_pipeline) {
		_flush_push_constants(cmd, cmd->render_state.current_pipeline->shader);
	}

	perf.draw_calls++;
	if (p_first_instance > 0) {
		perf.first_instance_draws++;
	}
	wgpuRenderPassEncoderDraw(cmd->render_encoder, p_vertex_count, p_instance_count, p_base_vertex, p_first_instance);
}

void RenderingDeviceDriverWebGPU::command_render_draw_indexed(CommandBufferID p_cmd_buffer, uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index, int32_t p_vertex_offset, uint32_t p_first_instance) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);
	if (cmd->render_state.pipeline_unavailable) {
		return; // See command_bind_render_pipeline.
	}

	WGPipelineWrapper *pw = cmd->render_state.current_pipeline;
	if (pw) {
		_flush_push_constants(cmd, pw->shader);
		// For strip topologies, ensure the pipeline variant matches the bound index format.
		// ⚠ This used to call setPipeline on EVERY indexed draw of every strip mesh, because
		// the index format can change after the pipeline bind. It only has to change when the
		// variant actually differs from what this encoder was last given — which the encoder
		// cache answers exactly, including after a mid-pass restart (which rebinds the BASE
		// handle and records it).
		if (pw->is_strip && pw->render_handle_u16) {
			WGPURenderPipeline needed = (cmd->render_state.current_index_format == WGPUIndexFormat_Uint16)
					? pw->render_handle_u16
					: pw->render_handle;
			if (needed != cmd->render_state.last_set_pipeline) {
				wgpuRenderPassEncoderSetPipeline(cmd->render_encoder, needed);
				cmd->render_state.last_set_pipeline = needed;
			}
		}
	}

	perf.draw_calls++;
	if (p_first_instance > 0) {
		perf.first_instance_draws++;
	}
	wgpuRenderPassEncoderDrawIndexed(cmd->render_encoder, p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
}

void RenderingDeviceDriverWebGPU::command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *indirect = (WGBuffer *)(p_indirect_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(indirect);
	ERR_FAIL_COND(!cmd->render_encoder);
	if (cmd->render_state.pipeline_unavailable) {
		return; // See command_bind_render_pipeline.
	}

	WGPipelineWrapper *pw = cmd->render_state.current_pipeline;
	if (pw) {
		_flush_push_constants(cmd, pw->shader);
		if (pw->is_strip && pw->render_handle_u16) {
			WGPURenderPipeline needed = (cmd->render_state.current_index_format == WGPUIndexFormat_Uint16)
					? pw->render_handle_u16
					: pw->render_handle;
			if (needed != cmd->render_state.last_set_pipeline) {
				wgpuRenderPassEncoderSetPipeline(cmd->render_encoder, needed);
				cmd->render_state.last_set_pipeline = needed;
			}
		}
	}

	// WebGPU has no multi-draw-indirect — must loop.
	for (uint32_t i = 0; i < p_draw_count; i++) {
		wgpuRenderPassEncoderDrawIndexedIndirect(cmd->render_encoder, indirect->handle, p_offset + i * p_stride);
	}
}

void RenderingDeviceDriverWebGPU::command_render_draw_indexed_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	// TODO: Read count from buffer (requires async readback). For now, use max count.
	command_render_draw_indexed_indirect(p_cmd_buffer, p_indirect_buffer, p_offset, p_max_draw_count, p_stride);
}

void RenderingDeviceDriverWebGPU::command_render_draw_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *indirect = (WGBuffer *)(p_indirect_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(indirect);
	ERR_FAIL_COND(!cmd->render_encoder);
	if (cmd->render_state.pipeline_unavailable) {
		return; // See command_bind_render_pipeline.
	}

	if (cmd->render_state.current_pipeline) {
		_flush_push_constants(cmd, cmd->render_state.current_pipeline->shader);
	}

	for (uint32_t i = 0; i < p_draw_count; i++) {
		wgpuRenderPassEncoderDrawIndirect(cmd->render_encoder, indirect->handle, p_offset + i * p_stride);
	}
}

void RenderingDeviceDriverWebGPU::command_render_draw_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	command_render_draw_indirect(p_cmd_buffer, p_indirect_buffer, p_offset, p_max_draw_count, p_stride);
}

void RenderingDeviceDriverWebGPU::command_render_bind_vertex_buffers(CommandBufferID p_cmd_buffer, uint32_t p_binding_count, const BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	for (uint32_t i = 0; i < p_binding_count; i++) {
		WGBuffer *buf = (WGBuffer *)(p_buffers[i].id);
		if (buf) {
			uint64_t offset = p_offsets[i];
			if (buf->is_dynamic()) {
				uint64_t frame_idx = p_dynamic_offsets & 0x3;
				p_dynamic_offsets >>= 2;
				offset += frame_idx * buf->per_frame_size;
			}
			// Skip redundant SetVertexBuffer calls.
			if (i < WGCommandBuffer::RenderState::MAX_VERTEX_BINDINGS &&
					cmd->render_state.current_vertex_buffers[i] == buf->handle &&
					cmd->render_state.current_vertex_offsets[i] == offset) {
				continue;
			}
			wgpuRenderPassEncoderSetVertexBuffer(cmd->render_encoder, i, buf->handle, offset, WGPU_WHOLE_SIZE);
			perf.set_vertex_buffer_calls++;
			if (i < WGCommandBuffer::RenderState::MAX_VERTEX_BINDINGS) {
				cmd->render_state.current_vertex_buffers[i] = buf->handle;
				cmd->render_state.current_vertex_offsets[i] = offset;
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::command_render_bind_index_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, IndexBufferFormat p_format, uint64_t p_offset) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(buf);
	ERR_FAIL_COND(!cmd->render_encoder);

	WGPUIndexFormat format = (p_format == INDEX_BUFFER_FORMAT_UINT16) ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32;

	if (cmd->render_state.current_index_buffer == buf->handle &&
			cmd->render_state.current_index_offset == p_offset &&
			cmd->render_state.current_index_format == format) {
		return; // Index buffer already bound, skip redundant call.
	}

	wgpuRenderPassEncoderSetIndexBuffer(cmd->render_encoder, buf->handle, format, p_offset, WGPU_WHOLE_SIZE);
	cmd->render_state.current_index_buffer = buf->handle;
	cmd->render_state.current_index_offset = p_offset;
	cmd->render_state.current_index_format = format;
}

void RenderingDeviceDriverWebGPU::command_render_set_blend_constants(CommandBufferID p_cmd_buffer, const Color &p_constants) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	WGPUColor color = { p_constants.r, p_constants.g, p_constants.b, p_constants.a };
	wgpuRenderPassEncoderSetBlendConstant(cmd->render_encoder, &color);
}

void RenderingDeviceDriverWebGPU::command_render_set_line_width(CommandBufferID p_cmd_buffer, float p_width) {
	// No-op: WebGPU doesn't support line width > 1.0.
}

// =============================================================================
// Specialization Constant Support
// =============================================================================

// SPIR-V opcodes for specialization constant handling.
static constexpr uint16_t SPV_OP_DECORATE = 71;
static constexpr uint16_t SPV_OP_SPEC_CONSTANT_TRUE = 48;
static constexpr uint16_t SPV_OP_SPEC_CONSTANT_FALSE = 49;
static constexpr uint16_t SPV_OP_SPEC_CONSTANT = 50;
static constexpr uint16_t SPV_DECORATION_SPEC_ID = 1;

static inline uint32_t _spv_read_word(const uint8_t *p_data, uint32_t p_word_index) {
	const uint8_t *p = p_data + p_word_index * 4;
	return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24);
}

static inline void _spv_write_word(uint8_t *p_data, uint32_t p_word_index, uint32_t p_value) {
	uint8_t *p = p_data + p_word_index * 4;
	p[0] = p_value & 0xFF;
	p[1] = (p_value >> 8) & 0xFF;
	p[2] = (p_value >> 16) & 0xFF;
	p[3] = (p_value >> 24) & 0xFF;
}

// Patches SPIR-V bytecode to apply specialization constant values.
// Returns a modified copy with OpSpecConstant* values updated.
static PackedByteArray _patch_spirv_spec_constants(const PackedByteArray &p_spirv, VectorView<RDD::PipelineSpecializationConstant> p_constants) {
	if (p_constants.size() == 0 || p_spirv.size() < 20) {
		return p_spirv;
	}

	// Build a map: SpecId → value (as uint32_t).
	HashMap<uint32_t, uint32_t> spec_values;
	for (uint32_t i = 0; i < p_constants.size(); i++) {
		const RDD::PipelineSpecializationConstant &c = p_constants[i];
		uint32_t val = 0;
		switch (c.type) {
			case RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL:
				val = c.bool_value ? 1 : 0;
				break;
			case RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT:
				val = (uint32_t)c.int_value;
				break;
			case RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT:
				memcpy(&val, &c.float_value, sizeof(float));
				break;
		}
		spec_values[c.constant_id] = val;
	}

	// First pass: scan OpDecorate for SpecId → result_id mapping.
	HashMap<uint32_t, uint32_t> spec_id_to_result_id; // SpecId → result_id
	uint32_t total_words = p_spirv.size() / 4;
	uint32_t pos = 5; // Skip SPIR-V header (5 words).
	while (pos < total_words) {
		uint32_t w0 = _spv_read_word(p_spirv.ptr(), pos);
		uint32_t wc = w0 >> 16;
		uint32_t op = w0 & 0xFFFF;
		if (wc == 0 || pos + wc > total_words) {
			break;
		}
		// OpDecorate target decoration [literal...]
		// For SpecId: OpDecorate result_id SpecId(1) literal_spec_id
		if (op == SPV_OP_DECORATE && wc >= 4) {
			uint32_t target = _spv_read_word(p_spirv.ptr(), pos + 1);
			uint32_t decoration = _spv_read_word(p_spirv.ptr(), pos + 2);
			if (decoration == SPV_DECORATION_SPEC_ID) {
				uint32_t spec_id = _spv_read_word(p_spirv.ptr(), pos + 3);
				spec_id_to_result_id[spec_id] = target;
			}
		}
		pos += wc;
	}

	// Build result_id → value map.
	HashMap<uint32_t, uint32_t> result_to_value;
	for (const KeyValue<uint32_t, uint32_t> &kv : spec_id_to_result_id) {
		if (spec_values.has(kv.key)) {
			result_to_value[kv.value] = spec_values[kv.key];
		}
	}

	if (result_to_value.is_empty()) {
		return p_spirv; // No matching spec constants to patch.
	}

	// Second pass: patch the SPIR-V.
	PackedByteArray out = p_spirv;
	pos = 5;
	while (pos < total_words) {
		uint32_t w0 = _spv_read_word(out.ptr(), pos);
		uint32_t wc = w0 >> 16;
		uint32_t op = w0 & 0xFFFF;
		if (wc == 0 || pos + wc > total_words) {
			break;
		}

		if (op == SPV_OP_SPEC_CONSTANT_TRUE || op == SPV_OP_SPEC_CONSTANT_FALSE) {
			// OpSpecConstantTrue/False: wc=3, [type_id, result_id]
			if (wc >= 3) {
				uint32_t result_id = _spv_read_word(out.ptr(), pos + 2);
				if (result_to_value.has(result_id)) {
					uint32_t val = result_to_value[result_id];
					uint16_t new_op = val ? SPV_OP_SPEC_CONSTANT_TRUE : SPV_OP_SPEC_CONSTANT_FALSE;
					_spv_write_word(out.ptrw(), pos, (wc << 16) | new_op);
				}
			}
		} else if (op == SPV_OP_SPEC_CONSTANT) {
			// OpSpecConstant: wc>=4, [type_id, result_id, value...]
			if (wc >= 4) {
				uint32_t result_id = _spv_read_word(out.ptr(), pos + 2);
				if (result_to_value.has(result_id)) {
					_spv_write_word(out.ptrw(), pos + 3, result_to_value[result_id]);
				}
			}
		}

		pos += wc;
	}

	return out;
}

// Creates a WGPUShaderModule from SPIR-V with specialization constants applied.
// Returns nullptr on failure.
WGPUShaderModule RenderingDeviceDriverWebGPU::_create_module_with_spec_constants(
		const PackedByteArray &p_spirv,
		VectorView<PipelineSpecializationConstant> p_constants,
		ShaderStage p_stage,
		const String &p_shader_name) {
	// ⚠ The translation clock covers the whole preamble, not just the create.
	// This path is the expensive one — 58% of every shader module the driver
	// creates is a specialization module, and each is a full SPIR-V patch plus a
	// Tint translation that no bake can ever serve. Timing only the create
	// reported ~0.4 ms for work whose measured p50 gap was 10.2 ms.
	const double _translate_t0 = _cgperf_now_ms();
	PackedByteArray patched = _patch_spirv_spec_constants(p_spirv, p_constants);

	// Cached SPIR-V → WGSL via Tint (see _spv_to_wgsl_cached above).
	// ⚠ Always frozen, whatever the flag says, and not a bug: _patch_spirv_spec_constants
	// has already burned this variant's concrete values into the SPIR-V, so there is no
	// specialization left to preserve. With the flag ON this function should not be
	// reached at all for a shader whose WGSL carries overrides — that is the win.
	char *wgsl_str = _spv_to_wgsl_cached(patched.ptr(), (int)patched.size(), false);

	if (!wgsl_str) {
		// A failed translation still spent the time. It produces no compile
		// record, so charge the accumulator directly or the session total
		// silently under-reports exactly the shaders that cost the most.
		_cgperf.add(CGPerfChannel::C_TRANSLATE_MS, _cgperf_now_ms() - _translate_t0);
		ERR_PRINT("WebGPU: SPIR-V→WGSL conversion failed for specialized shader module.");
		return nullptr;
	}

	_apply_common_wgsl_passes(&wgsl_str, p_stage);

	_rewrite_depth_texture_samples(&wgsl_str);

	WGPUShaderSourceWGSL wgsl_source = {};
	wgsl_source.chain.sType = WGPUSType_ShaderSourceWGSL;
	wgsl_source.code = { wgsl_str, WGPU_STRLEN };

	WGPUShaderModuleDescriptor desc = {};
	desc.nextInChain = &wgsl_source.chain;

	// End of the translation window opened at the top of this function.
	const double _translate_ms = _cgperf_now_ms() - _translate_t0;

	// Label the specialized module so the JS-side createShaderModule patch identifies it.
	// ⚠ The owning shader's name is part of the label. Without it the records read
	// "specmod#388:stg0" and a specialization cost could not be attributed to any
	// shader at all — which is exactly what blocked reading the 2026-08-30
	// artifacts. The monotonic id stays first so the existing `specmod#` prefix
	// match and the consecutive-pair analysis both keep working.
	static int _spec_mod_id = 0;
	int _specid = _spec_mod_id++;
	String _spec_label = "specmod#" + itos(_specid) + ":" + p_shader_name + ":stg" + itos((int)p_stage);
	CharString _spec_label_cs = _spec_label.utf8();
	desc.label = { _spec_label_cs.get_data(), WGPU_STRLEN };

	const double _spec_t0 = _cgperf_now_ms();
	WGPUShaderModule mod = wgpuDeviceCreateShaderModule(device, &desc);
	_cgperf.count(CGPerfChannel::C_SHADER_MODULES_CREATED);
	// baked=false is a fact, not a default: specialization re-translates from the
	// container's SPIR-V through Tint, so a baked WGSL blob can never serve this
	// path however well the project was baked.
	_cgperf_push_compile("module", _spec_label_cs.get_data(), _spec_t0, _cgperf_now_ms() - _spec_t0, _translate_ms, false, frames_drawn);
	free(wgsl_str);

	return mod;
}

RDD::PipelineID RenderingDeviceDriverWebGPU::render_pipeline_create(
		ShaderID p_shader,
		VertexFormatID p_vertex_format,
		RenderPrimitive p_render_primitive,
		PipelineRasterizationState p_rasterization_state,
		PipelineMultisampleState p_multisample_state,
		PipelineDepthStencilState p_depth_stencil_state,
		PipelineColorBlendState p_blend_state,
		VectorView<int32_t> p_color_attachments,
		BitField<PipelineDynamicStateFlags> p_dynamic_state,
		RenderPassID p_render_pass,
		uint32_t p_render_subpass,
		VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_COND_V(!shader, PipelineID());
	WGVertexFormat *vf = p_vertex_format.id ? (WGVertexFormat *)(p_vertex_format.id) : nullptr;
	WGRenderPass *rp = (WGRenderPass *)(p_render_pass.id);
	ERR_FAIL_COND_V(!rp, PipelineID());
	ERR_FAIL_COND_V(p_render_subpass >= (uint32_t)rp->subpasses.size(), PipelineID());
	const WGRenderPass::SubpassInfo &subpass = rp->subpasses[p_render_subpass];

	// --- Specialization constants ---
	// If the base shader modules were compiled with WGSL override declarations
	// (spirv_to_wgsl_with_overrides), we can pass specialization values as
	// pipeline constants instead of creating specialized shader modules.
	// This eliminates all runtime SPIR-V patching and Tint conversion.
	WGPUShaderModule vertex_module = shader->stage_modules[SHADER_STAGE_VERTEX];
	WGPUShaderModule fragment_module = shader->stage_modules[SHADER_STAGE_FRAGMENT];
	WGPUShaderModule specialized_vertex = nullptr;
	WGPUShaderModule specialized_fragment = nullptr;

	// Build per-stage WGPUConstantEntry arrays from specialization constants.
	// WebGPU requires that every constant key passed to a stage actually exists
	// as an @id(N) override in that stage's module — unlike Vulkan which silently
	// ignores unknown spec constant IDs. So we filter by stage_override_ids.
	LocalVector<WGPUConstantEntry> vertex_constants;
	LocalVector<WGPUConstantEntry> frag_constants;
	LocalVector<CharString> constant_key_storage; // keep key strings alive
	bool use_override_path = shader->has_override_declarations;
	if (p_specialization_constants.size() > 0) {
		if (use_override_path) {
			// Override path: pass constants at pipeline creation, reuse base modules.
			const HashSet<uint32_t> &vtx_ids = shader->stage_override_ids[SHADER_STAGE_VERTEX];
			const HashSet<uint32_t> &frg_ids = shader->stage_override_ids[SHADER_STAGE_FRAGMENT];
			for (uint32_t i = 0; i < p_specialization_constants.size(); i++) {
				const PipelineSpecializationConstant &sc = p_specialization_constants[i];
				bool in_vtx = vtx_ids.has(sc.constant_id);
				bool in_frg = frg_ids.has(sc.constant_id);
				if (!in_vtx && !in_frg) {
					continue; // This constant ID doesn't exist in any stage's WGSL.
				}
				WGPUConstantEntry entry = {};
				String key_str = itos(sc.constant_id);
				CharString key_cs = key_str.utf8();
				constant_key_storage.push_back(key_cs);
				entry.key = { constant_key_storage[constant_key_storage.size() - 1].get_data(), WGPU_STRLEN };
				switch (sc.type) {
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL:
						entry.value = sc.bool_value ? 1.0 : 0.0;
						break;
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT:
						entry.value = (double)sc.int_value;
						break;
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT:
						entry.value = (double)sc.float_value;
						break;
				}
				if (in_vtx) {
					vertex_constants.push_back(entry);
				}
				if (in_frg) {
					frag_constants.push_back(entry);
				}
			}
		} else {
			// Legacy path: patch SPIR-V and create specialized modules via Tint.
			if (!shader->stage_spirv[SHADER_STAGE_VERTEX].is_empty()) {
				specialized_vertex = _create_module_with_spec_constants(
						shader->stage_spirv[SHADER_STAGE_VERTEX], p_specialization_constants, SHADER_STAGE_VERTEX, shader->name);
				if (specialized_vertex) {
					vertex_module = specialized_vertex;
				}
			}
			if (!shader->stage_spirv[SHADER_STAGE_FRAGMENT].is_empty()) {
				specialized_fragment = _create_module_with_spec_constants(
						shader->stage_spirv[SHADER_STAGE_FRAGMENT], p_specialization_constants, SHADER_STAGE_FRAGMENT, shader->name);
				if (specialized_fragment) {
					fragment_module = specialized_fragment;
				}
			}
		}
	}

	// --- Vertex state ---
	LocalVector<WGPUVertexBufferLayout> vb_layouts;
	LocalVector<WGPUVertexAttribute> vb_attrs;
	if (vf && !vf->attributes.is_empty()) {
		// Group attributes by binding, counting totals first.
		HashMap<uint32_t, uint32_t> binding_attr_count;
		for (const WGVertexFormat::Attribute &a : vf->attributes) {
			binding_attr_count[a.binding]++;
		}
		uint32_t total_attrs = vf->attributes.size();
		vb_attrs.resize(total_attrs); // Pre-allocate — no reallocation after this.

		// Determine start index per binding.
		HashMap<uint32_t, uint32_t> binding_start;
		uint32_t pos = 0;
		for (uint32_t b = 0; b < vf->bindings.size(); b++) {
			if (binding_attr_count.has(b)) {
				binding_start[b] = pos;
				pos += binding_attr_count[b];
			}
		}

		// Fill attrs per binding.
		HashMap<uint32_t, uint32_t> fill_pos;
		for (const WGVertexFormat::Attribute &a : vf->attributes) {
			uint32_t idx = binding_start[a.binding] + (fill_pos.has(a.binding) ? fill_pos[a.binding]++ : (fill_pos[a.binding] = 1, 0));
			vb_attrs[idx].format = a.format;
			vb_attrs[idx].offset = a.offset;
			vb_attrs[idx].shaderLocation = a.location;
		}

		// (debug removed)

		// Build layouts (one per binding that has attributes).
		for (uint32_t b = 0; b < vf->bindings.size(); b++) {
			if (!binding_attr_count.has(b)) {
				continue;
			}
			WGPUVertexBufferLayout layout = {};
			layout.arrayStride = vf->bindings[b].stride;
			layout.stepMode = vf->bindings[b].step_mode;
			layout.attributeCount = binding_attr_count[b];
			layout.attributes = vb_attrs.ptr() + binding_start[b];
			vb_layouts.push_back(layout);
		}
	}

	WGPUVertexState vertex_state = {};
	vertex_state.module = vertex_module;
	vertex_state.entryPoint = { "main", WGPU_STRLEN };
	vertex_state.bufferCount = vb_layouts.size();
	vertex_state.buffers = vb_layouts.ptr();
	if (use_override_path && !vertex_constants.is_empty()) {
		vertex_state.constantCount = vertex_constants.size();
		vertex_state.constants = vertex_constants.ptr();
	}

	// --- Primitive state ---
	WGPUPrimitiveState primitive = {};
	bool is_strip = false;
	switch (p_render_primitive) {
		case RENDER_PRIMITIVE_POINTS:
			primitive.topology = WGPUPrimitiveTopology_PointList;
			break;
		case RENDER_PRIMITIVE_LINES:
		case RENDER_PRIMITIVE_LINES_WITH_ADJACENCY:
			primitive.topology = WGPUPrimitiveTopology_LineList;
			break;
		case RENDER_PRIMITIVE_LINESTRIPS:
		case RENDER_PRIMITIVE_LINESTRIPS_WITH_ADJACENCY:
			primitive.topology = WGPUPrimitiveTopology_LineStrip;
			is_strip = true;
			break;
		case RENDER_PRIMITIVE_TRIANGLES:
		case RENDER_PRIMITIVE_TRIANGLES_WITH_ADJACENCY:
			primitive.topology = WGPUPrimitiveTopology_TriangleList;
			break;
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS:
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_AJACENCY:
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_RESTART_INDEX:
			primitive.topology = WGPUPrimitiveTopology_TriangleStrip;
			is_strip = true;
			break;
		default:
			primitive.topology = WGPUPrimitiveTopology_TriangleList;
			break;
	}
	if (is_strip) {
		primitive.stripIndexFormat = WGPUIndexFormat_Uint32;
	}
	switch (p_rasterization_state.cull_mode) {
		case POLYGON_CULL_FRONT:
			primitive.cullMode = WGPUCullMode_Front;
			break;
		case POLYGON_CULL_BACK:
			primitive.cullMode = WGPUCullMode_Back;
			break;
		default:
			primitive.cullMode = WGPUCullMode_None;
			break;
	}
	primitive.frontFace = (p_rasterization_state.front_face == POLYGON_FRONT_FACE_CLOCKWISE)
			? WGPUFrontFace_CW
			: WGPUFrontFace_CCW;

	// --- Multisample state ---
	WGPUMultisampleState multisample = {};
	// TextureSamples enum: 0=1x, 1=2x, 2=4x, 3=8x ... → 1 << sample_count
	multisample.count = (uint32_t)(1u << (uint32_t)p_multisample_state.sample_count);
	multisample.mask = 0xFFFFFFFFu;
	multisample.alphaToCoverageEnabled = p_multisample_state.enable_alpha_to_coverage;

	// --- Depth/stencil helpers ---
	auto map_compare = [](CompareOperator op) -> WGPUCompareFunction {
		switch (op) {
			case COMPARE_OP_NEVER:
				return WGPUCompareFunction_Never;
			case COMPARE_OP_LESS:
				return WGPUCompareFunction_Less;
			case COMPARE_OP_EQUAL:
				return WGPUCompareFunction_Equal;
			case COMPARE_OP_LESS_OR_EQUAL:
				return WGPUCompareFunction_LessEqual;
			case COMPARE_OP_GREATER:
				return WGPUCompareFunction_Greater;
			case COMPARE_OP_NOT_EQUAL:
				return WGPUCompareFunction_NotEqual;
			case COMPARE_OP_GREATER_OR_EQUAL:
				return WGPUCompareFunction_GreaterEqual;
			default:
				return WGPUCompareFunction_Always;
		}
	};
	auto map_stencil_op = [](StencilOperation op) -> WGPUStencilOperation {
		switch (op) {
			case STENCIL_OP_KEEP:
				return WGPUStencilOperation_Keep;
			case STENCIL_OP_ZERO:
				return WGPUStencilOperation_Zero;
			case STENCIL_OP_REPLACE:
				return WGPUStencilOperation_Replace;
			case STENCIL_OP_INCREMENT_AND_CLAMP:
				return WGPUStencilOperation_IncrementClamp;
			case STENCIL_OP_DECREMENT_AND_CLAMP:
				return WGPUStencilOperation_DecrementClamp;
			case STENCIL_OP_INVERT:
				return WGPUStencilOperation_Invert;
			case STENCIL_OP_INCREMENT_AND_WRAP:
				return WGPUStencilOperation_IncrementWrap;
			case STENCIL_OP_DECREMENT_AND_WRAP:
				return WGPUStencilOperation_DecrementWrap;
			default:
				return WGPUStencilOperation_Keep;
		}
	};

	// --- Depth/stencil state ---
	WGPUDepthStencilState ds = {};
	WGPUDepthStencilState *ds_ptr = nullptr;
	if ((int32_t)subpass.depth_stencil_reference.attachment != ATTACHMENT_UNUSED) {
		uint32_t ds_att = (uint32_t)subpass.depth_stencil_reference.attachment;
		ds.format = (ds_att < (uint32_t)rp->attachments.size())
				? _data_format_to_wgpu(rp->attachments[ds_att].format)
				: WGPUTextureFormat_Depth24Plus;

		ds.depthWriteEnabled = p_depth_stencil_state.enable_depth_write
				? WGPUOptionalBool_True
				: WGPUOptionalBool_False;
		ds.depthCompare = p_depth_stencil_state.enable_depth_test
				? map_compare(p_depth_stencil_state.depth_compare_operator)
				: WGPUCompareFunction_Always;

		// ⚠ A stencil op may only be non-Keep when the attachment format actually
		// has a stencil aspect. Godot happily builds pipelines that carry the
		// material's stencil state into passes whose depth attachment is
		// depth-only — the shadow atlas is D16_UNORM or D32_SFLOAT
		// (light_storage.cpp:2749), neither of which has one — and WebGPU rejects
		// the whole pipeline for it:
		//
		//   passOp (StencilOperation::Replace) is defined and not
		//   StencilOperation::Keep. - While validating that stencilFront doesn't
		//   use stencil when the depth-stencil format (TextureFormat::Depth16Unorm)
		//   doesn't have a stencil aspect.
		//
		// An invalid pipeline then invalidates every command buffer that binds it,
		// so a single stencil-using material takes down whole frames. Dropping the
		// stencil state here is not a behavioral change: without a stencil aspect
		// there is no stencil to test or write, so the ops could never have had an
		// effect. See RL-037.
		const bool ds_has_stencil_aspect =
				ds.format == WGPUTextureFormat_Stencil8 ||
				ds.format == WGPUTextureFormat_Depth24PlusStencil8 ||
				ds.format == WGPUTextureFormat_Depth32FloatStencil8;

		if (p_depth_stencil_state.enable_stencil && !ds_has_stencil_aspect) {
			WARN_PRINT_ONCE("WebGPU: stencil state requested on a depth-only attachment; ignoring it. This is expected for shadow passes, whose atlas has no stencil aspect.");
		}

		if (p_depth_stencil_state.enable_stencil && ds_has_stencil_aspect) {
			ds.stencilFront.compare = map_compare(p_depth_stencil_state.front_op.compare);
			ds.stencilFront.failOp = map_stencil_op(p_depth_stencil_state.front_op.fail);
			ds.stencilFront.depthFailOp = map_stencil_op(p_depth_stencil_state.front_op.depth_fail);
			ds.stencilFront.passOp = map_stencil_op(p_depth_stencil_state.front_op.pass);
			ds.stencilBack.compare = map_compare(p_depth_stencil_state.back_op.compare);
			ds.stencilBack.failOp = map_stencil_op(p_depth_stencil_state.back_op.fail);
			ds.stencilBack.depthFailOp = map_stencil_op(p_depth_stencil_state.back_op.depth_fail);
			ds.stencilBack.passOp = map_stencil_op(p_depth_stencil_state.back_op.pass);
			ds.stencilReadMask = p_depth_stencil_state.front_op.compare_mask;
			ds.stencilWriteMask = p_depth_stencil_state.front_op.write_mask;
			if (p_depth_stencil_state.front_op.compare_mask != p_depth_stencil_state.back_op.compare_mask ||
					p_depth_stencil_state.front_op.write_mask != p_depth_stencil_state.back_op.write_mask) {
				WARN_PRINT_ONCE("WebGPU: Front and back stencil masks differ, but WebGPU only supports a single mask pair. Back-face masks will be ignored (front-face masks used for both).");
			}
		} else {
			ds.stencilFront = { WGPUCompareFunction_Always, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep };
			ds.stencilBack = { WGPUCompareFunction_Always, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep };
			ds.stencilReadMask = 0xFF;
			ds.stencilWriteMask = 0xFF;
		}
		if (p_rasterization_state.depth_bias_enabled) {
			ds.depthBias = (int32_t)p_rasterization_state.depth_bias_constant_factor;
			ds.depthBiasSlopeScale = p_rasterization_state.depth_bias_slope_factor;
			ds.depthBiasClamp = p_rasterization_state.depth_bias_clamp;
		}
		ds_ptr = &ds;
	}

	// --- Blend factor/op helpers ---
	auto blend_factor = [](BlendFactor f) -> WGPUBlendFactor {
		switch (f) {
			case BLEND_FACTOR_ZERO:
				return WGPUBlendFactor_Zero;
			case BLEND_FACTOR_ONE:
				return WGPUBlendFactor_One;
			case BLEND_FACTOR_SRC_COLOR:
				return WGPUBlendFactor_Src;
			case BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
				return WGPUBlendFactor_OneMinusSrc;
			case BLEND_FACTOR_DST_COLOR:
				return WGPUBlendFactor_Dst;
			case BLEND_FACTOR_ONE_MINUS_DST_COLOR:
				return WGPUBlendFactor_OneMinusDst;
			case BLEND_FACTOR_SRC_ALPHA:
				return WGPUBlendFactor_SrcAlpha;
			case BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
				return WGPUBlendFactor_OneMinusSrcAlpha;
			case BLEND_FACTOR_DST_ALPHA:
				return WGPUBlendFactor_DstAlpha;
			case BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
				return WGPUBlendFactor_OneMinusDstAlpha;
			case BLEND_FACTOR_CONSTANT_COLOR:
				return WGPUBlendFactor_Constant;
			case BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR:
				return WGPUBlendFactor_OneMinusConstant;
			case BLEND_FACTOR_CONSTANT_ALPHA:
				return WGPUBlendFactor_Constant;
			case BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA:
				return WGPUBlendFactor_OneMinusConstant;
			case BLEND_FACTOR_SRC_ALPHA_SATURATE:
				return WGPUBlendFactor_SrcAlphaSaturated;
			default:
				return WGPUBlendFactor_Zero;
		}
	};
	auto blend_op = [](BlendOperation op) -> WGPUBlendOperation {
		switch (op) {
			case BLEND_OP_ADD:
				return WGPUBlendOperation_Add;
			case BLEND_OP_SUBTRACT:
				return WGPUBlendOperation_Subtract;
			case BLEND_OP_REVERSE_SUBTRACT:
				return WGPUBlendOperation_ReverseSubtract;
			case BLEND_OP_MINIMUM:
				return WGPUBlendOperation_Min;
			case BLEND_OP_MAXIMUM:
				return WGPUBlendOperation_Max;
			default:
				return WGPUBlendOperation_Add;
		}
	};

	// --- Color targets (one per fragment shader @location()) ---
	uint32_t color_target_count = p_color_attachments.size();
	LocalVector<WGPUColorTargetState> color_targets;
	LocalVector<WGPUBlendState> blend_states;
	color_targets.resize(color_target_count);
	blend_states.resize(color_target_count);
	memset(color_targets.ptr(), 0, sizeof(WGPUColorTargetState) * color_target_count);
	memset(blend_states.ptr(), 0, sizeof(WGPUBlendState) * color_target_count);

	for (uint32_t i = 0; i < color_target_count; i++) {
		// Get texture format from subpass color reference i.
		WGPUTextureFormat fmt = WGPUTextureFormat_RGBA8Unorm; // Placeholder for unused slots.
		if (i < (uint32_t)subpass.color_references.size()) {
			int32_t att_idx = subpass.color_references[i].attachment;
			if (att_idx != ATTACHMENT_UNUSED && (uint32_t)att_idx < (uint32_t)rp->attachments.size()) {
				const RDD::Attachment &att_desc = rp->attachments[att_idx];
				fmt = _data_format_to_wgpu(att_desc.format);
				// Mirror the R8/RG8/R16/RG16 → 32-bit promotion in texture_create() for
				// attachments that will also be used as storage textures. Canvas SDF
				// (renderer_canvas_render_rd.cpp) declares R8_UNORM + STORAGE_BIT +
				// COLOR_ATTACHMENT_BIT; the texture gets upgraded to R32Float but the
				// pipeline would otherwise still target R8Unorm → validation mismatch.
				if (att_desc.usage_flags & TEXTURE_USAGE_STORAGE_BIT) {
					fmt = _promote_storage_format(fmt);
				}
				if (fmt == WGPUTextureFormat_Undefined) {
					fmt = WGPUTextureFormat_RGBA8Unorm;
				}
			}
		}
		color_targets[i].format = fmt;

		if (p_color_attachments[i] == ATTACHMENT_UNUSED) {
			color_targets[i].writeMask = WGPUColorWriteMask_None;
			continue;
		}

		// Blend state from p_blend_state.attachments[i].
		if (i < (uint32_t)p_blend_state.attachments.size()) {
			const PipelineColorBlendState::Attachment &ba = p_blend_state.attachments[i];
			WGPUColorWriteMask mask = WGPUColorWriteMask_None;
			if (ba.write_r) {
				mask |= WGPUColorWriteMask_Red;
			}
			if (ba.write_g) {
				mask |= WGPUColorWriteMask_Green;
			}
			if (ba.write_b) {
				mask |= WGPUColorWriteMask_Blue;
			}
			if (ba.write_a) {
				mask |= WGPUColorWriteMask_Alpha;
			}
			// Strip alpha writes for ALL pipelines targeting the swap chain format.
			// Chrome ignores CompositeAlphaMode_Opaque and composites alpha=0
			// against a gray/white background. The swap chain (BGRA8Unorm) is the
			// only BGRA render target — internal targets use RGBA formats.
			// Stripping alpha for blended pipelines too ensures the clear value's
			// alpha=1 is never overwritten by shader output.
			if (fmt == WGPUTextureFormat_BGRA8Unorm) {
				mask &= ~WGPUColorWriteMask_Alpha;
				static int _alpha_strip_log = 0;
				if (_alpha_strip_log < 10) {
					[[maybe_unused]] const CharString sname_utf8 = p_shader.id ? ((WGShader *)(p_shader.id))->name.utf8() : CharString();
					[[maybe_unused]] const char *sname = p_shader.id ? sname_utf8.get_data() : "?";
					WEBGPU_DIAG({ console.log('[ALPHA-STRIP] Pipeline #' + $0 + ' fmt=BGRA8Unorm mask=' + $1 + ' blend=' + $2 + ' shader=' + UTF8ToString($3)); }, _alpha_strip_log, (int)mask, ba.enable_blend ? 1 : 0, sname);
					_alpha_strip_log++;
				}
			}
			color_targets[i].writeMask = mask;
			if (ba.enable_blend) {
				// float32-blendable: if the device lacks this feature, blending on
				// float32 render targets causes GPU validation errors. Skip the
				// blend state for these targets — writes still happen (writeMask),
				// but the GPU composites without blending.
				if (!float32_blendable_supported && _is_float32_format(fmt)) {
					static int _f32_blend_skip_log = 0;
					if (_f32_blend_skip_log < 10) {
						[[maybe_unused]] const CharString sname_utf8 = p_shader.id ? ((WGShader *)(p_shader.id))->name.utf8() : CharString();
						[[maybe_unused]] const char *sname = p_shader.id ? sname_utf8.get_data() : "?";
						WEBGPU_DIAG({ console.log('[FLOAT32-BLEND-SKIP] Pipeline fmt=' + $0 + ' shader=' + UTF8ToString($1) + ' — device lacks float32-blendable, disabling blend'); }, (int)fmt, sname);
						_f32_blend_skip_log++;
					}
					// Don't set blend — leave color_targets[i].blend = nullptr.
				} else {
					blend_states[i].color = { blend_op(ba.color_blend_op), blend_factor(ba.src_color_blend_factor), blend_factor(ba.dst_color_blend_factor) };
					blend_states[i].alpha = { blend_op(ba.alpha_blend_op), blend_factor(ba.src_alpha_blend_factor), blend_factor(ba.dst_alpha_blend_factor) };
					color_targets[i].blend = &blend_states[i];
				}
			}
		} else {
			color_targets[i].writeMask = WGPUColorWriteMask_All;
		}
	}

	// --- Fragment state ---
	WGPUFragmentState frag = {};
	frag.module = fragment_module;
	frag.entryPoint = { "main", WGPU_STRLEN };
	frag.targetCount = color_target_count;
	frag.targets = color_targets.ptr();
	if (use_override_path && !frag_constants.is_empty()) {
		frag.constantCount = frag_constants.size();
		frag.constants = frag_constants.ptr();
	}

	// --- Build and create render pipeline ---
	WGPURenderPipelineDescriptor desc = {};
	desc.layout = shader->pipeline_layout;
	desc.vertex = vertex_state;
	desc.primitive = primitive;
	desc.depthStencil = ds_ptr;
	desc.multisample = multisample;
	if (frag.module) {
		desc.fragment = &frag;
	}

	// Label the pipeline with the shader name + a monotonic id so Dawn's
	// validation error messages (and the JS-side create patch) identify it.
	static int _pcreate_id = 0;
	int _pid = _pcreate_id++;
	String _pipeline_label_str = "pipe#" + itos(_pid) + ":" + shader->name;
	CharString _pipeline_label_cs = _pipeline_label_str.utf8();
	desc.label = { _pipeline_label_cs.get_data(), WGPU_STRLEN };

	const double _pipe_t0 = _cgperf_now_ms();
	WGPipelineWrapper *pw = new WGPipelineWrapper();
	pw->type = WGPipelineWrapper::RENDER;
	pw->shader = shader;
	pw->specialized_modules[SHADER_STAGE_VERTEX] = specialized_vertex;
	pw->specialized_modules[SHADER_STAGE_FRAGMENT] = specialized_fragment;
	pw->stencil_reference = p_depth_stencil_state.front_op.reference;
	pw->is_strip = is_strip;
	pw->label = _pipeline_label_cs;
	pw->used_baked_wgsl = shader->used_baked_wgsl;

	if (deferred_pipeline_creation) {
		// Deferred: the caller (PipelineHashMapRD, for a non-blocking request) draws with the
		// ubershader until pipeline_is_ready(). Dawn compiles off its main thread and the frame
		// that first uses the pipeline no longer waits for the compile. The descriptor is
		// consumed synchronously by emdawnwebgpu, so the locals it points at may die here.
		pw->pending = is_strip ? 2 : 1;
		pw->async_t0 = _pipe_t0;
		WGPUCreateRenderPipelineAsyncCallbackInfo cb = {};
		cb.mode = WGPUCallbackMode_AllowSpontaneous;
		cb.callback = _render_pipeline_async_callback;
		cb.userdata1 = pw;
		cb.userdata2 = nullptr;
		wgpuDeviceCreateRenderPipelineAsync(device, &desc, cb);
		_cgperf.count(CGPerfChannel::C_RENDER_PIPELINES_CREATED);
		const String _async_label = _pipeline_label_str + ":async";
		_cgperf_push_compile("render", _async_label.utf8().get_data(), _pipe_t0, _cgperf_now_ms() - _pipe_t0, 0.0, shader->used_baked_wgsl, frames_drawn);
		if (is_strip) {
			desc.primitive.stripIndexFormat = WGPUIndexFormat_Uint16;
			cb.userdata2 = pw; // Marks the Uint16 variant for the callback.
			wgpuDeviceCreateRenderPipelineAsync(device, &desc, cb);
			_cgperf.count(CGPerfChannel::C_RENDER_PIPELINES_CREATED);
		}
		return PipelineID(pw);
	}

	WGPURenderPipeline pipeline = wgpuDeviceCreateRenderPipeline(device, &desc);
	_cgperf.count(CGPerfChannel::C_RENDER_PIPELINES_CREATED);
	_cgperf_push_compile("render", _pipeline_label_cs.get_data(), _pipe_t0, _cgperf_now_ms() - _pipe_t0, 0.0, shader->used_baked_wgsl, frames_drawn);
	if (!pipeline) {
		// The wrapper owns the specialized modules; destroying it releases them.
		_pipeline_wrapper_destroy(pw);
		ERR_FAIL_V_MSG(PipelineID(), "WebGPU: Failed to create render pipeline.");
	}
	pw->render_handle = pipeline;
	if (is_strip) {
		// Create a Uint16 variant — WebGPU bakes stripIndexFormat into the pipeline,
		// but Godot only knows the index format at bind time.
		desc.primitive.stripIndexFormat = WGPUIndexFormat_Uint16;
		// Recorded separately, with a ":u16" label suffix: a strip primitive really
		// does pay two pipeline creations, and folding them into one record would
		// halve the apparent cost of every strip material.
		const String _pipeline_u16_label = _pipeline_label_str + ":u16";
		const CharString _pipeline_u16_label_cs = _pipeline_u16_label.utf8();
		const double _pipe_u16_t0 = _cgperf_now_ms();
		pw->render_handle_u16 = wgpuDeviceCreateRenderPipeline(device, &desc);
		_cgperf.count(CGPerfChannel::C_RENDER_PIPELINES_CREATED);
		_cgperf_push_compile("render", _pipeline_u16_label_cs.get_data(), _pipe_u16_t0, _cgperf_now_ms() - _pipe_u16_t0, 0.0, shader->used_baked_wgsl, frames_drawn);
		// Non-fatal if this fails — Uint32 variant still works for the common case.
		if (!pw->render_handle_u16) {
			WARN_PRINT_ONCE("WebGPU: failed to create Uint16 strip pipeline variant.");
		}
	}
	return PipelineID(pw);
}

// =============================================================================
// COMPUTE
// =============================================================================

void RenderingDeviceDriverWebGPU::command_bind_compute_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_pipeline.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(pw);

	// Ensure we're in a compute pass (end any active render pass).
	if (cmd->active_encoder == WGCommandBuffer::RENDER) {
		cmd->end_active_encoder();
	}
	if (cmd->active_encoder != WGCommandBuffer::COMPUTE) {
		WGPUComputePassDescriptor pass_desc = {};
		cmd->compute_encoder = wgpuCommandEncoderBeginComputePass(cmd->encoder, &pass_desc);
		cmd->active_encoder = WGCommandBuffer::COMPUTE;
	}

	wgpuComputePassEncoderSetPipeline(cmd->compute_encoder, pw->compute_handle);
	cmd->render_state.current_pipeline = pw;

	// Pre-bind empty bind groups at pipeline layout gap slots.
	if (pw->shader) {
		for (uint32_t gap_idx : pw->shader->gap_bind_group_indices) {
			wgpuComputePassEncoderSetBindGroup(cmd->compute_encoder, gap_idx, empty_bind_group, 0, nullptr);
		}
	}
}

void RenderingDeviceDriverWebGPU::command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->compute_encoder);

	WGShader *pipeline_shader = cmd->render_state.current_pipeline ? cmd->render_state.current_pipeline->shader : nullptr;

	// Task 7.5: mirror the render path's dynamic offset unpacking.
	static constexpr uint32_t MAX_DYNAMIC_BUFFERS = 8;
	uint32_t dyn_shift = 0;

	for (uint32_t i = 0; i < p_set_count; i++) {
		WGUniformSet *us = (WGUniformSet *)(p_uniform_sets[i].id);
		if (us && us->handle) {
			uint32_t set_idx = p_first_set_index + i;
			WGPUBindGroup bg_to_bind = _get_compatible_bind_group(us, pipeline_shader, set_idx);

			uint32_t set_dyn_offsets[MAX_DYNAMIC_BUFFERS] = {};
			uint32_t num_dyn = us->dynamic_buffers.size();
			if (num_dyn > MAX_DYNAMIC_BUFFERS) {
				num_dyn = MAX_DYNAMIC_BUFFERS;
			}
			for (uint32_t j = 0; j < num_dyn; j++) {
				uint32_t frame_idx = (p_dynamic_offsets >> dyn_shift) & 0xFu;
				dyn_shift += 4u;
				const WGBuffer *dbuf = us->dynamic_buffers[j];
				set_dyn_offsets[j] = (uint32_t)(frame_idx * (dbuf ? dbuf->per_frame_size : 0));
			}

			// Same contract as the render path: a null return means SKIP, and the
			// dynamic-offset unpack above must still have consumed this set's
			// slots. See command_bind_render_uniform_sets for the reasoning.
			if (!bg_to_bind) {
				continue;
			}

			const bool is_pc_merged = (pipeline_shader && pipeline_shader->push_constant_size > 0 &&
					set_idx == pipeline_shader->push_constant_bind_group &&
					pipeline_shader->merged_pc_group_layout != nullptr);

			if (is_pc_merged) {
				// Save material offsets; _flush_push_constants preserves them each dispatch.
				cmd->pc_group_material_dyn_count = num_dyn;
				for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN; j++) {
					cmd->pc_group_material_dyn_offsets[j] = set_dyn_offsets[j];
				}
				if (num_dyn < MAX_DYNAMIC_BUFFERS) {
					set_dyn_offsets[num_dyn] = cmd->last_flushed_pc_offset;
					num_dyn++;
				}
				cmd->current_pc_bind_group = bg_to_bind;
				wgpuComputePassEncoderSetBindGroup(cmd->compute_encoder, set_idx, bg_to_bind, num_dyn, set_dyn_offsets);
			} else if (pipeline_shader && pipeline_shader->push_constant_size > 0 &&
					set_idx == pipeline_shader->push_constant_bind_group) {
				cmd->current_pc_bind_group = nullptr;
				cmd->pc_group_material_dyn_count = 0;
				wgpuComputePassEncoderSetBindGroup(cmd->compute_encoder, set_idx, bg_to_bind, num_dyn, num_dyn ? set_dyn_offsets : nullptr);
			} else {
				wgpuComputePassEncoderSetBindGroup(cmd->compute_encoder, set_idx, bg_to_bind, num_dyn, num_dyn ? set_dyn_offsets : nullptr);
			}
			// Save full state for mid-pass restart on ring overflow.
			if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
				auto &bs = cmd->last_bound_state[set_idx];
				bs.group = bg_to_bind;
				bs.dynamic_offset_count = num_dyn;
				for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_BIND_GROUP_DYN_OFFSETS; j++) {
					bs.dynamic_offsets[j] = set_dyn_offsets[j];
				}
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->compute_encoder);

	if (cmd->render_state.current_pipeline) {
		_flush_push_constants(cmd, cmd->render_state.current_pipeline->shader);
	}

	wgpuComputePassEncoderDispatchWorkgroups(cmd->compute_encoder, p_x_groups, p_y_groups, p_z_groups);
}

void RenderingDeviceDriverWebGPU::command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *indirect = (WGBuffer *)(p_indirect_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(indirect);
	ERR_FAIL_COND(!cmd->compute_encoder);

	if (cmd->render_state.current_pipeline) {
		_flush_push_constants(cmd, cmd->render_state.current_pipeline->shader);
	}

	wgpuComputePassEncoderDispatchWorkgroupsIndirect(cmd->compute_encoder, indirect->handle, p_offset);
}

RDD::PipelineID RenderingDeviceDriverWebGPU::compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_COND_V(!shader, PipelineID());
	ERR_FAIL_COND_V_MSG(!shader->stage_modules[SHADER_STAGE_COMPUTE], PipelineID(),
			"WebGPU: compute_pipeline_create called with a shader that has no compute stage.");

	// Specialization constants: override path or legacy module-patching path.
	WGPUShaderModule compute_module = shader->stage_modules[SHADER_STAGE_COMPUTE];
	WGPUShaderModule specialized_compute = nullptr;
	LocalVector<WGPUConstantEntry> compute_constants;
	LocalVector<CharString> compute_key_storage;
	bool use_override_path = shader->has_override_declarations;
	if (p_specialization_constants.size() > 0) {
		if (use_override_path) {
			const HashSet<uint32_t> &cmp_ids = shader->stage_override_ids[SHADER_STAGE_COMPUTE];
			for (uint32_t i = 0; i < p_specialization_constants.size(); i++) {
				const PipelineSpecializationConstant &sc = p_specialization_constants[i];
				if (!cmp_ids.has(sc.constant_id)) {
					continue; // This constant ID doesn't exist in the compute stage's WGSL.
				}
				WGPUConstantEntry entry = {};
				String key_str = itos(sc.constant_id);
				CharString key_cs = key_str.utf8();
				compute_key_storage.push_back(key_cs);
				entry.key = { compute_key_storage[compute_key_storage.size() - 1].get_data(), WGPU_STRLEN };
				switch (sc.type) {
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL:
						entry.value = sc.bool_value ? 1.0 : 0.0;
						break;
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT:
						entry.value = (double)sc.int_value;
						break;
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT:
						entry.value = (double)sc.float_value;
						break;
				}
				compute_constants.push_back(entry);
			}
		} else if (!shader->stage_spirv[SHADER_STAGE_COMPUTE].is_empty()) {
			specialized_compute = _create_module_with_spec_constants(
					shader->stage_spirv[SHADER_STAGE_COMPUTE], p_specialization_constants, SHADER_STAGE_COMPUTE, shader->name);
			if (specialized_compute) {
				compute_module = specialized_compute;
			}
		}
	}

	WGPUComputePipelineDescriptor desc = {};
	desc.layout = shader->pipeline_layout;
	desc.compute.module = compute_module;
	desc.compute.entryPoint = { "main", WGPU_STRLEN };
	if (use_override_path && !compute_constants.is_empty()) {
		desc.compute.constantCount = compute_constants.size();
		desc.compute.constants = compute_constants.ptr();
	}

	// Label the compute pipeline the same way render pipelines are labeled — it
	// had none, which left Dawn's validation messages and every compile record
	// for a compute pipeline anonymous.
	static int _cpcreate_id = 0;
	const int _cpid = _cpcreate_id++;
	const String _cpipe_label_str = "cpipe#" + itos(_cpid) + ":" + shader->name;
	const CharString _cpipe_label_cs = _cpipe_label_str.utf8();
	desc.label = { _cpipe_label_cs.get_data(), WGPU_STRLEN };

	const double _cpipe_t0 = _cgperf_now_ms();
	WGPUComputePipeline pipeline = wgpuDeviceCreateComputePipeline(device, &desc);
	_cgperf.count(CGPerfChannel::C_COMPUTE_PIPELINES_CREATED);
	_cgperf_push_compile("compute", _cpipe_label_cs.get_data(), _cpipe_t0, _cgperf_now_ms() - _cpipe_t0, 0.0, shader->used_baked_wgsl, frames_drawn);
	if (!pipeline) {
		if (specialized_compute) {
			wgpuShaderModuleRelease(specialized_compute);
		}
		ERR_FAIL_V_MSG(PipelineID(), "WebGPU: Failed to create compute pipeline.");
	}

	WGPipelineWrapper *pw = new WGPipelineWrapper();
	pw->type = WGPipelineWrapper::COMPUTE;
	pw->compute_handle = pipeline;
	pw->shader = shader;
	pw->specialized_modules[SHADER_STAGE_COMPUTE] = specialized_compute;
	return PipelineID(pw);
}

// =============================================================================
// QUERIES
// =============================================================================

RDD::QueryPoolID RenderingDeviceDriverWebGPU::timestamp_query_pool_create(uint32_t p_query_count) {
	WGQueryPool *pool = new WGQueryPool();
	pool->count = p_query_count;
	pool->cpu_results = (uint64_t *)memalloc(sizeof(uint64_t) * p_query_count);
	memset(pool->cpu_results, 0, sizeof(uint64_t) * p_query_count);

	if (!timestamp_supported) {
		// No hardware timestamp support — return a dummy pool that returns zeros.
		pool->is_real = false;
		return QueryPoolID(pool);
	}

	// Create query set. Twice the engine's count: every capture needs a second slot for the end
	// write WebGPU insists on but nothing reads (see command_timestamp_write). Only the lower half
	// is ever resolved or reported.
	pool->scratch_base = p_query_count;
	WGPUQuerySetDescriptor qs_desc = {};
	qs_desc.type = WGPUQueryType_Timestamp;
	qs_desc.count = p_query_count * 2;
	pool->handle = wgpuDeviceCreateQuerySet(device, &qs_desc);
	if (!pool->handle) {
		WARN_PRINT("WebGPU: Failed to create timestamp query set, falling back to dummy timestamps.");
		pool->is_real = false;
		return QueryPoolID(pool);
	}

	// Create resolve buffer (GPU-side, receives resolved query results).
	uint64_t buf_size = sizeof(uint64_t) * p_query_count;
	{
		WGPUBufferDescriptor bd = {};
		bd.size = buf_size;
		bd.usage = WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc;
		pool->resolve_buffer = wgpuDeviceCreateBuffer(device, &bd);
	}

	// Create readback buffer (CPU-readable staging buffer).
	{
		WGPUBufferDescriptor bd = {};
		bd.size = buf_size;
		bd.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
		pool->readback_buffer = wgpuDeviceCreateBuffer(device, &bd);
	}

	if (!pool->resolve_buffer || !pool->readback_buffer) {
		WARN_PRINT("WebGPU: Failed to create timestamp resolve/readback buffers.");
		if (pool->handle) {
			wgpuQuerySetRelease(pool->handle);
			pool->handle = nullptr;
		}
		if (pool->resolve_buffer) {
			wgpuBufferRelease(pool->resolve_buffer);
			pool->resolve_buffer = nullptr;
		}
		if (pool->readback_buffer) {
			wgpuBufferRelease(pool->readback_buffer);
			pool->readback_buffer = nullptr;
		}
		pool->is_real = false;
		return QueryPoolID(pool);
	}

	pool->is_real = true;
	return QueryPoolID(pool);
}

void RenderingDeviceDriverWebGPU::timestamp_query_pool_free(QueryPoolID p_pool_id) {
	WGQueryPool *pool = (WGQueryPool *)(p_pool_id.id);
	if (!pool) {
		return;
	}

	// If an async readback callback is in flight, mark freed and let
	// the callback handle cleanup (use-after-free prevention).
	if (pool->readback_pending) {
		pool->freed = true;
		return;
	}

	if (pool->handle) {
		wgpuQuerySetRelease(pool->handle);
	}
	if (pool->resolve_buffer) {
		wgpuBufferRelease(pool->resolve_buffer);
	}
	if (pool->readback_buffer) {
		wgpuBufferRelease(pool->readback_buffer);
	}
	if (pool->cpu_results) {
		memfree(pool->cpu_results);
	}
	delete pool;
}

void RenderingDeviceDriverWebGPU::timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	WGQueryPool *pool = (WGQueryPool *)(p_pool_id.id);
	if (!pool || !pool->is_real) {
		memset(r_results, 0, sizeof(uint64_t) * p_query_count);
		return;
	}

	// Copy from the CPU shadow buffer (populated by the async readback callback).
	uint32_t copy_count = MIN(p_query_count, pool->count);
	memcpy(r_results, pool->cpu_results, sizeof(uint64_t) * copy_count);
	if (p_query_count > copy_count) {
		memset(r_results + copy_count, 0, sizeof(uint64_t) * (p_query_count - copy_count));
	}
}

uint64_t RenderingDeviceDriverWebGPU::timestamp_query_result_to_time(uint64_t p_result) {
	return p_result; // WebGPU timestamps are already in nanoseconds.
}

void RenderingDeviceDriverWebGPU::command_timestamp_query_pool_reset(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_query_count) {
	// No-op: WebGPU query sets don't need reset. Resolve happens in command_buffer_end().
}

// Forward declared at the top of the file; defined here.
static void _timestamp_readback_callback(WGPUMapAsyncStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	WGQueryPool *pool = (WGQueryPool *)p_userdata1;
	if (!pool) {
		return;
	}

	// Pool was freed while this async readback was in flight — clean up.
	if (pool->freed) {
		if (pool->readback_buffer) {
			if (p_status == WGPUMapAsyncStatus_Success) {
				wgpuBufferUnmap(pool->readback_buffer);
			}
			wgpuBufferRelease(pool->readback_buffer);
		}
		if (pool->resolve_buffer) {
			wgpuBufferRelease(pool->resolve_buffer);
		}
		if (pool->handle) {
			wgpuQuerySetRelease(pool->handle);
		}
		if (pool->cpu_results) {
			memfree(pool->cpu_results);
		}
		delete pool;
		return;
	}

	// Stale callback from a cancelled/superseded mapAsync — ignore.
	uint32_t cb_generation = (uint32_t)(uintptr_t)p_userdata2;
	if (cb_generation != pool->map_generation) {
		if (p_status == WGPUMapAsyncStatus_Success) {
			wgpuBufferUnmap(pool->readback_buffer);
		}
		return;
	}

	if (p_status == WGPUMapAsyncStatus_Success) {
		const void *data = wgpuBufferGetConstMappedRange(pool->readback_buffer, 0, sizeof(uint64_t) * pool->count);
		if (data) {
			memcpy(pool->cpu_results, data, sizeof(uint64_t) * pool->count);
		}
		wgpuBufferUnmap(pool->readback_buffer);
		pool->readback_pending = false;
	}
	// On failure/abort: do NOT clear readback_pending.
	// command_buffer_end() handles cleanup and re-issue.
}

void RenderingDeviceDriverWebGPU::command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) {
	WGQueryPool *pool = (WGQueryPool *)(p_pool_id.id);
	if (!pool || !pool->is_real || p_index >= pool->count) {
		return;
	}

	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	// ⚠ There is no mid-encoder timestamp write in WebGPU any more.
	// GPUCommandEncoder.writeTimestamp was an early Chrome extension, the spec removed it, and
	// Chrome 153 dropped it; emdawnwebgpu still forwards wgpuCommandEncoderWriteTimestamp straight
	// to it, so this line threw `writeTimestamp is not a function` and took the whole render loop
	// down with it — a black canvas whenever timestamps were turned on.
	//
	// The replacement writes only at a pass boundary, so a capture becomes its own EMPTY COMPUTE
	// PASS: the beginning of that pass is a GPU timestamp at exactly this point in the command
	// stream, which is what the engine asked for. Attaching captures to the driver's real passes
	// instead would touch every pass descriptor here for a strictly worse approximation.
	// RenderingDevice::capture_timestamp() refuses to run inside a draw, compute or raytracing
	// list, so this is never called mid-pass.
	cmd->end_active_encoder();

	// ⚠ Both ends of the pair must be real, in-range and different. emdawnwebgpu's
	// makePassTimestampWrites forwards WGPU_QUERY_SET_INDEX_UNDEFINED to JS as the number
	// 0xFFFFFFFF rather than omitting the member, so "do not write the end" is not expressible and
	// would be an out-of-range validation error. The end write goes to this capture's own slot in
	// the upper half of the set, which nothing resolves.
	WGPUPassTimestampWrites ts_writes = {};
	ts_writes.querySet = pool->handle;
	ts_writes.beginningOfPassWriteIndex = p_index;
	ts_writes.endOfPassWriteIndex = pool->scratch_base + p_index;

	WGPUComputePassDescriptor cp_desc = {};
	cp_desc.timestampWrites = &ts_writes;
	WGPUComputePassEncoder ts_pass = wgpuCommandEncoderBeginComputePass(cmd->encoder, &cp_desc);
	if (ts_pass) {
		wgpuComputePassEncoderEnd(ts_pass);
		wgpuComputePassEncoderRelease(ts_pass);
	}

	// Track this pool so we resolve it in command_buffer_end.
	bool already_tracked = false;
	for (uint32_t i = 0; i < cmd->written_query_pools.size(); i++) {
		if (cmd->written_query_pools[i] == pool) {
			already_tracked = true;
			break;
		}
	}
	if (!already_tracked) {
		cmd->written_query_pools.push_back(pool);
	}
}

// =============================================================================
// LABELS & DEBUG
// =============================================================================

void RenderingDeviceDriverWebGPU::command_begin_label(CommandBufferID p_cmd_buffer, const char *p_label_name, const Color &p_color) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	if (cmd->render_encoder) {
		wgpuRenderPassEncoderPushDebugGroup(cmd->render_encoder, WGPUStringView{ p_label_name, WGPU_STRLEN });
	} else if (cmd->compute_encoder) {
		wgpuComputePassEncoderPushDebugGroup(cmd->compute_encoder, WGPUStringView{ p_label_name, WGPU_STRLEN });
	} else if (cmd->encoder) {
		wgpuCommandEncoderPushDebugGroup(cmd->encoder, WGPUStringView{ p_label_name, WGPU_STRLEN });
	}
}

void RenderingDeviceDriverWebGPU::command_end_label(CommandBufferID p_cmd_buffer) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	if (cmd->render_encoder) {
		wgpuRenderPassEncoderPopDebugGroup(cmd->render_encoder);
	} else if (cmd->compute_encoder) {
		wgpuComputePassEncoderPopDebugGroup(cmd->compute_encoder);
	} else if (cmd->encoder) {
		wgpuCommandEncoderPopDebugGroup(cmd->encoder);
	}
}

void RenderingDeviceDriverWebGPU::command_insert_breadcrumb(CommandBufferID p_cmd_buffer, uint32_t p_data) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	char marker[32];
	snprintf(marker, sizeof(marker), "breadcrumb_%u", p_data);

	if (cmd->render_encoder) {
		wgpuRenderPassEncoderInsertDebugMarker(cmd->render_encoder, WGPUStringView{ marker, WGPU_STRLEN });
	} else if (cmd->compute_encoder) {
		wgpuComputePassEncoderInsertDebugMarker(cmd->compute_encoder, WGPUStringView{ marker, WGPU_STRLEN });
	} else if (cmd->encoder) {
		wgpuCommandEncoderInsertDebugMarker(cmd->encoder, WGPUStringView{ marker, WGPU_STRLEN });
	}
}

// =============================================================================
// SUBMISSION
// =============================================================================

void RenderingDeviceDriverWebGPU::begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) {
	// ⚠ `now` is performance.now(), same as the EM_ASM_DOUBLE this replaces, but
	// through a direct wasm import instead of a JS eval — cheaper, and it makes
	// the per-frame path free of EM_ASM entirely. emscripten_get_now() is
	// `performance.timeOrigin + performance.now()`, so the origin is subtracted
	// back off; see CGPerfChannel::time_origin_ms for why that matters.
	double now = _cgperf_now_ms();

	// --- window.__cgPerf frame ring -----------------------------------------
	// Close out the frame that just ENDED. Everything measured here — the wall
	// time, the counter deltas — describes the frame whose index is still in the
	// `frames_drawn` member, so the row is written before the member is updated.
	if (cgperf_have_prev_begin) {
		double *row = _cgperf.frame_row_advance();
		row[CGPerfChannel::F_FRAME_IDX] = (double)frames_drawn;
		row[CGPerfChannel::F_CPU_FRAME_MS] = now - cgperf_prev_begin_ms;
		row[CGPerfChannel::F_RENDER_PIPELINES_CREATED] = _cgperf.counters[CGPerfChannel::C_RENDER_PIPELINES_CREATED] - cgperf_prev_counters[CGPerfChannel::C_RENDER_PIPELINES_CREATED];
		row[CGPerfChannel::F_COMPUTE_PIPELINES_CREATED] = _cgperf.counters[CGPerfChannel::C_COMPUTE_PIPELINES_CREATED] - cgperf_prev_counters[CGPerfChannel::C_COMPUTE_PIPELINES_CREATED];
		row[CGPerfChannel::F_SHADER_MODULES_CREATED] = _cgperf.counters[CGPerfChannel::C_SHADER_MODULES_CREATED] - cgperf_prev_counters[CGPerfChannel::C_SHADER_MODULES_CREATED];
		row[CGPerfChannel::F_BINDGROUP_LAYOUTS_CREATED] = _cgperf.counters[CGPerfChannel::C_BINDGROUP_LAYOUTS_CREATED] - cgperf_prev_counters[CGPerfChannel::C_BINDGROUP_LAYOUTS_CREATED];
		row[CGPerfChannel::F_BINDGROUPS_CREATED] = _cgperf.counters[CGPerfChannel::C_BINDGROUPS_CREATED] - cgperf_prev_counters[CGPerfChannel::C_BINDGROUPS_CREATED];
		row[CGPerfChannel::F_RENDER_PASSES] = (double)(perf.render_passes - cgperf_prev_render_passes);
		row[CGPerfChannel::F_DRAW_CALLS] = (double)(perf.draw_calls - cgperf_prev_draw_calls);
		row[CGPerfChannel::F_BINDGROUP_SETS] = (double)(perf.set_bind_group_calls - cgperf_prev_set_bind_group_calls);
		row[CGPerfChannel::F_ENCODER_SPLITS] = _cgperf.counters[CGPerfChannel::C_ENCODER_SPLITS] - cgperf_prev_counters[CGPerfChannel::C_ENCODER_SPLITS];
		row[CGPerfChannel::F_SUBMIT_MS] = cgperf_frame_submit_ms;
		// Signed; 0.0 means no fence was waited on during that frame. See
		// fence_wait() for the sign convention and why the force-signal it
		// measures is deliberately left alone.
		row[CGPerfChannel::F_FENCE_LAG] = cgperf_frame_fence_lag;
	} else {
		cgperf_first_begin_ms = now;
		cgperf_have_first_begin = true;
	}
	cgperf_prev_begin_ms = now;
	cgperf_have_prev_begin = true;
	cgperf_frame_submit_ms = 0.0;
	cgperf_frame_fence_lag = 0.0;

	frame_index = p_frame_index;
	frames_drawn = p_frames_drawn;
	_cgperf_frames_drawn_static = p_frames_drawn;

	// Performance counter tracking (always-on, 1 log/sec is negligible overhead).
	perf.frames_since_log++;
	if (perf.last_log_time == 0) {
		perf.last_log_time = now;
	} else if (now - perf.last_log_time >= 1000.0) {
		double elapsed = (now - perf.last_log_time) / 1000.0;
		uint32_t fps = (uint32_t)(perf.frames_since_log / elapsed);
		uint32_t f = perf.frames_since_log > 0 ? perf.frames_since_log : 1;
		EM_ASM({ console.log('[PERF] fps=' + $0 +
						 ' draws/f=' + $1 +
						 ' SetBG/f=' + $2 +
						 ' PC/f=' + $3 +
						 ' RP/f=' + $4 +
						 ' SetVB/f=' + $5 +
						 ' FI/f=' + $6 +
						 ' RingOF/f=' + $7); }, fps, perf.draw_calls / f, perf.set_bind_group_calls / f, perf.push_constant_writes / f, perf.render_passes / f, perf.set_vertex_buffer_calls / f, perf.first_instance_draws / f, perf.ring_overflows / f);
		perf.reset();
		perf.frames_since_log = 0;
		perf.last_log_time = now;
	}

	// ⚠ Snapshot AFTER the 1 Hz block, because perf.reset() may have just zeroed
	// these — the delta for the next frame is then measured from zero, which is
	// exactly right.
	cgperf_prev_render_passes = perf.render_passes;
	cgperf_prev_draw_calls = perf.draw_calls;
	cgperf_prev_set_bind_group_calls = perf.set_bind_group_calls;
	memcpy(cgperf_prev_counters, _cgperf.counters, sizeof(cgperf_prev_counters));

	// Deviation D-1: the boot line's `baked=` is structurally 0/0 (no shader has
	// loaded at driver init), so the real ratio goes out once, after boot shader
	// loading has settled. Same `[CGPERF] ` prefix, so one grep finds both.
	if (!cgperf_baked_line_emitted && cgperf_have_first_begin && (now - cgperf_first_begin_ms) >= 3000.0) {
		cgperf_baked_line_emitted = true;
		const uint32_t baked_hit = (uint32_t)_cgperf.counters[CGPerfChannel::C_BAKED_WGSL_HIT];
		const uint32_t baked_miss = (uint32_t)_cgperf.counters[CGPerfChannel::C_BAKED_WGSL_MISS];
		const uint32_t spv_hit = (uint32_t)_cgperf.counters[CGPerfChannel::C_SPV_WGSL_CACHE_HIT];
		const uint32_t spv_miss = (uint32_t)_cgperf.counters[CGPerfChannel::C_SPV_WGSL_CACHE_MISS];
		// ⚠ rd_miss is NOT redundant with baked=. It counts ShaderRD versions that
		// found no compiled container in either cache — the class the driver cannot
		// see, because such a container never reaches it. A boot can print
		// `baked=335/335` and a nonzero rd_miss in the same session; that pair means
		// the bake is complete for what was baked and something was never baked.
		const uint32_t rd_miss = (uint32_t)_cgperf.counters[CGPerfChannel::C_SHADER_RD_MISS];
		const String baked_line = vformat("[CGPERF] baked=%d/%d spv_wgsl=%d/%d engine=%s rd_miss=%d",
				baked_hit, baked_hit + baked_miss, spv_hit, spv_hit + spv_miss,
				String(GODOT_VERSION_HASH).left(12), rd_miss);
		const CharString baked_line_utf8 = baked_line.utf8();
		EM_ASM({ console.log(UTF8ToString($0)); }, baked_line_utf8.get_data());
	}

	// Reset push constant ring buffer offset and shadow buffer tracking at the start of each segment.
	push_constant_ring_offset = 0;
	push_constant_shadow_dirty_start = UINT32_MAX;
	push_constant_shadow_dirty_end = 0;
}

void RenderingDeviceDriverWebGPU::end_segment() {
	// Nothing to do.
}

// =============================================================================
// RAYTRACING (ALL STUBS — NO WEBGPU RAYTRACING EXISTS)
// =============================================================================
//
// No browser ships or drafts a WebGPU raytracing extension, so there is nothing
// to implement against. `has_feature()` reports SUPPORTS_RAY_QUERY and
// SUPPORTS_RAYTRACING_PIPELINE as false (its `default: return false`), which
// stops RenderingDevice before it reaches any of these. They exist purely to
// satisfy the pure virtuals 4.7.1 added to RenderingDeviceDriver.
//
// Every entry point returns an invalid ID / zero / false rather than crashing,
// matching this driver's existing treatment of `buffer_get_device_address`: a
// caller that ignores has_feature() gets a clean failure it can check, not an
// abort inside the driver.

RDD::AccelerationStructureID RenderingDeviceDriverWebGPU::blas_create(VectorView<AccelerationStructureGeometry> p_geometries, BitField<AccelerationStructureFlagBits> p_flags) {
	return AccelerationStructureID();
}

RDD::AccelerationStructureID RenderingDeviceDriverWebGPU::tlas_create(uint32_t p_max_instance_count, BitField<AccelerationStructureFlagBits> p_flags) {
	return AccelerationStructureID();
}

void RenderingDeviceDriverWebGPU::acceleration_structure_instance_write(uint8_t *r_driver_instance, const AccelerationStructureInstance &p_instance) {
}

void RenderingDeviceDriverWebGPU::acceleration_structure_free(AccelerationStructureID p_acceleration_structure) {
}

uint32_t RenderingDeviceDriverWebGPU::acceleration_structure_get_scratch_size_bytes(AccelerationStructureID p_acceleration_structure) {
	return 0;
}

RDD::RaytracingPipelineID RenderingDeviceDriverWebGPU::raytracing_pipeline_create(VectorView<PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, ShaderID p_layout_defining_shader) {
	return RaytracingPipelineID();
}

void RenderingDeviceDriverWebGPU::raytracing_pipeline_free(RaytracingPipelineID p_pipeline) {
}

bool RenderingDeviceDriverWebGPU::raytracing_pipeline_get_shader_group_handles(RaytracingPipelineID p_pipeline, uint32_t p_group_index_offset, VectorView<uint32_t> p_group_indices, uint8_t *r_data, uint32_t p_data_stride_bytes) {
	return false;
}

void RenderingDeviceDriverWebGPU::command_build_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer) {
}

void RenderingDeviceDriverWebGPU::command_build_tlas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, BufferID p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count) {
}

void RenderingDeviceDriverWebGPU::command_bind_raytracing_pipeline(CommandBufferID p_cmd_buffer, RaytracingPipelineID p_pipeline) {
}

void RenderingDeviceDriverWebGPU::command_bind_raytracing_uniform_set(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
}

void RenderingDeviceDriverWebGPU::command_trace_rays(CommandBufferID p_cmd_buffer, const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt, uint32_t p_width, uint32_t p_height, uint32_t p_depth) {
}

// =============================================================================
// MISC
// =============================================================================

void RenderingDeviceDriverWebGPU::set_object_name(ObjectType p_type, ID p_driver_id, const String &p_name) {
	// Propagate names to Dawn so validation errors reference the Godot resource
	// (otherwise Dawn reports "[Texture (unlabeled ...)]"). CharString must live
	// until wgpuXxxSetLabel returns — Dawn copies the string internally.
	if (p_driver_id.id == 0) {
		return;
	}
	const CharString name_utf8 = p_name.utf8();
	const WGPUStringView label = { name_utf8.get_data(), WGPU_STRLEN };
	switch (p_type) {
		case OBJECT_TYPE_TEXTURE: {
			WGTexture *tex = (WGTexture *)(p_driver_id.id);
			if (tex && tex->handle) {
				wgpuTextureSetLabel(tex->handle, label);
			}
		} break;
		case OBJECT_TYPE_SAMPLER: {
			// SamplerID stores the raw WGPUSampler handle directly.
			WGPUSampler sampler = (WGPUSampler)(p_driver_id.id);
			wgpuSamplerSetLabel(sampler, label);
		} break;
		case OBJECT_TYPE_BUFFER: {
			WGBuffer *buf = (WGBuffer *)(p_driver_id.id);
			if (buf && buf->handle) {
				wgpuBufferSetLabel(buf->handle, label);
			}
		} break;
		case OBJECT_TYPE_SHADER: {
			WGShader *shader = (WGShader *)(p_driver_id.id);
			if (shader) {
				shader->name = p_name;
				for (uint32_t i = 0; i < 6; i++) {
					if (shader->stage_modules[i]) {
						wgpuShaderModuleSetLabel(shader->stage_modules[i], label);
					}
				}
			}
		} break;
		case OBJECT_TYPE_UNIFORM_SET: {
			WGUniformSet *us = (WGUniformSet *)(p_driver_id.id);
			if (us && us->handle) {
				// ⚠ The bind group may be SHARED with other uniform sets whose
				// (layout, entries) were byte-identical, so the last name wins for
				// all of them. Diagnostic only — a label reaches no rendering
				// decision — but do not read a shared group's label as proof of
				// which set is bound.
				wgpuBindGroupSetLabel(us->handle, label);
			}
		} break;
		case OBJECT_TYPE_PIPELINE: {
			WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_driver_id.id);
			if (!pw) {
				break;
			}
			if (pw->type == WGPipelineWrapper::RENDER && pw->render_handle) {
				wgpuRenderPipelineSetLabel(pw->render_handle, label);
			} else if (pw->type == WGPipelineWrapper::COMPUTE && pw->compute_handle) {
				wgpuComputePipelineSetLabel(pw->compute_handle, label);
			}
		} break;
		default: {
			// 4.7.1 added OBJECT_TYPE_ACCELERATION_STRUCTURE and
			// OBJECT_TYPE_RAYTRACING_PIPELINE. WebGPU has no raytracing, so no
			// such object can exist to label. Explicit default rather than new
			// cases, so the next enum value 4.x adds does not warn again.
		} break;
	}
}

uint64_t RenderingDeviceDriverWebGPU::get_resource_native_handle(DriverResource p_type, ID p_driver_id) {
	return p_driver_id.id;
}

uint64_t RenderingDeviceDriverWebGPU::get_total_memory_used() {
	// ⚠ An accounting figure, not a driver query. WebGPU exposes nothing equivalent to
	// VMA's statistics, so this sums what the driver allocated: buffer sizes as requested,
	// texture sizes as Godot's own format-aware estimate. It excludes whatever the browser
	// and the GPU driver add on top — alignment, tiling, descriptor tables — and excludes
	// the swap chain, which the driver does not own. See WA-10-d.
	return _tracked_memory_used;
}

uint64_t RenderingDeviceDriverWebGPU::get_lazily_memory_used() {
	return 0;
}

uint64_t RenderingDeviceDriverWebGPU::limit_get(Limit p_limit) {
	switch (p_limit) {
		case LIMIT_MAX_BOUND_UNIFORM_SETS:
			return device_limits.maxBindGroups;
		case LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS:
			return device_limits.maxColorAttachments;
		case LIMIT_MAX_TEXTURES_PER_UNIFORM_SET:
			return device_limits.maxSampledTexturesPerShaderStage;
		case LIMIT_MAX_SAMPLERS_PER_UNIFORM_SET:
			return device_limits.maxSamplersPerShaderStage;
		case LIMIT_MAX_STORAGE_BUFFERS_PER_UNIFORM_SET:
			return device_limits.maxStorageBuffersPerShaderStage;
		case LIMIT_MAX_STORAGE_IMAGES_PER_UNIFORM_SET:
			return device_limits.maxStorageTexturesPerShaderStage;
		case LIMIT_MAX_UNIFORM_BUFFERS_PER_UNIFORM_SET:
			return device_limits.maxUniformBuffersPerShaderStage;
		case LIMIT_MAX_PUSH_CONSTANT_SIZE:
			return 128; // Emulated via ring buffer.
		case LIMIT_MAX_UNIFORM_BUFFER_SIZE:
			return device_limits.maxUniformBufferBindingSize;
		case LIMIT_MAX_TEXTURES_PER_SHADER_STAGE:
			return device_limits.maxSampledTexturesPerShaderStage;
		case LIMIT_MAX_TEXTURE_ARRAY_LAYERS:
			return device_limits.maxTextureArrayLayers;
		case LIMIT_MAX_TEXTURE_SIZE_1D:
			return device_limits.maxTextureDimension1D;
		case LIMIT_MAX_TEXTURE_SIZE_2D:
			return device_limits.maxTextureDimension2D;
		case LIMIT_MAX_TEXTURE_SIZE_3D:
			return device_limits.maxTextureDimension3D;
		case LIMIT_MAX_TEXTURE_SIZE_CUBE:
			return device_limits.maxTextureDimension2D; // Cube faces are 2D.
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTE_OFFSET:
			return device_limits.maxVertexBufferArrayStride;
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTES:
			return device_limits.maxVertexAttributes;
		case LIMIT_MAX_VERTEX_INPUT_BINDINGS:
			return device_limits.maxVertexBuffers;
		case LIMIT_MAX_COMPUTE_SHARED_MEMORY_SIZE:
			return device_limits.maxComputeWorkgroupStorageSize;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X:
			return device_limits.maxComputeWorkgroupsPerDimension;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y:
			return device_limits.maxComputeWorkgroupsPerDimension;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z:
			return device_limits.maxComputeWorkgroupsPerDimension;
		case LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS:
			return device_limits.maxComputeInvocationsPerWorkgroup;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X:
			return device_limits.maxComputeWorkgroupSizeX;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y:
			return device_limits.maxComputeWorkgroupSizeY;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Z:
			return device_limits.maxComputeWorkgroupSizeZ;
		case LIMIT_MAX_SHADER_VARYINGS:
			return device_limits.maxInterStageShaderVariables;
		case LIMIT_SUBGROUP_SIZE:
			return 0; // Subgroups not available in WebGPU.
		case LIMIT_SUBGROUP_MIN_SIZE:
			return 0;
		case LIMIT_SUBGROUP_MAX_SIZE:
			return 0;
		case LIMIT_SUBGROUP_IN_SHADERS:
			return 0;
		case LIMIT_SUBGROUP_OPERATIONS:
			return 0;
		default:
			return 0;
	}
}

uint64_t RenderingDeviceDriverWebGPU::api_trait_get(ApiTrait p_trait) {
	switch (p_trait) {
		case API_TRAIT_HONORS_PIPELINE_BARRIERS:
			return 0; // No barriers in WebGPU.
		case API_TRAIT_SHADER_CHANGE_INVALIDATION:
			return SHADER_CHANGE_INVALIDATION_ALL_BOUND_UNIFORM_SETS;
		case API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT:
			return 256;
		case API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP:
			return 256;
		case API_TRAIT_SECONDARY_VIEWPORT_SCISSOR:
			return 0;
		case API_TRAIT_BUFFER_CLEARS_WITH_COPY_ENGINE:
		case API_TRAIT_TEXTURE_CLEARS_WITH_COPY_ENGINE:
			return 0;
		case API_TRAIT_USE_GENERAL_IN_COPY_QUEUES:
			return 0;
		case API_TRAIT_BUFFERS_REQUIRE_TRANSITIONS:
			return 0;
		case API_TRAIT_TEXTURE_OUTPUTS_REQUIRE_CLEARS:
			return 0;
		// Force RD::texture_get_data() to route through driver->texture_get_data()
		// because the synchronous draw-graph + buffer_map path can't wait for
		// wgpuBufferMapAsync (no Asyncify, can't yield to JS during a sync C call).
		// driver->texture_get_data() handles this with a persistent staging buffer
		// + frame-deferred async map (see ASYNC BUFFER READBACK section).
		case API_TRAIT_TEXTURE_GET_DATA_VIA_DRIVER:
			return 1;
		// Skip transfer-worker path for layered Texture2DArray uploads; we
		// implement texture_initialize_direct_layered using wgpuQueueWriteTexture
		// directly (no GPU staging buffer, no command encoder, no barriers).
		// Eliminates a same-size wasted VRAM allocation per Texture2DArray
		// upload and the queue serialization that came with it.
		case API_TRAIT_TEXTURE_INITIALIZE_DIRECT_WRITE:
			return 1;
		// Use mappedAtCreation for buffer creation with initial data —
		// bypasses staging buffer + wgpuQueueWriteBuffer overhead entirely.
		case API_TRAIT_BUFFER_CREATE_MAPPED_AT_CREATION:
			return 1;
		// Cap the staging buffer pool to 16 MB. WebGPU staging blocks use
		// CPU shadow memory (memalloc), so idle blocks waste heap after
		// the loading spike. 16 MB is generous for per-frame dynamic
		// updates; overflow stalls briefly and reuses blocks.
		case API_TRAIT_STAGING_BUFFER_MAX_SIZE_MB:
			return 16;
		case API_TRAIT_SKELETON_BUFFER_DIRECT_WRITE:
			return 1;
		// Force dual-paraboloid shadows for omni lights. Cubemap shadows
		// require 6 render pass encoder cycles + 2 copy-to-atlas ops per
		// light; dual-paraboloid uses 2 passes directly into the atlas,
		// saving ~80% of shadow encoder overhead for typical scenes.
		case API_TRAIT_FORCE_OMNI_DUAL_PARABOLOID:
			return 1;
		// Batch consecutive same-mesh shadow draws into instanced draws.
		// Reduces per-draw IPC from 2 crossings/draw to 2 crossings/batch.
		case API_TRAIT_BATCH_INSTANCE_DRAWS:
			return 1;
		// Pass instance index via firstInstance instead of push constants.
		// Eliminates per-draw SetBindGroup for push constant ring buffer.
		case API_TRAIT_FIRST_INSTANCE_INDEX:
			return 1;
		case API_TRAIT_BUFFER_MAP_IS_CPU_SHADOW:
			// buffer_map() hands back shadow_map, a plain CPU allocation. Writes
			// only reach the GPU through wgpuQueueWriteBuffer, which buffer_unmap
			// issues for the dirty range.
			return 1;
		default:
			return RenderingDeviceDriver::api_trait_get(p_trait);
	}
}

bool RenderingDeviceDriverWebGPU::has_feature(Features p_feature) {
	switch (p_feature) {
		case SUPPORTS_HALF_FLOAT:
			return false; // WebGPU shader-f16 extension not reliably available; avoid f16 in generated SPIR-V.
		case SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS:
			return true; // WebGPU render passes work with no color attachments.
		case SUPPORTS_IMAGE_ATOMIC_32_BIT:
			return false; // WebGPU has no image atomics support.
		case SUPPORTS_MULTIVIEW:
			return false; // Not available in WebGPU.
		case SUPPORTS_ATTACHMENT_VRS:
			return false; // Not available in WebGPU.
		case SUPPORTS_METALFX_SPATIAL:
		case SUPPORTS_METALFX_TEMPORAL:
			return false; // Metal-only features.
		case SUPPORTS_BUFFER_DEVICE_ADDRESS:
			return false; // Not available in WebGPU.
		case SUPPORTS_VULKAN_MEMORY_MODEL:
			return false; // Not available in WebGPU.
		case SUPPORTS_FRAMEBUFFER_DEPTH_RESOLVE:
			return false; // Not available in WebGPU.
		case SUPPORTS_POINT_SIZE:
			return false; // Point size not controllable in WebGPU.
		default:
			return false;
	}
}

const RDD::MultiviewCapabilities &RenderingDeviceDriverWebGPU::get_multiview_capabilities() {
	return multiview_capabilities;
}

const RDD::FragmentShadingRateCapabilities &RenderingDeviceDriverWebGPU::get_fragment_shading_rate_capabilities() {
	return fsr_capabilities;
}

const RDD::FragmentDensityMapCapabilities &RenderingDeviceDriverWebGPU::get_fragment_density_map_capabilities() {
	return fdm_capabilities;
}

String RenderingDeviceDriverWebGPU::get_api_name() const {
	return "WebGPU";
}

String RenderingDeviceDriverWebGPU::get_api_version() const {
	return "1.0";
}

String RenderingDeviceDriverWebGPU::get_pipeline_cache_uuid() const {
	return "";
}

const RDD::Capabilities &RenderingDeviceDriverWebGPU::get_capabilities() const {
	return capabilities;
}

const RenderingShaderContainerFormat &RenderingDeviceDriverWebGPU::get_shader_container_format() const {
	return *shader_container_format;
}

#endif // WEBGPU_ENABLED
