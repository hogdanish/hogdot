---
name: build-export
description: Compiling hogdot — the scons invocations for the macOS editor and the web export templates, the ccache/pre-commit/Emscripten toolchain and why each is pinned the way it is, running Godot's own lint gates, the unit-test target, fork CI and the cg-release artifact channel, and getting a build into CommonGrounds.
when_to_use: Load before running scons, before linting, when a build or link fails, when choosing which verification tier a change needs to reach, or when an Emscripten or web-export problem appears. Boundary — what to build and in what order is the port skill; what the WebGPU backend does is godotwebgpu; the tier policy itself is the verification rule.
user-invocable: false
---

# Building hogdot

**Status — the macOS editor build is now OBSERVED, not documented.** Measured 2026-08-06 on the M5:

| What | Result |
| --- | --- |
| `scons platform=macos target=editor arch=arm64` | **builds**, `bin/godot.macos.editor.arm64`, 130 MB |
| Cold build, 2,890 objects, `-j$(sysctl -n hw.ncpu)` | **~4–5 minutes**, not "tens of minutes" |
| `pre-commit run --all-files` on untouched 4.7.1 | **clean** — every hook passes (see below) |

⚠ **Godot cold-builds in minutes on this machine.** The plan's "builds are long, work around them"
posture is calibrated for far slower hardware. Backgrounding a build is still right, but do not
restructure a session around a wait that is shorter than a single reference read.

⚠ **`bin/` did not exist and `arch=arm64` is required** — plain `scons platform=macos` picks a
different default.

## Parallelism — this machine has 24 GB, and the default `-j` will exhaust it

⚠ **Always pass `num_jobs=4` and `nice -n 10` for `webgpu=yes` web builds.** SCons auto-detects 10
cores and defaults to **`-j9`**. Nine concurrent `em++` processes on the Tint / SPIRV-Tools
translation units drove this machine to 100 % RAM and made it unusable (measured 2026-08-06, Ethan
reported it mid-session). ⚠ **The tell is a pegged machine with quiet fans** — that is swap thrash,
which is I/O-bound, so it never spins the fans up. Do not read a quiet fan as a healthy build.

Which knobs actually reach the spawned processes — the distinction that matters, because Godot's build
spawns tools through scripts:

| Knob | Reaches children? | Why |
| --- | --- | --- |
| `num_jobs=N` / `-j N` | ✅ | SCons *is* the spawner, so it caps the count directly. |
| `nice -n 10 scons …` | ✅ | Niceness is inherited across `fork`/`exec`, so it covers every child. |
| Environment variables | ❌ | The `import_env_vars` trap below — name them or they are silently dropped. |

⚠ **`EMCC_CORES` is an environment variable**, so emcc's *own* internal parallelism is not covered by
`num_jobs` and is dropped unless named in `import_env_vars`. It is the knob that matters during a
ThinLTO link, where emcc — not SCons — decides how many backend threads to run.

## LTO — possible here, but not worth it before Phase 5

⚠ **LTO is OFF by default and was never the cause of any memory problem here.** `lto` defaults to
`"none"` (`SConstruct:183`) and only becomes `"auto"` when `production=yes` is passed
(`SConstruct:681`). Nothing in Phases 1–2 passed either.

- On web, `lto=auto` resolves to **`thin`**, not `full` (`platform/web/detect.py:173-174`; it falls
  back to `full` only below Emscripten 4.0.9, which does not apply at 6.0.5). ThinLTO's peak memory is
  a small multiple of one module, not the whole program — the ~30 GB figure in Godot's docs is for
  monolithic desktop `-flto`. **A production web template with LTO does fit in 24 GB.**
- ⚠ **"Push through once so it caches" does not apply to LTO.** ccache caches *object compilations*;
  LTO does its work at **link** time, which ccache never caches. Every relink pays it again, forever.
  What does cache is the ordinary compile of Tint + SPIRV-Tools (~1,200 files) — and that happens with
  `lto=none` anyway.
- **Therefore: keep `lto=none` for all port iteration; spend LTO exactly once, on the
  `production=yes` template handed to CommonGrounds.**

⚠ **Linker choice is not a lever.** Web output has no alternative linker — `wasm-ld` is part of the
LLVM/Emscripten toolchain and `emcc` drives it; `mold`/`lld` swaps do not apply to wasm. On macOS the
link is seconds inside a ~4-minute build, so it is not the bottleneck, and `mold` has no Mach-O
support anyway.

## The toolchain (installed and verified 2026-08-06)

| Tool | Version | Notes |
| --- | --- | --- |
| `scons` | brew | Godot's build system. |
| `ccache` | 4.13.6 | ⚠ **NOT automatic, and needs THREE things, not one** — see "Making ccache actually work" below. Config `~/.config/ccache/ccache.conf`, cache `~/.cache/ccache`, cap 30G. |
| Vulkan SDK | LunarG, installed 2026-08-06 | Needed for `-lMoltenVK` at link time. Headless, no sudo, lands in `~/VulkanSDK`; outside Homebrew, so `brewup` does not cover it. ⚠ Prefer **`./hogdot/install-vulkan-sdk-macos.sh`** (pinned + sha256-verified, what CI runs) over upstream's `misc/scripts/install_vulkan_sdk_macos.sh` (fetches `latest`, verifies nothing) — using the same one locally keeps the dev machine on the SDK the release channel builds against. |
| `pre-commit` | 4.6.1 | The only way to run Godot's `.pre-commit-config.yaml`. |
| `emcc` | **6.0.12, from an emsdk** (since 2026-12-20) | Web targets only. Godot 4.8 refuses a `dlink_enabled=yes threads=yes` template below 6.0.12, and the Homebrew `emcc` floats (7.0.5 on 2026-12-20, a major ahead of the pin), so shipped templates are built with an emsdk at the CI pin. See "Emscripten — the decision record" for the emsdk recipe and the two `EM_CACHE` traps. `emcc --version` is the answer, never a doc. |
| `glslang` | brew 16.5.0 | ⚠ **No longer a build dependency of `webgpu=yes`** — see below. Still needed for the offline dev tooling in `webgpu_tests/shader_corpus/` (`compile_fixtures.sh`, `validate_spirv_dump.mjs`) and for `bin/tint_convert_cli` corpus work. |

⚠ **`webgpu=yes` needs one host toolchain step no other target needs:**
`drivers/webgpu/tint_cli/build.sh` compiles a **native** `bin/tint_convert_cli` (~570 objects, 13 MB).
It is a separate build inside the build and respects none of SCons's flags.

⚠ **The build-time SPIR-V→WGSL precompile table is gone, and `glslang` is not a build-time dependency
any more.** `wgsl_precompile.py` and `wgsl_precompiled.gen.h` were **deleted in `28a9960` (phase 7,
2026-08-06)** — measured 100% dead across every phase-4/5/6/7 run (`table_count=141`, 600+ lookups,
0 hits; every shader took the live Tint path regardless). `drivers/webgpu/SCsub` no longer shells out to
`glslangValidator` at build time, so its absence no longer breaks a `webgpu=yes` build. See ledger
**RL-025** (moot) and **RL-009** (the original dead-table finding) in
`.claude/skills/port/references/review-ledger.md`. The engine still compiles GLSL→SPIR-V with its own
**vendored** glslang at runtime, which never depended on the Homebrew copy — that skew (RL-020/RL-009)
is retired along with the table it affected.

⚠ **`clang-format` is deliberately NOT installed and must stay that way.** Godot pins
`mirrors-clang-format` **v23.1.5** (4.8; v21.1.7 on 4.7) in `.pre-commit-config.yaml` and pre-commit fetches that exact version
itself. A Homebrew `clang-format` would be a different version and would reformat the whole engine into a
diff nobody can review. **Always `pre-commit run`, never a bare `clang-format`.**

## Commands

```bash
# macOS editor — the binary CommonGrounds opens. ~4-5 min cold, seconds incremental.
# The CCACHE_* exports + import_env_vars are all required; see "Making ccache work".
export CCACHE_DIR="$HOME/.cache/ccache" CCACHE_CONFIGPATH="$HOME/.config/ccache/ccache.conf"
scons platform=macos target=editor arch=arm64 -j"$(sysctl -n hw.ncpu)" \
      cpp_compiler_launcher=ccache c_compiler_launcher=ccache \
      import_env_vars=HOME,CCACHE_DIR,CCACHE_CONFIGPATH
# -> bin/godot.macos.editor.arm64

# web export template, mainline (no WebGPU until the port lands)
# ⚠ EM_CACHE must be BOTH exported AND named in import_env_vars — exporting alone
#   does nothing, because SCons does not pass the environment through (see below).
#   Without it emcc caches its system libs inside the Homebrew Cellar, which
#   `brew autoupdate` deletes every 12 h, forcing a slow sysroot rebuild.
export EM_CACHE="$HOME/.cache/emscripten"
scons platform=web target=template_release import_env_vars=HOME,EM_CACHE

# web export template WITH WebGPU — the Phase 2 command, run 2026-08-06.
# ⚠ num_jobs=4 + nice are REQUIRED here: the default -j9 exhausts 24 GB on the
#   Tint/SPIRV-Tools sources. See "Parallelism" above.
# `glslangValidator` is NOT required to build this target (the precompile step
#   that needed it was deleted in 28a9960) — only for the offline shader_corpus tooling.
#   ⚠ The two `*_compiler_launcher=ccache` options were MISSING from this recipe until
#   2026-08-30, so every web build ran cold-compiler while appearing to be cached
#   (`ccache -s` never moved). Adding them is right, but it changes the compile action
#   string, so the FIRST build after adopting them is a full rebuild of that variant —
#   measured 8m57s for template_debug/nothreads, against 42s for a warm relink after a
#   one-TU driver edit. Budget that once per variant, not per build.
export EM_CACHE="$HOME/.cache/emscripten" CCACHE_DIR="$HOME/.cache/ccache" \
       CCACHE_CONFIGPATH="$HOME/.config/ccache/ccache.conf"
nice -n 10 scons platform=web target=template_debug webgpu=yes opengl3=no threads=no \
     num_jobs=4 cpp_compiler_launcher=ccache c_compiler_launcher=ccache \
     import_env_vars=HOME,CCACHE_DIR,CCACHE_CONFIGPATH,EM_CACHE

# a GDExtension-capable template (dlink). Since 2026-09-09 the release channel
# builds all four of these beside the four ordinary ones; see "The dlink templates".
# ⚠ Slower than its non-dlink twin: the whole engine becomes a wasm SIDE_MODULE.
scons platform=web target=template_release dlink_enabled=yes webgpu=yes opengl3=no threads=yes

# ⚠ threads=yes is supported as of 2026-08-10 and both templates ship. Same command,
#   threads=yes — cold 7m34s, warm relink ~1m, same num_jobs=4 memory law.
#   ⚠ The ONLY difference in the artifact name is the suffix: threads=yes writes
#   godot.web.template_*.wasm32.zip, threads=no adds `.nothreads`. A preset naming the
#   wrong one is silent at export and fails at runtime. Serving a threaded build needs
#   COOP/COEP or it cannot start. Everything else: .claude/work/plans/THREADS.md
nice -n 10 scons platform=web target=template_debug webgpu=yes opengl3=no threads=yes \
     num_jobs=4 import_env_vars=HOME,CCACHE_DIR,CCACHE_CONFIGPATH,EM_CACHE

# ⚠ single-TU gate — the cheapest real proof for a driver-only change. Measured
#   2026-08-30: ~1.2-1.6 s of scons time per variant, so there is no excuse for an
#   uncompiled `drivers/webgpu/` edit. Name the `bin/obj/…` object, NOT the
#   identically-named stale `.o` sitting in drivers/webgpu/ — that one has no builder
#   attached, so scons prints `Nothing to be done` and EXITS 0, which reads exactly
#   like a passing gate. Confirm the output says `Compiling drivers/webgpu/… ...`.
nice -n 10 scons platform=web target=template_debug webgpu=yes opengl3=no threads=no \
     num_jobs=4 import_env_vars=HOME,CCACHE_DIR,CCACHE_CONFIGPATH,EM_CACHE \
     bin/obj/drivers/webgpu/rendering_device_driver_webgpu.web.template_debug.wasm32.nothreads.o
#   ⚠ A driver change is only proven across all four shipped variants when it is built
#   in all four: target=template_{debug,release} × threads={no,yes}. The object suffix
#   is `.nothreads` for threads=no and empty for threads=yes — the same naming trap as
#   the zips. `#ifdef THREADS_ENABLED` code exists only in the threads=yes objects.

# ⚠ configure-only smoke test — seconds, compiles nothing. Godot runs platform
#   detection and every module config.py before printing help, so this catches an
#   undeclared option, a config.py KeyError or a broken SConscript for free.
scons platform=web target=template_debug webgpu=yes opengl3=no threads=no --help

# unit tests: build them in, then run the suite
scons platform=macos target=editor arch=arm64 tests=yes && bin/godot.macos.editor.arm64 --test

# lint — Godot's own gates (clang-format, clang-tidy, ruff, mypy, codespell, XML validation, …)
pre-commit run --all-files
pre-commit run <hook-id> --files <path>      # scoped; much faster
```

### The coherent build set — six artifacts, one commit (2026-08-30)

Anything a consumer *measures* needs all six built from the **same** commit: the macOS editor, the
four web templates (`template_{debug,release}` × `threads={no,yes}`), and `bin/tint_convert_cli`.
`GODOT_VERSION_HASH` is part of every shader-cache path (RL-055) **and** of the driver's
`[CGPERF] build engine=` boot line, so a skewed set degrades to zero baked hits silently and fails
the consumer's currency assertion.

⚠ **Commit BEFORE building.** The hash is baked in at compile time, so a build made from a dirty
tree is stamped with the **parent** commit — the artifact does not carry the change you are about to
quote a number for. Recovering is a stamp pass (one TU + relink per target), cheap but easy to
forget: measured 2026-08-30, 39–56 s per web template, 7 s for the editor, 3 s for
`tint_convert_cli`.

```bash
export CCACHE_DIR="$HOME/.cache/ccache" \
       CCACHE_CONFIGPATH="$HOME/.config/ccache/ccache.conf" \
       EM_CACHE="$HOME/.cache/emscripten"

scons platform=macos target=editor arch=arm64 -j"$(sysctl -n hw.ncpu)" \
      cpp_compiler_launcher=ccache c_compiler_launcher=ccache \
      import_env_vars=HOME,CCACHE_DIR,CCACHE_CONFIGPATH

for T in template_debug template_release; do
  for TH in no yes; do
    nice -n 10 scons platform=web target=$T webgpu=yes opengl3=no threads=$TH \
         num_jobs=4 cpp_compiler_launcher=ccache c_compiler_launcher=ccache \
         import_env_vars=HOME,CCACHE_DIR,CCACHE_CONFIGPATH,EM_CACHE
  done
done

drivers/webgpu/tint_cli/build.sh          # the CLI the editor's shader baker shells out to
```

Measured wall times, this machine, 2026-08-30:

| Step | Cold (first build after adopting the ccache launchers) | Warm (one driver TU + relink) |
| --- | ---: | ---: |
| macOS editor | — (already warm) | 7 s stamp-only |
| web template_debug nothreads | 8 m 57 s | 42 s |
| web template_debug threads | 6 m 06 s | ~43 s stamp-only |
| web template_release threads | 7 m 19 s | ~49 s stamp-only |
| web template_release nothreads | 5 m 06 s | ~56 s stamp-only |
| `tint_convert_cli` | — | 3 s |
| single-TU compile gate | — | 1.3 s |

**Prove the set, don't assume it** — three cheap checks, all run 2026-08-30: `strings` each `.wasm`
for the commit hash (all four carried it), `bin/godot.macos.editor.arm64 --version` (reported
`4.7.2.stable.custom_build.e59d59c58`), and the `tint_convert_cli --pipeline-id` vs. generated-header
diff below.

⚠ **Run the check before anyone else reads `bin/`, and never hand over `bin/` while a build
runs** (2026-12-20). A consumer copied `bin/` in the middle of a build chain and got an editor of
one pipeline id beside templates of another. Its bake fell back to SPIR-V only, the game's pack grew
from 38.7 MB to 107.5 MB, and nothing failed. The set is coherent when this prints one engine hash
and one pipeline id for the editor, the CLI and every template:

```bash
hash=$(bin/godot.macos.editor.arm64 --version); hash=${hash##*.}
id=$(bin/tint_convert_cli --pipeline-id)
echo "editor $hash, pipeline id $id, editor carries the id: $(rg -c -a "$id" bin/godot.macos.editor.arm64)"
t=$(mktemp -d)
for z in bin/godot.web.template_*.zip; do
  unzip -q -o "$z" 'godot*.wasm' -d "$t"   # a dlink template keeps both strings in godot.side.wasm
  echo "$z hash: $(cat "$t"/godot*.wasm | rg -c -a "$hash") id: $(cat "$t"/godot*.wasm | rg -c -a "$id")"
  rm -f "$t"/godot*.wasm
done
rmdir "$t"
```

Every count must be 1. `rg -c` prints nothing for no match, so an empty field is the failure.

⚠ **A fresh profile with no bake never takes a shader cache hit** (RL-063). Prove a template with
`node run_scenes.mjs --export --warm-reload …`: the second load of each scene reads the
`user://` shader cache, which is the path a returning player and a baked pack both take.

⚠ **`production=yes` (and therefore LTO) is deliberately omitted from that recipe** — see the LTO
section. Templates built this way are **not** byte-equivalent to a shipped CI release build, and no
number taken on them describes the shipped artifact. Say so beside any figure.

⚠ **And the omission is bigger than LTO — that loop is a COMPILE gate, not a shippable set**
(learned 2026-09-08 by building the wrong thing first). The recipe of record for the templates
CommonGrounds actually runs is `cg_release.yml`'s web-template matrix, and it adds four flags the
loop above has none of:

```bash
scons platform=web target=$T arch=wasm32 webgpu=yes vulkan=no opengl3=no threads=$TH \
      build_profile=hogdot/build_profile.web.gdbuild initial_memory=256 \
      production=yes            # release targets ONLY; debug deliberately skips it
```

`build_profile` is the load-bearing one: it **disables engine classes**, so a template built without
it carries classes the shipped one does not, and a defect that only appears when a class is missing
is invisible in a locally built template. That is exactly how a stripped `Line2D` hid a reticle
online for a whole session in the consumer repo. `initial_memory=256` and `vulkan=no` are smaller but
still make the artifact a different one.
⚠ Build the loop above to prove a change *compiles* in all four variants. Build the recipe of record
to hand anything to CommonGrounds or to quote a number.
⚠ **`modules/register_module_types.gen.cpp` is ONE file shared by every configuration in the
tree, and alternating a web build with a macOS editor build can leave it describing the wrong
module set** (hit 2026-09-08). The web recipe's `build_profile` sets
`"module_text_server_fb_enabled": true`; on macOS that module defaults to **off**. Build the web
templates, then the editor, and the editor can compile a `register_module_types.gen.cpp` that
registers `text_server_fb` while its library is not a target for that configuration — the failure is
a **link** error, `Undefined symbols … initialize_text_server_fb_module`, three minutes into a build
that looked fine. The cure is one line before each scons invocation:

```bash
rm -f modules/register_module_types.gen.cpp
```

⚠ It does not reproduce every time — whichever configuration ran last leaves the file — so a build
set that happened to work is not evidence that the hazard is gone.

⚠ **`dlink_enabled=yes` is not part of that loop either, and it is a different artifact, not a
flag you can add to a template a preset already names.** It appends `.dlink` to `extra_suffix`
(`platform/web/detect.py`), so it writes `godot.web.template_release.wasm32.nothreads.dlink.zip` —
a preset pointed at the non-dlink name simply does not find it, which fails as a missing template
rather than as a build error. Since 2026-09-09 the release channel ships all four dlink templates
as their own assets; see "The dlink templates" below.

⚠ **The web template `.wasm` grew ~24 % somewhere between the 2026-08-20 and 2026-08-30 builds** and
nobody has bisected it: `template_debug.nothreads` 35,420,664 → 43,906,827 bytes (the `.zip`
9,339,405 → 11,701,202). It is **not** the `__cgPerf` ring, which is zero-init `.bss` and occupies no
file bytes — the growth was already present in the first template built that day, so it landed
somewhere in the ten commits between the two builds. This is first-load cost CommonGrounds pays;
treat it as an open regression, not a baseline.

⚠ **`codespell` rewrites your files in place.** Godot sets `write-changes = true` and the
`en-GB_to_en-US` builtin in `pyproject.toml`, so a lint run silently converts British/Canadian
spelling to American in **any** tracked file, `.claude/skills/**` included — the `-our`/`-ise`/`-gement`
endings all get rewritten. **Write US English in this repo** (Ethan dropped the global
Canadian-English preference here for exactly this reason); the alternative is a permanently dirty
tree. A "failed" codespell run reporting `files were modified by this hook` has **already edited your
working tree** — re-run to confirm, don't hand-revert. This paragraph deliberately names no en-GB
word, because codespell would rewrite the example too.

⚠ **A missing final newline in README.md blocked every fork CI run ever** (found 2026-08-27):
upstream's `static_checks.yml` runs prek's `file-format` hook, which fails on a file without a
trailing newline, and `runner.yml` gates every build job on static-checks — so one missing `\n`
at EOF failed all of fork CI. Fixed the same day; `pre-commit run file-format --files <path>`
catches it locally before CI does.

⚠ **`validate-codeowners` fails on any tracked file with no `.github/CODEOWNERS` entry.** `hogdot/`
needed its own line (added `7d5f060`-era, commit `e2450de`). `.claude/**` passes only by accident —
upstream's root catch-all `/*.*` compiles to a regex that matches any path whose first segment
contains a dot. A new top-level directory without a dot in its name will fail this hook.

⚠ **First `pre-commit run` is slow** — it initializes environments for **every** hook in the config, not
just the one you asked for (clang-format, clang-tidy 21.1.6, ruff, mypy, codespell, check-jsonschema, plus
local node/eslint/jsdoc/svgo and an xmlschema env) under `~/.cache/pre-commit`. Measured 2026-08-06: a
single-file `clang-format` run took minutes on a cold cache and seconds after. Run it scoped to touched
files while porting; save `--all-files` for before a real commit.

⚠ **Builds are long and belong in the background** (`run_in_background`), and a failed build's **first**
error is the only real one — C++ template and macro errors cascade. Pipe to a file and read the head.

## Emscripten — the decision record

Chosen 2026-08-06: **Homebrew `emscripten` 6.0.5**, over pinning emsdk to 5.0.0.

The reasoning, because it will need revisiting if a web build misbehaves:

- `--use-port=emdawnwebgpu` requires Emscripten **≥ 4.0.10**; it *replaced* `-sUSE_WEBGPU=1`, which was
  removed in 5.0. So 4.0.10 is a **floor**, not a target — the fork's `platform/web/detect.py` says so in
  a comment, and `review_v3/06_build_system.md` states the integration is "forward-compatible with
  Emscripten 5.x".
- The fork actually **shipped and benchmarked on 5.0.0** (`notes/manualy_run_benchmark_scenes.md` records
  `Build configuration: Emscripten 5.0.0`), and `drivers/webgpu/README.md` lists "Emscripten 5.x" as the
  prerequisite. Mainline Godot 4.7.1 requires ≥ 4.0.0.
- ⚠ **6.0.5 is therefore one unverified major ahead of the last version GodotWebGPU was proven on.** When
  web-only breakage appears, **suspect the toolchain before the port**. The fallback is a manual
  `emscripten-core/emsdk` clone pinned to 5.0.0 — emsdk holds versions side by side, but it lives outside
  Homebrew, so `brewup`/`brew autoupdate` and the Brewfile would not cover it.

⚠ An **earlier claim that the fork targeted "4.0.10+" and that 6.0.5 was a two-major gap was wrong** —
corrected here from the fork's own sources. Don't reintroduce it.

**CI pin, decided 2026-08-27: emsdk `6.0.8` for every `webgpu=yes` CI build** — the two WebGPU jobs
in `web_builds.yml` (per-matrix `em-version-override: webgpu` → `EM_VERSION_WEBGPU`), all four
templates in `cg_release.yml`, and the template build in `webgpu_tests.yml`. Rationale: the driver
targets emdawnwebgpu's current `webgpu.h`
(4-parameter `WGPUQueueWorkDoneCallback` etc.), which upstream's `EM_VERSION: 4.0.11` pin cannot
compile — run 33120336421 failed exactly there — and 6.0.8 is the exact emcc the shipped
CommonGrounds templates were built and verified with (the local Homebrew keg measured 6.0.8,
2026-08-27). The pin was chosen over `#ifdef`-ing the driver for old headers: the fork is verified
on 6.0.x only, so compiling it under 4.x would produce an artifact nobody tests. The vanilla web
canary job deliberately **stays on upstream's 4.0.11** — it exists to prove the default web config
still builds as upstream builds it, and it is unverified under emcc 6. ⚠ CI is pinned to an exact
emsdk on purpose while the local Homebrew emcc floats (table above) — when they drift, local
observations stop transferring to CI; bump `EM_VERSION_WEBGPU` (all three files, in lockstep) only
together with rebuilt-and-verified shipped templates. ⚠ The webgpu CI jobs also carry
`EMCC_CFLAGS: -Wno-unused-template` (workflow env + `import_env_vars=EMCC_CFLAGS` in their scons
flags): 6.0.8's clang warns on unused static function templates in **upstream** headers
(`modules/gltf/gltf_template_convert.h`) that upstream's own 4.0.11 clang never sees, and
dev_mode's werror turns that into a fork-CI-only failure. Policy (owner, 2026-08-27): **suppress,
never patch upstream module code** — that is pure rebase tax; and if a *second* upstream warning
class ever surfaces under emcc 6, flip the webgpu jobs to `werror=no` rather than grow the list
(fork-owned code cleanliness is already proven; upstream's warning set is calibrated to 4.0.11's
clang). ⚠ Suppression mechanics matter: scons `ccflags=`/`cxxflags=` append **before** the
warnings block, so a later `-Wall` re-enables the warning (measured, run 33122928238) — emcc
appends `EMCC_CFLAGS` after everything, which is the only injection point that wins (verified
locally on 6.0.8, 2026-08-27). Release-channel templates never set werror, so they need none of
this. The webgpu jobs additionally pass `use_closure_compiler=no` (overriding upstream's env
flag — scons last-value-wins): under emcc 6.0.8 closure's bundled externs now declare
`OVR_multiview2`, colliding with Godot's `platform/web/js/libs/library_godot_webgl2.externs.js`
(`JSC_VAR_MULTIPLY_DECLARED_ERROR`, run 33124255404). Nothing shipped uses closure
(prod-web-build §1 lists it as candidate-only) and the 4.0.11 canary keeps upstream's closure
coverage. ⚠ That externs collision must be solved for real (fix the externs file, or
`--jscomp_off`) before the game's closure-compiler A/B can run on emcc 6.

**CI pin moved to emsdk `6.0.12` on 2026-12-20, with the rebase onto Godot 4.8.** 4.8 requires
Emscripten 6.0.1 for any web build and 6.0.12 for `dlink_enabled=yes threads=yes`
(`platform/web/detect.py`, upstream `0fd56b4b3e`), and upstream's own CI pins 6.0.12. So
`EM_VERSION` (upstream's, used by the vanilla canary) and `EM_VERSION_WEBGPU` are the same value
now; the second variable stays so that the fork can move alone again. All three workflows moved
together (`web_builds.yml`, `webgpu_tests.yml`, `cg_release.yml`);
`hogdot/check_webgpu_ci_contracts.py` proves they agree. ⚠ The game pins the same version in three
places (`game/engine.env` `HOGDOT_EMSDK`, its `sim-toolchain` action `EMSDK_COMMIT`, its CI box):
a release built on a new pin is not usable until those move. emsdk tag `6.0.12` is commit
`35ff8a6d150541276abbc6bae512ca90bcfbe220`. ⚠ The vanilla canary is therefore on 6.0.12 too, with
`use_closure_compiler=yes`, and 4.8 (`f58c2c7687`) made that job strict: Closure compiles the loader
(`platform/web/js/engine/*.js`) with `--jscomp_error='*'` when `werror=yes`, which `dev_mode=yes` sets.
It is the only fork CI job that reads fork JavaScript through Closure, so run its shape locally
after any change to the loader or to a `library_godot_*.js` file:
`scons platform=web target=template_release dev_mode=yes debug_symbols=no use_closure_compiler=yes threads=no`
(6m30s cold on 2026-12-20). The `OVR_multiview2` externs collision recorded above for 6.0.8 does
not occur on 4.8 with 6.0.12: that link passed.

**Local web builds use an emsdk at the pin, not the Homebrew `emcc`** (2026-12-20). Recipe:
`git clone https://github.com/emscripten-core/emsdk`, `./emsdk install 6.0.12`,
`./emsdk activate 6.0.12`, then for each build put `<emsdk>`, `<emsdk>/upstream/emscripten` and
`<emsdk>/upstream/bin` first on `PATH`, export `EMSDK=<emsdk>` and `EM_CONFIG=<emsdk>/.emscripten`,
**unset `EM_CACHE`**, and add `EM_CONFIG,EMSDK` to `import_env_vars`. Two traps, both hit on
2026-12-20:

- ⚠ **The shell exports `EM_CACHE=~/.cache/emscripten`, and a second emcc version that sees it
  clears it.** One `emcc --version` from the emsdk ran its sanity check against the Homebrew
  cache, found another version's stamp and deleted the cache. Only derived data is lost (system
  libraries and ports, rebuilt on the next Homebrew `emcc` call), but it costs minutes and a
  network fetch of the emdawnwebgpu port.
- ⚠ **Do not point `EM_CACHE` at a private directory either.** Godot's `detect.py` adds
  `<emcc dir>/cache/sysroot/include` to `CPPPATH` (meant for `compile_commands.json`). With
  `EM_CACHE` elsewhere the build has two sysroots on the include path, and every C++ file fails
  with `<cstddef> tried including <stddef.h> but didn't find libc++'s <stddef.h> header`. With
  `EM_CACHE` unset the emsdk uses `<emsdk>/upstream/emscripten/cache`, which is the same
  directory `detect.py` adds, and is private to that emsdk.

## Getting a build into CommonGrounds

`/Users/ethan/Projects/commongrounds` is the sole consumer — in-browser multiplayer, Mobile renderer, web
export, wants compute shaders. Read access is granted in `.claude/settings.json`.

**The handoff is: rebuild in place — CommonGrounds consumes hogdot's `bin/` directly** (derived
2026-08-20 from `scripts/run-web.sh` + `godot/export_presets.cfg`):

- **Editor:** `run-web.sh` requires `GODOT_BIN` to resolve under a hogdot `bin/` (default
  `../hogdot/bin/godot.macos.editor.arm64`; the `hogdot` fish function points there). A stock
  editor is rejected — it has no WebGPU backend and its exports churn importer keys (RL-040).
- **Templates:** the export presets hardcode relative paths into hogdot —
  `custom_template/{debug,release}="../../hogdot/bin/godot.web.template_{debug,release}.wasm32[.nothreads].zip"`
  (threaded presets use the suffixless names). Nothing is installed into
  `~/Library/Application Support/Godot/export_templates/` — the version-named install dir is not
  part of this flow, so a base-version bump needs no re-install step.
- **Freshness is checked on their side:** `run-web.sh` dies if a template zip is older than the
  newest hogdot commit touching engine code (`--allow-stale-template` overrides).
- ⚠ **Re-export the pck after any editor rebuild.** The editor moving commits moves
  `GODOT_VERSION_HASH`, which moves every shader-cache directory name (RL-055), so a pck exported
  against an older editor is a 0-hit pck against these templates. Re-export before quoting a number.
- Threads handoff details: `.claude/work/plans/THREADS.md`.
- **Consumer protocol:** how CommonGrounds drives these artifacts and reads the `__cgPerf` channel is
  its own `perf` skill, `references/hogdot-tooling.md` — one home, over there, not restated here.

### Shader baking for web works as of 2026-08-11 (RL-042 step 1)

`shader_baker/enabled=true` in a Web preset now bakes SPIR-V containers into the pck at
`res://.godot/shader_cache/…/*.webgpu.cache`; the runtime loads them and skips glslang on first
use of every baked shader. The pieces: the WebGPU shader container compiles into every editor
build (`editor/shader/shader_baker/SCsub` when `webgpu=no` — beside its only consumer, moved out
of `drivers/SCsub` 2026-08-27 for GNU ld; RL-057), `ShaderBakerExportPluginPlatformWebGPU` is
registered unconditionally in
`editor_node.cpp`, and the web export plugin declares the option, pushes the `shader_baker`
feature, and warns on renderer mismatch. Details and verification:
`.claude/work/plans/features/feature-shader-baker.md`.

The command that bakes (a windowed CLI export — the window is the point):

```bash
cd webgpu_tests/test_project && ../../bin/godot.macos.editor.arm64 --path . \
    --rendering-method mobile --export-debug "WebGPU" export/index.html
```

⚠ **A `--headless` export can never bake shaders, on any platform.** Baking pulls the embedded
shaders out of a live `RendererSceneRenderRD`, and headless has none — hogdot warns when baking
was requested and cannot run (RL-041). Every fully-scripted export (CommonGrounds' `run-web.sh`)
must drop `--headless` on the export step to bake.

⚠ **The editor must run the target's rendering method** (`--rendering-method mobile` for
CommonGrounds/web) or the core shaders bake for the wrong renderer and miss at runtime.

⚠ **The bake compiles SPIR-V at the export target's version, not the editor driver's** — plumbed
through `compile_stages` (a Metal editor otherwise emits 1.6, which runtime Tint rejects). Keep
that in mind before "simplifying" the extra parameter away.

⚠ **The export cache reused SPIR-V-only containers forever** (fixed 2026-09-01). The baker keeps
its compiled containers under `.godot/exported/<id>/shader_baker/<platform>/<driver>` and never
re-validates them, and the export platform caches customized resources by a per-plugin hash — so
one export during a stale-CLI window (or before WGSL baking existed) left every later export with
13 of 16 scene shader versions unbaked and no warning. Both keys now carry the bake state
(`webgpu-wgsl-<pipeline id>` vs `webgpu-spv`). Audit a pck's coverage with
`webgpu_tests/perf/pck-bake-audit.py`-style parsing of `.godot/**/*.webgpu.cache` (flag bit 0 of the
WebGPU header = baked WGSL), and read `__cgPerf.counters.baked_wgsl_hit/miss` at runtime.

⚠ **What the exporting editor decides for ITSELF is the whole class of bake gaps** (2026-09-01,
RL-058). Three questions are now answered by the export platform rather than by whatever device
the editor happens to run on, and every one of them was found by reading a verbose browser boot
that still logged cache misses against a "fully baked" pck:

| Question | Platform hook | WebGPU answer | What went unbaked without it |
| --- | --- | --- | --- |
| Can the target report `SUPPORTS_HALF_FLOAT`? | `supports_half_float()` | `false` | nothing — it *removes* 40 MB of dead FP16 |
| Can the target read an input attachment? | `supports_input_attachments()` | `false` | nothing — it excludes untranslatable subpass variants |
| Does the target take the **raster** octmap path? | `uses_raster_octmap()` | `true` | `Octmap{Downsampler,Filter,Roughness}RasterShaderRD` — 3 live Tint translations on the browser main thread at first sky radiance, every boot |

⚠ **A fourth, nastier member of the same family, fixed 2026-09-01 (RL-059): the exporting device
decided the CONTENT of a version, not just which versions existed.** Forward-Mobile set
`actions.base_varying_index = has_feature(SUPPORTS_MULTIVIEW) ? 13 : 11`, so a Metal editor baked
every user varying at `layout(location = 13+)` while the browser looked one up at 11+ — the
generated code is hashed into the version sha1, so **every `.gdshader` declaring a `varying` missed
its own baked container on every boot since baking existed** (11 of the 14 remaining
`SceneForwardMobileShaderRD` misses). It is now a constant `11`; Clustered stays at 15.
⚠ **The rule:** anything reaching `ShaderCompiler::DefaultIdentifierActions` that varies with the
*running* device is a bake-invalidating bug, not a tuning knob — and its failure mode is a silent
miss, indistinguishable from a shader that was never baked.

The third one is the inverted case and needs a different mechanism: the editor's verdict is the
*narrower* one, so the bit has to **create** versions that do not exist.
`RenderingShaderLibrary::FEATURE_RASTER_OCTMAP_BIT` → `RendererSceneRenderRD::enable_features()` →
`CopyEffects::enable_raster_octmap_shaders_for_baking()` (idempotent; `version_create()` only — the
baker needs `version_build_variant_stage_sources()`, never a local compile). ⚠ **Its mode lists must
stay identical to `CopyEffects`' raster branches** — they feed `_version_get_sha1()`, so a drifted
`#define` bakes a container at a cache path the runtime never looks up, silently.

⚠ **The baker enumerates `SpriteBase3D`, not `Sprite3D`** (fixed 2026-09-01). `AnimatedSprite3D` is
a sibling subclass reaching the same `StandardMaterial3D::get_material_for_2d()` call with the same
node properties, and a `Sprite3D`-only cast left every one of them unbaked.

⚠ **`Index p_pass = 1 is out of bounds (draw_passes.size() = 1)`, hundreds of them, is not the
baker's fault and is not real.** `EditorExportPlatform::_export_customize_object()` walked every
entry of `get_property_list()` including the ones `_validate_property()` had switched off to
`PROPERTY_USAGE_NONE` (it blanks the usage, it does not erase the entry), and `GPUParticles3D`
always declares four `draw_pass_N` properties. Fixed by skipping `PROPERTY_USAGE_NONE`. Resource
customization only runs when a plugin claims the export, which is why the noise looked like the
shader baker's.

⚠ **A cache-miss line now names its origin** (2026-09-01):
`Shader cache miss for <name>/<group>/<sha1> (origin: <res:// path or "runtime">; uniforms: a,b,c)`.
`ShaderRD::version_set_name()` carries the material's `shader_set_path_hint()` path onto the
version (set *before* `version_set_code()`, which is what starts the compile that reads the cache);
a version with no path — every `StandardMaterial3D` built at runtime — falls back to up to 16
declared uniform names, which is what a `BaseMaterial3D` feature set is actually recognizable by
(`m_albedo,…,m_normal_scale,…` is the normal-mapped one; `m_clearcoat` is another). ⚠ **The
version's `uniforms` block holds no `uniform` keyword to parse** — `ShaderCompiler` emits the
non-sampler uniforms as bare members of the `MaterialUniforms` UBO the stage template wraps around
them, and routes sampler uniforms into the stage globals instead, so the digest parses
declarations. `print_verbose` only, and the whole hint is built inside an
`is_print_verbose_enabled()` guard.

⚠ **The baked cache only hits when the editor and the export template are built from the same
commit** — `GODOT_VERSION_HASH` is part of every cache path (RL-055). Commit first, then build
both, then export. A skewed pair degrades silently to full runtime compilation.

**Step 2 (bake WGSL) landed 2026-08-11 (`49eb3381e3`)** and removes SPIR-V preprocessing + Tint
from the runtime too (~7.6 s of a 16.95 s measured cold start; glslang was ~4.4 s). It needs
`bin/tint_convert_cli` **beside the editor binary and built from the same tree** — the baker
runs `tint_convert_cli --pipeline-id` and refuses WGSL baking (warning, SPIR-V-only bake) when
the stamp differs from the editor's build-time copy. Rebuild it with
`drivers/webgpu/tint_cli/build.sh` after touching anything in
`drivers/webgpu/tint_cli/pipeline_id_inputs.txt`.

### `tint_convert.wasm` — the Tint core as a standalone module (added 2026-08-30)

```bash
./drivers/webgpu/tint_cli/build.sh --wasm      # -> bin/tint_convert.{js,wasm}
TINT_WASM_ENVIRONMENT=worker,node ./drivers/webgpu/tint_cli/build.sh --wasm   # node-loadable, for testing
```

Same script, same source lists and same Tint defines as the native CLI — deliberately, because the
two must emit byte-identical WGSL and a second source list is the cheapest way to lose that. It
exists for the parked Tint-Web-Worker idea; **read the update block at the top of
`godotwebgpu/references/notes/finish_async_shader_comp.md` before spending anything on that**, the
worker is blocked on the forbidden async-pipeline half.

⚠ **STATUS: it LINKS, it does not yet TRANSLATE.** `tint_wasm_pipeline_id()` returns correctly, so
the module loads and calls in; `tint_wasm_translate()` dies with `RuntimeError: function signature
mismatch` a couple of frames into `tint_wrapper_spirv_to_wgsl`, i.e. on the **setjmp** side of the
vendored ICE handler (patch 0008). Two flag combinations were tried and both fail the same way at
that point: emcc defaults (legacy sjlj), and `-sSUPPORT_LONGJMP=wasm -fno-exceptions` matching the
engine. The remaining suspect is the JS glue carrying legacy sjlj helpers against a wasm-native
sjlj module. **Do not quote this module as working.** Work stopped here deliberately — the worker it
exists for is blocked anyway (see the notes file), so the last mile was not worth buying.

| artifact | raw | gzip |
| --- | ---: | ---: |
| `tint_convert.wasm` | 4,166,787 B | 1,191,587 B |
| `tint_convert.js` | 60,322 B | 17,221 B |

⚠ **That is a SECOND copy of Tint + SPIRV-Tools**, **~1.21 MB gzipped** on top of an 11.7 MB
template zip — roughly +10% on the engine download. It cannot be shared with the engine's copy: a
Web Worker is its own JS realm with its own wasm instance. Measured 2026-08-30, emcc 6.0.8-git, 569
objects, `-O2`, `JOBS_WASM=4`, ~35 min from clean. Treat it as accurate to a few percent for a
module that also runs; the size is dominated by Tint, which is already linked and complete.

Three build facts are load-bearing, and none of them fails at build time:

- ⚠ **`-sSUPPORT_LONGJMP=wasm` and `-fno-exceptions` are ONE decision**, on BOTH compile and link.
  Without `-fno-exceptions` libc++ emits `__cxa_throw`, Emscripten links no throwing support under
  wasm sjlj, and the **link** fails; the obvious escape is refused outright with
  `SUPPORT_LONGJMP=wasm cannot be used with DISABLE_EXCEPTION_THROWING=0`. The pair matches how the
  engine already compiles Tint (`SConstruct`'s `disable_exceptions` defaults to `True`), so the two
  copies agree rather than merely both building.
- ⚠ The wasm build takes Tint's `*_other.cc` platform sources, not the host's posix ones — those
  reach for fork/exec and real temp files.
- ⚠ `wasm_entry.cpp` bumps the SPIR-V header to >= 1.3 the way the CLI does. A no-op on engine
  SPIR-V (already >= 1.3, so a worker's WGSL would stay identical to the main thread's), but
  required to drive the module against the 1.0 fixtures in `webgpu_tests/shader_corpus/` — which is
  how it is meant to be verified without a browser, and how the runtime failure above was found.

⚠ **`drivers/webgpu/rendering_device_driver_webgpu.cpp` is a pipeline-id input as of 2026-08-30**,
because the driver defines translation too — the pass order, the conditional freeze behind the
runtime-overrides flag, and the WGSL rewrites that run *after* Tint. The cost is real and
deliberate: **every edit to the driver now moves the pipeline id**, so `tint_convert_cli` must be
rebuilt (3 s) and the project re-exported before any bake-dependent number is quoted.
⚠ Listing it exposed a latent trap in both SCsubs: the driver `.cpp` **includes** the generated
stamp header (it publishes the id on `__cgPerf`), so declaring the hash inputs as `File()` nodes
made SCons scan them, find that include and abort with `Found dependency cycle(s):
tint_pipeline_id.gen.h -> tint_pipeline_id.gen.h`. There is no cycle in time — the header is
generated from the file's *content*, not its object — so both SCsubs now depend on an
`env.Value()` of the inputs' digest (`tint_pipeline_id_builders.pipeline_id_dependency`), which
expresses exactly that and cannot be defeated by a future input that also includes the header.

⚠ **Check the stamp rather than trusting the binary's date.** Measured 2026-08-30 at `d0b909c192`:
`bin/tint_convert_cli` (dated Aug 11) answered `0093378c6126fc53` while both generated headers said
`cff62efc3cb732f6`, so every WGSL bake would have degraded to SPIR-V-only. The rebuild that fixed it
took **3 s** — its `.build` objects were already current and only the stamp and link were stale, so
there is no reason to skip it. The one-line check, run before any export whose numbers matter:

```bash
diff <(bin/tint_convert_cli --pipeline-id) \
     <(sed -n 's/.*TINT_BAKE_PIPELINE_ID "\(.*\)"/\1/p' editor/shader/shader_baker/tint_pipeline_id.gen.h)
```

⚠ **`--headless` can never bake.** `editor/export/shader_baker_export_plugin.cpp:69` warns
*"Shader baking was requested but no RenderingDevice renderer is running"* and exports unbaked —
which every `godot --headless … --export-release` recipe in `webgpu_tests/` therefore does. The
`__cgPerf` counters say so out loud (`baked_wgsl_hit=0`), and that is the fastest way to notice. Only `createShaderModule` +
`createRenderPipeline` remain at runtime for baked shaders; runtime-generated materials
(procedural `ShaderMaterial`s) still pay the full path — only shaders visible at export time
can bake. Verification and numbers: `feature-shader-baker.md`.

### The bake ships only the shader groups the target can select (2026-08-30)

A WebGPU export used to carry **both** copies of `SceneForwardMobileShaderRD` — measured on
CommonGrounds, **40,313,384 of 86,819,845 baked bytes** (≈10.9 MB of a 75 MB first load once
zstd'd) that the browser never reads, because
`RenderingDeviceDriverWebGPU::has_feature(SUPPORTS_HALF_FLOAT)` is false and a WebGPU runtime
therefore selects the FP32 group. The gate is the platform's own answer, never a driver-name
comparison: `ShaderBakerExportPluginPlatform::supports_half_float()`, `false` only in the WebGPU
platform. ⚠ **That override and the driver's `has_feature()` are one decision** — enabling f16
for WebGPU means flipping both, or the export ships no FP16 shaders for a runtime asking for them.

⚠ **Withholding `FEATURE_FP16_BIT` from `enable_features()` saves nothing on its own.** Group
enablement comes from the *editor's* device (`default_enabled = (use_fp16 == fp16)` in
`SceneShaderForwardMobile::init()`), so a Metal editor — or a Vulkan one on any fp16-capable GPU,
CI's lavapipe included — arrives with FP16 already on and FP32 *off*, and `enable_features()` only
adds. The renderer states the verdict both ways into `ShaderRD::set_group_excluded_from_baking()`,
a bake-time-only flag. ⚠ Not a `disable_group()`: the editor mints shader versions *during* the
export (`_customize_scene` builds Label3D/Sprite3D materials) and would starve them.

⚠ **`file_cache` puts skipped bytes straight back** — `_end_customize_resources()` re-packs every
listed path it did not bake this run, off disk; that is how incremental exports keep untouched
shaders. Skipped groups are excluded by their `<shader>/<group sha256>` directory too, or the
change measures as a no-op. Stale FP16 files stay in `.godot/exported/<id>/shader_baker/…`
unpacked; delete the directory if the disk matters.

No cache invalidation: `ShaderRD::_initialize_cache()` hashes a group from `base_sha256` +
`general_defines` + the group id + only *that* group's variant defines + the dynamic buffers, so
the FP32 sha256 is byte-identical across the change. Full record: `feature-shader-baker.md` § step 3.

### The bake covers every `.gdshader`, not just every `Material` (2026-08-30)

⚠ **Mainline's baker enumerates *materials*, and that silently misses whole shaders.**
`ShaderBakerExportPlugin::_customize_resource()` cast only to `Ref<Material>`, so a `.gdshader`
worn exclusively by a `ShaderMaterial.new()` built in GDScript — referenced by no `.tscn`/`.tres`
anywhere — reached the customizer and was dropped on the floor. Measured on CommonGrounds:
**24 of 51 project shaders had no resource reference, 17 of them `shader_type spatial`**, which is
15 unbaked `SceneForwardMobileShaderRD` versions (35 baked against the editor's own 50 for the same
group hash). Every one of those paid glslang + Tint in the browser on first use.

A `Ref<Shader>` branch beside the material one fixes it: `Shader::get_rid()` →
`MaterialStorage::shader_get_data()` → `get_native_shader_and_version()`. It is sound because the
ShaderRD version key hashes the **compiled code sections only** (`_version_get_sha1`), never how
the material wearing the shader was built, so the entry produced at bake time is byte-identically
the one the runtime asks for. `MaterialStorage::shader_set_code()` builds the `ShaderData` and its
ShaderRD version with no material attached, so a bare `.gdshader` is enough.

⚠ **This does not reach runtime-generated `BaseMaterial3D`/`ParticleProcessMaterial` combos.**
Their code comes from `BaseMaterial3D::_update_shader()` via `shader_create_from_code(…, p_embedded
= false)` — neither embedded nor an exported resource. Those still need a `.tres` on disk or a
generated bake manifest on the project side.

⚠ **It grows the pack.** The FP32 scene shader is the largest class in the bake; measure the delta
rather than assuming it.

### The bake skips variants the export target can never run (2026-08-30)

The group-level `set_group_excluded_from_baking()` above has a per-variant twin,
`ShaderRD::set_variant_excluded_from_baking()`, for the other way a bake can go wrong: a variant
whose enablement was decided by the platform **the editor binary was compiled for**. The only such
gate in the tree is `ToneMapper`'s `#ifdef WEB_ENABLED` block, which disables the four mobile
`SUBPASS` variants because WebGPU has no input attachments. A macOS editor exporting to web does
not take that `#ifdef`, so it queued them, and two then failed `subpassLoad` translation —
**two `WGSL translation failed` warnings and ~33 KB of dead SPIR-V per export**, plus the habit of
walking past a bake warning.

The seam mirrors the FP16 one exactly:
`ShaderBakerExportPluginPlatform::supports_input_attachments()` (default `true`, `false` only in
the WebGPU platform) → `RenderingShaderLibrary::FEATURE_INPUT_ATTACHMENT_BIT` →
`RendererSceneRenderRD::enable_features()` → `ToneMapper::set_subpass_variants_baked()`.

⚠ **`enable_features()` is now implemented on `RendererSceneRenderRD` itself** and the two forward
renderers chain up to it — `ToneMapper` is constructed in `RendererSceneRenderRD::init()`, long
before any export, and is unreachable from `RenderForwardMobile`. A new
`RendererSceneRenderRD` subclass that overrides `enable_features` without calling the base silently
loses this gate.

⚠ **The dangerous direction is the inverse**, and it is what the seam really guards: an editor that
*disables* a variant its export target *enables* bakes a hole into the group, and one enabled
variant with zero data fails the whole group load (`ShaderRD::_load_from_cache`) and recompiles
every variant in it. Nothing else prevents that.

## Linux editor (linuxbsd) — first built 2026-08-27

The first linuxbsd editor build ever attempted (CommonGrounds CI spike 6.A.1) succeeded on
Ubuntu 24.04 arm64 — the OrbStack VM `cg-hogdot-build`, gcc 13.3, scons 4.5.2:
`scons platform=linuxbsd target=editor` with the usual ccache trio, **~8 min cold at `-j8` on
9 M5 cores**, stamping `4.7.2.stable.custom_build`.

- ⚠ **`webgpu=yes` stays a hard error on linuxbsd by design** — the driver is web-only. The
  editor still bakes for web through the always-compiled
  `ShaderBakerExportPluginPlatformWebGPU` plus the WebGPU shader container (section above).
- ⚠ **The first link died with `undefined reference to RenderingShaderContainerWebGPU::…`**
  (RL-057): the container was compiled into `libdrivers.a` while its only consumer sits in
  `libeditor.a`, and GNU ld scans static archives in a single pass, so the member was silently
  skipped — Apple ld resolves it, which is why macOS editors always linked. Fixed 2026-08-27 by
  compiling the container into the editor library beside its consumer
  (`editor/shader/shader_baker/SCsub`, `webgpu=no` builds).
- ⚠ **This Mac cannot even configure linuxbsd** — `platform/linuxbsd` fails `can_build()` on a
  macOS host, so SCons does not offer the platform (measured 2026-08-27). The configure-only
  smoke test (`scons platform=linuxbsd target=editor --help`) must run in the VM.
- **Ubuntu 24.04 deps:** `build-essential scons pkg-config libx11-dev libxcursor-dev
  libxinerama-dev libgl1-mesa-dev libglu1-mesa-dev libasound2-dev libpulse-dev libudev-dev
  libxi-dev libxrandr-dev libwayland-dev`. Bake environment: `xvfb` + `mesa-vulkan-drivers`
  (lavapipe presents a Vulkan 1.4 `llvmpipe` device under Xvfb, satisfying the windowed-export
  requirement for baking on a headless host). `tint_convert_cli`: `shasum`
  (`libdigest-sha-perl`) + `g++`.

## Fork CI (trimmed 2026-08-27 — deliberate, owner-approved)

**CI runs only what the fork ships**: `runner.yml` calls static-checks, `linux_builds.yml` (one
plain `target=editor` job — the compile gate for the release channel's baker editor) and
`web_builds.yml` (the two `webgpu=yes` wasm32 jobs + one vanilla wasm32 nothreads canary on
upstream's emsdk 4.0.11). The android/ios/macos/windows workflows and the rest of upstream's
Linux/web matrices are **not called** — those platforms ship on official Godot (the game's S8
engine split), and the ~20 concurrent-job account cap means dead jobs queue against the release
workflow and the game repo's Actions. `webgpu_tests.yml` remains self-triggered on
`drivers/webgpu/**` PRs. Its one `webgpu=yes` build uses the same emsdk pin, setup action, warning
suppression and no-Closure configuration as the trimmed matrix; `check_webgpu_ci_contracts.py` plus
its downstream pre-commit hooks fail when any of the three pins, required build flags or
browser-execution contracts drift. The screenshot job runs Chromium in its supported Linux headless
Vulkan mode and Firefox headed under `xvfb-run`; Mesa llvmpipe supplies both hosted adapters. Earlier
headed Chromium lost its external Dawn Instance and headless Firefox exposed no adapter in run
33481861452. A green run requires exactly **8/8
data-bearing captures** (four deterministic raw-WebGPU scenes in both browsers), writes
`screenshots/report.json`, and uploads the screenshot artifact with `if-no-files-found: error`;
zero, partial and one-browser known-bad tests guard that closure. The engine scene gate now lives in
`build-webgpu`, where the built Linux editor and exact template actually exist: it exports all eight
tracked `benchmark_*` projects and requires the exact **16/16 scene/browser matrix** to pass in headless
Chromium/Vulkan and headed Firefox under Xvfb. Browser execution keeps the dynamic-link template shape
used by the release channel. Run 33492977615 proved the earlier startup failure was not dynamic linking:
the standard export shell rejected all eight WebGPU projects because its generic feature preflight
required WebGL2 even when `renderingDriver` was `webgpu`. The shell now skips only that irrelevant
precondition for WebGPU while retaining WebGL2 as mandatory for Compatibility exports; a no-WebGL
known-bad test locks the renderer-specific contract. A pass requires the engine-start marker plus a
capturable, nonblank canvas; heavy scenes are polled for render proof until the per-scene timeout instead
of being judged after a fixed ten-second post-start delay. Hosted software rendering uses explicit smoke
profiles for the two outliers: `benchmark_postfx` still exercises SubViewports, SSAO and glow with two
256px targets, while `benchmark_batching` still creates individual MeshInstance3D nodes across all ten
materials at 5,000 instances. Required `[SCENE-SMOKE]` markers prove the profile reached each exported
project; direct benchmark runs retain the full six 512px targets and 60,000 instances. Their first
capture waits 30 seconds and is bounded by the remainder of the 180-second scene deadline. Playwright
previously let a single capture overrun the nominal 30-second timeout by more than a minute. A missing or
timed-out capture is a failure rather than an assumed render. The benchmark projects no longer declare the shared
`benchmark_profiler.gd` as a permanently available autoload: `run_benchmark.sh` already injects and
removes it for measurement runs, and the scene exporter now rejects any dangling project autoload before
export. The workflow contract enumerates
all eight tracked IDs and a known-bad test proves that dropping any one fails. The former independent
job had no exports or artifact; all 19 configured scenes reported `SKIP (not exported)` while it
exited 0 in run 33481861452. The other 11 entries point outside this checkout into the absent
`godot-demo-projects` repository, so they are honestly local/manual coverage rather than advertised
hosted coverage. The headed downstream smoke test also runs under Xvfb. The final summary requires
every dependency to be exactly `success` (skipped/cancelled is not green).
Run 33478955073 demonstrated the earlier stale contracts: emsdk 4.0.11 exposed a three-parameter
`WGPUQueueWorkDoneCallback` against the driver's four-parameter callback, and headed Playwright died
before either browser opened. Run 33487995717 subsequently proved the complete **8/8 screenshot**
artifact under the hybrid launch topology. Run 33492977615 repeated **0/8 Chromium**, but the added
diagnostics exposed the common pre-WASM WebGL2 rejection above rather than a GPU or shader failure.
Run 33497433868 reached **6/8 Chromium** after that source fix; the remaining post-FX and 60k-instance
scenes emitted no GPU, shader, or device-lost error, but a first capture at ten seconds blocked past the
nominal deadline and returned blank. All eight exports also emitted the now-removed dangling-profiler
autoload error. A later isolated full-load software-adapter control lost the WebGPU device in both scenes,
so merely waiting longer was rejected in favor of the explicit smoke profiles above.
Run `33505889510` proved the source-compatible **16/16 scene matrix**: exactly 8/8 in Chromium and
8/8 in Firefox (`gh run view 33505889510 --job 99849704446 --log`). It also exposed that the next
producer step had never been part of that proof. It installed the template under stale hard-coded
`4.6.2.dev` while the built editor expected `4.7.2.stable`, ignored both the copy and export exits,
ran the SPIR-V dump under `--headless` even though shader compilation needs a renderer, and let both
empty uploads warn. The build job therefore went green while downstream consumers failed because
`spirv-dump` and `webgpu-export` did not exist. The fixed workflow aliases the built dlink release
template to both tracked custom-template paths, fails the headless export closed, runs the Mobile
coverage scene separately under Xvfb, asserts the HTML and a non-empty SPIR-V set, and makes both
uploads fail on missing files. `check_webgpu_ci_contracts.py` rejects each known-bad shape. A green
rerun with both downstream consumers is the remaining artifact-closure proof.
`runner.yml` triggers on `branches: ['**', '!dependabot/**']` only, so
`cg-v*` tag pushes never start the matrix and a Dependabot branch push does not run the whole
matrix a second time on top of its own PR (on the push event the `sources-changed` gate does not
apply, so a workflow-file-only bump would otherwise trigger the editor and web builds for nothing).

⚠ **Rebase-forward: these workflow edits are a recorded mechanical step** to re-apply on every
future upstream merge — upstream will reintroduce the platform jobs and matrix entries. The
re-apply list: (1) `runner.yml` — keep only static-checks/linux/web call jobs, `branches`-only
push trigger with `!dependabot/**`; (2) `web_builds.yml` — drop wasm64 + extras, keep the vanilla
wasm32 canary, keep the two webgpu jobs with `em-version-override: webgpu`, the
`EM_VERSION_WEBGPU: 6.0.12` + `EMCC_CFLAGS: -Wno-unused-template` env, and per-job
`import_env_vars=EMCC_CFLAGS use_closure_compiler=no` (rationale for each: the Emscripten decision
record above); (3) `webgpu_tests.yml` — keep the same WebGPU pin, setup action, suppression and
no-Closure flags, plus the hybrid Chromium-headless/Firefox-Xvfb launches, renderer-aware shell
preflight, complete-result and artifact
closure, and all three contract hooks; (4)
`linux_builds.yml` — one plain editor matrix entry; (5) re-SHA-pin any new
third-party `uses:` (repo setting `sha_pinning_required` rejects tag refs, and
`allowed_actions: selected` blocks unlisted owners — patterns live in the repo's Actions settings,
set 2026-08-27); (6) `.github/dependabot.yml` is fork-only and survives untouched, but if upstream
adds a composite action carrying a third-party `uses:`, it needs its own `directory:` entry there.

- **Every third-party action is SHA-pinned** (`@<40-hex> # vN`), across workflows *and* the
  `.github/actions/*` composites. Local `./.github/actions/*` and same-repo reusable workflows are
  exempt from both repo settings.
- **Dependabot watches `github-actions` only** (`.github/dependabot.yml`, added 2026-08-28):
  weekly, Monday 06:00 America/Chicago, grouped into one PR, `ci(deps)` commit prefix. ⚠ It does
  **not** weaken the SHA-pinning policy — Dependabot rewrites the 40-hex SHA *and* the trailing
  `# vN` comment together, and `sha_pinning_required` is the backstop if it ever did. ⚠ The
  `github-actions` ecosystem does **not** support the plural `directories:` key or its globs: `/`
  covers `.github/workflows/` and nothing else, so each composite action that carries a
  third-party `uses:` needs its own entry. Six do (`godot-deps`, `godot-cache-restore`,
  `godot-cache-save`, `upload-artifact`, `download-artifact`, `godot-cpp-build`); the other six
  are pure shell and have nothing to update.
- **No secrets in this repo's Actions, ever** (decision of record) — the release channel uses only
  the ambient `GITHUB_TOKEN`. The game repo is private; anything needing its content is *copied
  into* hogdot (see the build profile below), never checked out from it.
- ⚠ **CI deletes `editor/` before every non-editor target.** `.github/actions/godot-build`
  runs `rm -rf editor` when `target != editor` — upstream's guard that no editor code reaches an
  export template. So **a template build's SConscripts must not read, import from, or `Dir("#editor/…")`
  into that tree**, and no local build can catch a violation: locally `editor/` is always present,
  and an *editor* build reads `editor/SCsub` (SConstruct line 1234) **before** `drivers/SCsub`
  (1235), so a stale `sys.modules` entry hides the breakage a second time. Cost 2026-08-30: the
  cgperf pipeline-id stamp imported its builder from `editor/shader/shader_baker/`, passed every
  local gate, and failed both `webgpu=yes` web jobs at SConscript-read time
  (`ModuleNotFoundError: No module named 'shader_baker_builders'`). The builder now lives at
  `drivers/webgpu/tint_pipeline_id_builders.py`; the editor SCsub loads it by explicit path.
  **To reproduce a CI-only SConscript failure locally**: clone clean, `rm -rf editor`, run the
  template `--dry-run`. Neither the SCons version (CI pins 4.10.1 in `.github/actions/godot-deps`,
  Homebrew ships 4.11.1) nor Python 3.14 was implicated — both reproduce identically once `editor/`
  is gone.
- **Repo default workflow permissions are `read`** (measured 2026-08-28 via
  `gh api repos/hogdanish/hogdot/actions/permissions/workflow`), and the repo is public. That is
  why only `cg_release.yml` needed the least-privilege fix below: every other workflow's persisted
  checkout credential is a read token on a public tree, and adding `persist-credentials: false` to
  upstream's workflow files would buy nothing while costing a conflict on every rebase-forward.
  ⚠ **If that default is ever flipped to write, or the repo is made private, revisit that** —
  the reasoning, not the conclusion, is what is recorded here.
- ⚠ A README.md missing its final newline blocked every fork CI run ever (see lint section).

## The cg-release channel (`cg_release.yml`, first cut 2026-08-27)

**The release path is `workflow_dispatch` on `main` with a `tag` input** (scheme:
`cg-v<godot-base>-r<N>`; driven by the game repo's `cg engine release`): the run validates the
tag fast-fail (well-formed, not already existing), builds everything game CI consumes from the
dispatched `GITHUB_SHA`, creates+pushes the tag only after every build succeeded (a failed run
leaves no tag; a `GITHUB_TOKEN`-pushed tag cannot retrigger the workflow), and publishes the
GitHub Release. Standalone workflow — not gated on static-checks, own concurrency group
(`cg-release|<tag>`, `cancel-in-progress: false`).

⚠ **Dispatch-from-main is what makes releases cacheable (fixed 2026-08-28).** GitHub cache
isolation scopes a run's saved caches to the run's own ref plus the default branch — so the
original tag-push design saved every `cg-release-*` scons cache under `refs/tags/<tag>`, where
no later tag could ever restore it: r2 recompiled everything from scratch, and main's
`linux-editor`/`web-webgpu-template*` caches were no help either (different cache names AND
different build signatures — `dev_mode`, no `production`, no `build_profile`). A dispatch run
executes on `refs/heads/main`, so its saves land at `cg-release-*|main|<sha>` — exactly the
default-branch fallback every later run's restore step reads. **Pushing a `cg-v*` tag by hand
still works as the break-glass path, but it is cold by construction and skips the cache-save
steps** (a tag-scoped save is unreachable dead weight against the 10 GiB cache quota).

**Assets** (names state both variant dimensions explicitly; the body maps them back to the
`bin/` filenames the game's export presets expect):

| Asset | Contents |
| --- | --- |
| `editor-linux-x86_64.tar.gz` | `godot.linuxbsd.editor.x86_64` + `tint_convert_cli` — the baker pair, same commit (RL-055 + the tint pipeline-id stamp), must stay beside each other. |
| `editor-macos-arm64.tar.gz` | `godot.macos.editor.arm64` + `tint_convert_cli` (since r2, 6.A.4) — the Mac dev editor as a pinned asset instead of an mtime in `bin/`. Built on `macos-15` with the Vulkan SDK step REQUIRED (the editor links `-lMoltenVK`; matches the local recipe above), via the pinned `hogdot/install-vulkan-sdk-macos.sh`. arm64 only. |
| `web-template_{release,debug}.{threads,nothreads}.wasm32.zip` | Not built since r14. CommonGrounds ships a GDExtension in one threaded preset, so nothing consumed these four. r1–r13 carry them. |
| `web-template_{release,debug}.threads.dlink.wasm32.zip` | The two shipped web templates: the builds above plus `dlink_enabled=yes`, threaded only since r14. From r15 the release one also takes `optimize=speed` (`-O3` over the web default `-Os`): the game's frame time outranks the few MB `-Os` saves; the debug one stays `-Os`. See "The dlink templates". The `.nothreads.dlink` pair is in r9–r13 only. |
| `linux-template_{release,debug}.x86_64` | The CommonGrounds dedicated-server templates (added in r14, 2026-09-18), raw ELF files, not archives. `platform=linuxbsd arch=x86_64 build_profile=hogdot/build_profile.server.gdbuild`, `production=yes` on release only. The server profile is minimal and headless: no renderer, no windowing system, no audio device, no 3D physics. The debug twin is there because the game's break-glass `cg deploy --local --server` exports debug by default. Layout: `godot.linuxbsd.template_{release,debug}.x86_64`. |
| `editor-linux-x86_64.debugsymbols.tar.gz` | The linuxbsd editor's separated DWARF (`godot.linuxbsd.editor.x86_64.debugsymbols`). Diagnostic-only; nothing needs it to build or export. See "Symbolizing a stalled editor" below. |
| `checksums.txt` | sha256 per asset; also in the release body. |
| `build-manifest.txt` | Runner image + toolchain per asset (see "Reproducibility" below); also in the release body, folded into a `<details>`. |

The release body carries the fork commit, the editor `--version` string (game CI's
`HOGDOT_BUILD`; format `4.7.2.stable.custom_build.<sha9>` — CI must NOT set `BUILD_NAME`, which
upstream's godot-build composite sets to `gh`), the emsdk pin, the web build profile's sha256
(row `Build profile sha256`) and the server build profile's sha256 (row `Server profile sha256`).
The game parses each row by its exact first cell, so neither name may contain the other's.

⚠ **The game downloads assets by name** (`web-export.yml`: an explicit list, each verified against
an `HOGDOT_SHA256_*` pin in `engine.env`), so adding an asset to a release is safe and removing or
renaming one is not.

### The dlink templates (added 2026-09-09)

**Four more web assets, `dlink_enabled=yes` on top of each existing row.** `dlink_enabled` builds
the engine as an emscripten `SIDE_MODULE` behind a small `MAIN_MODULE` runtime, which is the only
shape a **GDExtension** can link against in a browser. Their consumer is CommonGrounds' Rust
simulation core; nothing selects them today, which is exactly why adding them is cheap.

| Release asset | `bin/` name the preset points at | scons |
| --- | --- | --- |
| `web-template_release.threads.dlink.wasm32.zip` | `godot.web.template_release.wasm32.dlink.zip` | `production=yes threads=yes dlink_enabled=yes` |
| `web-template_release.nothreads.dlink.wasm32.zip` | `godot.web.template_release.wasm32.nothreads.dlink.zip` | `production=yes threads=no dlink_enabled=yes` |
| `web-template_debug.threads.dlink.wasm32.zip` | `godot.web.template_debug.wasm32.dlink.zip` | `threads=yes dlink_enabled=yes` |
| `web-template_debug.nothreads.dlink.wasm32.zip` | `godot.web.template_debug.wasm32.nothreads.dlink.zip` | `threads=no dlink_enabled=yes` |

⚠ **The suffix order is `.nothreads.dlink`, not `.dlink.nothreads`** — `SConstruct` appends
`.nothreads` first and `extra_suffix` (which `platform/web/detect.py` prefixes with `.dlink`) after
it. Copy the names above rather than deriving them.

⚠ **`timeout-minutes` on the `web-template` job went 120 -> 180 for these.** A dlink build links a
~50 MB side module on top of a second module and is the slowest leg in the workflow. The four
non-dlink legs are untouched.

**`EXPORT_ALL=1` had to go, and this is the whole reason.** `platform/web/SCsub` used to pass
`-sEXPORT_ALL=1` on every dlink build. `EXPORT_ALL` does one thing: it adds `Module['X'] = X` for
every JS symbol. With `-pthread` and `ALLOW_MEMORY_GROWTH`, emscripten's `growableHeap` pass
(`tools/acorn-optimizer.mjs`) rewrites every read of a `HEAPxx` view into `(growMemViews(), HEAPxx)`
— including the ten it just added at module-factory top level. `MODULARIZE` runs that factory in
**every pthread worker** (`isPthread && Godot()`), before the worker has been handed `wasmMemory`,
so `growMemViews()` dereferences `undefined.buffer`, every worker throws
`TypeError: Cannot read properties of undefined (reading 'buffer')`, and the engine never reaches
`main`. A `dlink_enabled=yes threads=yes` template built before this change does not boot at all.

⚠ **Exactly one symbol was load-bearing, and it is `loadDynamicLibrary`.** `engine.js` guards the
extension preload with `if (gdextensionLibs.length > 0 && !rtenv['loadDynamicLibrary'])` and
rejects with *"GDExtension libraries are not supported by this engine version"* — the same line a
plain non-dlink template prints, which makes the failure look like a wrong template rather than a
missing export. `detect.py` now adds `loadDynamicLibrary` to `EXPORTED_RUNTIME_METHODS` for every
dlink build. MEASURED: the first template built without `EXPORT_ALL` booted, ran its pthread
workers and fetched the extension's `.wasm`, and still refused to register it, because of this one
name. Nothing else the fork's JS reads off the module was lost: of the 7,771 `Module['X']` exports
`EXPORT_ALL` was adding, `loadDynamicLibrary` is the only one `platform/web/js/**` touches
(`callMain`, `copyToFS`, `initConfig`, `locateFile` and `request_quit` survive on their own).

Everything else about the flag was dead weight:

- The heap views the engine's own JS uses are requested **by name** through
  `EXPORTED_RUNTIME_METHODS` in `detect.py` (`callMain`, `cwrap`, plus the ten `HEAP*`), and
  emscripten's `shouldExportHeap` honors that list whether or not `EXPORT_ALL` is set.
- `MAIN_MODULE=1` implies `LINKABLE`, so the main module is linked `--export-dynamic` and the side
  module resolves every symbol regardless.
- MEASURED on emcc 6.0.9, on the real `template_release threads=yes dlink_enabled=yes` artifact
  against the one built from the same commit with the flag: **`godot.wasm` and the 40,886,563-byte
  `godot.side.wasm` are byte-identical**, the ten bad exports go 10 -> 0, and `godot.js` drops
  2,221,834 -> 862,390 bytes (-61 %, -137,846 in the zip). A minimal emcc repro says the same at
  both `-O1` and `-O3`. The only cost is that emscripten runs `wasm-ld` twice in `LINKABLE` mode
  when `EXPORT_ALL` is off (`tools/link.py`), which is cheap here because the main module is one
  translation unit.
- BOOT PROOF, Chrome 153 / metal-3 / WebGPU Forward Mobile, the gdext 0.5.5 hello extension on
  **both** dlink release templates, with no post-link patch of any kind. Threads, over COOP/COEP:
  `Initialize godot-rust (API v4.7.stable.official, runtime v4.7.2.stable.custom_build)`,
  `Build configuration: Emscripten 6.0.9-git, multi-threaded, GDExtension support.`,
  `ready HelloSim=true threads=true | rust 5M sin 29.51 ms | done frames=120`, and zero
  `Cannot read properties of undefined` in any worker. Nothreads, over plain HTTP:
  `single-threaded, GDExtension support.`, `ready HelloSim=true threads=false | rust 5M sin
  21.70 ms | done frames=120`. ⚠ The extension must match the template: a `-pthread` build against
  a nothreads engine fails at instantiate with `"env" "memory": mismatch in shared state of
  memory`, which is loud, not silent.

⚠ **`detect.py`'s `__emscripten_thread_crashed` workaround still skips dlink builds, but for a new
reason** — `--export-dynamic`, not `EXPORT_ALL`. The comment there says so; keep the two in step.

⚠ **The alternative fix is a post-link rewrite of the exported `index.js`, and it is NOT what
shipped.** Rewriting the ten statements into lazy getters
(`Object.defineProperty(Module,"HEAP32",{get:()=>(growMemViews(),HEAP32)})`) also boots, and was
how the defect was first proven, but it patches the game's export instead of the template and has
to be reapplied by every consumer on every export. Keep it recorded as the fallback if a future
emscripten emits the same shape from somewhere other than `EXPORT_ALL`.

⚠ **Upstream defect, deliberately not filed.** This is an emscripten codegen problem
(`EXPORT_ALL` + pthreads + `MODULARIZE`), in the family of godotengine/godot#105717. Emscripten's
own docs call dynamic linking plus pthreads experimental. Fork policy is a local workaround with a
written reason; do not open an issue or a pull request upstream.

⚠ **An older emscripten cannot dodge it.** 4.0.11 (the oldest Godot 4.7 + emdawnwebgpu accepts)
fails to compile `drivers/webgpu/rendering_device_driver_webgpu.cpp`: the driver tracks current
Dawn's four-parameter `WGPUQueueWorkDoneCallback`. The fork is on 6.0.x or nothing.

**The emsdk pin is `6.0.12` since 2026-12-20** (it was `6.0.8` through `cg-v4.7.2-r19`). A
GDExtension is a side module and the template is its main module, so the two must be built by the
**same** emscripten; the consumer reads the release body's `emsdk pin` row and refuses a mismatch.
Godot 4.8 moved the pin, not a failure: it refuses a threaded dlink template below 6.0.12. The
pin moves across all three files at once, as the Emscripten decision record requires. ⚠ 4.8 also
builds the dlink main module with `-fwasm-exceptions` (upstream `cb1dfbf265`): a C++ side module
must use the same exception model; a Rust side module that aborts on panic needs nothing.

**`GDExtension` being in `disabled_classes` does not block an extension.** The vendored
`hogdot/build_profile.web.gdbuild` disables the `GDExtension` class, and a dlink template built
with that profile still loads and runs a Rust GDExtension: the loader constructs the object
directly, so the build profile only removes its `ClassDB` exposure. Do not "fix" the profile — it
is a synced copy of the game's and editing it here creates drift.

**Proving a dlink template locally, in about fifteen minutes.** A CI release is the wrong
instrument for a template that may not boot. MEASURED 2026-09-09 on the M5: `template_release
threads=yes dlink_enabled=yes lto=none` is **8 m 47 s** cold at `num_jobs=4`, and a relink after a
link-flag-only change is **5.5 s** (only the ~1.4 MB main module rebuilds; the 40 MB side module is
untouched). The recipe:

```bash
# 1. build into a worktree, never into ~/Projects/hogdot/bin/
git worktree add --detach <scratch>/hogdot-build HEAD
rm -f modules/register_module_types.gen.cpp
nice -n 10 scons platform=web target=template_release arch=wasm32 webgpu=yes vulkan=no opengl3=no \
     threads=yes dlink_enabled=yes lto=none use_closure_compiler=no \
     build_profile=hogdot/build_profile.web.gdbuild initial_memory=256 num_jobs=4 \
     cpp_compiler_launcher=ccache c_compiler_launcher=ccache \
     import_env_vars=HOME,CCACHE_DIR,CCACHE_CONFIGPATH,EM_CACHE

# 2. the two static checks that catch this defect class before a browser does
grep -c 'Module\["loadDynamicLibrary"\]' bin/godot.web.template_release.wasm32.dlink.js   # must be 1
grep -o 'Module\["HEAP[A-Z0-9]*"\]=(growMemViews(),HEAP[A-Z0-9]*)' bin/*.dlink.js | wc -l  # must be 0

# 3. export a tiny project with `variant/extensions_support=true` and
#    `variant/thread_support=true`, serve it with COOP/COEP, and read the result
lsof -iTCP:8799 -sTCP:LISTEN        # a live server on the port serves the OLD export, silently
"/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" --user-data-dir=<fresh> \
  --remote-debugging-port=9225 --enable-logging=stderr http://127.0.0.1:8799/index.html
curl -s http://127.0.0.1:9225/json  # the page title, which the test project writes to
```

⚠ **Headless Chrome never loads the bundle** — it requests `/` and the favicon and nothing else.
Use a headed window. ⚠ **`console.log` does not reach `--enable-logging=stderr`; errors do**, so a
test project reports through `push_error` or `document.title`. ⚠ **Do not delete the directory a
running `http.server` is serving** — it stays up and answers every request with a 500 from
`os.getcwd()`, which reads like a broken export.

**One dlink row, then hands off.** This fork's whole responsibility is producing the four templates
and naming them in the release body. The extension crate, its emscripten flags, the
`.gdextension` file, `variant/extensions_support=true` in the export preset, and the COOP/COEP
serving a threads build needs are all the consumer's, and are recorded in CommonGrounds' `gdext`
skill. Do not grow a second dlink row here for a consumer-side variation.

### Symbolizing a stalled editor

**The linuxbsd editor is built `debug_symbols=yes separate_debug_symbols=yes` and ships its DWARF
as a second asset.** This is a diagnostic-only change; it does not alter the editor.

*Why.* The game's web export intermittently deadlocks inside `WorkerThreadPool` during PCK packing
(CommonGrounds audit WEB-01: 19 threads, none running, two `WorkerThread N` blocked in
`pthread_mutex_lock` while the main thread waits on a condvar under `savepack`). The watchdog's
`thread apply all bt` was worthless — **every frame in the main binary read `?? ()`**, because
`debug_symbols=no` makes SConstruct link with `-s` (`SConstruct:885`, the `else` of the
`debug_symbols` branch). That one linker flag, not any explicit `strip` step, is the whole reason
the fork's editors are unsymbolizable. A stripped binary cannot be post-mortemed at all, so an
intermittent stall that costs 16–44 minutes a run stayed undiagnosable for weeks.

*What the two flags do here* (verified in this tree, not assumed): `debug_symbols=yes` drops the
`-s` and compiles `-g2 -gdwarf-4`; `separate_debug_symbols=yes` enables the linuxbsd post-action in
`platform/linuxbsd/platform_linuxbsd_builders.py`, which runs `objcopy --only-keep-debug` →
`strip --strip-debug --strip-unneeded` → `objcopy --add-gnu-debuglink`. The shipped binary ends up
**stripped exactly as before plus a ~112-byte `.gnu_debuglink` section** (measured on a minimal
ubuntu-24.04 repro: 67 664 B with `-s` vs 67 776 B through the post-action), so
`editor-linux-x86_64.tar.gz` is unchanged in shape and effectively unchanged in size.

*How to use it.* Unpack the sidecar so that `godot.linuxbsd.editor.x86_64.debugsymbols` sits **in
the same directory as** `godot.linuxbsd.editor.x86_64`, then attach gdb normally. Nothing else:
gdb reads `.gnu_debuglink`, finds the sidecar by basename beside the executable, verifies the
embedded CRC, and resolves frames — no `add-symbol-file`, no PIE load-bias arithmetic, and a
sidecar from the wrong build warns instead of inventing names. Verified against the WEB-01 failure
shape: without the sidecar a blocked mutex frame is `#4 0x… in ?? ()`; with it, the same frame
resolves to the function, its `file:line`, *and* the identity of the mutex being waited on.

*What it found.* Both independent export attempts had the same two-worker starvation cycle. The
main thread held `SceneShaderForwardMobile::singleton_mutex` in `ShaderData::is_valid()` while
waiting for a `ShaderCompilation` group; both worker threads were already running
`PipelineCompilation` tasks blocked in `ShaderData::get_shader_variant()` on that mutex. Upstream
Godot narrowed the equivalent Forward+ lock scope in #102877 / `09282c316a` but omitted Mobile.
The Mobile invariant and repair live in **`engine`**; a release is not proof until this exact export
completes twice with the repaired editor.

⚠ **Do not extend this to the web templates.** Emscripten debug info means `-g3` (`SConstruct:869`),
which inflates the wasm players actually download. The macOS editor is also deliberately left at
`debug_symbols=no`: `separate_debug_symbols` there means a `dsymutil` `.dSYM` bundle, and no
incident has ever needed one.

⚠ **`debug_symbols=yes` costs runner disk**, which is why the `linux-editor` job now deletes the
preinstalled Android/.NET/GHC/CodeQL toolchains first. `-g2` inflates the object tree several-fold
(the fork's `linux-editor-llvm-sanitizers` SCons cache is 772 MB against 118 MB for the same editor
without symbols) and the SCons `CacheDir` keeps a second copy of every derived file, against ~12 GB
free on a stock `ubuntu-24.04` runner. Linking with full DWARF also raises peak `ld` memory on a
16 GB runner; if that is what breaks, the first lever is `linkflags=-Wl,--no-keep-memory` — SCons
appends that variable to `LINKFLAGS` (`SConstruct:641`), so it needs no patch. If instead the job
fails on ENOSPC, or the SCons cache starts crowding the 10 GiB repo quota, the cheaper fallback is
a **symbol-table-only** sidecar: drop the `-s` *without* `-g`, which costs nothing at compile time
and still names every frame, but needs a fork-local `SConstruct`/`platform/linuxbsd/SCsub` patch
and gives no line numbers. Neither has been needed.

⚠ **Both of those numbers are MEASURED every release, not assumed.** The `linux-editor` job wraps
scons in `/usr/bin/time -v` and brackets it with `df`, then folds `peak rss`, `build wall` and
`disk free` into that asset's `build-manifest.txt` fragment — a durable copy, because the run log
expires in 90 days and "does a `-g2` editor still fit a hosted runner" is exactly the question a
future incident asks. Read the manifest before touching either lever above.

**First measurement, 2026-09-01, cold `-g2` build on `ubuntu-24.04` (job 99700410256):**

| Quantity | Measured | Against the assumption |
| --- | ---: | --- |
| Peak RSS (largest process; the link) | **5,479,960 kB ≈ 5.2 GiB** | Fits 16 GB with 3× headroom. **`linkflags=-Wl,--no-keep-memory` is not needed** — that lever is now parked, not pending. |
| Build wall (cold, `-j4`) | **43 m 15 s** | vs. ~8 min for the same editor without symbols. |
| Disk free after the build | **88 GB** of 145 GB | ⚠ The "~12 GB free on a hosted runner" premise was **wrong**: `/` is 145 GB with **85 GB already free before** the reclaim step. The build used ~19 GB. The reclaim step is insurance, not a precondition. |
| Shipped editor | **162,905,928 B** | r4's was 162,905,800 B, so `.gnu_debuglink` costs **+128 bytes** — the container repro's 112 was close but not exact. The shipped tarball is 87,450,258 B, unchanged in shape. |
| Sidecar, uncompressed | **1,888,578,536 B ≈ 1.76 GiB** | Nobody had a figure. It is **11.6× the editor itself**. |
| Sidecar, as shipped `.tar.gz` | **557,036,862 B ≈ 531 MiB** | ⚠ See the warning below — this invalidates a consumer-side assumption. |

⚠⚠ **The sidecar is 531 MiB compressed and 1.76 GiB unpacked, and any consumer plan that treats it
as a small on-demand fetch needs re-checking against those numbers.** CommonGrounds' recorded
design is to fetch and digest-verify it *inside* `export-watchdog.sh`'s `dump()`, within a 120 s
whole-fetch bound sitting inside a 240 s diagnostic→kill window. 531 MiB in 120 s requires ~4.4
MB/s sustained end-to-end — release downloads on a hosted runner normally beat that comfortably,
but it is no longer the rounding error the plan assumed, and the **untar needs ~1.8 GB of free
disk in the export job** on top of it. Neither is a blocker; both must be budgeted deliberately
rather than discovered. The alternative shape (adding it to the always-downloaded asset list) now
means paying 531 MiB on **every** web-export run, which this measurement argues firmly against.

⚠ **The post-action cannot fail.** `make_debug_linuxbsd` drives all three tools through bare
`os.system()` and discards their exit codes, so a broken objcopy would leave SCons reporting
success while shipping an unstripped editor with no sidecar. The job's `Verify the symbol split`
step is the fail-closed check: DWARF present in the sidecar, absent from the binary, and the
binary's `.gnu_debuglink` naming the sidecar.

**`hogdot/build_profile.web.gdbuild` is a tracked COPY of the game's
`godot/build_profile.web.gdbuild`** (copied-profile-with-drift-check, decided 2026-08-27 — a
cross-repo checkout was rejected: the game repo is private and hogdot holds zero secrets). Its
sha256 in the release body is the drift check: game CI compares it against its own copy, and a
mismatch means "profile changed ⇒ cut a new engine release". ⚠ When the game's profile changes,
re-copy it here and tag a new release — the copy is otherwise never edited by hand.

Iterating on a failed release: each fix is a new push to main, then re-dispatch with the same
tag input — a failed dispatch run created no tag, so there is nothing to clean up. Once a tag
exists (the run succeeded), it is consumed by the game's `engine.env` digest pins: cut the next
`-rN` instead of touching it.

### Least privilege and the supply chain (hardened 2026-08-28)

This channel is the fork's only workflow with write access and the only one whose output is
consumed as a trusted binary, so it is the only one where either mistake is expensive.

- **`permissions: contents: read` at workflow level; `contents: write` on the `release` job
  alone.** It used to be workflow-level write, which handed a repo-mutating credential to
  preflight and all six compilation jobs — jobs that pull apt packages, an emsdk, a Vulkan SDK and
  a pip SCons, then run a build system that executes arbitrary in-tree Python for two hours. The
  `release` job compiles nothing (`download-artifact` + `gh`), so write lives on the smallest
  possible surface.
- **`persist-credentials: false` on every checkout except `release`'s.** `actions/checkout`
  otherwise leaves the token in `.git/config` as an extraheader for the life of the job. ⚠ The
  `release` job's checkout keeps it *and says so explicitly* — its tag step is a real
  `git push origin`, which authenticates through exactly that header. `gh release create` does
  not need it (`GH_TOKEN` from the environment); the tag push does. Do not "tidy" it away.
- ⚠ **The macOS Vulkan SDK is pinned and digest-verified, by
  `hogdot/install-vulkan-sdk-macos.sh`, NOT upstream's
  `misc/scripts/install_vulkan_sdk_macos.sh`.** Upstream's fetches LunarG's `latest` and executes
  the installer with no pin, no digest and no signature — ~360 MiB of remote code running on the
  runner that builds a shipped asset, and a silent reproducibility hole ("latest" is a different
  SDK every few weeks, recorded nowhere). The replacement verifies sha256 *before* it unzips
  anything and fails closed. Currently **1.4.357.1** (LunarG 2026-08-17, `cf23e604…c769a5`,
  376,108,497 bytes) — which was `latest` when it was pinned, so pinning changed nothing about
  what gets built. Upstream's script is deliberately left untouched: it is mainline Godot's file
  and editing it would conflict on every rebase-forward. **Bumping the pin moves two constants in
  that script and they must move together** — the header carries the exact `curl | shasum` recipe.
  A version without its matching digest is worse than no pin, because it looks verified.
- ⚠⚠ **That script runs under Apple's bash 3.2, and it cost a release run to learn what that
  means** (`cg-v4.7.2-r5`, first attempt, 2026-09-01). Two independent defects, both of which any
  fork-local macOS shell script can repeat:
  1. **bash 3.2 is not multibyte-aware when it scans an identifier**, so a UTF-8 character touching
     a `$VAR` expansion is swallowed *into the variable name*. `"… $SDK_VERSION…"` became a lookup
     of a variable whose name ended in the ellipsis's bytes; `set -u` aborted the script on its
     first `echo`. Reproduced exactly: `/bin/bash` (3.2.57) errors, Homebrew's bash 5 does not, so
     **a local test with the wrong bash proves nothing**. Defense: `${VAR}` braces everywhere, and
     ASCII-only in executable lines. Comments are safe — bash never scans them.
  2. ⚠ **A bare `trap 'rm -rf "$dir"' EXIT` silently converts a failed script into a green step.**
     Bash takes the EXIT trap's *last command's* status as the script's exit status, and `rm`
     succeeds — so the aborting script above exited **0** and GitHub reported
     `Setup Vulkan SDK: success` with no SDK installed. The failure only surfaced 30 seconds later
     as `MoltenVK SDK installation directory not found` in a compile step that looks unrelated.
     The trap must re-raise: `trap 'rc=$?; rm -rf "$dir"; exit "$rc"' EXIT`. Verified both ways
     under 3.2 — with the bare trap `exit=0`, with the re-raising trap `exit=6`.

  The script now also asserts its **postcondition** (`$SDK_ROOT` exists) rather than trusting the
  installer's exit code: SCons looks for a `MoltenVK.xcframework` under a versioned directory
  (`platform_methods.get_mvk_sdk_path`), not for an installer that returned 0, so a silent no-op
  install fails in the step that owns it. Prove changes to it against **`/bin/bash`**, not
  `$(which bash)`, and exercise all three paths (already-installed, download failure, digest
  mismatch) — each must fail closed and non-zero.

### Reproducibility — `build-manifest.txt`

`ubuntu-24.04` and `macos-15` are rolling labels, not images, and everything inside them floats.
Each build job therefore drops a `manifest-NN-*.txt` fragment (runner `ImageOS`/`ImageVersion`,
compiler, Python, SCons, plus emcc/emsdk on web and the Vulkan SDK on macOS); the `release` job
concatenates them into the `build-manifest.txt` asset with the fork commit, build-profile sha256
and the workflow-run URL on top. A missing fragment fails the step on purpose — a manifest with a
hole in it is worse than none.

**Python is pinned to `3.13` at this channel's `godot-deps` call sites** (`env.PYTHON_VERSION`),
not in the composite: the composite's `3.x` default is upstream's file, and a floating Python is
the right behavior for a pass/fail CI gate — it is only wrong for a shipped artifact. SCons is
already pinned (`4.10.1`) inside the composite.

### Artifact and cache storage (HOG-03, 2026-08-28)

- **`retention-days: 1` on every `upload-artifact` in this workflow.** The `cg-release-*`
  artifacts exist only to hand bytes to the `release` job in the same run; the permanent copy is
  the Release asset, which is what the game downloads. At the 90-day default they were an exact
  duplicate of the release — measured 2026-08-28, 12 unexpired `cg-release-*` artifacts holding
  ~320 MB. (⚠ The larger consumer is fork-CI matrix output: 3.13 GB of unexpired artifacts total,
  the rest of it from `./.github/actions/upload-artifact`, which upstream sets to 60 days.)
- ⚠ **13 tag-scoped `cg-release-*` scons caches (~1.01 GB) are permanently unreachable** and
  must be swept by hand — r1 and r2 ran as tag pushes, so their saves landed on
  `refs/tags/cg-v4.7.2-r{1,2}` where no run can ever restore them. The dispatch-from-main design
  plus the `if: github.event_name == 'workflow_dispatch'` guard on the save steps means no new
  ones are created; this is a one-time cleanup:

  ```fish
  # dry run — list what would go
  gh api --paginate '/repos/hogdanish/hogdot/actions/caches?per_page=100' \
    --jq '.actions_caches[] | select(.ref | test("refs/tags/cg-v")) | [.id, .ref, .key] | @tsv'
  # then delete
  gh api --paginate '/repos/hogdanish/hogdot/actions/caches?per_page=100' \
    --jq '.actions_caches[] | select(.ref | test("refs/tags/cg-v")) | .id' |
    while read -l id; gh api -X DELETE "/repos/hogdanish/hogdot/actions/caches/$id"; end
  ```

## Builds without 3D physics (`disable_physics_3d`, since 2026-09-18)

CommonGrounds' web profile and its dedicated-server profile both set `disable_physics_3d`. Stock
4.7.2 does not link that way with the CSG module on: `modules/csg/csg_shape.cpp` put
`set_autosmooth`, `is_autosmooth`, `set_smoothing_angle` and `get_smoothing_angle` inside its
`#ifndef PHYSICS_3D_DISABLED` block, but `_bind_methods` binds them and `csg_shape.h` declares them
unconditionally. The link fails with `undefined reference to CSGShape3D::set_autosmooth(bool)`.

The fork moved the `#endif` up so that only the collision accessors stay guarded. Upstream
took the same fix in 4.8 (`0e56b860db`), and the fork patch was dropped at the 4.8 rebase.

⚠ **4.8 broke the same build again, in a new place.** `29dca1ae68` added a call to
`is_using_collision()` in `CSGPolygon3D::_notification`, outside the guard:
`csg_shape.cpp:2693: error: use of undeclared identifier 'is_using_collision'`. The fork guards
that one read (found 2026-12-20 by the web template build with the game's profile). This is an
upstream defect of a kind that comes back: no upstream CI job builds with
`disable_physics_3d=yes` and the CSG module on. A web or `linuxbsd` template build with the
game's profile is the proof on every rebase-forward; the macOS editor build cannot see it.

## The lint baseline (established 2026-08-06, before the first port commit)

`pre-commit run --all-files` on untouched 4.7.1 **passes every hook**. The snapshot is
`.claude/work/plans/research/lint-baseline.txt`; the only two failures in it were hogdot's own files
(codespell spelling, unowned `hogdot/`), both fixed in `e2450de`. There is no upstream noise to
subtract — judge future runs against green.

⚠ **One deliberate exception, from Phase 1 onward: `drivers/webgpu/` is not clang-format clean.**
The vendored trees are covered by the config's global `.*thirdparty/.*` exclude, but
`drivers/webgpu/` and `webgpu_tests/` are not. Measured 2026-08-06, clang-format v21.1.7 would
rewrite **~1,667 insertions / 1,009 deletions** across 6 files, 2,421 lines of it in
`rendering_device_driver_webgpu.cpp` alone.

**Do not format it until Phase 5.** Reformatting before the driver is adapted to the 4.7.1 API
destroys the only cheap way to diff hogdot's driver against the fork's original, which is what the
whole provenance scheme rests on. Format once, mechanically, as its own commit, after adaptation is
done. Until then, lint scoped (`--files`) rather than `--all-files`, and treat a `drivers/webgpu`
clang-format failure as expected.

## Making ccache actually work (solved 2026-08-06 — three things, all required)

⚠ **This bit everyone once and will bite again. `scons … cpp_compiler_launcher=ccache` alone does
nothing measurable.** The root cause is that **SCons does not pass your environment to the processes
it spawns.** Godot builds `env["ENV"]` from scratch and copies over *only* the variables named in its
`import_env_vars` option (`SConstruct`, "Copy custom environment variables if set"). Anything you
`export` in the shell is invisible to the compiler unless you list it.

That produced a genuinely confusing failure: `verbose=yes` prints the compile line as
`ccache clang++ -o … -c …`, so the launcher *is* applied and ccache *is* on the command line — but
ccache then runs with no `HOME` and no XDG variables, silently falls back to macOS-native paths
(`~/Library/Caches/ccache`, `~/Library/Preferences/ccache/ccache.conf`), never reads the 30G config,
and reports nothing to a `ccache -s` that is looking at `~/.cache/ccache`. It is not broken, it is
answering about a different cache.

All three of these are needed:

```bash
export CCACHE_DIR="$HOME/.cache/ccache" CCACHE_CONFIGPATH="$HOME/.config/ccache/ccache.conf"
scons … cpp_compiler_launcher=ccache c_compiler_launcher=ccache \
        import_env_vars=HOME,CCACHE_DIR,CCACHE_CONFIGPATH
```

1. the launcher options (puts `ccache` on the command line),
2. the `CCACHE_*` exports (ccache cannot find the XDG paths without `XDG_*`, which SCons strips),
3. `import_env_vars` (without it, 1 and 2 never reach the compiler).

**Verified 2026-08-06:** first build of one object → `Cacheable calls: 1/1, Misses: 1`; rebuilding
the same object → `Hits: 1/2, Direct: 1/1`. `ccache -s` moving during a real build is the *only*
acceptable proof — the printed command line is not.

⚠ **The same trap applies to `EM_CACHE` for web builds**, and to any other environment variable a
tool in the build reads. `EM_CACHE=… scons platform=web` **does not work**; it needs
`import_env_vars=HOME,EM_CACHE`.

⚠ **Stale caches from before this fix were trashed 2026-08-06**: 192 MB in `~/Library/Caches/ccache`
and 34 MB in `/opt/homebrew/Cellar/emscripten/6.0.5/libexec/cache`. If `~/Library/Caches/ccache`
reappears, something is building without `CCACHE_DIR` reaching it.

## Not yet established

- ccache hit rate across a realistic port session, and whether the 30G cap is justified. Now
  measurable, since ccache demonstrably records.
- ~~Whether `platform=web` **links** on Emscripten 6.0.5~~ — settled: all four `webgpu=yes` templates
  link and run under emcc 6.0.8-git (2026-08-30, the coherent build set above).
- ~~The CommonGrounds handoff~~ — exercised end to end 2026-08-30; the open part is the release
  channel, next line.
- ~~A `cg-v4.7.2-r3` release has not been cut~~ — stale twice over: **r3 was cut and pinned**
  (game repo `engine.env`, 2026-08-30 morning), and **r4** followed the same day carrying the
  2026-08-30 optimization pass (shader-enumerating baker, translate_ms instrumentation, BGL
  lifetime fixes, flag-gated runtime overrides). **`cg-v4.7.2-r5`** followed 2026-09-01 at
  `52bef3108e` — the first release with **nine** assets (eight of them checksum-listed): the
  debug-symbol sidecar and `build-manifest.txt` joined the six. It is the release that made a
  stalled editor post-mortemable.
- ~~Whether the `-g2` editor's link fits a 16 GB runner, and the sidecar's actual size~~ — both
  settled by r5's build; the table under "Symbolizing a stalled editor" carries the numbers.
  ⚠ **The symbolization itself is now PROVEN against a shipped binary, not a repro.** Run on
  r5's own `editor-linux-x86_64.tar.gz` + sidecar in an x86_64 container: with the sidecar moved
  away every address answers `No symbol matches` / `No line number information available`; laid
  beside the binary, with no `add-symbol-file` and no load-bias arithmetic, the same addresses
  resolve to `WorkerThreadPool::wait_for_group_task_completion(long)` at
  `core/object/worker_thread_pool.cpp:727`, `_process_task` at `:57`, `_thread_function` at
  `:186` and `wait_for_task_completion` at `:403` — i.e. exactly the main-thread waiter and the
  two worker functions the WEB-01 dump named as `?? ()`. A corrupted sidecar produces
  `warning: … does not match … (CRC mismatch)` and falls back to no line info, so a mismatched
  pair warns instead of inventing names.
- ~~The ~24 % web `.wasm` growth flagged above is unbisected~~ — closed by r3's zip sizes
  (the game's W30 register; a bisect is not owed). The profiled `production=yes` release wasm
  is 36.9 MB raw / 8.95 MB wire; the 45.6 MB figure was the unprofiled local template.

---

*Source of truth for building hogdot — correct it in the same change as any build command you actually run.*
