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
static int64_t perf_vcpu_dl_wait_ns, perf_download_ns;
static uint32_t perf_mmio_count[NV_NUM_BLOCKS][2];
static int64_t perf_mmio_ns[NV_NUM_BLOCKS][2];
extern uint64_t xemu_notdirty_writes, xemu_tlb_reset_dirty_calls; /* cputlb.c */
extern uint64_t xemu_tlb_range_flushes, xemu_tlb_full_flushes;
extern uint64_t xemu_tb_lookups, xemu_tb_jc_miss, xemu_tb_notfound; /* cpu-exec.c */
extern uint64_t xemu_tb_gen; /* translate-all.c */
static uint64_t perf_tcg_prev[4];
static uint64_t perf_tlbrange_prev, perf_tlbfull_prev;
static uint64_t perf_notdirty_prev, perf_tlbreset_prev;

/*
 * XEMU_PERF_LOG histograms (top keys per second):
 * 0 = PGRAPH register writes, 1 = PGRAPH register reads,
 * 2 = guest pages hit by writes that invalidate translated code,
 * 3 = guest pages of newly translated blocks
 */
#define PERF_HIST_N 6
#define PERF_HIST_SLOTS 256
typedef struct PerfHist {
    QemuSpin lock;
    uint32_t key[PERF_HIST_SLOTS];
    uint32_t count[PERF_HIST_SLOTS];
    uint64_t ns[PERF_HIST_SLOTS];
} PerfHist;
static PerfHist perf_hist[PERF_HIST_N];
static const char *perf_hist_name[PERF_HIST_N] = {
    "pgraph_w", "pgraph_r", "smc_addr", "tbgen_pc", "nop_param_rtt",
    "pgraph_w_lockwait",
};

void xemu_perf_hist_add(int h, uint32_t key, uint64_t ns)
{
    if (perf_enabled != 1 || h < 0 || h >= PERF_HIST_N) {
        return;
    }
    PerfHist *p = &perf_hist[h];
    uint32_t k = key + 1;
    unsigned int i = (k * 2654435761u) % PERF_HIST_SLOTS;
    qemu_spin_lock(&p->lock);
    for (unsigned int n = 0; n < PERF_HIST_SLOTS; n++) {
        if (p->key[i] == k || p->key[i] == 0) {
            p->key[i] = k;
            p->count[i]++;
            p->ns[i] += ns;
            break;
        }
        i = (i + 1) % PERF_HIST_SLOTS;
    }
    qemu_spin_unlock(&p->lock);
}

static void perf_hist_print(void)
{
    for (int h = 0; h < PERF_HIST_N; h++) {
        PerfHist *p = &perf_hist[h], snap;
        qemu_spin_lock(&p->lock);
        memcpy(snap.key, p->key, sizeof(snap.key));
        memcpy(snap.count, p->count, sizeof(snap.count));
        memcpy(snap.ns, p->ns, sizeof(snap.ns));
        memset(p->key, 0, sizeof(p->key));
        memset(p->count, 0, sizeof(p->count));
        memset(p->ns, 0, sizeof(p->ns));
        qemu_spin_unlock(&p->lock);

        char line[512];
        int n = snprintf(line, sizeof(line), "perf: hist %s:", perf_hist_name[h]);
        for (int top = 0; top < 8; top++) {
            int best = -1;
            for (int i = 0; i < PERF_HIST_SLOTS; i++) {
                if (snap.key[i] && (best < 0 || snap.count[i] > snap.count[best])) {
                    best = i;
                }
            }
            if (best < 0) {
                break;
            }
            n += snprintf(line + n, sizeof(line) - n, " %x=%u/%.1fms",
                          snap.key[best] - 1, snap.count[best],
                          snap.ns[best] / 1e6);
            snap.key[best] = 0;
            if (n >= (int)sizeof(line) - 40) {
                break;
            }
        }
        fprintf(stderr, "%s\n", line);
    }
}

void nv2a_perf_mmio(int block, bool write, int64_t ns)
{
    qatomic_inc(&perf_mmio_count[block][write]);
    qatomic_add(&perf_mmio_ns[block][write], ns);
}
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

void nv2a_perf_add_vcpu_dl_wait(int64_t ns)
{
    qatomic_add(&perf_vcpu_dl_wait_ns, ns);
}

void nv2a_perf_add_download(int64_t ns)
{
    qatomic_add(&perf_download_ns, ns);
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
    double vcpu_dl_ms = qatomic_xchg(&perf_vcpu_dl_wait_ns, 0) / 1e6;
    double dl_ms = qatomic_xchg(&perf_download_ns, 0) / 1e6;
    uint32_t c[NV2A_PROF__COUNT];
    for (int i = 0; i < NV2A_PROF__COUNT; i++) {
        c[i] = qatomic_xchg(&perf_counters[i], 0);
    }
    fprintf(stderr,
            "perf: fps=%u vblank=%u frame_max=%.1fms vcpu_idle=%.0f%% "
            "pfifo_busy=%.0f%% flip_finish=%.1fms draws=%u shader_gen=%u "
            "surf_down=%u surf_up=%u tex_up=%u surf2tex=%u surf2tex_slow=%u "
            "vcpu_dl_wait=%.1fms dl_time=%.1fms\n",
            qatomic_xchg(&perf_flips, 0), qatomic_xchg(&perf_vblanks, 0),
            qatomic_xchg(&perf_max_frame_us, 0) / 1000.0, vcpu_idle,
            pfifo_busy < 0 ? 0 : pfifo_busy, flip_ms,
            c[NV2A_PROF_BEGIN_ENDS], c[NV2A_PROF_SHADER_GEN],
            c[NV2A_PROF_SURF_DOWNLOAD], c[NV2A_PROF_SURF_UPLOAD],
            c[NV2A_PROF_TEX_UPLOAD], c[NV2A_PROF_SURF_TO_TEX],
            c[NV2A_PROF_SURF_TO_TEX_FALLBACK], vcpu_dl_ms, dl_ms);

    uint64_t nd = qatomic_read(&xemu_notdirty_writes);
    uint64_t tr = qatomic_read(&xemu_tlb_reset_dirty_calls);
    char mmio[640];
    uint64_t trf = qatomic_read(&xemu_tlb_range_flushes);
    uint64_t tff = qatomic_read(&xemu_tlb_full_flushes);
    int n = snprintf(mmio, sizeof(mmio), "perf: vcpu notdirty_writes=%" PRIu64
                     " tlb_reset_dirty=%" PRIu64 " tlb_full_flush=%" PRIu64
                     " tlb_range_flush=%" PRIu64 " mmio:",
                     nd - perf_notdirty_prev, tr - perf_tlbreset_prev,
                     tff - perf_tlbfull_prev, trf - perf_tlbrange_prev);
    perf_tlbfull_prev = tff;
    perf_tlbrange_prev = trf;

    uint64_t tcg_now[4] = { xemu_tb_lookups, xemu_tb_jc_miss,
                            xemu_tb_notfound, xemu_tb_gen };
    fprintf(stderr, "perf: tcg tb_lookups=%" PRIu64 " jc_miss=%" PRIu64
            " notfound=%" PRIu64 " tb_gen=%" PRIu64 "\n",
            tcg_now[0] - perf_tcg_prev[0], tcg_now[1] - perf_tcg_prev[1],
            tcg_now[2] - perf_tcg_prev[2], tcg_now[3] - perf_tcg_prev[3]);
    memcpy(perf_tcg_prev, tcg_now, sizeof(tcg_now));
    perf_hist_print();
    perf_notdirty_prev = nd;
    perf_tlbreset_prev = tr;
    for (int b = 0; b < NV_NUM_BLOCKS && n < (int)sizeof(mmio) - 64; b++) {
        uint32_t rc = qatomic_xchg(&perf_mmio_count[b][0], 0);
        uint32_t wc = qatomic_xchg(&perf_mmio_count[b][1], 0);
        int64_t rn = qatomic_xchg(&perf_mmio_ns[b][0], 0);
        int64_t wn = qatomic_xchg(&perf_mmio_ns[b][1], 0);
        if (rc || wc) {
            n += snprintf(mmio + n, sizeof(mmio) - n, " %s r=%u/%.1fms w=%u/%.1fms",
                          blocktable[b].name ? blocktable[b].name : "?", rc,
                          rn / 1e6, wc, wn / 1e6);
        }
    }
    fprintf(stderr, "%s\n", mmio);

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
