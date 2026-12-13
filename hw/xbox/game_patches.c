/*
 * Optional per-title code patches applied to guest memory.
 *
 * Ninja Gaiden Black (USA, title 5443000D): scales the damage dealt to every
 * target other than Ryu by game_patches.ngb_damage_percent.
 *
 * Every hit goes through sub_001E1680(target, attacker, segment). At 0x1E17AC
 * it multiplies the hit's damage factors (mulss xmm2, xmm3; mulss xmm2, xmm1)
 * before converting the result to an integer (minimum 1). Those 8 bytes are
 * replaced by a jump to a small routine in the unused tail of the XBE header
 * page (the header ends at 0x10AF8, .text starts at 0x11000) that does the same
 * two multiplies, multiplies by the configured factor unless the target is Ryu
 * (0x4B4E50, [esp+0x1C] at that point), restores the flags from `test bx, bx`
 * that the following `je` reads, and jumps back.
 *
 * The patch is only written when the title ID and the exact original bytes
 * match, the cave is still zero, and all vCPUs are stopped.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "ui/xemu-settings.h"
#include "game_patches.h"

#define XBE_CERT_PTR_VA   0x00010118
#define NGB_TITLE_ID      0x5443000D
#define NGB_SITE_VA       0x001E17AC
#define NGB_RESUME_VA     0x001E17B4
#define NGB_CAVE_VA       0x00010F00
#define NGB_CAVE_LEN      0x28
#define NGB_FACTOR_OFF    0x24
#define NGB_RYU_OBJECT    0x004B4E50

static const uint8_t ngb_site_orig[8] = {
    0xF3, 0x0F, 0x59, 0xD3, /* mulss xmm2, xmm3 */
    0xF3, 0x0F, 0x59, 0xD1, /* mulss xmm2, xmm1 */
};

static QEMUTimer *patch_timer;

static bool guest_read(CPUState *cpu, uint32_t va, void *buf, size_t len)
{
    return cpu_memory_rw_debug(cpu, va, buf, len, false) == 0;
}

static bool guest_write(CPUState *cpu, uint32_t va, const void *buf, size_t len)
{
    return cpu_memory_rw_debug(cpu, va, (void *)buf, len, true) == 0;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static void build_ngb_cave(uint8_t *c, float factor)
{
    memset(c, 0x90, NGB_CAVE_LEN);
    memcpy(c + 0x00, ngb_site_orig, sizeof(ngb_site_orig));
    /* 08: cmp dword ptr [esp+0x1c], NGB_RYU_OBJECT */
    c[0x08] = 0x81; c[0x09] = 0x7C; c[0x0A] = 0x24; c[0x0B] = 0x1C;
    put32(c + 0x0C, NGB_RYU_OBJECT);
    /* 10: je 0x1A */
    c[0x10] = 0x74; c[0x11] = 0x08;
    /* 12: mulss xmm2, dword ptr [cave + NGB_FACTOR_OFF] */
    c[0x12] = 0xF3; c[0x13] = 0x0F; c[0x14] = 0x59; c[0x15] = 0x15;
    put32(c + 0x16, NGB_CAVE_VA + NGB_FACTOR_OFF);
    /* 1A: test bx, bx (flags for the je that follows the patch site) */
    c[0x1A] = 0x66; c[0x1B] = 0x85; c[0x1C] = 0xDB;
    /* 1D: jmp NGB_RESUME_VA */
    c[0x1D] = 0xE9;
    put32(c + 0x1E, NGB_RESUME_VA - (NGB_CAVE_VA + 0x22));
    /* 24: factor */
    memcpy(c + NGB_FACTOR_OFF, &factor, sizeof(factor));
}

static void build_ngb_site(uint8_t *s)
{
    s[0] = 0xE9;
    put32(s + 1, NGB_CAVE_VA - (NGB_SITE_VA + 5));
    s[5] = s[6] = s[7] = 0x90;
}

static void apply_ngb_patch(CPUState *cpu, run_on_cpu_data data)
{
    int percent = g_config.game_patches.ngb_damage_percent;
    uint32_t cert = 0, title = 0;
    uint8_t site[8], cave[NGB_CAVE_LEN], want_site[8], want_cave[NGB_CAVE_LEN];
    static const uint8_t zero[NGB_CAVE_LEN];

    if (percent < 10 || percent > 1000 || percent == 100) {
        return;
    }
    if (!guest_read(cpu, XBE_CERT_PTR_VA, &cert, 4) ||
        cert < 0x10000 || cert >= 0x11000 ||
        !guest_read(cpu, le32_to_cpu(cert) + 8, &title, 4) ||
        le32_to_cpu(title) != NGB_TITLE_ID) {
        return;
    }
    if (!guest_read(cpu, NGB_SITE_VA, site, sizeof(site)) ||
        !guest_read(cpu, NGB_CAVE_VA, cave, sizeof(cave))) {
        return;
    }

    build_ngb_cave(want_cave, percent / 100.0f);
    build_ngb_site(want_site);

    if (!memcmp(site, want_site, sizeof(site))) {
        /* already patched: keep the factor in step with the setting */
        if (!memcmp(cave, want_cave, NGB_FACTOR_OFF) &&
            memcmp(cave + NGB_FACTOR_OFF, want_cave + NGB_FACTOR_OFF, 4)) {
            guest_write(cpu, NGB_CAVE_VA + NGB_FACTOR_OFF,
                        want_cave + NGB_FACTOR_OFF, 4);
        }
        return;
    }
    if (memcmp(site, ngb_site_orig, sizeof(site)) ||
        memcmp(cave, zero, sizeof(cave))) {
        return; /* different build of the game, or the cave is in use */
    }
    if (guest_write(cpu, NGB_CAVE_VA, want_cave, sizeof(want_cave)) &&
        guest_write(cpu, NGB_SITE_VA, want_site, sizeof(want_site))) {
        fprintf(stderr, "game_patches: Ninja Gaiden Black damage x%d%%\n",
                percent);
    }
}

static void patch_timer_cb(void *opaque)
{
    CPUState *cpu = first_cpu;

    if (cpu) {
        async_safe_run_on_cpu(cpu, apply_ngb_patch, RUN_ON_CPU_NULL);
    }
    timer_mod(patch_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
}

void xbox_game_patches_init(void)
{
    patch_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, patch_timer_cb, NULL);
    timer_mod(patch_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
}
