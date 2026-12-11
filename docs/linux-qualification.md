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
