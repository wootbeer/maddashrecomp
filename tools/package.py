"""Builds a release and zips it for players.

    python tools/package.py

Needs gen/ (tools/recomp.py) first. Builds into build-release/ with no
console window on Windows and the C runtime linked in, then writes
dist/MadDashRecomp-v<version>-windows-x64.zip (Windows; run it from a Visual
Studio developer shell, like a normal build) or
dist/MadDashRecomp-v<version>-linux-x86_64.tar.gz (Linux and Steam Deck: a
tarball keeps the executable bit, and the binary is stripped; the
unstripped one stays in build-release/ to read crash reports), with the
README, CHANGELOG and the licenses.
"""
import os
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
BUILD = os.path.join(ROOT, "build-release")
DIST = os.path.join(ROOT, "dist")


def run(*cmd):
    print("+", " ".join(cmd), flush=True)
    if subprocess.run(cmd, cwd=ROOT).returncode != 0:
        sys.exit(f"error: {cmd[0]} failed")


GLIBC_MAX = (2, 35)                     # Ubuntu 22.04, as BUILDING.md says


def check_glibc(binary):
    """Print the newest glibc the binary needs; warn past GLIBC_MAX (a build
    on a newer system, say Ubuntu 24.04, needs 2.38 and will not start on
    older ones)."""
    try:
        out = subprocess.run(["objdump", "-T", binary], capture_output=True, text=True).stdout
    except OSError:
        print("WARNING: objdump not found; the glibc the binary needs is not checked")
        return
    found = {tuple(int(x) for x in v.split(".")) for v in re.findall(r"GLIBC_([0-9]+(?:\.[0-9]+)+)", out)}
    if not found:
        print("WARNING: no GLIBC versions found in the binary")
        return
    need = max(found)
    print("needs glibc " + ".".join(map(str, need)))
    if need > GLIBC_MAX:
        print(f"WARNING: newer than glibc {'.'.join(map(str, GLIBC_MAX))}: this build will not start "
              "on older systems; build releases on Ubuntu 22.04 (BUILDING.md)")


def main():
    if not os.path.exists(os.path.join(ROOT, "gen", "recomp_dispatch.c")):
        sys.exit("error: no generated code; run tools/recomp.py on your default.xbe first")
    with open(os.path.join(ROOT, "CMakeLists.txt")) as f:
        version = re.search(r"project\(MadDashRecomp VERSION ([0-9.]+)", f.read()).group(1)

    # RelWithDebInfo: the configuration every test so far ran; the symbols
    # stay in build-release/ (the .pdb), for crash reports.
    run("cmake", "-S", ".", "-B", BUILD, "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=RelWithDebInfo", "-DMDR_RELEASE=ON")
    run("cmake", "--build", BUILD)

    windows = platform.system() == "Windows"
    exe = "MadDashRecomp.exe" if windows else "MadDashRecomp"
    files = [(os.path.join(BUILD, exe), exe)]
    if not windows:                     # symbols left in build-release/
        stripped = os.path.join(BUILD, "MadDashRecomp.stripped")
        shutil.copyfile(files[0][0], stripped)
        run("strip", "--strip-debug", stripped)
        os.chmod(stripped, 0o755)
        check_glibc(stripped)
        files = [(stripped, exe)]
    files += [(os.path.join(ROOT, n), n) for n in ("README.md", "CHANGELOG.md", "COPYING")]
    if not windows:                     # the icon, for a Steam shortcut or a desktop entry
        files.append((os.path.join(ROOT, "icons", "app.png"), "MadDashRecomp.png"))
    files += [(os.path.join(ROOT, "licenses", n), f"licenses/{n}")
              for n in sorted(os.listdir(os.path.join(ROOT, "licenses")))]

    os.makedirs(DIST, exist_ok=True)
    name = f"MadDashRecomp-v{version}-" + ("windows-x64" if windows else f"linux-{platform.machine().lower()}")
    if windows:
        out = os.path.join(DIST, name + ".zip")
        with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
            for src, arc in files:
                z.write(src, arc)
    else:
        out = os.path.join(DIST, name + ".tar.gz")
        with tarfile.open(out, "w:gz") as t:
            for src, arc in files:
                t.add(src, f"{name}/{arc}")
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
