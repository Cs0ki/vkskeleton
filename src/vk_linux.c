/*
 * vk_linux.c - Linux / LD_PRELOAD platform layer: X11 window capture,
 * Vulkan Xlib surface, dlsym / glXGetProcAddress hooks, ELF constructor.
 */
#include "vk_internal.h"

#ifdef VKSKELETON_LINUX

#define MAX_TRACKED_WINDOWS 16

typedef Window (*fn_x_create_window)(Display *, Window, int, int, unsigned int,
                                     unsigned int, unsigned int, int,
                                     unsigned int, Visual *, unsigned long,
                                     XSetWindowAttributes *);
typedef Window (*fn_x_create_simple_window)(Display *, Window, int, int,
                                            unsigned int, unsigned int,
                                            unsigned int, unsigned long,
                                            unsigned long);
typedef int (*fn_x_map_window)(Display *, Window);
typedef int (*fn_x_map_raised)(Display *, Window);
typedef int (*fn_x_destroy_window)(Display *, Window);

typedef struct {
    Display *dpy;
    Window window;
    Window parent;
    unsigned int width;
    unsigned int height;
    int mapped;
} tracked_window_t;

vk_display_t vk_dpy;
vk_window_t vk_win;
int vk_surface_lost; /* window destroyed; waiting for its successor */

static dlsym_t real_dlsym;
static getproc_t real_getproc_arb;
static getproc_t real_getproc;
static fn_x_create_window real_x_create_window;
static fn_x_create_simple_window real_x_create_simple_window;
static fn_x_map_window real_x_map_window;
static fn_x_map_raised real_x_map_raised;
static fn_x_destroy_window real_x_destroy_window;

static tracked_window_t tracked[MAX_TRACKED_WINDOWS];
static int tracked_count;

void *next_symbol(const char *name)
{
    return real_dlsym ? real_dlsym(RTLD_NEXT, name) : NULL;
}

void *vk_lib_symbol(void *lib, const char *name)
{
    return real_dlsym ? real_dlsym(lib, name) : NULL;
}

/* Video restarts (resolution, fullscreen) destroy the game window and create
 * a new one.  Release the surface while the old window still exists; GL
 * draws take over until the new window is mapped (mark_mapped). */
static void vulkan_window_lost(void)
{
    if (!device || !surface)
        return;
    if (render_thread_enabled)
        render_thread_wait_idle();
    pthread_mutex_lock(&queue_mtx);
    p_vkDeviceWaitIdle(device);
    pthread_mutex_unlock(&queue_mtx);
    completed_serial = frame_serial;
    destroy_swap_resources();
    if (swapchain)
        p_vkDestroySwapchainKHR(device, swapchain, NULL);
    swapchain = VK_NULL_HANDLE;
    p_vkDestroySurfaceKHR(instance, surface, NULL);
    surface = VK_NULL_HANDLE;
    frame_active = 0;
    ready = 0;
    vk_surface_lost = 1;
}

static void vulkan_window_new(vk_display_t dpy, vk_window_t win)
{
    int rc;

    vk_dpy = dpy;
    vk_win = win;
    if (!vk_surface_create())
        return;
    vk_surface_lost = 0;
    rc = create_swapchain();
    if (rc > 0 && create_swap_resources())
        swapchain_needs_rebuild = 0;
    else
        swapchain_needs_rebuild = 1; /* begin_frame retries */
    ready = 1;
    logf_msg("vkskeleton: Vulkan moved to new window %lu\n", (unsigned long)win);
}

/* ---------- X11 window capture ---------- */

static void track_window(Display *dpy, Window window, Window parent,
                         unsigned int width, unsigned int height)
{
    int i;

    if (!enabled || !dpy || !window)
        return;

    for (i = 0; i < tracked_count; i++) {
        if (tracked[i].dpy == dpy && tracked[i].window == window) {
            tracked[i].width = width;
            tracked[i].height = height;
            return;
        }
    }
    if (tracked_count >= MAX_TRACKED_WINDOWS)
        return;

    i = tracked_count++;
    tracked[i].dpy = dpy;
    tracked[i].window = window;
    tracked[i].parent = parent;
    tracked[i].width = width;
    tracked[i].height = height;
    tracked[i].mapped = 0;

    logf_msg("vkskeleton: captured X window %lu parent=%lu %ux%u\n",
             (unsigned long)window, (unsigned long)parent, width, height);
}

static void mark_mapped(Display *dpy, Window window)
{
    int i;

    if (!enabled)
        return;
    for (i = 0; i < tracked_count; i++) {
        if (tracked[i].dpy == dpy && tracked[i].window == window) {
            if (!tracked[i].mapped)
                logf_msg("vkskeleton: X window %lu mapped\n",
                         (unsigned long)window);
            tracked[i].mapped = 1;
            if (vk_surface_lost && tracked[i].width >= 64 &&
                tracked[i].height >= 64)
                vulkan_window_new(dpy, window);
            return;
        }
    }
}

int choose_window(Display **dpy_out, Window *win_out)
{
    int best = -1;
    unsigned long best_score = 0;
    int i;

    for (i = 0; i < tracked_count; i++) {
        unsigned long area;
        unsigned long score;

        if (tracked[i].width < 64 || tracked[i].height < 64)
            continue;
        area = (unsigned long)tracked[i].width *
               (unsigned long)tracked[i].height;
        score = area + (tracked[i].mapped ? 0x10000000UL : 0);
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }

    if (best < 0) {
        logmsg("vkskeleton: no usable captured X window\n");
        return 0;
    }

    logf_msg("vkskeleton: selected X window %lu %ux%u mapped=%d\n",
             (unsigned long)tracked[best].window, tracked[best].width,
             tracked[best].height, tracked[best].mapped);
    *dpy_out = tracked[best].dpy;
    *win_out = tracked[best].window;
    return 1;
}

VKS_EXPORT Window XCreateWindow(Display *dpy, Window parent, int x, int y,
                                unsigned int width, unsigned int height,
                                unsigned int border_width, int depth,
                                unsigned int klass, Visual *visual,
                                unsigned long valuemask,
                                XSetWindowAttributes *attributes)
{
    Window result;

    if (!real_x_create_window)
        real_x_create_window = (fn_x_create_window)next_symbol("XCreateWindow");
    result = real_x_create_window
                 ? real_x_create_window(dpy, parent, x, y, width, height,
                                        border_width, depth, klass, visual,
                                        valuemask, attributes)
                 : None;
    track_window(dpy, result, parent, width, height);
    return result;
}

VKS_EXPORT Window XCreateSimpleWindow(Display *dpy, Window parent, int x, int y,
                                      unsigned int width, unsigned int height,
                                      unsigned int border_width,
                                      unsigned long border,
                                      unsigned long background)
{
    Window result;

    if (!real_x_create_simple_window)
        real_x_create_simple_window =
            (fn_x_create_simple_window)next_symbol("XCreateSimpleWindow");
    result = real_x_create_simple_window
                 ? real_x_create_simple_window(dpy, parent, x, y, width,
                                               height, border_width, border,
                                               background)
                 : None;
    track_window(dpy, result, parent, width, height);
    return result;
}

VKS_EXPORT int XDestroyWindow(Display *dpy, Window window)
{
    int i;

    if (!real_x_destroy_window)
        real_x_destroy_window =
            (fn_x_destroy_window)next_symbol("XDestroyWindow");
    if (window) {
        for (i = 0; i < tracked_count; i++) {
            if (tracked[i].dpy == dpy && tracked[i].window == window) {
                tracked[i] = tracked[--tracked_count];
                break;
            }
        }
    }
    if (window && window == vk_win) {
        logf_msg("vkskeleton: XDestroyWindow on the Vulkan window %lu\n",
                 (unsigned long)window);
        vulkan_window_lost(); /* before the window is gone */
    }
    return real_x_destroy_window ? real_x_destroy_window(dpy, window) : 0;
}

VKS_EXPORT int XMapWindow(Display *dpy, Window window)
{
    int result;

    if (!real_x_map_window)
        real_x_map_window = (fn_x_map_window)next_symbol("XMapWindow");
    result = real_x_map_window ? real_x_map_window(dpy, window) : 0;
    if (result)
        mark_mapped(dpy, window);
    return result;
}

VKS_EXPORT int XMapRaised(Display *dpy, Window window)
{
    int result;

    if (!real_x_map_raised)
        real_x_map_raised = (fn_x_map_raised)next_symbol("XMapRaised");
    result = real_x_map_raised ? real_x_map_raised(dpy, window) : 0;
    if (result)
        mark_mapped(dpy, window);
    return result;
}

int vk_surface_create(void)
{
    VkXlibSurfaceCreateInfoKHR sci = {0};

    sci.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
    sci.dpy = vk_dpy;
    sci.window = vk_win;
    if (p_vkCreateXlibSurfaceKHR(instance, &sci, NULL, &surface) != VK_SUCCESS) {
        logmsg("vkskeleton: CreateXlibSurfaceKHR failed\n");
        return 0;
    }
    return 1;
}

int vk_window_size(uint32_t *w, uint32_t *h)
{
    XWindowAttributes attrs;

    if (!vk_dpy || !vk_win || !XGetWindowAttributes(vk_dpy, vk_win, &attrs))
        return 0;
    *w = (uint32_t)attrs.width;
    *h = (uint32_t)attrs.height;
    return 1;
}

/* LD_PRELOAD entry points: the engine resolves GL through GLX. */
VKS_EXPORT void *dlsym(void *handle, const char *symbol)
{
    void *result;

    if (!real_dlsym)
        return NULL;
    result = real_dlsym(handle, symbol);
    return substitute(symbol, result);
}

VKS_EXPORT __GLXextFuncPtr glXGetProcAddressARB(const GLubyte *name)
{
    void *result;

    if (!real_getproc_arb)
        real_getproc_arb =
            (getproc_t)real_dlsym(RTLD_NEXT, "glXGetProcAddressARB");
    result = real_getproc_arb ? (void *)real_getproc_arb(name) : NULL;
    return (__GLXextFuncPtr)substitute((const char *)name, result);
}

VKS_EXPORT __GLXextFuncPtr glXGetProcAddress(const GLubyte *name)
{
    void *result;

    if (!real_getproc)
        real_getproc = (getproc_t)real_dlsym(RTLD_NEXT, "glXGetProcAddress");
    result = real_getproc ? (void *)real_getproc(name) : NULL;
    return (__GLXextFuncPtr)substitute((const char *)name, result);
}

__attribute__((constructor)) static void vkskeleton_init(void)
{
    real_dlsym = (dlsym_t)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.0");
    if (!real_dlsym)
        real_dlsym = (dlsym_t)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
    vkskeleton_init_common();
}

#endif /* VKSKELETON_LINUX */
