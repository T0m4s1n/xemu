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

/*
 * Conker: Live & Reloaded (USA). The game checks pointers with
 * IsBadReadPtr (0x42C843; a 1-byte wrapper at 0x42C911 has ~400 callers),
 * which touches one byte per page under SEH. It does so for its render
 * target textures every frame, and in xemu each touch of a GPU-rendered
 * surface forces a full download and a GPU drain (~25 per frame).
 * The stub answers the same question from the page tables (self-map at
 * 0xC0000000) without touching the memory, for single-page ranges in the
 * physical memory window 0x80000000-0x83FFFFFF; everything else runs the
 * original code.
 */
#define CONKER_TITLE_ID      0x4D530051
#define CONKER_SITE_VA       0x0042C843
#define CONKER_RESUME_VA     0x0042C84A
#define CONKER_CAVE_VA       0x00010F00
#define CONKER_CAVE_LEN      0x62
#define XBOX_PTE_BASE        0xC0000000
#define XBOX_PDE_BASE        0xC0300000

static const uint8_t conker_site_orig[7] = {
    0x6A, 0x10,                         /* push 0x10 */
    0x68, 0x70, 0x12, 0x56, 0x00,       /* push 0x561270 */
};

static const uint8_t conker_cave_code[CONKER_CAVE_LEN - 4] = {
    0x8B, 0x44, 0x24, 0x04,             /* 00 mov eax, [esp+4]  (ptr) */
    0x8B, 0x4C, 0x24, 0x08,             /* 04 mov ecx, [esp+8]  (size) */
    0x85, 0xC9,                         /* 08 test ecx, ecx */
    0x74, 0x4A,                         /* 0A jz orig */
    0x2D, 0x00, 0x00, 0x00, 0x80,       /* 0C sub eax, 0x80000000 */
    0x3D, 0x00, 0x00, 0x00, 0x04,       /* 11 cmp eax, 0x04000000 */
    0x73, 0x3E,                         /* 16 jae orig */
    0x8D, 0x54, 0x08, 0xFF,             /* 18 lea edx, [eax+ecx-1] */
    0x3B, 0xD0,                         /* 1C cmp edx, eax */
    0x72, 0x36,                         /* 1E jb orig */
    0x33, 0xD0,                         /* 20 xor edx, eax */
    0xF7, 0xC2, 0x00, 0xF0, 0xFF, 0xFF, /* 22 test edx, 0xFFFFF000 */
    0x75, 0x2C,                         /* 28 jnz orig (crosses a page) */
    0x8B, 0xD0,                         /* 2A mov edx, eax */
    0xC1, 0xEA, 0x16,                   /* 2C shr edx, 22 */
    0x8B, 0x14, 0x95, 0x00, 0x08, 0x30, 0xC0, /* 2F mov edx, [edx*4+0xC0300800] */
    0xF6, 0xC2, 0x01,                   /* 36 test dl, 1 (PDE present) */
    0x74, 0x1B,                         /* 39 jz orig */
    0xF6, 0xC2, 0x80,                   /* 3B test dl, 0x80 (large page) */
    0x75, 0x11,                         /* 3E jnz ok */
    0x8B, 0xD0,                         /* 40 mov edx, eax */
    0xC1, 0xEA, 0x0C,                   /* 42 shr edx, 12 */
    0x8B, 0x14, 0x95, 0x00, 0x00, 0x20, 0xC0, /* 45 mov edx, [edx*4+0xC0200000] */
    0xF6, 0xC2, 0x01,                   /* 4C test dl, 1 (PTE present) */
    0x74, 0x05,                         /* 4F jz orig */
    0x33, 0xC0,                         /* 51 ok: xor eax, eax (readable) */
    0xC2, 0x08, 0x00,                   /* 53 ret 8 */
    0x6A, 0x10,                         /* 56 orig: push 0x10 */
    0x68, 0x70, 0x12, 0x56, 0x00,       /* 58 push 0x561270 */
    0xE9,                               /* 5D jmp CONKER_RESUME_VA */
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

/*
 * The stub reads PDEs/PTEs through the self-map. Check that, for pages
 * across the physical window, the self-map gives the same translation as
 * the CPU's own page walk.
 */
static bool xbox_selfmap_matches(CPUState *cpu)
{
    static const uint32_t probes[] = {
        0x80000000, 0x80010000, 0x81000000, 0x82000000, 0x83900000,
        0x83FFF000,
    };
    for (int i = 0; i < ARRAY_SIZE(probes); i++) {
        uint32_t va = probes[i], pde = 0, pte = 0, frame;
        hwaddr pa = cpu_get_phys_page_debug(cpu, va);

        if (!guest_read(cpu, XBOX_PDE_BASE + (va >> 22) * 4, &pde, 4)) {
            return false;
        }
        pde = le32_to_cpu(pde);
        if (!(pde & 1)) {
            if (pa != -1) {
                return false;
            }
            continue;
        }
        if (pde & 0x80) {
            frame = (pde & 0xFFC00000) | (va & 0x003FF000);
        } else {
            if (!guest_read(cpu, XBOX_PTE_BASE + (va >> 12) * 4, &pte, 4)) {
                return false;
            }
            pte = le32_to_cpu(pte);
            if (!(pte & 1)) {
                if (pa != -1) {
                    return false;
                }
                continue;
            }
            frame = pte & 0xFFFFF000;
        }
        if (pa == -1 || (uint32_t)pa != frame) {
            return false;
        }
    }
    return true;
}

static void apply_conker_patch(CPUState *cpu)
{
    uint32_t cert = 0, title = 0;
    static bool warned;
    uint8_t site[7], cave[CONKER_CAVE_LEN], want_site[7], want_cave[CONKER_CAVE_LEN];
    static const uint8_t zero[CONKER_CAVE_LEN];

    if (!g_config.game_patches.conker_fast_pointer_check) {
        return;
    }
    if (!guest_read(cpu, XBE_CERT_PTR_VA, &cert, 4) ||
        cert < 0x10000 || cert >= 0x11000 ||
        !guest_read(cpu, le32_to_cpu(cert) + 8, &title, 4) ||
        le32_to_cpu(title) != CONKER_TITLE_ID) {
        return;
    }
    if (!guest_read(cpu, CONKER_SITE_VA, site, sizeof(site)) ||
        !guest_read(cpu, CONKER_CAVE_VA, cave, sizeof(cave))) {
        return;
    }

    memcpy(want_cave, conker_cave_code, sizeof(conker_cave_code));
    put32(want_cave + sizeof(conker_cave_code),
          CONKER_RESUME_VA - (CONKER_CAVE_VA + CONKER_CAVE_LEN));
    want_site[0] = 0xE9;
    put32(want_site + 1, CONKER_CAVE_VA - (CONKER_SITE_VA + 5));
    want_site[5] = want_site[6] = 0x90;

    if (!memcmp(site, want_site, sizeof(site))) {
        return; /* already patched */
    }
    if (memcmp(site, conker_site_orig, sizeof(site)) ||
        memcmp(cave, zero, sizeof(cave))) {
        return; /* different build of the game, or the cave is in use */
    }
    /* the stub relies on the page table self-map: check it is there */
    if (!xbox_selfmap_matches(cpu)) {
        if (!warned) {
            warned = true;
            fprintf(stderr, "game_patches: Conker: page table self-map not "
                    "as expected, not patching\n");
        }
        return;
    }
    if (guest_write(cpu, CONKER_CAVE_VA, want_cave, sizeof(want_cave)) &&
        guest_write(cpu, CONKER_SITE_VA, want_site, sizeof(want_site))) {
        fprintf(stderr, "game_patches: Conker pointer checks without "
                "touching GPU surfaces\n");
    }
}

static void apply_patches(CPUState *cpu, run_on_cpu_data data)
{
    apply_ngb_patch(cpu, data);
    apply_conker_patch(cpu);
}

static void patch_timer_cb(void *opaque)
{
    CPUState *cpu = first_cpu;

    if (cpu) {
        async_safe_run_on_cpu(cpu, apply_patches, RUN_ON_CPU_NULL);
    }
    timer_mod(patch_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
}

void xbox_game_patches_init(void)
{
    patch_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, patch_timer_cb, NULL);
    timer_mod(patch_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
}
