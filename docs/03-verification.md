# Verification

What is actually tested, how to reproduce it, and — just as importantly — what is
not tested.

This file is the authority on the project's status. If it disagrees with the
README, believe this file.

## The test corpus

There is no OFX plugin on a clean machine, even with Resolve installed: Resolve
compiles its own ResolveFX into the application rather than shipping loadable
bundles, so `/Library/OFX/Plugins` is empty and Resolve's own
`OFXPluginCacheV2.xml` is a two-line stub.

So the corpus is built from the OpenFX project's example plugins:

```bash
./scripts/build-test-plugins.sh
```

| Plugin | Why it is in the corpus |
|---|---|
| `Invert` | the minimal filter — no parameters at all |
| `Basic` (Gain) | doubles with display ranges, a boolean, a group, a page |
| `ChoiceParams` | choice parameters with named options |
| `Custom` | General context only — exercises the "cannot host this" path |
| `OpenGL` | implements OFX OpenGL render — the only test subject for that path |
| `metalgain` | **ours**, not vendored: implements OFX Metal render, GPU-only |
| `openclgain` | **ours**: implements OFX OpenCL buffer render, GPU-only |

## Level 1 — introspection

```bash
./build/ofxprobe --dir build/test-plugins
```

Verified: plugin metadata, parameter types, labels, hints, group parenting,
display ranges, and choice options are all extracted correctly; the manifest JSON
round-trips through Python's `json.load`; and the General-only plugin is
correctly reported as unusable rather than half-loaded.

## Level 2 — CPU render

```bash
./build/ofxprobe --dir build/test-plugins --render uk.co.thefoundry.OfxInvertExample
./build/ofxprobe --dir build/test-plugins --render uk.co.thefoundry.BasicGainPlugin --set scale=0.5
```

This instantiates the plugin and pushes one frame through it with no OpenGL
involved, so a render failure can be attributed without a GPU or a host.

Verified:

- Invert produces exact complements — `0,0,128,255` → `255,255,127,0`.
- Gain at `scale=0.5` halves every channel: `128,128,128,255` → `64,64,64,127`.
- Gain at `scale=2` saturates, and at its default of 1 is bit-exact identity
  (0 of 8192 bytes differ), which is a useful null test.
- ChoiceParams at its default options zeroes red and green and leaves blue and
  alpha alone.

`--set` drives parameters through `Effect::setParamValue` — the same path the
FFGL wrapper uses — so this covers the parameter plumbing as well as the render.

Beyond one frame at time 0, `ofxprobe` is a test host in its own right —
image inputs and sequences, any time, the Transition and Generator contexts,
keyframes, and `--quirks fusion` for Resolve's Fusion page. See
[06-ofxprobe.md](06-ofxprobe.md).

## Level 3 — bundle loading

```bash
./build/ofxgen generate --dir build/test-plugins --out build/generated
./build/ofxgen verify build/generated/OFX_Gain_Example.bundle
```

`verify` `dlopen`s a generated bundle and calls `plugMain` exactly as a host
would, so the whole load path — self-location, manifest parsing, parameter table
construction, FFGL registration — runs without Resolume.

Verified: correct effect type, a deterministic 4-character ID, and the expected
parameter table (group and page dropped, ranges preserved, children grouped under
the group's label, choice elements present and in the plugin's own order).

### The app takes the same route

`OFX Bridge.app` calls `ofxgen::generate`, the same function the CLI calls, so
Level 3 covers both. Driven end to end against `build/test-plugins`, the app
reported **6 generated, 1 skipped** — the same counts, the same skip reason and
the same bundle names as `ofxgen generate` — and `ofxgen verify` on a bundle the
*app* wrote printed the expected parameter table.

What that does not cover: the app's quarantine clearing. A generated bundle
carries no `com.apple.quarantine`, even when the wrapper template it was copied
from has one, but the case that motivates the code — a downloaded app passing
the flag to every file it writes — needs a downloaded build to reproduce.

## Level 4 — OpenGL

```bash
./build/ffgltest build/generated/OFX_Invert_Example.bundle
./build/ffgltest build/generated/OFX_Gain_Example.bundle 0=0.5
```

`ffgltest` creates an offscreen CGL context at OpenGL 4.1 core — matching what
Resolume uses on macOS — uploads a texture, and calls `FF_INSTANTIATE_GL`,
`FF_SET_PARAMETER` and `FF_PROCESS_OPENGL` in the same sequence a host does.

This is the only way to exercise `ProcessOpenGL` at all, and it earned its keep
immediately: it found that `CFFGLPlugin::InitGL` dereferences its viewport
argument unconditionally, which the wrapper was passing as null.

Verified: texture readback, OFX render, upload and blit into the host FBO all
work, and parameters reach the plugin through the FFGL interface.

### Orientation

```bash
./build/ffgltest build/generated/OFX_Invert_Example.bundle --demo docs/demo-invert.png
```

The demo images are written straight out of the plugin's framebuffer. The grey
wedge along the bottom of the test pattern stays along the bottom on both sides,
which confirms empirically that no vertical flip is introduced: OFX's bottom-up
image convention and FFGL's bottom-left texture origin agree, so the code applies
no correction.

## Level 5 — the OpenGL render path

```bash
./build/ffgltest build/generated/OFX_OpenGL_Example.bundle --legacy-gl
```

Verified: the plugin advertises OFX OpenGL render, the manifest records it, the
wrapper takes the GL path, `clipLoadTexture` returns valid texture ids and
targets for both the source and output clips, and the plugin's drawing lands in
the host framebuffer — with no pixel crossing to the CPU.

`--legacy-gl` is required *for this plugin*, not by the path: the OpenFX example
draws with immediate mode, which is illegal in the core profile Resolume uses.
In a 4.1 core context the same code produces `GL_INVALID_OPERATION` and a black
frame. See [04-gpu-acceleration.md](04-gpu-acceleration.md).

There is **no core-profile OFX GL plugin to test against**, so the path is proven
against an immediate-mode plugin in a legacy context, and unproven in the profile
Resolume actually runs.

## Level 6 — the Metal render path

```bash
./build/ffgltest build/generated/Metal_Gain_Example.bundle 0=0.5
```

Verified: gain at 0.5 halves every channel including alpha
(`128,128,128,255` → `64,64,64,127`), at 2.0 saturates, and at its default of 1.0
is bit-exact identity — which rules out the blit-through case that would
otherwise look like success. The demo image is visually identical to the CPU
gain, confirming channel order survives the BGRA IOSurface round trip, which a
uniform gain alone would hide.

The test plugin is GPU-only by design: it returns `kOfxStatErrImageFormat` if the
host has not set `kOfxImageEffectPropMetalEnabled`, so a host that quietly falls
back to CPU fails the test rather than passing it.

## Level 7 — the OpenCL render path

```bash
./build/ffgltest build/generated/OpenCL_Gain_Example.bundle 0=0.5 --expect-centre 64,64,64,127
```

Verified: gain 0.5 halves every channel including alpha, and 1.0 is bit-exact
identity, ruling out a blit-through. GPU-only test plugin, as with Metal.

## CUDA is not verified at all

There is no NVIDIA GPU here, so the CUDA path has never been compiled against the
toolkit or executed, and no CUDA test plugin exists because none could be run.
Detection works; the bridge does not exist. See
[04-gpu-acceleration.md](04-gpu-acceleration.md).

## Performance

```bash
./build/ffgltest <bundle> --size 3840x2160 --bench 60
OFXBRIDGE_TIMING=1 ./build/ffgltest <bundle> --size 1920x1080
```

Measured on an M4 Max, pipelined:

| | CPU | Metal | OpenCL |
|---|---|---|---|
| 1080p | 2.22 ms | 0.42 ms | 0.53 ms |
| 4K | 2.95 ms | 0.64 ms | 1.07 ms |

On the CPU path the transfer costs ~2.2 ms at both resolutions — latency-bound
rather than bandwidth-bound, because memory is unified.

## What CI does and does not cover

The release workflow runs the introspection, CPU render, generation and bundle
checks on every tag, and asserts actual pixel values rather than exit codes — a
black frame fails.

It **cannot** verify the GPU paths. GitHub's hosted macOS runners report
`Apple Software Renderer` and have no GPU, and IOSurface-backed GL/Metal sharing
cannot work there. `ffgltest --require-gpu` exits 3 in that case and CI skips
with a notice.

That was found the hard way: the first Metal CI run reported success while
producing an entirely black frame, because the check only looked at the exit
code. Both the assertion and the explicit skip exist because of it.

**So every GPU result in this document comes from a real M4 Max, not from CI.**

## Windows

Windows runs the same self-test, from a corpus built by
`scripts/build-test-plugins.ps1` (the counterpart of the shell script; edit
both). Run on an ARM64 Windows 11 guest building x64, and on `windows-latest` in
CI:

| | result |
|---|---|
| introspection | 5 plugins found, Custom declined for context — the same verdict as macOS |
| CPU render | Invert produces exact complements; Gain at `scale=0.5` takes 128 to 64 — the same numbers as macOS |
| generation | `.dll` plus sidecar manifest per plugin |
| bundle loading | `ofxgen verify` LoadLibrary's a generated plugin and reads back the same unique id and parameter table macOS produces |
| wrap-ffgl | writes `Contents\Win64`, and our own OFX host then discovers and describes the wrapped plugin |
| GL render | **not run** — see below |
| Metal / OpenCL / CUDA | not advertised in this build, so plugins offering them are declined at describe time rather than failing mid-render |

Two things had to be fixed before any of that could work, and both failed
silently rather than loudly:

- The wrapped bundle put its binary in `Contents/MacOS` on every platform. Only
  a macOS host falls back to that directory, so a Windows bundle was not broken,
  it was invisible — a host scan found nothing and reported nothing.
- The shell was built with vcpkg's default dynamic triplet, leaving it importing
  `glew32.dll`, which is on no ordinary machine and was in no archive. Measured
  with `dumpbin /dependents`, now asserted in CI.

The `ofxprobe --render` numbers matching macOS digit for digit is the useful
part: the host, the parameter plumbing and the render action are one
implementation, and it now demonstrably behaves the same under MSVC.

## What is *not* verified

- **Resolume itself has only been tried by hand, on a Mac.** Generated bundles
  were run inside Resolume on real content (the author's report, 2026-08-02, at
  v0.5.1); nothing has run there on Windows. Every GL test uses our own offscreen
  context, so Resolume's real texture sizes (it may hand over a padded hardware
  texture larger than the image), its premultiplication behaviour, its resize
  behaviour and its parameter UI rendering are all unconfirmed by any test.
- **Premultiplication is asserted, not measured.** The host tells plugins the
  input is premultiplied RGBA because that is what Resolume is documented to use.
  Nothing has checked it against real Resolume output.
- **No commercial plugin has been tried**, only the OpenFX examples. Real-world
  plugins are larger, more likely to be GPU-only, and more likely to refuse an
  unrecognised host.
- **The GL path in a core profile.** Proven only under `--legacy-gl`, because the
  one available GL-render plugin uses immediate mode.
- **A residual `GL_INVALID_OPERATION` in the legacy path**, most likely our own
  FBO calls wanting the `EXT` entry points under GL 2.1. It does not affect the
  core-profile path that ships.
- **The GL render path on Windows, on a GPU.** CI cannot run it: a hosted runner
  has no OpenGL 4.1 core driver, and a headless session 0 has no desktop for WGL,
  so `ffgltest` exits 3 and says which of the two it hit, rather than reporting a
  pass. On 2026-11-28 it ran for the first time, on win-lab (an x64 QEMU VM, no GPU) in its
  interactive session, with the Mesa llvmpipe `opengl32.dll` that Resolume Arena ships
  copied beside `ffgltest.exe`: 0.10.1's `ffgltest --reinstance` on a wrapped Porthole
  (Porthole 1.0.7's Windows OFX build) gave the same pixels as on macOS, and Arena
  7.27.1 loaded the wrapped `Porthole.dll`, rendered it and took its Preset choice by
  REST through nine instances without a crash. That is software GL on one VM, not a
  GPU driver. CI still cannot run it.
- **Linux, entirely.** Only the FFGL->OFX shell is built there and nothing has
  been run.
- **CUDA, entirely.** Written from the specification, never compiled, never run.
- **The GPU paths on any machine but the author's.** CI cannot run them, so
  there is exactly one data point of hardware.
- **No sustained run.** Nothing has been left running long enough to surface a
  leak in the per-resize instance rebuild.

## Known limitation

`createEffect` loads every OFX bundle in the target bundle's directory, not just
the one it needs, because HostSupport's `addFileToPath` is directory-scoped. In a
live video process that is wasteful, and lets an unrelated broken plugin
misbehave during a show. Fixing it properly needs a bundle-scoped load path in
HostSupport.
