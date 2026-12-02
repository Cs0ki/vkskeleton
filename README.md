# vkskeleton — experimental Vulkan renderer for Sven Co-op

`vkskeleton` replaces Sven Co-op's OpenGL rendering with Vulkan, without
engine source code. On Linux it is a preloaded library (`LD_PRELOAD`) that
intercepts the engine's OpenGL 1.x calls; on Windows it is a plugin for
[MetaHookSv](https://github.com/MetaHookSv/MetaHookSv) using the same renderer
core. In both cases it emulates the fixed-function state the engine uses and
draws the frame with Vulkan on the game's own window.

See [docs/WINDOWS.md](docs/WINDOWS.md) for the Windows/MetaHookSv build; the
rest of this README (unless noted) describes the original Linux build.

> **Status: experimental.** It runs real maps (world, lightmaps, models, HUD,
> menus, mirrors) and has been played on, but it is not a complete OpenGL
> implementation. Developed and tested on one machine: AMD RX 580, Mesa RADV,
> Debian, KDE Plasma on Wayland (game via Xwayland).

> **⚠️ VAC warning.** A library that hooks OpenGL with `LD_PRELOAD` looks like a
> classic GoldSrc cheat to anti-cheat. Joining VAC-secured servers with it loaded
> can get your account VAC-banned for the game, and VAC bans cannot be appealed.
> Use it offline or on servers you trust, at your own risk.

Not affiliated with or endorsed by the Sven Co-op team or Valve.

## Features

- **World**: textures + lightmaps (two texture units), perspective-correct
  mapping, alpha test, blending and depth/stencil state, emulating the
  fixed-function subset the engine uses. Opaque brush polygons are coalesced
  into one Vulkan draw per texture/state chain (`VKSKELETON_WORLD_BATCH=0`
  disables this). The fragment shader also specializes away the lightmap
  sample and alpha test when the draw state does not need them
  (`VKSKELETON_SHADER_SPEC=0` disables this).
- **Models, sprites, HUD, menus, console text.**
- **Mirrors**: framebuffer→texture copies (`glCopyTexSubImage2D`), mid-frame
  clears, stencil, user clip planes.
- **Decals** without z-fighting (`glPolygonOffset` → depth bias).
- **Performance**: no duplicate GL rendering or GL state forwarding, two
  frames in flight, batched texture uploads, vertex transform and clipping on
  the GPU, indexed drawing, cached draw state, keyed pipeline cache,
  SSE2/`-O3` build, render thread.
- **Window resize** (swapchain rebuild), `MAILBOX` presentation when available.
- **Freecam**: press **I** to fly the camera (see *Controls*).
- Options → Video → Renderer reads **"Vulkan"** during Vulkan sessions.

## Requirements

- Linux/x86, Sven Co-op (Steam, Linux build), Steam running.
- A Vulkan driver with 32-bit support (e.g. `lib32-vulkan-icd-loader`,
  `libvulkan1:i386`, `vulkan-loader.i686`).
- `python3`, a C compiler that can build `-m32` (`gcc` or `clang`),
  Vulkan/X11 headers, and the 32-bit libc/libm/libX11 runtime libraries.
  `build.sh` detects those by ELF class, so both `/usr/lib32` (Arch) and
  `/usr/lib/i386-linux-gnu` (Debian) work without editing the script.

| Distro | Packages |
|---|---|
| Arch / CachyOS | `sudo pacman -S base-devel vulkan-headers lib32-glibc lib32-gcc-libs lib32-libx11 lib32-vulkan-icd-loader` |
| Debian / Ubuntu | `sudo dpkg --add-architecture i386 && sudo apt install build-essential gcc-multilib python3 libvulkan-dev:i386 libx11-dev:i386` |
| Fedora | `sudo dnf install gcc python3 vulkan-headers vulkan-loader-devel.i686 glibc-devel.i686 libX11-devel.i686` |
| openSUSE | `sudo zypper install gcc python3 vulkan-devel glibc-devel-32bit libX11-devel-32bit` |

- Optional: `spirv-tools` (`spirv-val`) validates the generated shaders.
  No shader compiler is needed; SPIR-V is emitted by `tools/gen_shaders.py`.

## Build

```sh
./build.sh          # -> build/vkskeleton.so (Linux)
make                # same
make verify         # build, then ldd -r build/vkskeleton.so
```

Windows/MetaHookSv plugin (cross-compiled here, see [docs/WINDOWS.md](docs/WINDOWS.md)):

```sh
./build-windows.sh  # -> build/vkskeleton.dll (IPluginsV4, Windows x86)
make windows        # same
make verify-windows # build, then check the CreateInterface export
```

Overrides: `CC=clang`, `PYTHON=python3`, `CFLAGS=...`, `LDFLAGS=...`, and
`VKSKELETON_LIBDIR=/path1:/path2` (colon-separated search path for the 32-bit
libraries). Extra `CFLAGS`/`LDFLAGS` are appended to the generated flags.

## Play

```sh
./play_vulkan.sh                 # start Sven Co-op with the Vulkan renderer
./play_vulkan.sh +map hl_t00     # extra arguments go to the game
```

The script finds the game in the usual Steam locations; otherwise set
`SVEN_DIR=/path/to/Sven Co-op`. It waits until you quit the game.

While the game runs it temporarily:

- adds the preload to the game's `svencoop.sh` (original saved as
  `svencoop.sh.vkskeleton-orig` next to it), and
- places a copy of `gameui_english.txt` in `svencoop_addon/resource/` that
  relabels the Renderer entry.

Both are undone when the game exits or on Ctrl-C; a run that was killed hard is
repaired on the next start. Starting Sven Co-op normally from Steam runs the
stock OpenGL renderer.

### Environment variables

| Variable | Effect |
|---|---|
| `SVEN_DIR` | game folder, if not found automatically |
| `VKSKELETON_PRESENT_MODE` | `mailbox`, `immediate` or `fifo` (default: best available, `mailbox` preferred) |
| `VKSKELETON_GL_PASSTHROUGH=1` | also send draws to OpenGL (slower; for debugging) |
| `VKSKELETON_STUDIO=0` | draw all models through the engine (disables the model fast path) |
| `VKSKELETON_GPU_SKIN=0` | skin and light fast-path models on the CPU instead of the GPU |
| `VKSKELETON_RENDER_THREAD=0` | record/submit/present Vulkan frames on the game thread instead of a separate render thread (on by default) |
| `VKSKELETON_WORLD_BATCH=0` | keep each opaque brush polygon as its own Vulkan draw (batching is on by default) |
| `VKSKELETON_SHADER_SPEC=0` | use one fragment shader variant with both lightmap sampling and alpha test enabled (specialization is on by default) |
| `VKSKELETON_DEBUG=1` | extra one-shot logging of GL state events |
| `VKSKELETON_PROFILE=1` | log game/render-thread CPU ms per frame and a sampled per-module profile every 900 frames; per-function detail with `tools/prof_report.py <log>.prof` (Linux) |

Logs: `/tmp/vkplay.log.<pid>` (renderer) and `/tmp/vk-play-stdout.log` (game).

## Controls (freecam)

| Key | Action |
|---|---|
| **I** | toggle freecam |
| W / A / S / D | fly along the view |
| Space / Ctrl | up / down |
| Shift | 3× speed |
| Mouse | look (turns the player too) |

The engine renders and culls from the freecam position, so the world draws
correctly; distant entities may be missing because the server only sends what
is near your player. `I` is bound to `inventory` by default (`unbind i` if it
gets in the way).

## Known limitations

- Not emulated: fog, rendering into framebuffer objects, display lists, mipmaps,
  full `GL_COMBINE` semantics, and GL state combinations the engine was not seen
  to use.
- Models are skinned and lit on the GPU by default, including chrome, glow-shell,
  masked/additive textures and `T.mdl` texture headers. Unusual models or state
  combinations still fall back to the engine path.

## How it works / development notes

See [docs/NOTES.md](docs/NOTES.md) for the research log: GL call traces,
measurements, profiling results and the reasoning behind each fix.
The MetaHookSv Renderer project (<https://github.com/MetaHookSv/Renderer>)
was read as an architecture reference only; no code was taken from it. The
Windows plugin adapter in `src/metahook_plugin.cpp` implements MetaHookSv's
published plugin ABI from scratch and does not link against MetaRenderer.

## License

[MIT](LICENSE)
