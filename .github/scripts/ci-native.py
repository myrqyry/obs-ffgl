"""FFGL-specific verification; shared obs-ci owns the SDK and archive."""
import os
import runpy
from pathlib import Path
import subprocess

from native_caller import stage_standard_install
from native_ctest import run, verify
from standard_linux import extract_archive_for_runtime

MODULE = "obs-ffgl"
REQUIRED = ("ffgl-linux-pixels", "ffgl-linux-macroblock-audio",
            "ffgl-linux-benchmark-smoke", "ffgl-linux-benchmark-cpu-only")
MACROBLOCK_REV = "d62de1dadccf87c88b42b046453b069c99947360"
SDK_REV = "b1afaf9399ff4ed75ff42611ce99db68a124869b"


def command(*args, **kwargs):
    subprocess.run(list(map(str, args)), check=True, timeout=180, **kwargs)


def fixture(work):
    local = os.environ.get("OBS_FFGL_LOCAL_MACROBLOCK")
    if local:
        if os.environ.get("GITHUB_ACTIONS") == "true":
            raise ValueError("Local fixture override prohibited on hosted runners")
        path = Path(local).resolve(strict=True)
        if not path.is_file():
            raise ValueError("Missing local fixture")
        return path
    source = work / "macroblock-source"
    build = work / "macroblock-build"
    command("git", "clone", "--no-checkout", "https://github.com/stoatworks-labs/macroblock.git", source)
    command("git", "-C", source, "checkout", "--detach", MACROBLOCK_REV)
    command("git", "-C", source, "submodule", "update", "--init", "--recursive")
    for path, revision in ((source, MACROBLOCK_REV), (source / "external/ffgl", SDK_REV)):
        actual = subprocess.check_output(["git", "-C", str(path), "rev-parse", "HEAD"], text=True).strip()
        if actual != revision:
            raise ValueError(f"Unexpected fixture revision: {actual}")
    command("cmake", "-S", source, "-B", build, "-G", "Ninja",
            "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_OFX=OFF",
            "-DMACROBLOCK_BUILD_TOOLS=OFF", "-DCMAKE_POSITION_INDEPENDENT_CODE=ON")
    command("cmake", "--build", build, "--parallel", "2", "--target", "MacroblockPluginBundle")
    result = build / "libMacroblock.so"
    if not result.is_file():
        raise ValueError("Native Macroblock fixture was not built")
    return result


def configure(root, work, target, version):
    if (target, version) != ("linux-x86_64", "32.2.0"):
        raise ValueError("FFGL qualification currently covers Linux OBS 32.2 only")
    args = ["-DOBS_FFGL_LINUX_TESTS=ON", f"-DOBS_FFGL_MACROBLOCK_FIXTURE={fixture(work)}"]
    for name in ("GLEW_INCLUDE_DIR", "GLEW_SHARED_LIBRARY_RELEASE"):
        value = os.environ.get("OBS_FFGL_LOCAL_" + name)
        if value:
            if os.environ.get("GITHUB_ACTIONS") == "true":
                raise ValueError("Local GLEW override prohibited on hosted runners")
            args.append(f"-D{name}={Path(value).resolve(strict=True)}")
    return args


def test_inventory(root, target, version):
    return REQUIRED


def stage(root, installed, destination, target, version):
    notices = {"COPYING-GPL-2.0": (root / "COPYING-GPL-2.0").read_bytes(),
               "ATTRIBUTIONS.md": (root / "ATTRIBUTIONS.md").read_bytes(),
               "LICENSE-oxbow": (root / "third_party/oxbow/LICENSE").read_bytes(),
               "LICENSE-ffgl-sdk.md": (root / "third_party/oxbow/third_party/ffgl/LICENSE.md").read_bytes()}
    return stage_standard_install(
        installed, destination, MODULE, target, version, (root / "LICENSE").read_bytes(),
        notices=notices, assets={"locale/en-US.ini": (root / "data/locale/en-US.ini").read_bytes()})


def linux_test(root, work, build, binary, prefix, env, minimum, config):
    # Use the selected SDK renderer, not another system libobs-opengl.
    renderers = list(prefix.rglob("libobs-opengl.so"))
    if len(renderers) != 1:
        raise ValueError(f"Expected exactly one SDK OpenGL renderer, got {renderers}")
    data = prefix / "share/obs/libobs"
    if not (data / "default.effect").is_file():
        raise ValueError("Missing SDK core effect data")
    env["OBS_FFGL_TEST_GRAPHICS_MODULE"] = str(renderers[0].resolve(strict=True))
    env["OBS_FFGL_TEST_CORE_DATA"] = str(data.resolve(strict=True)) + "/"
    print("SDK renderer:", env["OBS_FFGL_TEST_GRAPHICS_MODULE"], flush=True)
    evidence = work / "ctest-evidence"
    run(build, evidence, config, minimum, required=REQUIRED, env=env)
    verify(build, evidence, config, minimum)


def verify_archive(root, work, build, archive, version, env):
    binary, data = extract_archive_for_runtime(work, archive, MODULE, version)
    cache = (build / "CMakeCache.txt").read_text()
    fixture_line = next(line for line in cache.splitlines() if line.startswith("OBS_FFGL_MACROBLOCK_FIXTURE:FILEPATH="))
    macroblock = Path(fixture_line.split("=", 1)[1])
    guest_dir = build / "guests"
    home = work / "archive-home"
    home.mkdir()
    env = env.copy()
    env.update(HOME=str(home), XDG_CONFIG_HOME=str(home / "config"),
               XDG_DATA_HOME=str(home / "data"), XDG_CACHE_HOME=str(home / "cache"),
               OBS_FFGL_PATH=os.pathsep.join((str(guest_dir), str(macroblock.parent))),
               OBS_FFGL_SLOW_FIXTURE=str(build / "slow/SlowAddSubtract.so"))
    env.pop("OBS_FFGL_BENCH", None)
    command("xvfb-run", "-a", build / "ffgl-linux-probe", binary, data,
            guest_dir / "Gradients.so", guest_dir / "AddSubtract.so", macroblock, env=env)
    print("Replayed real visual, lifecycle and audio tests against the archived module")


def source_export(root, archive, public_name):
    runpy.run_path(str(root / "scripts/export-linux-source.py"))["export"](root, archive, public_name)
