# resolume-ofx-bridge — agent onboarding

Host OpenFX (OFX) plugins — the plugin format DaVinci Resolve uses — inside
Resolume Arena/Avenue, which speaks FreeFrameGL (FFGL).

## The shape of the problem

OFX and FFGL disagree about almost everything:

| | OFX | FFGL |
|---|---|---|
| pixels | CPU buffers (or CUDA/Metal/OpenCL via the Blackmagic extension) | OpenGL textures |
| params | typed, named, with real units and ranges | flat floats, mostly 0–1 |
| params known | at instance time, per plugin | **at plugin load, fixed** |
| discovery | host scans directories at runtime | one binary = one effect |

The last row is the load-bearing one — see the next section.

## Why this is a generator, not one dynamic plugin

The obvious design is a single "OFX Host" FFGL plugin with a dropdown listing
discovered plugins. That was evaluated and rejected on evidence:

FFGL 2.2 **can** change a param's display name, visibility, and dropdown
elements at runtime (`FF_EVENT_FLAG_DISPLAY_NAME` / `_VISIBILITY` / `_ELEMENTS`,
raised via `RaiseParamEvent`). But `external/ffgl/source/lib/ffgl/FFGL.h:449`
explicitly lists range and default-value change events as **not supported yet**,
and `dwType` is fixed once set.

So a dynamic wrapper would have to declare a fixed pool of pre-typed 0–1 slots
and relabel them. Every OFX param loses its real units, and a plugin with more
params of a type than the pool has slots simply cannot be represented.

Instead we generate **one FFGL bundle per OFX plugin**, with the parameter table
baked to match that plugin exactly.

### The generator needs no compiler

`g_CurrPluginInfo` (`FFGLPluginInfoData.cpp:13`) is a plain global pointer that
`getInfo()` reads lazily. So a *single prebuilt* FFGL binary can be copied per
plugin and configure itself from a sidecar JSON manifest read at load time.

This is the key architectural fact: the generator is a file-copier, not a build
system. Users do not need Xcode/MSVC.

## The any-to-any matrix

The OFX→FFGL direction was the founding product, but the architecture — a
prebuilt self-configuring shell + a sidecar manifest + a file-copying
generator — is direction-agnostic. Where each cell stands:

| guest ↓ / host → | FFGL (Resolume) | OpenFX (Resolve, Vegas, Nuke, Natron) | AE / Premiere |
|---|---|---|---|
| **OpenFX** | ✅ `ofxgen generate` — the original | native | planned: Rust AE shell over `ofxbridge` (gated on the Adobe pipe-cleaner being seen in a real host) |
| **FFGL** | native | ✅ `ofxgen wrap-ffgl` — shell `ffglofxshell`, guest lib `source/ffglguest/` | planned: same guest lib, AE shell |
| **AE** | ✅ by composition: `wrap-ae` then `generate` | ✅ `ofxgen wrap-ae` — minimal AE host in `aeguest/` (Rust) + `source/aeguest/` | native |

AE-as-guest runs on a deliberately **minimal** AE host (`aeguest/`, Rust over
the community `-sys` bindings — no Adobe SDK): the `add_param` interact
callback, the `iterate` util callback, the pica Handle Suite (served for
versions 1 AND 2 — Adobe's `kPFHandleSuiteVersion1` is literally 2), and
round-tripped global/sequence data. Well-behaved CPU effects work; effects
demanding deeper application services are skipped BY NAME — every unknown
suite request prints to stderr, so the next capability is always evidence.
The AE→FFGL cell is the two bridges composed: `wrap-ae` writes an OFX bundle,
`generate` wraps that for Resolume, and the chain renders through real GL
with only 8-bit rounding between it and the native effect.

What the FFGL→OFX crossing costs, stated on the tin: frames cross as RGBA8
premultiplied (FFGL is an 8-bit world), the guest renders in a private
offscreen CGL context serialised by a global mutex, and a guest that
integrates its own clock scrubs like a live source, not a file. Stateless
guests are exact: a wrapped Luma Key agrees byte-for-byte with the
hand-written OFX port on the probe's test frame.

### Traps found building it

- **`FF_GET_PARAM_GROUP` is a fill-my-buffer call** (`GetStringStruct` with a
  host-supplied `StringBufferStruct`), unlike the neighbouring getters that
  return a pointer. Passing an index like the others does, the plugin
  memmoves into garbage and dies inside its own `getParamGroup`.
- FFGL strings are bounded, not terminated: 16-char names, 4-char ids.
- Repeated `--bundle` flags: the generate path keeps one, wrap-ffgl takes all.
- **Resolve's Fusion page reports no frame rate on its clips, and a missing property
  throws.** Found 2026-10-03 on the fleet's OFX ports in Resolve Studio 21.1: Fusion
  gives `kOfxImageEffectPropFrameRate` on the effect but on no clip. The OFX Support
  library turns a missing property into `PropertyUnknownToHost`, and out of `render`
  that is `kOfxStatErrMissingHostFeature`. `ffglofxshell` read `dstClip->getFrameRate()`
  unguarded to turn OFX frames into the guest's seconds, so every wrapped FFGL and
  AE plugin failed every frame there. `framesPerSecond()` now asks the output clip,
  the source clip and the effect, each in its own `try`, else 24 (Resolve's default
  timeline rate). In Fusion that is the effect's rate, which follows the timeline: a
  raw-API probe plugin read 24 there in a 24 fps project and 25 in a 25 fps one
  (2026-10-04). Checked with `ofxprobe --quirks fusion`, which is stricter
  than Fusion and withholds the effect's rate too: the old shell fails under it; the
  new one renders and hands the guest `setTime( 1.25 )` at frame 30, exactly as a
  24 fps host does.
  A wrapped FFGL guest cannot prove it byte for byte: run frame by frame it is not
  deterministic, and rendered alone it has no elapsed time to show a rate with. A
  wrapped bundle carries its own copy of the shell, so only a re-wrap picks this up.
- **Declare the output frame-varying, or Fusion repeats a generator's first frame.**
  `getClipPreferences` calls `setOutputFrameVarying( true )`: the guest is handed
  the frame's time and most FFGL plugins animate with it, and the shell cannot tell
  which do. Undeclared, a host may treat the output as fixed while inputs and
  parameters hold still, and Resolve 21.1's Fusion page does: a wrapped FFGL Orrery
  (a source) rendered frames 20-22 byte-identical before the flag and moves after
  (2026-10-04). Wrapped effects fed by a MediaIn were re-rendered every frame either
  way. Like the frame-rate fix, it reaches a user only through a re-wrap.

## Layout

- `source/ofxbridge/` — the OFX host. Shared by the probe and the FFGL wrapper,
  deliberately so: the params a generated wrapper advertises are by construction
  the params the renderer will drive.
  - `Host.{h,cpp}` — host, effect instance, clips, images, suites
  - `Params.{h,cpp}` — concrete param instances (HostSupport leaves these abstract)
  - `Catalog.{h,cpp}` — discovery, describe, manifest JSON
- `source/ffgl/` — the generic FFGL wrapper (manifest, param mapping, GL bridge).
  `MetalBridge`/`OpenCLBridge` are macOS; `GpuBridgeUnavailable.cpp` supplies
  both as declining stubs elsewhere, so the render path has one shape on every
  platform and the host advertises only what it can honour
  (`OFXBRIDGE_HAS_METAL` / `_HAS_OPENCL`).
- `source/gen/` — `Generator.{h,cpp}` is the scan-and-copy step with no argv and
  no UI; `main.cpp` is the `ofxgen` CLI around it, including the bundle verifier.
  Anything that changes what a generated bundle *contains* belongs in the former,
  or the app and the CLI drift apart.
- `source/ui/` — `OFX Bridge.app`, a Cocoa window over `Generator`. AppKit only,
  built by the same CMake; it holds no generation logic of its own.
- `source/gltest/` — `ffgltest`, offscreen-GL harness for `ProcessOpenGL`. Gets
  its context and module loader from `ffglguest/Platform`, so there is one WGL
  context creation in the repo rather than two.
- `source/probe/` — `ofxprobe` CLI
- `external/openfx` — OFX headers + **HostSupport**, a BSD-3 host implementation
  maintained by the OFX project. Natron is built on it. Do not hand-roll suites.
- `external/ffgl` — Resolume's FFGL SDK

## Traps

- **Nothing OFX is installed on a clean machine.** Resolve compiles ResolveFX
  into the app; `/Library/OFX/Plugins` is empty and `OFXPluginCacheV2.xml` is a
  two-line stub. Run `scripts/build-test-plugins.sh` to get a real corpus.
- **Don't build openfx via its own CMake.** It resolves EXPAT as Conan's
  `expat::expat`, which system `FindEXPAT` doesn't define, so generate fails on a
  plain checkout. Our `CMakeLists.txt` compiles HostSupport from source; the test
  script compiles the Support library directly.
- **`OFX::Host::ImageEffect::Texture` and `flushOpenGLResources` don't exist**
  unless `OFX_SUPPORTS_OPENGLRENDER` is defined. They are not overridable now.
- **Use `getParamList()`, not `getParams()`**, when order matters — the latter is
  a `std::map` and loses declaration order, which is the UI order.
- `CMAKE_OSX_ARCHITECTURES` must be set before `project()` or a "universal" build
  silently ships single-arch. Verify artefacts with `lipo`, not the build log.

### HostSupport traps (each of these cost real debugging time)

- **`Instance::getClipPreferences()` returns `bool`, not `OfxStatus`.** Every
  neighbouring action returns a status, so comparing it against `kOfxStatOK`
  looks right and turns success (`true` == 1) into an error.
- **`ImageEffectPlugin::createInstance()` already calls `populate()`**
  (`ofxhImageEffectAPI.cpp:251`). Calling it again fails on duplicate parameter
  names — and only for plugins that *have* parameters, so a no-param plugin will
  happily hide the bug.
- **`PluginCache::addFileToPath()` takes a directory, not a bundle.** Passing a
  `.ofx.bundle` path finds nothing, with no error.
- ☠️ **`PluginCache`'s constructor stores the host in a global**
  (`gImageEffectHost`, `ofxhImageEffectAPI.cpp:282`), and the suites a plugin
  calls (`multiThread`, mutexes, messages) and every later `createInstance` go
  through it. A host must live as long as its cache. The FFGL wrapper once made
  one per instance and freed it on resize and deinstantiate while the cache
  lived on, so the next instance ran on freed memory. It passed every test,
  because the next `Host` is the same size and usually got the same address
  back, and crashed Arena 7.29 on the first frame of a wrapped Porthole.
  `MallocScribble=1` does not catch it, for the same reason. Guard Malloc does:
  `DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib ./build/ffgltest <bundle> --reinstance`.
- HostSupport declares every `Param::*Instance` abstract; the host supplies the
  storage. See `Params.{h,cpp}`.
- **`CFFGLPlugin::InitGL` dereferences its viewport argument unconditionally**
  (`FFGLPluginSDK.h:59`, `currentViewport = *vp`). Passing null traps.
- **`external/openfx` stays unpatched.** HostSupport has no way to remove a
  property or keep `PluginCache`'s constructor off the system folders, but
  `Property::Set::_props` and `PluginCache::_pluginPath` are protected:
  `removeProperty` in `Host.cpp` reaches the map through a member pointer
  formed in a derived class, and `BridgePluginCache` in `Catalog.cpp` clears the
  path after the base constructor. `~PluginCache` is not virtual, so hold the
  derived type, never delete one through a base pointer.

### The test host shares the library

`ofxprobe` is also a test host for OFX ports ([docs/06-ofxprobe.md](docs/06-ofxprobe.md)):
stills and sequences, any time, Transition/Generator contexts, keyframes, a
stricter-than-Fusion `--quirks fusion`. Its knobs live in `Host`/`Params`/
`Catalog`, which the wrapper and the app link too, so the rule is: **only
`ofxprobe` sets them, and their defaults are what the bridge always
reported** -- `hostOptions()` all off, `setFrameRateValue` unset (60),
timeline `[0, 0]`, no forced depth, no `FrameSource` bound (an input is
connected only when it has a frame), no keys (every param one constant).
Anything added there must keep that: a wrapper generated before and after must
render byte-identical frames through `ffgltest`.

### OpenGL render path

- **HostSupport's `renderAction` cannot set `kOfxImageEffectPropOpenGLEnabled`.**
  `Effect::renderGL` reissues the action itself, mirroring
  `Instance::renderAction` (`ofxhImageEffect.cpp:918`) with that property added.
  Without it a GL-capable plugin takes its CPU branch, or refuses outright.
- **The OFX GL contract is "draw into whatever is bound".** The plugin fetches
  the output texture id for reference but renders into the current framebuffer,
  so the host must bind it and set the viewport before the render action.
- **Immediate-mode GL plugins cannot work in Resolume.** Resolume uses a core
  profile (FFGL 2.x shaders are `#version 410 core`) and macOS has no
  compatibility profile above 2.1. `ffgltest --legacy-gl` exists only to test
  such plugins; it is not how Resolume runs.

### Metal render path

- **`CGLTexImageIOSurface2D` accepts only `GL_TEXTURE_RECTANGLE`**, never
  `GL_TEXTURE_2D`. macOS constraint, not a choice.
- **IOSurface pads rows**, so `rowBytes != width * 4`. A kernel assuming
  otherwise shears the image.
- **IOSurface gives coherency, not ordering.** `glFlush` after the GL blit before
  Metal reads; wait on the Metal queue before GL reads the output. The OFX
  contract explicitly lets a plugin return before its work completes.
- **`newBufferWithBytesNoCopy` over `IOSurfaceGetBaseAddress`** is what makes this
  zero-copy. Base addresses are page-aligned, which that call requires.
- `MetalBridge.mm` needs `-fobjc-arc`, or the Metal objects it holds are not
  retained.

### OpenCL and CUDA

- **`clCreateFromGLBuffer` takes a GL buffer, not a texture**, so the shared
  object is a PBO rather than an IOSurface. `glReadPixels` into a pixel-pack
  buffer stays on the GPU.
- **The CL context must come from the CGL share group**
  (`CL_CONTEXT_PROPERTY_USE_CGL_SHAREGROUP_APPLE`) or `clCreateFromGLBuffer`
  returns `CL_INVALID_CONTEXT`.
- Ownership is explicit: `clEnqueueAcquireGLObjects` / `ReleaseGLObjects`, plus
  `clFinish` before GL reads the output.
- **CUDA is UNVERIFIED** — never compiled, never run, no NVIDIA hardware. The
  host deliberately does not advertise `kOfxImageEffectPropCudaRenderSupported`
  unless built with `OFXBRIDGE_ENABLE_CUDA`, so CUDA plugins are declined cleanly
  instead of failing mid-render. Do not "fix" that by advertising it.

### Known limitation

`createEffect` loads every OFX bundle in the target bundle's directory, because
`addFileToPath` is directory-scoped. In a live video process that is wasteful and
lets an unrelated broken plugin misbehave mid-show. A proper fix needs a
bundle-scoped load path in HostSupport.

### App traps

- **`PluginCache::addFileToPath()` is directory-scoped**, so "generate from this
  one plugin" cannot be done by pointing the scanner at a `.ofx.bundle`. The
  scanner takes the parent directory and `Options::onlyBundlePath` filters the
  results — which means selecting one plugin still loads every plugin beside it.
- **Quarantine is inherited from the writing process**, not copied from the
  source file: a downloaded, still-quarantined `OFX Bridge.app` marks everything
  it writes, and Resolume then skips those plugins silently. The generator clears
  the attribute unconditionally, because that case cannot be reproduced from a
  local build.
- **Paths are displayed `~`-abbreviated and expanded before use.** The window ends
  up in screenshots and in a published video, and the account name does not
  belong in either. Note that `HOME=` does not help: `NSHomeDirectory()` ignores
  the environment for a normal .app, which was measured, so abbreviating on
  display is the only lever there is.
- **Only Arena and Avenue scan `Extra Effects`.** `strings` finds that path in
  the Arena binary and not in Alley's or Wire's, even though all three link the
  same FFGL engine — so buttons for those two are offered with a caveat, not as
  a promise.

### Windows traps

Each of these compiled or ran cleanly on macOS and broke on Windows, and none of
them announced what was actually wrong.

- **An OFX bundle's binary must sit in `Contents/<ARCH>`** — `Win64`,
  `Linux-x86-64`, `MacOS` — and only a macOS host falls back to `Contents/MacOS`
  (`ofxhPluginCache.cpp` guards that with `__APPLE__`). A bundle laid out the
  macOS way on Windows is not broken, it is **invisible**: the scan finds
  nothing and says nothing. `Generator.cpp`'s `ofxArchDir()` is the one place
  that decides this; the browser wrapper carries the same table in `SHELLS`.
- **`pascal` is still a calling-convention keyword in MSVC.** A local named that
  turns its declaration into a function, and the error arrives two lines later
  complaining about `__cdecl`.
- **`(const char*[]){ ... }[i]` is a GNU compound literal.** clang takes it,
  MSVC does not, and its lifetime rules never made returning a pointer into one
  sound anyway. Use a `static const` table.
- **vcpkg's default triplet is dynamic.** Build with `x64-windows` and the
  artefacts import `glew32.dll`, which is on no ordinary machine and in no
  archive we ship — a green build that fails on a user's machine with "the
  specified module could not be found". Use `x64-windows-static-md`: static
  libraries, dynamic CRT. CI asserts it with `dumpbin /dependents`.
- **Cargo builds for the host, MSVC builds for the target.** On an ARM64
  Windows machine producing x64 binaries, an unqualified `cargo build` hands the
  linker an arm64 `.lib` and the error names only missing symbols. The AE guest
  passes `--target` derived from `CMAKE_GENERATOR_PLATFORM`.
- **WGL needs a desktop.** In session 0 — a service, a scheduled task with no
  logged-in user, a headless remote-exec agent — there is no window station, and
  the Parallels ICD does not fail politely there, it takes the process down with
  no output. `Platform.cpp` checks `WSF_VISIBLE` first so the failure has a
  sentence attached to it.
- **`OFX_SUPPORTS_MULTITHREAD` was inside an `if(APPLE)`** for no reason but
  nobody having compiled elsewhere; our implementation is `std::thread` and
  `std::recursive_mutex`. Without the define, the suite's overrides override
  nothing and MSVC says so nine times.
- **Redirected stdout is fully buffered.** A harness that crashes in driver code
  loses everything it printed, so the run that most needs explaining produces an
  empty log. `ffgltest` sets `_IONBF` and announces the context attempt *before*
  making it.

### FFGL traps

- **`FFInstanceID` is `void*`, not a 32-bit id.** Declaring `plugMain`'s third
  parameter as `FFUInt32` corrupts the call frame on 64-bit.
- **`FF_FAIL` is `0xFFFFFFFF` returned in the `FFMixed` union's integer member.**
  Reading that back as `PointerValue` gives a non-null pointer that faults on
  dereference. Filter every pointer result.
- **`FF_GET_PARAM_GROUP` takes a `GetStringStruct*`, not an index** — the caller
  supplies the buffer, and the plugin does not nul-terminate.
- **`FF_EFFECT` is 0 and `FF_SOURCE` is 1**, which is the opposite of the guess.
- **`SetOptionParamInfo()` does not set a range.** Without a following
  `SetParamRange()`, a choice param reports 0..1 no matter how many options.

### ☠️ One process, many copies: export only the entry points

Both shells -- `ofxwrapper` (OFX into Resolume) and `ffglofxshell` (FFGL or AE
into an OFX host) -- are copied once per wrapped plugin, and a host loads every
copy into one process. Identical binaries define identical weak symbols. In a
host that loads plugins RTLD_GLOBAL, dyld binds each later copy's weak
references to the FIRST copy's definitions, so the copies stop being separate:

- `ffglofxshell` exported the OFX Support library's
  `FactoryMainEntryHelper<FfglOfxShellFactory>::mainEntry` and `::_uid`. Every
  later copy's plugin ran the first copy's `mainEntry` against one shared `_uid`.
  DaVinci Resolve loads plugins that way: two wrapped bundles on its plugin path
  aborted it at plugin scan (`std::terminate` in `mainEntryStr`, 2026-10-04,
  v0.9.3's shell and later), while either alone loaded fine.
- `ofxwrapper` exported the FFGL SDK's `PluginFactory<OfxFFGLPlugin>`. With a
  wrapped Gain loaded RTLD_GLOBAL first, a wrapped Invert rendered Gain's output
  (`ffgltest --expect-centre` failed, 128 not 127). Whether Resolume loads
  plugins globally has not been tested; the hazard is real either way.

So each binary exports exactly the symbols a host looks up, enforced at link time
in CMakeLists.txt: `_OfxGetPlugin` and `_OfxGetNumberOfPlugins` for the shell
(an `-exported_symbol` list on macOS, `cmake/ofxshell.map` on Linux), and
`_plugMain` and `_SetLogCallback` for the wrapper. On Windows a DLL exports only
what is `dllexport`ed already. The macOS release job checks both export lists. Do
not loosen them for a new entry point without adding it to the list.

**Every test host here loads RTLD_LOCAL** -- `ofxprobe`'s HostSupport, `ofxgen`,
`ffgltest`, the FFGL guest loader -- which is why none of them ever showed this.
To reproduce it, load two copies RTLD_GLOBAL and ask where the second plugin's
`mainEntry` lives (`dladdr`), or run with `DYLD_PRINT_BINDINGS=1` and look for a
weak-def lookup that resolves into the other copy. A bundle wrapped or generated
before this fix keeps the old binary until it is wrapped again.

## Host identification

The host reports itself honestly as `com.stoatworks.ofxbridge`. Some commercial
OFX plugins gate their licence on host name and will refuse to load. **Do not add
host-name spoofing** — that is licence circumvention, not compatibility work.

## Verified vs assumed

Verified on this machine (macOS arm64), against four OFX plugins built from the
OpenFX examples:

- `ofxprobe` extracts plugin metadata, param types, labels, hints, group
  parenting, display ranges and choice options; manifest JSON round-trips
  through `json.load`. A General-context-only plugin is correctly declined.
- **CPU rendering works.** `ofxprobe --render` pushes a frame through a real
  plugin: Invert produces exact complements; Gain with `--set scale=0.5` halves
  every channel (128 -> 64) and with `scale=2` saturates; ChoiceParams zeroes red
  and green at its default options.
- **Parameters reach the plugin**, via the same `Effect::setParamValue` path the
  FFGL wrapper uses.
- `ofxgen generate` emits loadable FFGL bundles, and `ofxgen verify` dlopens one
  exactly as a host would: correct effect type, deterministic 4-char id, and the
  expected parameter table (group and page params dropped, ranges preserved,
  children grouped under the OFX group's label, choice elements in plugin order).

- **Texture orientation needs no correction.** OFX images are bottom-up and FFGL
  textures are bottom-left-origin, so they agree and the code applies no flip.
  Confirmed empirically: in the demo images the grey wedge stays along the bottom
  edge on both sides.
- **The full GL path works.** `ffgltest` creates an offscreen CGL context
  (GL 4.1 core, as Resolume uses), hands the wrapper a texture, and calls
  `FF_INSTANTIATE_GL` / `FF_SET_PARAMETER` / `FF_PROCESS_OPENGL` exactly as a
  host would. Invert inverts; Gain is identity by default and halves every
  channel at `0=0.5`. That covers texture readback, OFX render, upload and blit
  into the host FBO.

- **The app generates what the CLI does.** Driven end to end on this machine
  against `build/test-plugins`: 6 generated, 1 skipped — the same result as
  `ofxgen generate` — and a bundle it wrote passes `ofxgen verify` with the
  expected parameter table.

Assumed / not yet done:
- **The app's quarantine clearing is unproven in the case that matters.** A
  generated bundle carries no `com.apple.quarantine`, including when the wrapper
  template has one, but the real path — a downloaded app passing the flag to
  files it writes — needs a signed-and-downloaded build to test.
- **Inside Resolume, only by hand.** It has been run in Arena on real content
  since 2026-08-02 (see docs/NOTES.md), and on 2026-11-28 a wrapped Porthole was
  added, rendered and driven by REST in Arena 7.29 after the host-lifetime fix.
  No automated test drives Resolume itself, and resize behaviour there is
  still unconfirmed.
- Premultiplication is asserted, not verified against Resolume's actual output.
- GPU render paths (Metal/CUDA/OpenCL) are not implemented; CPU only, which means
  a full texture round trip per frame.
- **Windows is built and self-tested; its GL render path only in software.**
  Everything else there is run, in CI and on an ARM64 Windows guest targeting
  x64. The GL path first ran on 2026-11-28 on win-lab under Mesa llvmpipe
  (`ffgltest --reinstance`, and a wrapped Porthole in Arena 7.27.1); never on a
  Windows GPU driver. See
  docs/03-verification.md. Linux builds the FFGL->OFX shell only, and nothing
  on it has been run.
- CUDA is written but never compiled or run (no NVIDIA hardware).

## Parameter edits are actions, not just values

Since the preset work (2026-08-03) the host delivers `kOfxActionInstanceChanged`
the way a real UI does, and that changed the parameter flow in three ways worth
knowing before touching `applyParams()`:

- **Only changed values cross per frame.** The FFGL layer keeps a dirty flag per
  slot; pushing every value every frame (the old behaviour) would overwrite
  values the plugin set on itself — a preset choice filling in the sliders is
  exactly that. After the push, each changed param gets `instanceChanged` with
  `kOfxChangeUserEdited`, bracketed by begin/end.
- **The first push is setup, not an edit** — except for values that already
  differ from their declared defaults, which happens when the operator (or
  `ffgltest`) set a param before the first frame rendered. Those are delivered
  as edits, or a preset picked before playback would be silently swallowed.
- **Plugin-initiated changes flow back.** HostSupport routes a plugin's own
  `paramSetValue` to `Effect::paramChangedByPlugin`, which the FFGL layer hooks
  to refresh its copy (so the per-frame push does not undo it) and raise
  `FF_EVENT_FLAG_VALUE` so Resolume re-reads the control. A host that ignores
  the event still renders correctly and merely shows a stale knob.

`ofxprobe` grew `--edit name=value` alongside `--set`: `--set` writes the value
store silently (what project load looks like), `--edit` delivers a user edit
with the action (what the inspector looks like). Behaviour a plugin hangs off
`changedParam` — presets — only runs under `--edit`. Both accept comma lists
for multi-component params (`--set colour=1,0.72,0.2`).

## Notes

`docs/NOTES.md` carries this repo's working notes — current status, decisions
already made, and the traps that have actually bitten. Read it before changing
anything non-obvious. Cross-cutting fleet knowledge lives in
[fleet-notes](https://github.com/stoatworks-labs/fleet-notes).
