/*
 * vk_win.c - Windows / MetaHookSv platform layer: Win32 surface, IAT/wgl
 * hooking, SwapBuffers fallback, and weak vkx stubs.
 */
#include "vk_internal.h"

#ifdef VKSKELETON_WINDOWS

vk_display_t vk_dpy;
vk_window_t vk_win;

static HMODULE win_gl_module;
static getproc_t win_wgl_getproc;
static getproc_t real_getproc;
static BOOL(WINAPI *real_swap_buffers)(HDC);

void *next_symbol(const char *name)
{
    void *p = NULL;

    if (!win_gl_module)
        win_gl_module = GetModuleHandleA("opengl32.dll");
    if (win_gl_module)
        p = (void *)GetProcAddress(win_gl_module, name);
    if (!p) {
        if (!win_wgl_getproc && win_gl_module)
            win_wgl_getproc = (getproc_t)GetProcAddress(win_gl_module,
                                                       "wglGetProcAddress");
        if (win_wgl_getproc)
            p = (void *)win_wgl_getproc(name);
    }
    return p;
}

void *vk_lib_symbol(void *lib, const char *name)
{
    return lib ? (void *)GetProcAddress((HMODULE)lib, name) : NULL;
}

int vk_surface_create(void)
{
    VkWin32SurfaceCreateInfoKHR sci = {0};

    sci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    sci.hinstance = GetModuleHandle(NULL);
    sci.hwnd = vk_win;
    if (p_vkCreateWin32SurfaceKHR(instance, &sci, NULL, &surface) != VK_SUCCESS) {
        logmsg("vkskeleton: CreateWin32SurfaceKHR failed\n");
        return 0;
    }
    return 1;
}

int vk_window_size(uint32_t *w, uint32_t *h)
{
    RECT rc;

    if (!vk_win || !GetClientRect(vk_win, &rc))
        return 0;
    *w = rc.right > rc.left ? (uint32_t)(rc.right - rc.left) : 0;
    *h = rc.bottom > rc.top ? (uint32_t)(rc.bottom - rc.top) : 0;
    return 1;
}

/* MetaHookSv plugin path.  The engine imports GL from opengl32.dll and gets
 * extension pointers from wglGetProcAddress; MetaHook's IATHook redirects
 * those imports to the same wrappers the Linux dlsym hook would return.
 * SvEngine presents with SDL2.dll!SDL_GL_SwapWindow (the SwapBuffers call
 * happens inside SDL2.dll, out of reach of the engine's import table);
 * engines without SDL import SwapBuffers / wglSwapBuffers directly. */

static vk_glproc_t WINAPI vk_wglGetProcAddress(LPCSTR name)
{
    void *result;

    if (!real_getproc) {
        if (!win_gl_module)
            win_gl_module = GetModuleHandleA("opengl32.dll");
        if (win_gl_module)
            real_getproc = (getproc_t)GetProcAddress(win_gl_module,
                                                     "wglGetProcAddress");
    }
    result = real_getproc ? (void *)real_getproc(name) : NULL;
    return (vk_glproc_t)substitute(name, result);
}

static BOOL WINAPI vk_SwapBuffers(HDC hdc)
{
    if (!enabled || !real_swap_buffers)
        return real_swap_buffers ? real_swap_buffers(hdc) : FALSE;

    if (!vk_win)
        vk_win = WindowFromDC(hdc); /* the engine's own window */
    if (!device)
        init_vulkan_captured();
    if (ready && (frame_has_clear || frame_vertex_count) && submit_frame())
        return TRUE;

    /* No Vulkan frame (minimized/resizing): still execute queued uploads. */
    if (upload_recording)
        flush_uploads_sync();
    reset_frame_state();
    frame_has_clear = 0;
    return real_swap_buffers(hdc);
}

typedef void *(*vk_iat_hook_t)(void *, const char *, const char *, void *,
                               void **);

static const char *const win_gl_hook_names[] = {
    "glClear", "glClearColor", "glBegin", "glEnd",
    "glVertex2f", "glVertex3f", "glVertex3fv", "glVertex3i",
    "glTexCoord2f", "glColor3f", "glColor4f", "glColor3ubv", "glColor4ub",
    "glColor4ubv", "glMatrixMode", "glLoadIdentity", "glPushMatrix",
    "glPopMatrix", "glTranslatef", "glRotatef", "glScalef", "glOrtho",
    "glFrustum", "glLoadMatrixf", "glEnable", "glDisable", "glBindTexture",
    "glPixelStorei", "glTexImage2D", "glTexSubImage2D", "glDeleteTextures",
    "glCopyTexSubImage2D", "glCopyTexImage2D", "glClipPlane", "glStencilFunc",
    "glStencilOp", "glColorMask", "glViewport", "glDepthFunc", "glDepthMask",
    "glCullFace", "glPolygonOffset", "glTexParameteri", "glTexParameterf",
    "glAlphaFunc", "glTexEnvf", "glBlendFunc", "glEnableClientState",
    "glDisableClientState", "glVertexPointer", "glTexCoordPointer",
    "glColorPointer", "glDrawArrays", "glTexEnvi", "glDepthRange",
    "glActiveTexture", "glActiveTextureARB", "glMultiTexCoord2f",
    "glMultiTexCoord2fARB", "glMultiTexCoord2fv", "glMultiTexCoord2fvARB",
    "glBindFramebufferEXT", "glBindFramebuffer", "glFramebufferTexture2DEXT",
    "glFramebufferTexture2D", "glFramebufferRenderbufferEXT",
    "glFramebufferRenderbuffer",
};

static void win_hook_module(void *module, vk_iat_hook_t iat)
{
    size_t i;

    if (!module || !iat)
        return;
    for (i = 0; i < sizeof(win_gl_hook_names) / sizeof(win_gl_hook_names[0]);
         i++) {
        const char *name = win_gl_hook_names[i];
        void *real = next_symbol(name);
        void *wrap = substitute(name, real);
        if (wrap && wrap != real)
            iat(module, "opengl32.dll", name, wrap, NULL);
    }
    iat(module, "opengl32.dll", "wglGetProcAddress",
        (void *)vk_wglGetProcAddress, (void **)&real_getproc);
    /* SDL_GL_SwapWindow() is the shared (Linux) swap hook; it forwards to
     * real_sdl_swap_window when Vulkan does not present the frame. */
    if (iat(module, "SDL2.dll", "SDL_GL_SwapWindow", (void *)SDL_GL_SwapWindow,
            (void **)&real_sdl_swap_window))
        return;
    if (!iat(module, "opengl32.dll", "SwapBuffers", (void *)vk_SwapBuffers,
             (void **)&real_swap_buffers) &&
        !iat(module, "gdi32.dll", "SwapBuffers", (void *)vk_SwapBuffers,
             (void **)&real_swap_buffers))
        iat(module, "opengl32.dll", "wglSwapBuffers", (void *)vk_SwapBuffers,
            (void **)&real_swap_buffers);
}

/* Called by metahook_plugin.cpp from LoadEngine / LoadClient.  Regular and
 * blob engines expose different module handles and IATHook entry points;
 * whichever pair is NULL is simply skipped. */
int vkskeleton_win_install_hooks(void *engine, void *client, void *engine_blob,
                                 void *client_blob, void *iat, void *blob_iat)
{
    if (!enabled)
        return 0;
    win_hook_module(engine, (vk_iat_hook_t)iat);
    win_hook_module(client, (vk_iat_hook_t)iat);
    win_hook_module(engine_blob, (vk_iat_hook_t)blob_iat);
    win_hook_module(client_blob, (vk_iat_hook_t)blob_iat);
    return 1;
}

void vkskeleton_win_log(const char *msg)
{
    logmsg(msg);
}

/* Wrap a client.dll export slot.  As on Linux, a linked vkx module sees
 * every export except V_CalcRefdef / CL_CreateMove first; the renderer's
 * own hooks (V_CalcRefdef, CL_CreateMove, HUD_GetStudioModelInterface)
 * then wrap the result. */
void vkskeleton_win_client_export(void **slot, const char *name)
{
    if (!enabled || !slot || !*slot || !name)
        return;
    if (vkx_client_symbol && strcmp(name, "V_CalcRefdef") &&
        strcmp(name, "CL_CreateMove")) {
        void *w = vkx_client_symbol(name, *slot);
        if (w)
            *slot = w;
    }
    if (!strcmp(name, "CL_CreateMove")) {
        real_cl_createmove = (fn_cl_createmove)*slot;
        *slot = (void *)vk_CL_CreateMove;
    } else if (!strcmp(name, "V_CalcRefdef")) {
        real_v_calcrefdef = (fn_v_calcrefdef)*slot;
        *slot = (void *)vk_V_CalcRefdef;
    } else if (!strcmp(name, "HUD_GetStudioModelInterface")) {
        real_hud_get_studio_iface = (fn_hud_get_studio_iface)*slot;
        *slot = (void *)vk_HUD_GetStudioModelInterface;
    }
}

/* Called once from IPluginsV4::Init in metahook_plugin.cpp. */
void vkskeleton_win_init(void)
{
    vkskeleton_init_common();
}

#ifndef VKSKELETON_VKX_MODULE
/* MinGW/PE resolves undefined __attribute__((weak)) references to an
 * arbitrary fallback symbol, which would make the vkx_* checks look as if
 * a linked extension module were present.  Define no-op weak stubs
 * instead.  Builds that link a module (vkskeleton-vr) define
 * VKSKELETON_VKX_MODULE: with two weak definitions MinGW would keep
 * whichever came first. */
__attribute__((weak)) const char *const *vkx_device_extensions(void)
{
    return NULL;
}
__attribute__((weak)) void vkx_on_device(VkInstance inst,
                                         VkPhysicalDevice pdev,
                                         VkDevice dev, VkQueue q,
                                         uint32_t family,
                                         PFN_vkGetDeviceProcAddr gdpa)
{
    (void)inst; (void)pdev; (void)dev; (void)q; (void)family; (void)gdpa;
}
__attribute__((weak)) void vkx_frame_end(VkCommandBuffer cb, VkImage image,
                                         VkFormat format, VkExtent2D extent,
                                         VkFence fence, const float proj_tan[4],
                                         VkImage eye_image,
                                         VkExtent2D eye_target,
                                         VkImage hud_image)
{
    (void)cb; (void)image; (void)format; (void)extent; (void)fence;
    (void)proj_tan; (void)eye_image; (void)eye_target; (void)hud_image;
}
__attribute__((weak)) int vkx_eyes(VkExtent2D *extent, vkx_eye_t eyes[2])
{
    (void)extent; (void)eyes;
    return 0;
}
__attribute__((weak)) int vkx_hud(void)
{
    return 0;
}
__attribute__((weak)) int vkx_viewmodel(float m[16])
{
    (void)m;
    return 0;
}
__attribute__((weak)) void *vkx_client_symbol(const char *name, void *real)
{
    (void)name;
    (void)real;
    return NULL; /* no wrapper */
}
__attribute__((weak)) int vkx_laser(float from[3], float dir[3])
{
    (void)from; (void)dir;
    return 0;
}
__attribute__((weak)) void vkx_create_move(float frametime, void *cmd,
                                           int active)
{
    (void)frametime; (void)cmd; (void)active;
}
__attribute__((weak)) void vkx_view(float *ref_params)
{
    (void)ref_params;
}
#endif /* !VKSKELETON_VKX_MODULE */

#endif /* VKSKELETON_WINDOWS */
