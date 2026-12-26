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

/*
 * Ninja Gaiden Black: Kitetsu changes (game_patches.ngb_weapon_mods).
 *
 * Item 0x0CC (Kitetsu level 2) becomes a second Kitetsu: the level 3 action
 * file with the True Dragon Sword model, shown as level 3 under its own name.
 * Item 0x182 (level 1) then upgrades straight to 0x183 (level 3). The base
 * damage of any Kitetsu held by the player is raised to that of the True
 * Dragon Sword where the game copies it on equip (0x1537E8).
 *
 * The game reloads its item tables from disc with every save, so the file
 * numbers {actions, model, -, sheath, motion} of the second Kitetsu are
 * returned by a hook in the lookup function (0x1732B0) instead of being
 * written to the table. The menu data is only cosmetic and is rewritten by
 * the timer when it is back to its original bytes.
 *
 * Kitetsu effects draw pieces 21..34 of the weapon model, but the True
 * Dragon Sword's has 21 pieces (Kitetsu: 35) and the game does not check the
 * index, so it crashes in most combos. The piece drawing function (0x1CA870)
 * is made to skip pieces the model does not have.
 *
 *  - descriptor: +0x1D..+0x2B levels, +0x22 next item in the upgrade chain
 *  - names: 12-byte entries {u16 id, u16 kind, char *en, char *jp}
 */
#define NGB_ITEM_PTR_VA      0x00DB98E4
#define NGB_NAME_VA          0x00D6B37C /* name entry of item 0x0CC */
#define NGB_KIT1_ID          0x182
#define NGB_KIT2_ID          0x0CC
#define NGB_KIT_SITE_VA      0x001537E8
#define NGB_KIT_RESUME_VA    0x001537F0
#define NGB_KIT_NAME_VA      0x00010F30
#define NGB_KIT_NAME_LEN     0x10
#define NGB_KIT_CAVE_VA      0x00010F40
#define NGB_KIT_CAVE_LEN     0x39
#define NGB_KIT_FILES_VA     0x00010F80
#define NGB_RES_SITE_VA      0x001732B0
#define NGB_RES_RESUME_VA    0x001732B6
#define NGB_RES_CAVE_VA      0x00010F90
#define NGB_RES_CAVE_LEN     0x21
#define NGB_PIECE_SITE_VA    0x001CA88D
#define NGB_PIECE_RESUME_VA  0x001CA894
#define NGB_PIECE_EXIT_VA    0x001CAC93
#define NGB_PIECE_CAVE_VA    0x00010FC0
#define NGB_PIECE_CAVE_LEN   0x1A

static const char ngb_kit_name[NGB_KIT_NAME_LEN] = "True Kitetsu";

static const uint8_t ngb_kit_site_orig[8] = {
    0x66, 0x8B, 0x10,                   /* mov dx, [eax] (base damage) */
    0xA0, 0x55, 0x97, 0x58, 0x00,       /* mov al, [0x589755] (difficulty) */
};

static const uint8_t ngb_kit_cave_code[NGB_KIT_CAVE_LEN - 4] = {
    0x66, 0x8B, 0x10,                   /* 00 mov dx, [eax] */
    0x80, 0x7B, 0x59, 0x00,             /* 03 cmp byte [ebx+0x59], 0 (owner) */
    0x75, 0x26,                         /* 07 jne out (not the player) */
    0x66, 0x8B, 0x4B, 0x50,             /* 09 mov cx, [ebx+0x50] (item) */
    0x66, 0x81, 0xF9, 0x83, 0x01,       /* 0D cmp cx, 0x183 */
    0x74, 0x0E,                         /* 12 je kit */
    0x66, 0x81, 0xF9, 0xCC, 0x00,       /* 14 cmp cx, 0x0CC */
    0x74, 0x07,                         /* 19 je kit */
    0x66, 0x81, 0xF9, 0x82, 0x01,       /* 1B cmp cx, 0x182 */
    0x75, 0x0D,                         /* 20 jne out */
    0x66, 0x81, 0xFA, 0x2C, 0x01,       /* 22 kit: cmp dx, 300 */
    0x73, 0x06,                         /* 27 jae out */
    0x66, 0xBA, 0x2C, 0x01,             /* 29 mov dx, 300 */
    0x90, 0x90,                         /* 2D */
    0xA0, 0x55, 0x97, 0x58, 0x00,       /* 2F out: mov al, [0x589755] */
    0xE9,                               /* 34 jmp NGB_KIT_RESUME_VA */
};

static const uint8_t ngb_kit_files[10] = {
    0xF5, 0x0C,                         /* actions: Kitetsu level 3 */
    0x3C, 0x03,                         /* model: True Dragon Sword */
    0xFF, 0xFF, 0xB2, 0x02, 0x47, 0x08, /* the rest is common to both */
};

static const uint8_t ngb_res_site_orig[6] = {
    0x53,                               /* push ebx */
    0x55,                               /* push ebp */
    0x8B, 0x6C, 0x24, 0x10,             /* mov ebp, [esp+0x10] */
};

static const uint8_t ngb_res_cave_code[NGB_RES_CAVE_LEN - 4] = {
    0x66, 0x81, 0x7C, 0x24, 0x08, 0xCC, 0x00, /* 00 cmp word [esp+8], 0x0CC */
    0x75, 0x0D,                         /* 07 jne orig */
    0x80, 0x7C, 0x24, 0x04, 0x02,       /* 09 cmp byte [esp+4], 2 (items) */
    0x75, 0x06,                         /* 0E jne orig */
    0xB8, 0x80, 0x0F, 0x01, 0x00,       /* 10 mov eax, NGB_KIT_FILES_VA */
    0xC3,                               /* 15 ret (caller pops) */
    0x53,                               /* 16 orig: push ebx */
    0x55,                               /* 17 push ebp */
    0x8B, 0x6C, 0x24, 0x10,             /* 18 mov ebp, [esp+0x10] */
    0xE9,                               /* 1C jmp NGB_RES_RESUME_VA */
};
static const uint8_t ngb_piece_site_orig[7] = {
    0x8D, 0x0C, 0x9A,                   /* lea ecx, [edx+ebx*4] */
    0x57,                               /* push edi */
    0x8B, 0x3C, 0x01,                   /* mov edi, [ecx+eax] (piece) */
};

static const uint8_t ngb_piece_cave_code[NGB_PIECE_CAVE_LEN] = {
    0x8D, 0x0C, 0x9A,                   /* 00 lea ecx, [edx+ebx*4] */
    0x57,                               /* 03 push edi */
    0x3B, 0x58, 0x14,                   /* 04 cmp ebx, [eax+0x14] (count) */
    0x73, 0x0C,                         /* 07 jae skip */
    0x8B, 0x3C, 0x01,                   /* 09 mov edi, [ecx+eax] */
    0x85, 0xFF,                         /* 0C test edi, edi */
    0x74, 0x05,                         /* 0E jz skip */
    0xE9, 0, 0, 0, 0,                   /* 10 jmp NGB_PIECE_RESUME_VA */
    0xE9, 0, 0, 0, 0,                   /* 15 skip: jmp NGB_PIECE_EXIT_VA */
};

/* descriptor bytes 0x1A..0x2B */
static const uint8_t ngb_desc_kit1[18] = {
    0xCC, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00, 0x01, 0xCC,
    0x00, 0x01, 0x00, 0x0B, 0x00, 0x0E, 0x00, 0x00, 0x00,
};
static const uint8_t ngb_desc_kit2[18] = {
    0xCC, 0x00, 0x00, 0x0E, 0x01, 0x01, 0x01, 0x01, 0x83,
    0x01, 0x01, 0x00, 0x0B, 0x00, 0xFC, 0x00, 0xFF, 0xFF,
};
static const uint8_t ngb_desc_kit3[18] = {
    0xCC, 0x00, 0x00, 0x0E, 0x02, 0x02, 0x02, 0x00, 0xFF,
    0xFF, 0x01, 0x00, 0x0B, 0x00, 0x00, 0x00, 0x00, 0x00,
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

static bool guest_read32(CPUState *cpu, uint32_t va, uint32_t *v)
{
    if (!guest_read(cpu, va, v, 4)) {
        return false;
    }
    *v = le32_to_cpu(*v);
    return true;
}

/* jmp cave, padded with nops */
static void build_jump(uint8_t *s, size_t len, uint32_t site, uint32_t cave)
{
    memset(s, 0x90, len);
    s[0] = 0xE9;
    put32(s + 1, cave - (site + 5));
}

#include "ngb_light_ddb.c.inc"

/* called with the game identified and the Kitetsu changes in place */
static void apply_ngb_light_ddb(CPUState *cpu)
{
    static const uint8_t zero[sizeof(ngb_lddb_cave)];
    uint8_t buf[sizeof(ngb_lddb_cave)];
    int n = ARRAY_SIZE(ngb_lddb_edits);

    if (!guest_read(cpu, ngb_lddb_edits[0].va, buf, ngb_lddb_edits[0].len) ||
        !memcmp(buf, ngb_lddb_edits[0].patch, ngb_lddb_edits[0].len)) {
        return; /* already applied */
    }
    for (int i = 0; i < n; i++) {
        if (!guest_read(cpu, ngb_lddb_edits[i].va, buf,
                        ngb_lddb_edits[i].len) ||
            memcmp(buf, ngb_lddb_edits[i].orig, ngb_lddb_edits[i].len)) {
            return;
        }
    }
    if (!guest_read(cpu, NGB_LDDB_CAVE_VA, buf, sizeof(buf)) ||
        memcmp(buf, zero, sizeof(buf)) ||
        !guest_write(cpu, NGB_LDDB_CAVE_VA, ngb_lddb_cave,
                     sizeof(ngb_lddb_cave))) {
        return;
    }
    /* the first edit makes the item usable and marks the patch as applied */
    for (int i = n - 1; i >= 0; i--) {
        if (!guest_write(cpu, ngb_lddb_edits[i].va, ngb_lddb_edits[i].patch,
                         ngb_lddb_edits[i].len)) {
            return;
        }
    }
    fprintf(stderr, "game_patches: Ninja Gaiden Black Light Dark Dragon "
            "Blade\n");
}

static void apply_ngb_kitetsu(CPUState *cpu)
{
    uint32_t cert = 0, title = 0, base, off;
    uint8_t site[8], want_site[8], site2[6], want_site2[6], d[18], name[12];
    uint8_t site3[7], want_site3[7];
    /* cave: name, damage stub, file numbers, lookup stub, piece stub */
    uint8_t cave[NGB_PIECE_CAVE_VA + NGB_PIECE_CAVE_LEN - NGB_KIT_NAME_VA];
    uint8_t want[sizeof(cave)] = { 0 };
    static const uint8_t zero[sizeof(cave)];
    char str[8];

    if (!g_config.game_patches.ngb_weapon_mods) {
        return;
    }
    if (!guest_read32(cpu, XBE_CERT_PTR_VA, &cert) ||
        cert < 0x10000 || cert >= 0x11000 ||
        !guest_read32(cpu, cert + 8, &title) || title != NGB_TITLE_ID) {
        return;
    }
    if (!guest_read(cpu, NGB_KIT_SITE_VA, site, sizeof(site)) ||
        !guest_read(cpu, NGB_RES_SITE_VA, site2, sizeof(site2)) ||
        !guest_read(cpu, NGB_PIECE_SITE_VA, site3, sizeof(site3)) ||
        !guest_read(cpu, NGB_KIT_NAME_VA, cave, sizeof(cave))) {
        return;
    }
    build_jump(want_site, sizeof(want_site), NGB_KIT_SITE_VA, NGB_KIT_CAVE_VA);
    build_jump(want_site2, sizeof(want_site2), NGB_RES_SITE_VA,
               NGB_RES_CAVE_VA);
    build_jump(want_site3, sizeof(want_site3), NGB_PIECE_SITE_VA,
               NGB_PIECE_CAVE_VA);

    if (memcmp(site, want_site, sizeof(site))) {
        uint8_t *c = want + (NGB_KIT_CAVE_VA - NGB_KIT_NAME_VA);

        if (memcmp(site, ngb_kit_site_orig, sizeof(site)) ||
            memcmp(site2, ngb_res_site_orig, sizeof(site2)) ||
            memcmp(site3, ngb_piece_site_orig, sizeof(site3)) ||
            memcmp(cave, zero, sizeof(cave))) {
            return; /* different build of the game, or the cave is in use */
        }
        memcpy(want, ngb_kit_name, sizeof(ngb_kit_name));
        memcpy(c, ngb_kit_cave_code, sizeof(ngb_kit_cave_code));
        put32(c + sizeof(ngb_kit_cave_code),
              NGB_KIT_RESUME_VA - (NGB_KIT_CAVE_VA + NGB_KIT_CAVE_LEN));
        memcpy(want + (NGB_KIT_FILES_VA - NGB_KIT_NAME_VA), ngb_kit_files,
               sizeof(ngb_kit_files));
        c = want + (NGB_RES_CAVE_VA - NGB_KIT_NAME_VA);
        memcpy(c, ngb_res_cave_code, sizeof(ngb_res_cave_code));
        put32(c + sizeof(ngb_res_cave_code),
              NGB_RES_RESUME_VA - (NGB_RES_CAVE_VA + NGB_RES_CAVE_LEN));
        c = want + (NGB_PIECE_CAVE_VA - NGB_KIT_NAME_VA);
        memcpy(c, ngb_piece_cave_code, sizeof(ngb_piece_cave_code));
        put32(c + 0x11, NGB_PIECE_RESUME_VA - (NGB_PIECE_CAVE_VA + 0x15));
        put32(c + 0x16, NGB_PIECE_EXIT_VA - (NGB_PIECE_CAVE_VA + 0x1A));
        /* the piece check goes in before anything can load the new model */
        if (!guest_write(cpu, NGB_KIT_NAME_VA, want, sizeof(want)) ||
            !guest_write(cpu, NGB_PIECE_SITE_VA, want_site3,
                         sizeof(want_site3)) ||
            !guest_write(cpu, NGB_RES_SITE_VA, want_site2,
                         sizeof(want_site2)) ||
            !guest_write(cpu, NGB_KIT_SITE_VA, want_site, sizeof(want_site))) {
            return;
        }
        fprintf(stderr, "game_patches: Ninja Gaiden Black Kitetsu changes\n");
    }

    apply_ngb_light_ddb(cpu);

    /* menu data, each only while it holds the original bytes */
    if (guest_read32(cpu, NGB_ITEM_PTR_VA, &base) && base >= 0x80000000) {
        if (guest_read32(cpu, base + NGB_KIT2_ID * 4, &off) && off &&
            off < 0x10000 && guest_read(cpu, base + off + 0x1A, d, 18) &&
            !memcmp(d, ngb_desc_kit2, 18)) {
            guest_write(cpu, base + off + 0x1A, ngb_desc_kit3, 18);
        }
        if (guest_read32(cpu, base + NGB_KIT1_ID * 4, &off) && off &&
            off < 0x10000 && guest_read(cpu, base + off + 0x1A, d, 18) &&
            !memcmp(d, ngb_desc_kit1, 18)) {
            /* next level: 0x0CC -> 0x183 */
            guest_write(cpu, base + off + 0x22, ngb_desc_kit2 + 8, 2);
        }
    }
    if (guest_read(cpu, NGB_NAME_VA, name, sizeof(name)) &&
        lduw_le_p(name) == NGB_KIT2_ID &&
        guest_read(cpu, ldl_le_p(name + 4), str, sizeof(str)) &&
        !memcmp(str, "Kitetsu", sizeof(str))) {
        put32(name + 4, NGB_KIT_NAME_VA);
        guest_write(cpu, NGB_NAME_VA, name, sizeof(name));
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
    apply_ngb_kitetsu(cpu);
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
