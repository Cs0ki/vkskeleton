#!/usr/bin/env bash
# Build build/vkskeleton.so (32-bit, for Sven Co-op's 32-bit engine).
#
# The build auto-detects 32-bit libc/libm/libX11 by checking the ELF class of
# the usual multilib directories, so it works on Arch/CachyOS (/usr/lib32),
# Debian/Ubuntu (/usr/lib/i386-linux-gnu), Fedora/openSUSE (/usr/lib) and with
# custom sysroots.  See README.md for per-distro package names.
#
# Needs: a C compiler with -m32 support, python3, Vulkan and X11 headers.
# Optional: spirv-val (spirv-tools) validates the generated SPIR-V.
# No shader compiler is needed: tools/gen_shaders.py emits SPIR-V directly.
#
# Overrides: CC, PYTHON, CFLAGS, LDFLAGS, VKSKELETON_LIBDIR (colon-separated).
set -euo pipefail
cd "$(dirname "$0")"

PYTHON="${PYTHON:-python3}"
CC="${CC:-gcc}"

fail() {
    printf 'build.sh: %s\n' "$*" >&2
    exit 1
}

command -v "$PYTHON" >/dev/null 2>&1 || fail "python3 not found (set PYTHON=...)"
command -v "$CC" >/dev/null 2>&1 || fail "C compiler not found (set CC=...)"

mkdir -p build
rm -f build/*.o build/vkskeleton.so

"$PYTHON" tools/gen_shaders.py src/shaders_spirv.h

if command -v spirv-val >/dev/null 2>&1; then
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT
    "$PYTHON" - "$tmp" <<'PY'
import re
import sys
from pathlib import Path

text = Path("src/shaders_spirv.h").read_text()
for name in ("vk_vertex_spirv", "vk_fragment_spirv", "vk_skin_vertex_spirv"):
    body = re.search(r"static const uint32_t " + name + r"\[\] = \{(.*?)\};",
                     text, re.S).group(1)
    words = [int(w, 16) for w in re.findall(r"0x[0-9a-fA-F]+", body)]
    Path(sys.argv[1], name + ".spv").write_bytes(
        b"".join(w.to_bytes(4, "little") for w in words))
PY
    spirv-val --target-env vulkan1.0 "$tmp/vk_vertex_spirv.spv"
    spirv-val --target-env vulkan1.0 "$tmp/vk_fragment_spirv.spv"
    spirv-val --target-env vulkan1.0 "$tmp/vk_skin_vertex_spirv.spv"
    echo "SPIR-V validation: OK"
else
    echo "SPIR-V validation: skipped (spirv-val not installed)"
fi

if ! printf 'int main(void){return 0;}\n' \
        | "$CC" -m32 -x c -c -o /dev/null - >/dev/null 2>&1; then
    fail "$CC cannot compile -m32; install 32-bit multilib headers/libs"
fi

libs="$(CC="$CC" "$PYTHON" tools/find_32bit_libs.py)" || exit 1
mapfile -t LIBS <<< "$libs"
[[ ${#LIBS[@]} -eq 3 ]] || fail "could not resolve the 32-bit runtime libraries"

# src/compat holds minimal 32-bit glibc header shims.  It must stay before
# the system include dirs so, for example, its bits/wordsize.h wins.
INCLUDES=(-Isrc -Isrc/compat)
SYS_INCLUDES=()
have_vulkan=0
have_x11=0
for d in /usr/include/x86_64-linux-gnu /usr/include/i386-linux-gnu \
         /usr/local/include /usr/include; do
    [[ -d "$d" ]] || continue
    SYS_INCLUDES+=("-I$d")
    [[ -f "$d/vulkan/vulkan.h" ]] && have_vulkan=1
    [[ -f "$d/X11/Xlib.h" ]] && have_x11=1
done
INCLUDES+=("${SYS_INCLUDES[@]}")
if (( !have_vulkan || !have_x11 )); then
    fail "missing Vulkan or X11 headers; see README.md for distro packages"
fi

# SSE2 avoids the x87 float copies that dominated the old per-vertex path.
# -mfpmath=sse is GCC-specific; clang enables the same codegen with -msse2.
# -fvisibility=hidden keeps internal cross-TU symbols out of .dynsym so
# LD_PRELOAD cannot accidentally interpose game/driver symbols.
FLAGS=(-m32 -O3 -fPIC -fvisibility=hidden -fno-stack-protector -Wall -Wextra -Wno-missing-braces)
if "$CC" --version 2>/dev/null | head -n 1 | grep -qi clang; then
    FLAGS+=(-msse2)
else
    FLAGS+=(-msse2 -mfpmath=sse)
fi
read -r -a USER_CFLAGS <<< "${CFLAGS:-}"
read -r -a USER_LDFLAGS <<< "${LDFLAGS:-}"

SRCS=(
    src/vkskeleton.c
    src/vk_linux.c
    src/vk_math.c
    src/vk_vulkan.c
    src/vk_texture.c
    src/vk_pipeline.c
    src/vk_frame.c
    src/vk_batch.c
    src/vk_gl_draw.c
    src/vk_gl_state.c
    src/vk_freecam.c
    src/vk_studio.c
    src/vk_profile.c
)
OBJS=()
for src in "${SRCS[@]}"; do
    obj="build/$(basename "${src%.c}").o"
    "$CC" "${FLAGS[@]}" "${INCLUDES[@]}" "${USER_CFLAGS[@]}" -c "$src" -o "$obj"
    OBJS+=("$obj")
done

# -nostdlib: the versioned 32-bit libraries above provide everything, so no
# 32-bit -dev symlinks are required.  -z defs catches missing symbols here
# instead of at LD_PRELOAD time.
"$CC" -m32 -nostdlib -shared -Wl,-z,defs "${USER_LDFLAGS[@]}" \
    -o build/vkskeleton.so "${OBJS[@]}" "${LIBS[@]}"

printf 'linked against: %s\n' "${LIBS[*]}"
echo "built: $(pwd)/build/vkskeleton.so"
