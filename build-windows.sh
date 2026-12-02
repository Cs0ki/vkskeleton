#!/usr/bin/env bash
# Cross-build build/vkskeleton.dll: the vkskeleton renderer as a MetaHookSv
# plugin (Windows x86, IPluginsV4 / "METAHOOK_PLUGIN_API_VERSION004").
#
# The Linux renderer is untouched: this script compiles the same renderer
# core (src/vkskeleton.c) with VKSKELETON_WINDOWS plus the MetaHook adapter
# (src/metahook_plugin.cpp).  Runtime behaviour under MetaHookSv is not
# verified by this build; see docs/WINDOWS.md.
#
# Needs: i686-w64-mingw32-gcc/g++ (or set WINCC/WINCXX), python3, Vulkan
# headers. Overrides: WINCC, WINCXX, PYTHON, WIN_CFLAGS, WIN_LDFLAGS,
# VULKAN_INCLUDE (directory containing vulkan/vulkan.h).
set -euo pipefail
cd "$(dirname "$0")"

PYTHON="${PYTHON:-python3}"
WINCC="${WINCC:-i686-w64-mingw32-gcc}"
WINCXX="${WINCXX:-i686-w64-mingw32-g++}"
VULKAN_INCLUDE="${VULKAN_INCLUDE:-/usr/include}"

fail() { printf 'build-windows.sh: %s\n' "$*" >&2; exit 1; }

command -v "$PYTHON" >/dev/null 2>&1 || fail "python3 not found"
command -v "$WINCC" >/dev/null 2>&1 || fail "$WINCC not found (set WINCC=...)"
command -v "$WINCXX" >/dev/null 2>&1 || fail "$WINCXX not found (set WINCXX=...)"
[[ -f "$VULKAN_INCLUDE/vulkan/vulkan.h" ]] ||
    fail "no vulkan/vulkan.h under $VULKAN_INCLUDE (set VULKAN_INCLUDE=...)"
[[ -f "$VULKAN_INCLUDE/vulkan/vulkan_win32.h" ]] ||
    fail "no vulkan/vulkan_win32.h under $VULKAN_INCLUDE"

mkdir -p build
rm -f build/vkskeleton.dll build/vkskeleton-win.o build/metahook_plugin.o

"$PYTHON" tools/gen_shaders.py src/shaders_spirv.h

# MinGW's own sysroot must not see glibc's headers (time_t conflicts), so
# stage only the Vulkan headers in a private include directory.
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/include/vulkan"
cp -a "$VULKAN_INCLUDE/vulkan/." "$tmp/include/vulkan/"
# Recent Vulkan headers include ../vk_video/vulkan_video_codec_*.h
if [[ -d "$VULKAN_INCLUDE/vk_video" ]]; then
    cp -a "$VULKAN_INCLUDE/vk_video" "$tmp/include/"
fi

INCLUDES=(-Isrc "-I$tmp/include")
FLAGS=(-O2 -fno-stack-protector -Wall -Wno-attributes -Wno-missing-braces -DVKSKELETON_WINDOWS)
read -r -a USER_CFLAGS <<< "${WIN_CFLAGS:-}"
read -r -a USER_LDFLAGS <<< "${WIN_LDFLAGS:-}"

"$WINCC" "${FLAGS[@]}" "${INCLUDES[@]}" "${USER_CFLAGS[@]}" \
    -c src/vkskeleton.c -o build/vkskeleton-win.o
"$WINCXX" "${FLAGS[@]}" "${INCLUDES[@]}" "${USER_CFLAGS[@]}" \
    -c src/metahook_plugin.cpp -o build/metahook_plugin.o

"$WINCXX" -shared -static-libgcc -static-libstdc++ \
    -Wl,--no-undefined "${USER_LDFLAGS[@]}" \
    -o build/vkskeleton.dll build/vkskeleton-win.o build/metahook_plugin.o \
    -lopengl32 -lgdi32 -luser32 -lkernel32 \
    -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic

nm_tool="${WINCC%gcc}nm"
if command -v "$nm_tool" >/dev/null 2>&1; then
    "$nm_tool" build/vkskeleton.dll | grep -E ' T _?CreateInterface' ||
        fail "CreateInterface was not exported"
fi
echo "built: $(pwd)/build/vkskeleton.dll"
