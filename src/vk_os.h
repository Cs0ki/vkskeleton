/*
 * vk_os.h - the thin OS layer of vkskeleton.
 *
 * Linux (the original target):  X11 + GLX + libvulkan.so.1, preloaded with
 *                               LD_PRELOAD into svencoop_linux.
 * Windows (MetaHookSv target):  Win32 + wgl + vulkan-1.dll, loaded as a
 *                               MetaHookSv plugin DLL (IPluginsV4).
 *
 * Keep this file free of renderer logic: every platform-dependent type or
 * call used by the renderer core is defined here so the renderer compiles
 * cleanly on both systems.
 */
#pragma once

#if defined(_WIN32) && !defined(__linux__)
#define VKSKELETON_WINDOWS 1

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef VC_EXTRALEAN
#define VC_EXTRALEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <windows.h>
/* We define our own GL entry points; MinGW otherwise declares them
 * dllimport, and other source files would then call opengl32's copies.
 * <windows.h> sets WINGDIAPI itself, so clear it here, before GL/gl.h. */
#undef WINGDIAPI
#define WINGDIAPI
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <fcntl.h>
#include <io.h>
#include <pthread.h>
#include <GL/gl.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

/* GoldSrc calls GL through __stdcall on Windows; cdecl on Linux/GLX. */
#define VKAPI __stdcall
#define VKS_EXPORT

typedef void *vk_display_t;       /* unused on Win32 */
typedef HWND vk_window_t;
typedef void *vk_glproc_t;
typedef int vk_fd_t;

/* Small POSIX -> CRT spellings used by the shared code. */
#define open _open
#define write _write
#define read _read
#define getpid _getpid
#define strcasecmp _stricmp

#else /* Linux */

#define VKSKELETON_LINUX 1

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* Keep system/GL/X11/Vulkan declarations at default visibility when building
 * with -fvisibility=hidden so exported hooks match without warnings. */
#pragma GCC visibility push(default)
#include <dlfcn.h>
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_xlib.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#pragma GCC visibility pop

#define VKAPI                     /* cdecl */
#define VKS_EXPORT __attribute__((visibility("default")))

typedef Display *vk_display_t;
typedef Window vk_window_t;
typedef __GLXextFuncPtr vk_glproc_t;
typedef int vk_fd_t;

#endif
