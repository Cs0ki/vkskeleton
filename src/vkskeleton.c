/*
 * vkskeleton.c - Experimental native-Vulkan renderer core for Sven Co-op.
 *
 * Shared initialization, logging, timing and symbol substitution dispatch.
 */
#include "vk_internal.h"
#include "vk_profile.h"

int enabled;
int geometry_enabled;
int init_attempted;
int ready;
int skip_gl_draws = 1;        /* VKSKELETON_GL_PASSTHROUGH=1 disables */
int debug_enabled;            /* VKSKELETON_DEBUG=1: extra one-shot logging */
char log_path_buf[512];
unsigned dbg_frames;

static int log_fd = -1;
static int logged_frame_overflow;

void logmsg(const char *s)
{
    size_t n = strlen(s);
    if (log_fd >= 0)
        write(log_fd, s, n);
}

void logf_msg(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        if (n >= (int)sizeof(buf))
            n = sizeof(buf) - 1;
        if (log_fd >= 0)
            write(log_fd, buf, (size_t)n);
    }
}

/* VKSKELETON_DEBUG=1 only: log each distinct call+arguments once, with the
 * frame number and bound framebuffer (mirror / offscreen investigation). */
void dbg_event(const char *fmt, ...)
{
    static char seen[600][72];
    static int nseen;
    char buf[72];
    va_list ap;
    int i;

    if (!debug_enabled)
        return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    for (i = 0; i < nseen; i++)
        if (!strcmp(seen[i], buf))
            return;
    if (nseen >= 600)
        return;
    memcpy(seen[nseen++], buf, sizeof(buf));
    logf_msg("vkskeleton: dbg mirror f=%u fb=%u %s\n", dbg_frames,
             (unsigned)current_framebuffer, buf);
}

double now_ns(void)
{
#ifdef VKSKELETON_WINDOWS
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return freq.QuadPart ? (double)t.QuadPart * 1e9 / (double)freq.QuadPart : 0.0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
#endif
}

void note_frame_overflow(void)
{
    if (logged_frame_overflow < 4) {
        logged_frame_overflow++;
        logf_msg("vkskeleton: frame vertex buffer full (%u vertices); "
                 "rest of frame dropped\n", (unsigned)FRAME_MAX_VERTICES);
    }
}

void *substitute(const char *symbol, void *result)
{
    if (!enabled || !symbol || !result)
        return result;

    if (!strcmp(symbol, "glClear")) return (void *)glClear;
    if (!strcmp(symbol, "glClearColor")) return (void *)glClearColor;
    if (!strcmp(symbol, "SDL_GL_SwapWindow")) return (void *)SDL_GL_SwapWindow;
#ifdef VKSKELETON_LINUX
    /* client.so exports go to a linked vkx module first; the renderer's own
     * wrappers below then wrap whatever it returned, so both run (the
     * studio-interface hook used to shadow the module's). */
    if (vkx_client_symbol && strcmp(symbol, "V_CalcRefdef") &&
        strcmp(symbol, "CL_CreateMove")) {
        Dl_info di;
        size_t n;
        if (dladdr(result, &di) && di.dli_fname &&
            (n = strlen(di.dli_fname)) >= 9 &&
            !strcmp(di.dli_fname + n - 9, "client.so")) {
            void *w = vkx_client_symbol(symbol, result);
            if (w)
                result = w;
        }
    }
#endif
    if (!strcmp(symbol, "V_CalcRefdef")) { /* client.so view hook: freecam */
        real_v_calcrefdef = (fn_v_calcrefdef)result; /* client.so reloads on video restart */
        return (void *)vk_V_CalcRefdef;
    }
    if (!strcmp(symbol, "HUD_GetStudioModelInterface")) {
        real_hud_get_studio_iface = (fn_hud_get_studio_iface)result; /* client.so reloads on video restart */
        return (void *)vk_HUD_GetStudioModelInterface;
    }
    if (!strcmp(symbol, "CL_CreateMove")) { /* freeze player in freecam */
        real_cl_createmove = (fn_cl_createmove)result; /* client.so reloads on video restart */
        return (void *)vk_CL_CreateMove;
    }
    if (!geometry_enabled)
        return result;

#ifndef VKSKELETON_NO_GEOMETRY_WRAPPERS
    {
        void *w = vk_gl_state_substitute(symbol, result);
        if (w)
            return w;
        w = vk_gl_draw_substitute(symbol, result);
        if (w)
            return w;
    }
#endif
    return result;
}

void vkskeleton_init_common(void)
{
    const char *e;
    const char *log_path;

#ifdef VKSKELETON_WINDOWS
    /* MetaHook loads this DLL explicitly: no LD_PRELOAD gate is needed. */
    enabled = 1;
    log_path = getenv("VKSKELETON_LOG");
    if (!log_path || !*log_path) {
        log_path = getenv("TEMP");
        if (!log_path || !*log_path)
            log_path = ".";
        snprintf(log_path_buf, sizeof(log_path_buf), "%s\\vkskeleton.log",
                 log_path);
    } else {
        snprintf(log_path_buf, sizeof(log_path_buf), "%s", log_path);
    }
#else
    log_path = getenv("VKSKELETON_LOG");
    if (!log_path || !*log_path)
        log_path = "/tmp/vkskeleton.log";
    e = getenv("VKSKELETON_LOG_PID");
    if (e && *e && strcmp(e, "0"))
        snprintf(log_path_buf, sizeof(log_path_buf), "%s.%d", log_path,
                 (int)getpid());
    else
        snprintf(log_path_buf, sizeof(log_path_buf), "%s", log_path);
#endif
    log_fd = open(log_path_buf, O_WRONLY | O_CREAT | O_TRUNC, 0666);

#ifdef VKSKELETON_LINUX
    e = getenv("VKSKELETON_ENABLE");
    enabled = e && *e && strcmp(e, "0");
#endif
    e = getenv("VKSKELETON_STUDIO");
    studio_fast_enabled = !(e && !strcmp(e, "0"));
    e = getenv("VKSKELETON_RENDER_THREAD");
    render_thread_enabled = !(e && !strcmp(e, "0")); /* on unless =0 */
    e = getenv("VKSKELETON_WORLD_BATCH");
    world_batch_enabled = !(e && !strcmp(e, "0")); /* on unless =0 */
    e = getenv("VKSKELETON_SHADER_SPEC");
    shader_spec_enabled = !(e && !strcmp(e, "0")); /* on unless =0 */
    e = getenv("VKSKELETON_GL_PASSTHROUGH");
    skip_gl_draws = !(e && *e && strcmp(e, "0"));
    e = getenv("VKSKELETON_DEBUG");
    debug_enabled = enabled && e && *e && strcmp(e, "0");
    e = getenv("VKSKELETON_PROFILE");
    prof_enabled = enabled && e && *e && strcmp(e, "0");
    e = getenv("VKSKELETON_GEOMETRY");
#ifdef VKSKELETON_WINDOWS
    /* A MetaHook plugin is loaded on purpose: capture GL geometry unless
     * explicitly disabled (Linux needs VKSKELETON_GEOMETRY=1 from the play
     * script because the .so is preloaded into unrelated processes too). */
    geometry_enabled = !(e && !strcmp(e, "0"));
#else
    geometry_enabled = enabled && e && *e && strcmp(e, "0");
#endif
    mat_identity(&mat_model);
    mat_identity(&mat_proj);
    mat_identity(&mat_texture);
    mat_identity(&mat_color);
    mat_identity(&mat_mvp);

#ifdef VKSKELETON_WINDOWS
    logf_msg("vkskeleton: loaded as MetaHookSv plugin (geometry=%d)\n",
             geometry_enabled);
#else
    if (!enabled)
        logmsg("vkskeleton: loaded (disabled; set VKSKELETON_ENABLE=1)\n");
    else
        logf_msg("vkskeleton: loaded (enabled, geometry=%d)\n",
                 geometry_enabled);
#endif
}
