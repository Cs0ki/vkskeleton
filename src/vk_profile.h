/*
 * vk_profile.h - opt-in in-process CPU profiler (VKSKELETON_PROFILE=1, Linux).
 */
#pragma once

#include <pthread.h>

extern int prof_enabled;
void prof_frame(int render_thread_running, pthread_t render_tid);
