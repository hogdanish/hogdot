# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

**This file is the router/glossary.** `.claude/rules/` are always-on law; `.claude/skills/` are the source of truth per scope; `.claude/work/` is gitignored scratch (plans, specs, notes — **never a `docs/` directory**; ⚠ `doc/` singular is upstream Godot's class reference and is a real part of the engine). When a line here disagrees with a skill, the skill wins — fix both in the same change. General framework doctrine is the global `context-architecture` rule and is **not** restated here; only project deltas live in this repo.

## What this repository is

**hogdot** — Ethan's self-maintained fork of the Godot Engine, existing for exactly one purpose: to carry [GodotWebGPU](https://github.com/dwalter/godotwebgpu)'s WebGPU rendering backend on top of a current mainline Godot release. Its sole consumer is **`/Users/ethan/Projects/commongrounds`** (in-browser multiplayer game; Mobile renderer, web export, wants compute shaders). Read access to that repo is granted in `.claude/settings.json`.

- **Current base**: `4.8-stable` (`6b1d9928daae`, merged 2026-12-20; 190 textual conflicts, 37 of them in fork-touched files, and the build-system, RD-driver and web-JS changes logged in the slice-log entry of that date) · **WebGPU source**: `webgpu/webgpu-4.6.2`, which forked mainline at `4.6.2-stable` and is 165 linear commits ahead with **zero merge commits**.
- **Status (2026-08-11, the CommonGrounds web audit):** the port is complete and through feature implementation — all 8 slices landed, `pre-commit run --all-files` passes, CommonGrounds boots on WebGPU, threaded web builds ship, and 4.7's new features are validated or implemented (HDR display output is live in Chrome). ⚠ **Treat every "renders correctly" claim older than 2026-08-11 as unproven, and expect the next silent one to be a shim rather than a bug.** 2026-08-10's area-light gate found that **no positional light had ever cast a shadow** (RL-048); 2026-08-11's audit found that **`hint_depth_texture` had read zeros engine-wide since the port began** (RL-049, WA-18) — the driver was substituting a blank texture for every depth binding, silently, at eight sites that printed nothing. Both were invisible to gates whose pass state was also their failure state. Rendering is now judged against a native reference for four gates plus a controlled A/B on the screen-read gate; CommonGrounds has **not** been re-run since. No performance number exists. See `.claude/work/plans/STATUS.md` and `PORT-REPORT.md`.
- **Performance (2026-09-01):** the browser perf bed is `webgpu_tests/perf/` (CommonGrounds-shaped scenes, rAF busy time, WebGPU API census, screenshot A/B). Two frame-dominating defects shared with GodotWebGPU 4.6.2 were fixed (whole-slice buffer flushes, one queue submit per render pass): `world` 15.0 → 1.5 ms CPU/frame. The shader baker silently reused unbaked containers across exports; fixed. Ledger for CommonGrounds: `webgpu_tests/perf/HANDOFF.md`.
- ⚠ **`./hogdot/port-surface.sh` derives the port surface; it does NOT measure progress** and will report the same conflict count for a base forever (42 against `4.8-stable`). The per-file "did we carry it" check is in the slice-8 slice-log entry.
- This is a **long-term** fork: every future mainline release repeats the same rebase-forward exercise. That is why the port surface is _derived by a script_ rather than written down — a checked-in ledger would rot within one release.

## Git architecture (read before any git operation)

| Remote     | Points at                                          | Push                                  |
| ---------- | -------------------------------------------------- | ------------------------------------- |
| `origin`   | `hogdanish/hogdot` — GitHub fork of godotengine/godot | ours                                  |
| `upstream` | `godotengine/godot`                                | **disabled** (push URL set to a stub) |
| `webgpu`   | `dwalter/godotwebgpu`                              | **disabled** (push URL set to a stub) |

- **`main` is the trunk**, based at `4.8-stable` (merged forward from `4.7.2-stable` 2026-12-20). There is deliberately no local `master` — it was deleted so it can never be confused with upstream's.
- The 165 original WebGPU commits are **never rewritten and never lost**: `git log 4.6.2-stable..webgpu/webgpu-4.6.2`. Read them for the _why_ behind any hunk you port; their messages are unusually good.
- The three refs every derivation depends on live in **`hogdot/refs.env`**. Bump `HOGDOT_UPSTREAM_BASE` there — and nowhere else — when moving onto a newer Godot.
- ⚠ `webgpu` is fetched with `--no-tags` on purpose: GodotWebGPU carries Godot's own tags, and letting them in would silently clobber the local `4.6.2-stable` / `4.8-stable` that all the port math is measured against.

## The port, in one line

Run **`./hogdot/port-surface.sh --all`** — it classifies every file the fork touches in about a second and is the authority over any number written anywhere. Measured 2026-12-20 against `4.8-stable`: **1,447 additive · 1 collision · 10 clean · 42 conflicts · 0 deletions**, of which the 42 conflicts are the entire real integration surface. ⚠ **Start at the RD core.** Everything else — strategy, slice order, per-slice gotchas — is the **`port`** skill.

**The phase-by-phase execution plan is `.claude/work/plans/ROADMAP.md`** (authored 2026-08-06; gitignored scratch, like all of `.claude/work/`). Enter every port session through it — it routes to `STATUS.md` (where we are), `conventions.md` (session protocol, review directive, verification cadence) and the per-phase briefs.

## Skill map

| Skill | Owns |
| --- | --- |
| **`port`** | Sequencing and integrating the port — derivation, the hybrid strategy and why a rebase was rejected, the 8 slices in order, and `references/slice-log.md` (living, append-only). |
| **`godotwebgpu`** | How the WebGPU backend works — the driver, push-constant ring, subpass flattening, `spirv_preprocess.cpp` → Tint → WGSL, `wgsl_precompile.py`, the IPC optimizations. Owns the **50 imported fork documents** in `references/`, mapped by `references/index.md`. |
| **`engine`** | Mainline internals the port touches (4.7.x, plus a section on what 4.8 changed) — `RenderingDevice`/`RenderingDeviceDriver`, `storage_rd`, forward-mobile, driver registration. ⚠ **Scaffold — fill it as the RD-core slice lands.** |
| **`build-export`** | Compiling the editor and export templates, the ccache/pre-commit/Emscripten toolchain, lint gates, fork CI (deliberately trimmed) and the `cg-v*` release channel, handing a build to CommonGrounds. |
| **`docs`** | Where facts come from — in-tree `doc/classes/` (833 XML files at exactly this version), Context7 for external libs, which upstream URLs are safe to cite. |
| **`claude-framework`** | The framework itself — the skill map, authoring mechanics, frontmatter, budgets, templates. |

Always-on rules (a shared cost — keep the set lean): **`context-scale`** (surviving a 14,000-file repo) · **`port-provenance`** (the commit trailers that keep the fork maintainable) · **`verification`** (nothing is proven by reading it).

## Toolchain

`scons` 4.11.1 · `ccache` 4.14.4 · `pre-commit` 4.7.0 · `emcc` **6.0.12** from an emsdk, the CI pin and Godot 4.8's floor for a threaded dlink template (⚠ Homebrew's `emcc` floats and was 7.0.5 on 2026-12-20, a major ahead of the pin; ask `emcc --version`, never a doc, and run an emsdk with `EM_CACHE` unset: the `build-export` skill says why) · `glslang` 16.7.0 (⚠ no longer a build dependency — the precompile step died in `28a9960`; offline `webgpu_tests/shader_corpus/` tooling only). All installed and verified 2026-12-20.

⚠ **`ccache` is NOT automatic** — SCons passes the compiler no environment, so it needs the launcher option *plus* exported `CCACHE_DIR`/`CCACHE_CONFIGPATH` *plus* `import_env_vars`. ⚠ **`clang-format` is deliberately absent** — Godot pins v23.1.5 through `pre-commit`, which fetches it itself; always `pre-commit run`, never a bare `clang-format`. ⚠ **Pass `num_jobs=4` on `webgpu=yes` web builds** — the default `-j9` exhausts this machine's 24 GB. Every command, the Emscripten decision record and the LTO analysis are the **`build-export`** skill.

## Keep it current

- A change to a scope updates its owning skill **in the same change**; a new scope gets a new skill plus one glossary line here.
- ⚠ **Numbers in this file are measurements with a date.** When a re-measurement disagrees, the tool wins — update the figure and its date, never quietly leave both.
- Never grow this file past ~200 lines; it routes, skills hold depth. Cut cruft on sight.
