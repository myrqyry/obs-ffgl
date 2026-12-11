# Linux source and binary packages

The Linux module is distributed as a combined work with libobs under the
GPL-2.0-or-later terms; the project's own source remains under the original
MIT license. Preserve LICENSE, COPYING-GPL-2.0, and all upstream notices.
The source exporter includes committed host code, the build-time Oxbow
patch, the required upstream Oxbow host/core and FFGL SDK sources at their
recorded gitlinks, and SDK test examples. Unrelated Oxbow transports and
SDK precompiled libraries are omitted. SOURCE-REVISIONS.txt records the
exact revisions. Macroblock is a separately built, optional test fixture
and not part of the shipped host module.

For a source package extracted to obs-ffgl/, the dependency sources are
already present; no Git checkout or submodule downloads are needed.
Use matching OBS 32.2 development/runtime libraries, libGL and GLEW
development packages, CMake >= 3.21, a C++17 compiler, and patch.
On Ubuntu 24.04 the ordinary build dependencies include build-essential,
cmake, libglew-dev, libgl-dev, libopengl-dev, libsimde-dev and patch;
install matching OBS development files separately.

    cmake -S obs-ffgl -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build --parallel 2
    cmake --install build --prefix "$HOME/.config/obs-studio/plugins/obs-ffgl"

For the SDK regression test, additionally install xvfb and xauth, then
configure with -DOBS_FFGL_LINUX_TESTS=ON and run ctest --test-dir build.
To exercise real audio and benchmark checks, supply the independently
built Macroblock fixture via OBS_FFGL_MACROBLOCK_FIXTURE as described in
linux-qualification.md. The source archive can build without that fixture.
The matching OBS upstream source is https://github.com/obsproject/obs-studio
(tag 32.2.0 for the shared CI target). System-library packaging and public
distribution requirements must still be reviewed before a public release.
