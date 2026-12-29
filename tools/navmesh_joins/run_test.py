"""Builds and runs the comparison of the joins between walking map squares, before and after connectExtLinks was changed.

  python run_test.py --out <folder for the build> [--mmaps <folder with .mmap and .mmtile files>] [--map 000 ...]

The version before the change comes from git, so no copy of it has to be kept. The spoiled versions show that the
comparison can fail. Without --mmaps only the planted squares are compared. Reads the map files, writes only to --out.
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SOURCE = "dep/recastnavigation/Detour/Source/DetourNavMesh.cpp"
BEFORE = "e7e1d3e"
VCVARS = r"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"

# name: (text of the present version, what it is spoiled to)
SPOILED = {
    "BadOrder": ("polys ? polys[c] : c", "polys ? polys[npolys - 1 - c] : c"),
    "BadFirstEdge": ("bmin,bmax, 0.01f, tile->header->walkableClimb)) continue;",
                     "bmin,bmax, 0.01f, tile->header->walkableClimb)) break;"),
    "BadNoBreak": ("\t\t\t\tn++;\n\t\t\t}\n\t\t\tbreak;\n", "\t\t\t\tn++;\n\t\t\t}\n"),
    "BadMissing": ("\treturn polys;\n}", "\tif (npolys) --npolys;\n\treturn polys;\n}"),
    "BadLayers": ("(target && side != -1)", "(target)"),
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", required=True)
    parser.add_argument("--mmaps")
    parser.add_argument("--map", nargs="*", default=[])
    args = parser.parse_args()
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)

    old = subprocess.run(["git", "-C", ROOT, "show", f"{BEFORE}:{SOURCE}"], check=True, capture_output=True).stdout.decode("ascii")
    with open(os.path.join(ROOT, SOURCE), encoding="ascii") as f:
        now = f.read()
    versions = {"Old": old.replace("\r\n", "\n"), "New": now}
    if versions["Old"] == now:
        sys.exit("the old and the present version are the same: nothing to compare")
    for name, (good, bad) in SPOILED.items():
        if now.count(good) != 1:
            sys.exit(f"{name}: the text to spoil is there {now.count(good)} times, not once")
        versions[name] = now.replace(good, bad)

    files = []
    for name, text in versions.items():
        source = os.path.join(out, f"DetourNavMesh_{name}.cpp")
        with open(source, "w", encoding="ascii") as f:
            f.write(text)
        side = os.path.join(out, f"side_{name}.cpp")
        with open(side, "w", encoding="ascii") as f:
            f.write(f'#define SIDE {name}\n#define DETOUR_SOURCE "{source.replace(os.sep, "/")}"\n#include "mesh_side.inl"\n')
        files.append(side)
    detour = os.path.join(ROOT, "dep", "recastnavigation", "Detour")
    files += [os.path.join(detour, "Source", f) for f in ("DetourNavMeshBuilder.cpp", "DetourCommon.cpp", "DetourAlloc.cpp")]
    files.append(os.path.join(HERE, "test_navmesh_joins.cpp"))

    exe = os.path.join(out, "test_navmesh_joins.exe")
    if os.path.exists(exe):
        os.remove(exe)
    batch = os.path.join(out, "build.bat")
    with open(batch, "w", encoding="ascii") as f:
        f.write(f'@echo off\ncall "{VCVARS}" >nul\ncd /d "{out}"\n'
                f'cl /nologo /std:c++17 /EHsc /O2 /W3 /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /I"{HERE}" /I"{os.path.join(detour, "Include")}" '
                + " ".join(f'"{x}"' for x in files) + " /Fe:test_navmesh_joins.exe\n")
    if subprocess.run(["cmd", "/c", batch]).returncode or not os.path.exists(exe):
        sys.exit("the build failed")

    print("== planted squares", flush=True)
    code = subprocess.run([exe, "planted"]).returncode
    if args.mmaps:
        print(f"== real squares, {args.mmaps}", flush=True)
        code = subprocess.run([exe, "real", args.mmaps] + args.map).returncode or code
    print("RESULT", "FAILED" if code else "ok", flush=True)
    sys.exit(1 if code else 0)


if __name__ == "__main__":
    main()
