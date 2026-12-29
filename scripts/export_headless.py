"""Export a standalone headless source tree from local Git clones.

Use --deps for the directory of named library clones in cmake/headless/inputs.txt.
The host and library submodules listed below must be available at their gitlinks.
The output is a new directory, ready for the usual sim-only CMake build.
"""
import argparse
import io
import os
from pathlib import Path
import subprocess
import tarfile


def git(repo, *args):
    return subprocess.check_output(["git", "-c", "core.autocrlf=false", "-C", repo, *args])


def export(repo, rev, dest):
    commit = git(repo, "rev-parse", "--verify", rev + "^{commit}").decode().strip()
    print(commit, dest.name)
    with tarfile.open(fileobj=io.BytesIO(git(repo, "archive", "--format=tar", commit))) as archive:
        for member in archive:
            if member.isfile():
                archive.extract(member, dest, filter="data")


def submodule(parent, rev, path, dest):
    commit = git(parent, "rev-parse", rev + ":" + path).decode().strip()
    export(parent / path, commit, dest / path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--deps", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--ck2", type=Path, help="Separate CK2 clone")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    out = args.out.resolve()
    out.mkdir(parents=True)
    export(root, "HEAD", out)
    for name in ("asio", "parallel-hashmap", "picojson", "replxx", "ya_getopt", "zstd"):
        submodule(root, "HEAD", "submodule/" + name, out)

    recipe = out / "cmake/headless"
    for line in (recipe / "inputs.txt").read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        name, rev, path = line.split()
        repo = args.ck2 if name == "CK2" and args.ck2 else args.deps / name
        dest = out / "submodule/Ballanced" / path
        export(repo, rev, dest)
        for child in {"VxMath": ("deps/stb", "deps/simde", "deps/libx87"),
                      "CK2": ("deps/miniz",), "BuildingBlocks": ("3DTrans/qhull",)}.get(name, ()):
            submodule(repo, rev, child, dest)

    for patch in sorted(recipe.glob("*.diff")):
        subprocess.run(["git", "apply", "--ignore-space-change", patch], check=True, cwd=out,
                       env=dict(os.environ, GIT_CEILING_DIRECTORIES=str(out.parent)))


if __name__ == "__main__":
    main()
