/*
 * vk_profile.h - opt-in in-process CPU profiler (VKSKELETON_PROFILE=1, Linux).
 *
 * perf is often unavailable and ptrace_scope=1 forbids attaching to a game
 * started by Steam, so the renderer samples itself:
 *
 *   - a POSIX timer on the game thread's CPU-time clock delivers SIGPROF
 *     every PROF_PERIOD_NS of *CPU* time; the handler records the
 *     interrupted instruction pointer.  Time the engine sleeps to honour
 *     fps_max is not sampled, so the profile shows real work only;
 *   - every PROF_REPORT_FRAMES frames the samples are attributed to loaded
 *     modules (dl_iterate_phdr) and summarised in the renderer log, together
 *     with CPU ms/frame of the game and render threads;
 *   - per-address counts for vkskeleton and hw.so (16-byte buckets) are
 *     written to <log>.prof; tools/prof_report.py maps them to functions.
 *
 * Included once from vkskeleton.c (single translation unit).
 */
#pragma once
#ifdef VKSKELETON_LINUX

#include <link.h>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>

#ifndef sigev_notify_thread_id
#define sigev_notify_thread_id _sigev_un._tid
#endif

#define PROF_PERIOD_NS 500000        /* 2 kHz of game-thread CPU time */
#define PROF_RING 65536
#define PROF_REPORT_FRAMES 900
#define PROF_MAX_MODULES 96

static int prof_enabled;
static uint32_t prof_ring[PROF_RING];
static volatile uint32_t prof_head;   /* written by the signal handler only */
static uint32_t prof_dropped;

typedef int (*fn_timer_create)(clockid_t, struct sigevent *, timer_t *);
typedef int (*fn_timer_settime)(timer_t, int, const struct itimerspec *,
                                struct itimerspec *);

typedef struct {
    char name[48];
    uintptr_t lo, hi;      /* executable PT_LOAD range */
    uintptr_t base;        /* load bias, for offsets */
    uint32_t samples;
} prof_module_t;

static prof_module_t prof_mods[PROF_MAX_MODULES];
static int prof_nmods;

/* Cumulative per-16-byte-bucket counts for the two modules worth resolving. */
#define PROF_BUCKETS 262144                 /* covers 4 MiB of .text */
static uint16_t *prof_hist_self, *prof_hist_engine;
static uint32_t prof_self_samples_total, prof_engine_samples_total;

static void prof_signal(int sig, siginfo_t *si, void *uc_void)
{
    ucontext_t *uc = (ucontext_t *)uc_void;
    uint32_t i = prof_head;

    (void)sig;
    (void)si;
    if (i >= PROF_RING) {          /* ring full until next report */
        prof_dropped++;
        return;
    }
    prof_ring[i] = (uint32_t)uc->uc_mcontext.gregs[REG_EIP];
    prof_head = i + 1;
}

static int prof_phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    int k;
    (void)size;
    (void)data;
    for (k = 0; k < info->dlpi_phnum && prof_nmods < PROF_MAX_MODULES; k++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[k];
        prof_module_t *m;
        const char *base;

        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X))
            continue;
        m = &prof_mods[prof_nmods++];
        memset(m, 0, sizeof(*m));
        base = info->dlpi_name && *info->dlpi_name ? info->dlpi_name : "(main)";
        if (strrchr(base, '/'))
            base = strrchr(base, '/') + 1;
        snprintf(m->name, sizeof(m->name), "%s", base);
        m->base = info->dlpi_addr;
        m->lo = info->dlpi_addr + ph->p_vaddr;
        m->hi = m->lo + ph->p_memsz;
    }
    return 0;
}

static void prof_start(void)
{
    static int started;
    fn_timer_create tcreate;
    fn_timer_settime tsettime;
    struct sigaction sa;
    struct sigevent sev;
    struct itimerspec its;
    timer_t timer;

    if (started || !prof_enabled)
        return;
    started = 1;
    tcreate = (fn_timer_create)next_symbol("timer_create");
    tsettime = (fn_timer_settime)next_symbol("timer_settime");
    if (!tcreate || !tsettime) { /* glibc < 2.34 keeps them in librt */
        void *rt = dlopen("librt.so.1", RTLD_LAZY);
        if (rt) {
            tcreate = (fn_timer_create)real_dlsym(rt, "timer_create");
            tsettime = (fn_timer_settime)real_dlsym(rt, "timer_settime");
        }
    }
    prof_hist_self = calloc(PROF_BUCKETS, sizeof(uint16_t));
    prof_hist_engine = calloc(PROF_BUCKETS, sizeof(uint16_t));
    if (!tcreate || !tsettime || !prof_hist_self || !prof_hist_engine) {
        logmsg("vkskeleton: profile: timer_create unavailable\n");
        prof_enabled = 0;
        return;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = prof_signal;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);

    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGPROF;
    sev.sigev_notify_thread_id = (pid_t)syscall(SYS_gettid);
    if (tcreate(CLOCK_THREAD_CPUTIME_ID, &sev, &timer) != 0) {
        logmsg("vkskeleton: profile: timer_create failed\n");
        prof_enabled = 0;
        return;
    }
    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = PROF_PERIOD_NS;
    its.it_interval.tv_nsec = PROF_PERIOD_NS;
    tsettime(timer, 0, &its, NULL);
    logf_msg("vkskeleton: profile: sampling the game thread every %d us "
             "of CPU time\n", PROF_PERIOD_NS / 1000);
}

static double prof_thread_cpu_ms(pthread_t t, int self)
{
    clockid_t cid;
    struct timespec ts;

    if (self)
        cid = CLOCK_THREAD_CPUTIME_ID;
    else if (pthread_getcpuclockid(t, &cid) != 0)
        return 0.0;
    if (clock_gettime(cid, &ts) != 0)
        return 0.0;
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static int prof_cmp_mod(const void *a, const void *b)
{
    const prof_module_t *x = a, *y = b;
    return (y->samples > x->samples) - (y->samples < x->samples);
}

static void prof_write_hist(void)
{
    char path[600];
    FILE *f;
    uint32_t i;

    snprintf(path, sizeof(path), "%s.prof", log_path_buf);
    f = fopen(path, "w");
    if (!f)
        return;
    fprintf(f, "# module offset samples (cumulative, 16-byte buckets)\n");
    for (i = 0; i < PROF_BUCKETS; i++) {
        if (prof_hist_self[i])
            fprintf(f, "self 0x%x %u\n", i << 4, prof_hist_self[i]);
        if (prof_hist_engine[i])
            fprintf(f, "hw.so 0x%x %u\n", i << 4, prof_hist_engine[i]);
    }
    fclose(f);
}

/* Called once per swap on the game thread. */
static void prof_frame(int render_thread_running, pthread_t render_tid)
{
    static unsigned frames;
    static double t0_wall, t0_game, t0_render;
    double wall, game, render;
    uint32_t n, i, total = 0;
    char line[512];
    size_t len = 0;
    int k;

    if (!prof_enabled)
        return;
    prof_start();
    if (!prof_enabled)
        return;
    wall = now_ns() / 1e6;
    game = prof_thread_cpu_ms(0, 1);
    render = render_thread_running ? prof_thread_cpu_ms(render_tid, 0) : 0.0;
    if (!t0_wall) {
        t0_wall = wall;
        t0_game = game;
        t0_render = render;
        return;
    }
    if (++frames < PROF_REPORT_FRAMES)
        return;

    /* Attribute the samples.  Modules may have loaded (client.so after a
     * video restart), so the map is rebuilt for each report. */
    prof_nmods = 0;
    dl_iterate_phdr(prof_phdr_cb, NULL);
    n = prof_head;
    if (n > PROF_RING)
        n = PROF_RING;
    for (i = 0; i < n; i++) {
        uintptr_t pc = prof_ring[i];
        int hit = 0;
        for (k = 0; k < prof_nmods; k++) {
            prof_module_t *m = &prof_mods[k];
            if (pc >= m->lo && pc < m->hi) {
                uint32_t b = (uint32_t)((pc - m->base) >> 4);
                m->samples++;
                if (b < PROF_BUCKETS) {
                    if (!strcmp(m->name, "vkskeleton-play.so") ||
                        !strcmp(m->name, "vkskeleton.so")) {
                        if (prof_hist_self[b] < 0xffff)
                            prof_hist_self[b]++;
                        prof_self_samples_total++;
                    } else if (!strcmp(m->name, "hw.so")) {
                        if (prof_hist_engine[b] < 0xffff)
                            prof_hist_engine[b]++;
                        prof_engine_samples_total++;
                    }
                }
                hit = 1;
                break;
            }
        }
        (void)hit;
        total++;
    }
    prof_head = 0;   /* the handler only appends; resetting here is benign */

    logf_msg("vkskeleton: profile: %.2f ms/frame wall, game thread %.2f ms "
             "CPU/frame, render thread %.2f ms CPU/frame (%u samples%s)\n",
             (wall - t0_wall) / frames, (game - t0_game) / frames,
             (render - t0_render) / frames, total,
             prof_dropped ? ", ring overflowed" : "");
    qsort(prof_mods, (size_t)prof_nmods, sizeof(prof_mods[0]), prof_cmp_mod);
    for (k = 0; k < prof_nmods && k < 8 && prof_mods[k].samples; k++)
        len += (size_t)snprintf(line + len, sizeof(line) - len, " %s=%.1f%%",
                                prof_mods[k].name,
                                total ? 100.0 * prof_mods[k].samples / total : 0.0);
    if (len)
        logf_msg("vkskeleton: profile: game thread by module:%s\n", line);
    prof_write_hist();

    prof_dropped = 0;
    frames = 0;
    t0_wall = wall;
    t0_game = game;
    t0_render = render;
}

#else /* !VKSKELETON_LINUX */
static int prof_enabled;
static void prof_frame(int render_thread_running, pthread_t render_tid)
{
    (void)render_thread_running;
    (void)render_tid;
}
#endif
