#!/usr/bin/env python3
"""Locate the 32-bit runtime libraries needed by the -m32 build.

Prints three absolute paths on stdout, one per line:

    libc.so.6
    libm.so.6
    libX11.so.6

The search order is VKSKELETON_LIBDIR, LIBDIR, the directory reported by
"$CC -m32 -print-file-name=libc.so", ldconfig's i386 entries, then the usual
Arch/Debian/Fedora/openSUSE multilib directories.  A candidate is only used
when it is really an ELF32 object, so 64-bit library directories are skipped.

We link directly against the versioned .so files rather than using -l so the
build does not depend on 32-bit *development* symlinks being installed.
"""
import os
import subprocess
import sys

LIBS = ("libc.so.6", "libm.so.6", "libX11.so.6")

HINTS = """\
Install 32-bit multilib support and the Vulkan/X11 headers. Examples:

  Arch / CachyOS:
    sudo pacman -S base-devel vulkan-headers lib32-glibc lib32-gcc-libs \\
        lib32-libx11 lib32-vulkan-icd-loader

  Debian / Ubuntu:
    sudo dpkg --add-architecture i386
    sudo apt install build-essential gcc-multilib python3 \\
        libvulkan-dev:i386 libx11-dev:i386

  Fedora:
    sudo dnf install gcc python3 vulkan-headers vulkan-loader-devel.i686 \\
        glibc-devel.i686 libX11-devel.i686

  openSUSE:
    sudo zypper install gcc python3 vulkan-devel glibc-devel-32bit \\
        libX11-devel-32bit

Override the search path with VKSKELETON_LIBDIR=/path1:/path2 ./build.sh
"""


def is_elf32(path):
    try:
        with open(path, "rb") as f:
            header = f.read(5)
    except OSError:
        return False
    return header[:4] == b"\x7fELF" and header[4] == 1


def add(candidates, path):
    if not path:
        return
    path = os.path.abspath(path)
    if path not in candidates:
        candidates.append(path)


def compiler_libdir():
    cc = os.environ.get("CC", "gcc")
    try:
        result = subprocess.run(
            [cc, "-m32", "-print-file-name=libc.so"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            universal_newlines=True, timeout=5, check=False)
    except (OSError, subprocess.SubprocessError):
        return None
    path = result.stdout.strip()
    if not path or path == "libc.so":
        return None
    return os.path.dirname(path)


def ldconfig_dirs():
    try:
        result = subprocess.run(
            ["ldconfig", "-p"], stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, universal_newlines=True,
            timeout=5, check=False)
    except (OSError, subprocess.SubprocessError):
        return
    for line in result.stdout.splitlines():
        if "=>" not in line:
            continue
        if not any(name in line for name in LIBS):
            continue
        yield os.path.dirname(line.split("=>", 1)[1].strip())


def search_dirs():
    candidates = []
    for var in ("VKSKELETON_LIBDIR", "LIBDIR"):
        value = os.environ.get(var, "")
        for path in value.split(os.pathsep):
            add(candidates, path)
    add(candidates, compiler_libdir())
    for path in ldconfig_dirs():
        add(candidates, path)
    for path in (
            "/usr/lib32", "/lib32",
            "/usr/lib/i386-linux-gnu", "/lib/i386-linux-gnu",
            "/usr/lib/i386-linux-gnu/i686/cmov",
            "/usr/lib", "/lib", "/usr/local/lib", "/usr/lib64"):
        add(candidates, path)
    return candidates


def main():
    dirs = search_dirs()
    found = []
    missing = []
    for name in LIBS:
        path = None
        for directory in dirs:
            candidate = os.path.join(directory, name)
            if is_elf32(candidate):
                path = candidate
                break
        if path:
            found.append(path)
        else:
            missing.append(name)
    if missing:
        sys.stderr.write(
            "vkskeleton: cannot find 32-bit runtime library: " +
            ", ".join(missing) + "\n\n" + HINTS)
        return 1
    for path in found:
        print(path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
