/*
 * QEMU Geforce NV2A profiling helpers
 *
 * Copyright (c) 2020-2024 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "hw/xbox/nv2a/nv2a_int.h"

NV2AStats g_nv2a_stats;

/*
 * XEMU_PERF_LOG=1: one line per second on stderr with the guest frame rate,
 * vblanks delivered, worst frame interval, how idle the vCPU was, how busy
 * the PFIFO/PGRAPH thread was, time blocked in the flip finish, and per-second
 * renderer counters. Used to find what limits the frame rate on a given host.
 */
extern int64_t xemu_vcpu_idle_ns; /* system/cpus.c */

static int perf_enabled = -1;
static int64_t perf_window_start_ns, perf_vcpu_idle_prev_ns;
static uint32_t perf_flips, perf_vblanks;
static int64_t perf_pfifo_wait_ns, perf_flip_stall_ns;
static int64_t perf_max_frame_us, perf_last_inc_us;
static uint32_t perf_counters[NV2A_PROF__COUNT];

bool nv2a_perf_enabled(void)
{
    if (perf_enabled < 0) {
        const char *v = getenv("XEMU_PERF_LOG");
        perf_enabled = v && *v && strcmp(v, "0") != 0;
    }
    return perf_enabled;
}

void nv2a_perf_add_pfifo_wait(int64_t ns)
{
    qatomic_add(&perf_pfifo_wait_ns, ns);
}

void nv2a_perf_add_flip_stall(int64_t ns)
{
    qatomic_add(&perf_flip_stall_ns, ns);
}

void nv2a_perf_vblank(void)
{
    if (!nv2a_perf_enabled()) {
        return;
    }
    qatomic_inc(&perf_vblanks);
    int64_t now = get_clock();
    if (!perf_window_start_ns) {
        perf_window_start_ns = now;
        perf_vcpu_idle_prev_ns = qatomic_read(&xemu_vcpu_idle_ns);
        return;
    }
    int64_t elapsed = now - perf_window_start_ns;
    if (elapsed < 1000000000LL) {
        return;
    }
    int64_t idle_now = qatomic_read(&xemu_vcpu_idle_ns);
    double vcpu_idle = 100.0 * (idle_now - perf_vcpu_idle_prev_ns) / elapsed;
    double pfifo_busy =
        100.0 - 100.0 * qatomic_xchg(&perf_pfifo_wait_ns, 0) / elapsed;
    double flip_ms = qatomic_xchg(&perf_flip_stall_ns, 0) / 1e6;
    uint32_t c[NV2A_PROF__COUNT];
    for (int i = 0; i < NV2A_PROF__COUNT; i++) {
        c[i] = qatomic_xchg(&perf_counters[i], 0);
    }
    fprintf(stderr,
            "perf: fps=%u vblank=%u frame_max=%.1fms vcpu_idle=%.0f%% "
            "pfifo_busy=%.0f%% flip_finish=%.1fms draws=%u shader_gen=%u "
            "surf_down=%u surf_up=%u tex_up=%u surf2tex=%u surf2tex_slow=%u\n",
            qatomic_xchg(&perf_flips, 0), qatomic_xchg(&perf_vblanks, 0),
            qatomic_xchg(&perf_max_frame_us, 0) / 1000.0, vcpu_idle,
            pfifo_busy < 0 ? 0 : pfifo_busy, flip_ms,
            c[NV2A_PROF_BEGIN_ENDS], c[NV2A_PROF_SHADER_GEN],
            c[NV2A_PROF_SURF_DOWNLOAD], c[NV2A_PROF_SURF_UPLOAD],
            c[NV2A_PROF_TEX_UPLOAD], c[NV2A_PROF_SURF_TO_TEX],
            c[NV2A_PROF_SURF_TO_TEX_FALLBACK]);
    perf_window_start_ns = now;
    perf_vcpu_idle_prev_ns = idle_now;
}

void nv2a_profile_increment(void)
{
    int64_t now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    const int64_t fps_update_interval = 250000;
    g_nv2a_stats.last_flip_time = now;

    if (nv2a_perf_enabled()) {
        qatomic_inc(&perf_flips);
        if (perf_last_inc_us) {
            int64_t dt = now - perf_last_inc_us;
            if (dt > qatomic_read(&perf_max_frame_us)) {
                qatomic_set(&perf_max_frame_us, dt);
            }
        }
        perf_last_inc_us = now;
    }

    static int64_t frame_count = 0;
    frame_count++;

    static int64_t ts = 0;
    int64_t delta = now - ts;
    if (delta >= fps_update_interval) {
        g_nv2a_stats.increment_fps = frame_count * 1000000 / delta;
        ts = now;
        frame_count = 0;
    }
}

void nv2a_profile_flip_stall(void)
{
    int64_t now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    int64_t render_time = (now-g_nv2a_stats.last_flip_time)/1000;

    g_nv2a_stats.frame_working.mspf = render_time;
    g_nv2a_stats.frame_history[g_nv2a_stats.frame_ptr] =
        g_nv2a_stats.frame_working;
    g_nv2a_stats.frame_ptr =
        (g_nv2a_stats.frame_ptr + 1) % NV2A_PROF_NUM_FRAMES;
    g_nv2a_stats.frame_count++;
    if (nv2a_perf_enabled()) {
        for (int i = 0; i < NV2A_PROF__COUNT; i++) {
            if (g_nv2a_stats.frame_working.counters[i]) {
                qatomic_add(&perf_counters[i],
                            g_nv2a_stats.frame_working.counters[i]);
            }
        }
    }
    memset(&g_nv2a_stats.frame_working, 0, sizeof(g_nv2a_stats.frame_working));
}

const char *nv2a_profile_get_counter_name(unsigned int cnt)
{
    const char *default_names[NV2A_PROF__COUNT] = {
        #define _X(x) stringify(x),
        NV2A_PROF_COUNTERS_XMAC
        #undef _X
    };

    assert(cnt < NV2A_PROF__COUNT);
    return default_names[cnt] + 10; /* 'NV2A_PROF_' */
}

int nv2a_profile_get_counter_value(unsigned int cnt)
{
    assert(cnt < NV2A_PROF__COUNT);
    unsigned int idx = (g_nv2a_stats.frame_ptr + NV2A_PROF_NUM_FRAMES - 1) %
                       NV2A_PROF_NUM_FRAMES;
    return g_nv2a_stats.frame_history[idx].counters[cnt];
}
