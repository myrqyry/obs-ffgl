# Experimental Linux port

Local development branch of Stoatworks Labs obs-ffgl, upstream commit
3a70921ad82ae2cc435999d4ceaecd7d0ae07d02. Oxbow and the Resolume FFGL SDK
remain the upstream-pinned submodules (9cd5064117340b1971545bd2ed7b10147e3766b4
and b1afaf9399ff4ed75ff42611ce99db68a124869b). Their MIT and BSD-3-Clause
notices remain intact; combined binaries linking libobs are GPL-covered.

Linux uses the installed libobs CMake package, OpenGL and GLEW. Install
matching development packages through the distribution or use explicit
CMake dependency locations. No macOS bootstrap is required.

```sh
git submodule update --init --recursive
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DOBS_FFGL_LINUX_TESTS=ON
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

The opt-in test requires xvfb-run and xauth, builds two unchanged Resolume
SDK example modules, opens this module in actual libobs, discovers the
generator, captures its 64x64 output, then attaches AddSubtract with an
explicit red-channel setting. The gradient and all 4,096 transformed
pixels must match independently calculated expected colors within 2 codes.
The test does not install any modules or change the live OBS profile.
For hardware testing run ffgl-linux-probe with the same arguments shown by
ctest -N -V, outside Xvfb with a suitable display and isolated configuration.

Linux finds .so guests in OBS_FFGL_PATH, its module config plugins directory,
and ~/.local/share/FreeFrame. Only use trusted native guest binaries:
loading them runs native code in the OBS process.

## Verified 2026-12-10

- Linux Mint 22.3 x86_64, libobs headers 32.2.0.
- Original configuration failed with the macOS-only header bootstrap.
- Initial Linux module load failed because GLEW could not initialize GLX
  under an EGL context. Accept only the specific no-GLX-display result
  when core GL 3.3 entry points have initialized.
- Initial actual pixel comparison: 64/4096 matched. FFGL directly samples
  an OBS native texture name; GS_RGBA was sRGB-backed and decoded the input.
  GS_RGBA_UNORM avoids that automatic decode at the guest boundary.
- Final opt-in CTest: 1/1 passed; independent NVIDIA RTX 2070 SUPER run:
  catalog=1 gradient=1 pixels=4096 effect_correct=4096 changed=4096.
- Qualification used the SDK's bundled GLEW 2.1.0 headers and the local
  GLEW 2.2 shared runtime as an explicit CMake override; normal matching
  development headers are preferred for release qualification.

Not qualified: arbitrary guest compatibility, alpha/HDR, resize/reload,
multi-instance concurrency, full GL state restoration, render-thread
loading/locking, performance, actual OBS UI, audio buffers, Windows D3D11,
or regression testing on macOS. Do not distribute or install as a stable
release. Existing source and effect IDs are unchanged.

## Lifecycle and real third-party effect follow-up

The initial test did not cover multiple instance lifecycle operations.
The expanded regression checks an in-place brightness update, a second
independent generator, 64x64 to 96x48 resize, a missing-library bypass,
and switching back to the original effect with settings retained.
It reproduced GL_INVALID_OPERATION and second-instance output corruption
before guarding FFGL InitGL and DeInitGL; all five checks now pass on
Mesa llvmpipe and the RTX 2070 SUPER.

An optional fifth argument to ffgl-linux-probe is the path to a compiled
Stoatworks Macroblock FFGL module. The real unmodified source was built
from upstream d62de1dadccf87c88b42b046453b069c99947360, with its pinned FFGL
SDK, BUILD_OFX=OFF, MACROBLOCK_BUILD_TOOLS=OFF and PIC enabled. The guest
was compiled on Linux; no macOS or Windows binary is used. With two
full-frame subsampling controls at maximum, the probe verifies dry
identity, nonblack opaque spatially constant wet output and all 4096
pixels changed. Both software and NVIDIA passed. This is not an
independent numerical validation of Macroblock's full DSP, nor a test
of its audio path. The build emitted two upstream ignored-return-value
warnings. The optional external guest is not fetched by default CTest.

The original unqualified items above remain except the tested lifecycle
cases and the single opaque SDR Macroblock case. This does not establish
thread safety for simultaneous property edits or all GL state restoration.

## Transparent SDR filter and GL-state follow-up

The real SDK Gradient example produces straight-alpha colors and AddSubtract
expects/returns premultiplied effect pixels. At half opacity, the old host
returned premultiplied values to OBS's straight-alpha composition path:
Mesa sample (126,255,129,128) became (63,128,65,128) at neutral settings.
Use libobs DrawAlphaDivide for effect output; retain Draw for the tested
generator path. The new regression tests neutral and adjusted color at
half opacity, compositing onto a nonblack opaque background, and fully
transparent output without hidden RGB leakage. All 4096 pixels in each
comparison pass within the documented 2-code tolerance on Mesa and NVIDIA.
This is not qualification of arbitrary third-party generator alpha conventions.

A direct GL-context regression also reproduced lost clear color in the
state guard (read framebuffer restoration already passed). Preserve
GL_COLOR_CLEAR_VALUE; bind the guest read framebuffer inside the guard
rather than before it. Both checks now pass on Mesa and NVIDIA.
The optional Macroblock probe and previous lifecycle/opaque pixel tests
remain green on both. CTest 1/1 passes. Logs: alpha-red.log, state-red.log,
alpha-mesa.log and alpha-nvidia.log in the Windows qualification directory.
HDR, linear-light composition, other alpha conventions, exhaustive GL
state coverage and render-thread loading remain unqualified.

## Asynchronous library preparation

Cold native-library open, prototype initialization and metadata probing now run
on a single lazy loader worker. Video updates enqueue a path, and the render
callback checks its ticket's atomically published pointer. While pending or
failed, effects bypass and generators draw nothing. A completed obsolete
ticket cannot replace the current selection. Catalog discovery uses the same
cache/prototype and returns snapshots rather than mutable shared references;
property controls use the selected library's published metadata independently
of graphics instance initialization. Cached prototypes remain resident until
module teardown, and the worker is joined during unload.

Test fixture SlowAddSubtract is the real SDK example with a test-only 750 ms
static initialization delay. Before this change the first render took 753 ms
and did not bypass. After the change it measured 0 ms at millisecond
resolution on both llvmpipe and RTX 2070 SUPER, passed the input through, and
eventually rendered the correct pixels. Switching to an already prepared
effect while the slow load is pending, ignoring stale completion, switching
back, and exposing parameter metadata before render are also tested.
The NVIDIA run additionally passed the external Macroblock probe.
CTest 1/1 passed. Logs: cold-red.log, loader-nvidia.log, CTest LastTest.log.

Limits: the properties catalog can still wait for a slow guest scan; video
updates take a short queue mutex. FFGL InitGL, DeInitGL and ProcessOpenGL
still run on the OBS graphics context and arbitrary guest work there can
stall rendering. An indefinitely hung native library constructor can delay
module shutdown. Failure entries are cached for the process lifetime; no
hot-reload or in-process sandbox is provided. Native modules must be trusted.
HDR, full concurrency/sanitizer coverage, audio buffers, macOS regression
qualification and shared CI/release packaging remain open.

## FFT audio input

FFGL plugins declaring FF_TYPE_BUFFER / FF_USAGE_FFT now expose "Audio
spectrum input": Disabled (default), or OBS output audio track 1 through 6.
A shared capture/analysis worker per selected track receives float mono
48 kHz PCM via libobs's audio_output_connect. The audio callback only copies
into a bounded SPSC ring; a worker calculates a Hann-windowed 4096-sample
radix-2 FFT, with 1024-sample update hop. Peak magnitudes are normalized to
0..1 and grouped into 64 logarithmic bands, 20–250 Hz (8 bins), 250–2500 Hz
(20 bins), 2500–20000 Hz (36 bins), matching Macroblock's low/mid/high
indices. Other declared buffer lengths are aggregated or interpolated.
The render path reads a non-waiting atomic snapshot and writes elements
through FF_SET_PARAMETER_ELEMENT_VALUE. No FFT or PCM allocation occurs
in rendering. Disabled tracks receive zeroes; silence naturally clears
the spectrum. Missing input callbacks expire after 200 ms.

Oxbow remains pinned to its original gitlink. The small host ABI extension
is tracked as patches/oxbow-fft-buffer.patch and applied to a generated
build-directory copy of the canonical upstream host; the submodule is
untouched. This is a portable local qualification patch, not an upstream
merge. A future upstream/fork commit can replace the patch and generated
copy. CMake requires patch at configure time.

The optional real Macroblock test now creates a real libobs audio input,
routes a 120 Hz tone to OBS track 1 and compares rendered frames.
The baseline before audio implementation had zero changed pixels.
After implementation, silence preserves the image and the tone changes
4096/4096 pixels. Track 2 isolates the tone, switching back restores
reactivity, disabling input restores the silent image, and the properties
control exists. Both Mesa and RTX 2070 SUPER pass. Enable the external
CTest via -DOBS_FFGL_MACROBLOCK_FIXTURE=/absolute/path/to/libMacroblock.so.
Local CTest: 2/2 passed, including the independent upstream guest.
NVIDIA log: audio-routing-nvidia.log.

Limits: the 64-band mapping is our documented approximation, not a measured
match for Resolume's FFT levels/spacing. Audio track selection is not an
individual-source selector. Connection/disconnection and worker creation/
join happen in update/destruction, not in video_render; lifecycle changes
can still incur short waits. This test does not establish all guest buffer
conventions, stereo behavior, 44.1 kHz input, performance under load, or
long-duration race/sanitizer coverage. No installation or remote publication.

## Extended-range safety and user installation

FFGL's tested processing path is 8-bit SDR. The filter now advertises
the underlying source's color space and bypasses non-SRGB input or
render contexts rather than silently reducing precision. The isolated
probe registers a real extended-range libobs source with RGBA16F values
(2.0, 0.5, 0.25, 1.0). The previously installed module failed the
byte-identical bypass test; the new module preserves all 32768 bytes
on Mesa and NVIDIA. This does not implement native HDR FFGL processing.
SDR filters can still be composed into an HDR canvas by libobs's own
color-space conversion. Full HDR display, HDR generator behavior and
other high-precision sources are not independently qualified.

The installed user module is under
~/.config/obs-studio/plugins/obs-ffgl; native Macroblock, Gradients and
AddSubtract are under ~/.local/share/FreeFrame. The fork retains upstream
history and uses the aster/linux-qualification branch. No upstream push
or release publication. CTest 2/2 passed and the NVIDIA isolated probe
passed the prior visual, audio, cold-load and extended-range checks.

## NVIDIA OpenGL profiling checkpoint

On the RTX 2070 SUPER (driver 620.73.04), Nsight Systems 2025.1.3
captured the isolated 64x64 qualification workload at commit 1505977,
including the real Macroblock guest and routed tone. All exercised
pixel, extended-range, alpha, lifecycle and audio checks passed under
instrumentation. The optional slow-loader fixture was not enabled.
The local report and SQLite export are preserved under the Windows
qualification directory in profiles/ffgl-qualification.nsys-rep and
profiles/ffgl-qualification.sqlite. No trace data is committed.

OpenGL trace: 2800 API events, 495.810 ms summed duration, median
0.0068 ms, p95 0.0618 ms. eglMakeCurrent accounts for 448.547 ms,
including setup and the probe's own context acquisition; framebuffer
attachment accounts for 19.878 ms. 900 GPU workload events sum to
20.323 ms, median 0.0026 ms, p95 0.0101 ms. These ranges are batched
OpenGL work, not individual frame times. The trace includes setup,
readback, synchronization and idle intervals in a synthetic test,
not a representative broadcast or an isolated plugin overhead
measurement.

Reproduce with the documented NVIDIA hardware probe, prefixing the
probe executable with:

    nsys profile --trace=opengl --sample=none --cpuctxsw=none \
      --opengl-gpu-workload=true -o /path/to/profile

Export using nsys export --type sqlite. OPENGL_API and OPENGL_WORKLOAD
contain start/end timestamps in ns and nameId references to StringIds.
Do not add CUDA solely to accelerate this already-GPU-native path.
CUDA interop requires registering and mapping resources, exclusive
ownership while mapped and synchronization when transferring ownership
back to OpenGL. Reserve that path for demonstrated compute needs.
A representative 1080p/4K warm-frame benchmark with explicit phase
markers and no per-frame readback is the next performance qualification,
alongside the still-unimplemented shared CI caller adapter.

## Warm 1080p and 4K source-chain benchmark

The isolated Linux probe accepts OBS_FFGL_BENCH=smoke, hd or 4k with
the independently built Macroblock argument. It warms eight draws,
then records 120 draws per phase (12 for smoke) paced at 60 Hz.
OpenGL timestamp queries bracket the whole source chain, including
the test render target; results are retrieved only after the phase,
with a bounded availability wait. CPU submission timing excludes
graphics-context acquisition, flush, frame pacing and result retrieval.
A single final wet/dry readback rejects a missing/bypassed or blank
effect. The probe uses a 64x64 libobs canvas with manually rendered
1080p/4K source targets, not a full-size active OBS scene or encoder.

Macroblock settings: chroma H 0.75, luma H 0.65, mix 1.0, audio disabled.
The first weaker preset did not exceed the pixel comparison tolerance
on a smooth HD gradient; the final preset passes at both resolutions.

RTX 2070 SUPER, NVIDIA 620.73.04, 120 draws per phase (ms):

| Target | Chain | CPU p50 | CPU p95 | GPU p50 | GPU p95 | GPU max |
|---|---|---:|---:|---:|---:|---:|
| 1920x1080 | Gradient | 0.0889 | 0.1075 | 0.0680 | 0.0694 | 0.0711 |
| 1920x1080 | Gradient + Macroblock | 0.2368 | 0.3456 | 0.5785 | 0.7227 | 0.7312 |
| 3840x2160 | Gradient | 0.0941 | 0.1335 | 0.2232 | 0.2246 | 0.2601 |
| 3840x2160 | Gradient + Macroblock | 0.2539 | 0.3250 | 1.3450 | 2.0958 | 3.2630 |

Both final output checks passed. Raw logs: bench-hd.log and bench-4k.log
in the Windows qualification directory. CTest now registers the
benchmark smoke test when OBS_FFGL_MACROBLOCK_FIXTURE is set; 3/3 pass.
No hardware-specific performance threshold is enforced by CI.

Shared CI reviewed: its pinned Linux caller adapter can provision the
OBS SDK, run caller-specific tests, stage and inspect the package.
Still needed: the FFGL-specific caller hook, renderer/core-data path
plumbing and verified packaging on that SDK. Do not imply hosted
qualification from the local test.

## Shared OBS CI caller integration

The Linux-only qualification workflow uses the shared obs-plugin-ci
build and artifact verifier at immutable revision
5d0705c4a6a12f7b95bd5084a13100c464356855. It requires all three named
CTest cases, checks out recursive FFGL submodules, builds Macroblock
from d62de1dadccf87c88b42b046453b069c99947360 with SDK
b1afaf9399ff4ed75ff42611ce99db68a124869b, and selects the SDK's
OpenGL renderer and core effect data. The shared engine checks the exact
staged payload, native exports, dependencies, package integrity and
checksum; the caller replays the real visual, HDR-bypass, lifecycle and
audio tests against the independently extracted package.

Local end-to-end caller qualification passed using a clean build with
a dedicated copy of the installed OBS 32.2 headers/libraries/effect data,
the independently built pinned Macroblock fixture and explicit local
GLEW overrides. A direct /usr SDK selection failed correctly because
two libobs CMake configs existed; no system files were changed.
The final caller run (shared-ci-local.uJJ04F on the Windows qualification
drive) passed 3/3 CTests and extracted-archive runtime checks.
Archive SHA-256:
5a44127d64e27616d3dc899e492b633c9865ab47ef883e17df03f6a46bd482ae.
Payload includes the module, locale, project license, Oxbow and FFGL SDK
licenses and attribution. Guests are test-only and not packaged.

This is local caller/packaging evidence, not yet a hosted pinned-SDK
qualification. Hosted artifact uploads are deliberately disabled until
the corresponding-source archive and GPL distribution obligations
are qualified, including recursive upstream source and build instructions.
No stable release, macOS requalification, Windows backend or OBS33
support is implied.

## Final local source/package/install checkpoint

The source-only export at commit 44506aa includes the committed host,
build-time Oxbow patch, exact required Oxbow and FFGL SDK source and
upstream licenses, plus GPL-2.0 text and build instructions. A repeated
export is byte-identical. The archive excludes unrelated Oxbow transports,
precompiled SDK libraries and separately built Macroblock test fixtures.

Extracted the source into a fresh Windows-drive work directory with no
Git checkout, configured and built it using the installed OBS 32.2
development files and explicit local GLEW header/library overrides.
All three CTests passed from this source rebuild. The shared obs-ci
engine packed the staged output, inspected the ELF and OBS exports,
and verified the source archive against the binary payload manifest.
All seven packaged files were installed and compared byte-for-byte.
The installed module then passed the full isolated libobs probe on the
RTX 2070 SUPER, including real installed Gradients, AddSubtract and
Macroblock guests, plus the cold-load test fixture.

Local artifacts and previous-install backup:
  /media/myrqyry/Windows/AI-Storage/obs-ffgl-linux-qualification/source-proof.GQq3Yv

Binary archive:
  plugin-ci/obs-ffgl-linux-x86_64-obs32.2.0-test.tar.gz
  SHA256 03fc0fbd4ba3252c7e1a66a7f2f3b8eb881719cf1c1b9110a575585887e61dc9
Source archive:
  plugin-ci-source/obs-ffgl-source.tar.gz
  SHA256 108751748633c44c49deb40913974239b3690b55be14594860252bba2d292215
Installed module SHA256:
  9555382d60483451709bb44eba5c5f21e7d99f7b5549ef5a7f5cc3a71f9113e9

Evidence is for the local machine's isolated OBS runtime, not live GUI
or full-broadcast testing. Public uploads remain disabled; no hosted
SDK qualification, public release, native HDR processing, or Windows
and macOS requalification is implied. Existing user README edit is
preserved. No push in this local-only pass.

## PR #1 review follow-up

The FFT extension now lives in the Oxbow fork at
21fbaa8a38af3d698fcc6a6cac9d055d0ab857ea, pinned by the submodule gitlink.
The OBS target compiles that host directly. The configure-time patch and
its dependency were removed. Prior patch and source-package notes above
describe historical checkpoints, not the new build.

Generator-as-filter output uses straight alpha for FF_SOURCE; the old
installed module failed the half-opacity generator source/filter
comparison, including background composition. The new module passes.
An extended-range input still bypasses unchanged. SDR on a GS_CS_SRGB_16F
render target previously bypassed; the new output conversion preserves
the effect and applies sRGB-to-linear conversion after alpha division.
The probe also verifies opaque SDR on GS_CS_709_EXTENDED (libobs's
negotiated conversion) against independent linear values within 0.004.
Native HDR guest processing is not implemented.

Audio atomics must be always lock-free on supported architectures;
unsupported architectures fail at compile time rather than hiding a
mutex on the real-time callback. Only the producer advances write_,
and the consumer releases read_ after copying samples: observing a
newer read_ means more slots really have been freed, not a race.
A contested snapshot intentionally retains the last consistent spectrum.
Failed connections log the track. Worker polling is 10ms, below the
21.33ms FFT hop, without callback locking or condition-variable wakes.

Benchmark capability checks include GL timer support, query entry points,
timestamp width and allocated names. Unsupported timing reports
gpu=unavailable; a forced CPU-only CTest exercises that path. A failed
draw or missing/invalid timestamp rejects the entire measurement rather
than silently dropping a sample; failed draws never record CPU/end
timestamps. Late draws reset the pacing deadline rather than burst to
catch up. Output verification requires over 1% RGB differences above
two levels and over 1% nonblack opaque pixels, not a particular green.
Four required CTests passed and the NVIDIA pixel/audio/lifecycle probe
passed. Existing installed binary is unchanged by this PR review pass.
