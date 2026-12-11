#!/usr/bin/env python3
"""Export the committed Linux host and the exact upstream source it compiles."""
import argparse
import gzip
import io
from pathlib import Path, PurePosixPath
import re
import subprocess
import tarfile


def git(root, *args):
    return subprocess.check_output(["git", "-C", str(root), "-c",
                                    "core.autocrlf=false", "-c", "core.eol=lf", *args])


def gitlink(root, revision, path):
    entry = git(root, "ls-tree", revision, "--", path).decode().strip()
    match = re.fullmatch(r"160000 commit ([0-9a-f]{40})\t" + re.escape(path), entry)
    if not match:
        raise ValueError(f"Missing pinned gitlink: {path}")
    return match.group(1)


def export(root, destination, name="obs-ffgl", revision="HEAD"):
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", name):
        raise ValueError("Invalid archive root")
    root = Path(root).resolve(strict=True)
    revision = git(root, "rev-parse", revision + "^{commit}").decode().strip()
    oxbow = root / "third_party/oxbow"
    ffgl = oxbow / "third_party/ffgl"
    oxrev = gitlink(root, revision, "third_party/oxbow")
    ffrev = gitlink(oxbow, oxrev, "third_party/ffgl")
    for repo, pin in ((oxbow, oxrev), (ffgl, ffrev)):
        if git(repo, "rev-parse", "HEAD").decode().strip() != pin:
            raise ValueError(f"Checkout differs from pinned revision: {repo}")
        if git(repo, "status", "--porcelain", "--untracked-files=no"):
            raise ValueError(f"Tracked dependency modifications: {repo}")
    # Only the Oxbow host/core used by this module, not its independent
    # app, proprietary NDI headers, or the SDK's unrelated prebuilt libraries.
    selections = (
        (root, revision, "", (".",)),
        (oxbow, oxrev, "third_party/oxbow/", (
            "LICENSE", "ATTRIBUTIONS.md", "src/ffgl", "src/core/dylib.cpp", "src/core/dylib.h", "src/gl/gl_headers.h")),
        (ffgl, ffrev, "third_party/oxbow/third_party/ffgl/", (
            "LICENSE.md", "source/lib", "source/plugins/Gradients", "source/plugins/AddSubtract",
            "deps/glew-2.1.0/include", "deps/glew-2.1.0/LICENSE.txt")),
    )
    members = {}
    for repo, pin, prefix, paths in selections:
        raw = git(repo, "archive", "--format=tar", pin, "--", *paths)
        with tarfile.open(fileobj=io.BytesIO(raw)) as source:
            for item in source:
                if item.isdir():
                    continue
                path = PurePosixPath(item.name)
                if not item.isfile() or path.is_absolute() or ".." in path.parts:
                    raise ValueError(f"Unexpected source member: {item.name}")
                key = name + "/" + prefix + str(path)
                if key in members:
                    raise ValueError(f"Duplicate source member: {key}")
                members[key] = (source.extractfile(item).read(), 0o755 if item.mode & 0o111 else 0o644)
    provenance = (f"obs-ffgl {revision}\noxbow {oxrev}\nFFGL SDK {ffrev}\n").encode()
    members[name + "/SOURCE-REVISIONS.txt"] = (provenance, 0o644)
    with Path(destination).open("xb") as output:
        with gzip.GzipFile(filename="", fileobj=output, mode="wb", mtime=0) as gz:
            with tarfile.open(fileobj=gz, mode="w|", format=tarfile.GNU_FORMAT) as tar:
                for path, (data, mode) in sorted(members.items()):
                    info = tarfile.TarInfo(path)
                    info.size = len(data)
                    info.mode = mode
                    info.mtime = 0
                    tar.addfile(info, io.BytesIO(data))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--name", default="obs-ffgl")
    args = parser.parse_args()
    export(args.root, args.destination, args.name)
