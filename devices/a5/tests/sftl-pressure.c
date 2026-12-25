// SPDX-License-Identifier: GPL-2.0-only
/* All sectors mapped. Only five free superblocks at first mount.
 * A sentinel for each initial physical page allows on-demand generation
 * of the 16 GB fixture, including real tail tables for closed blocks.
 */
#include "sftl-fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { FIRST_HOT = 7, N_HOT = 32, N_HOT_LBAS = 64 };
static struct span { u32 start, length; } spans[SFTL_MAX_SB];
static struct payload marker;
static u8 erased_victim[SFTL_MAX_SB], reused[SFTL_MAX_SB], gen[COUNT];
static unsigned reclaims, nreuse, nctx, ncuts, nauto;
static unsigned long long inspected, bytechecked;
static bool probe, quick, writing;
static void verify_prefix(void);

static void bytes(u8 *buf, u32 lba, u32 version)
{
    memset(buf, (lba ^ (lba >> 12) ^ version) & 255, SFTL_LBA_SIZE);
    sftl_put32(buf, lba);
    sftl_put32(buf + SFTL_LBA_SIZE - 4, version);
}

static int dense_read(void *hw, unsigned b, unsigned sb, unsigned page, bool slc,
                      u8 *d, u8 *m, u8 *st)
{
    REQUIRE(hw == &live && b < 4 && page < SFTL_MLC_PAGES && (slc || sb < media_sb));
    unsigned row = page * 4 + b;
    if (slc || live.p[sb][row] != &marker)
        return read_page(hw, b, sb, page, slc, d, m, st);
    REQUIRE(sb < SFTL_NUM_SB && spans[sb].length);
    u32 start = spans[sb].start, n = spans[sb].length;
    u32 first = sftl_vba(sb, 0) + 1;
    *st = SFTL_ST_OK;
    memset(d, 0, SFTL_PAGE_SIZE);
    memset(m, 0, SFTL_META_PAGE);
    if (row == ROWS - 1) {
        /* One contiguous data run, then runs of padding. */
        struct sftl_btoc_entry ent[300];
        u32 count = 0, nb = 0;
        for (unsigned i = 0; i < SFTL_LBAS_PER_SB - 4; i++) {
            REQUIRE(count < sizeof ent / sizeof *ent);
            sftl_btoc_append(ent, &count, first, i < n ? start + i : SFTL_TOKEN_PAD,
                             first + i, 0);
        }
        REQUIRE(count < sizeof ent / sizeof *ent);
        REQUIRE(sftl_btoc_build(ent, count, d, &nb, 4) == SFTL_PAGE_SIZE);
        for (unsigned i = 0; i < 4; i++, m += 16) {
            m[0] = SFTL_MT_BTOC;
            m[1] = 8;
            sftl_put48(m + 2, first);
            sftl_put32(m + 8, SFTL_LBAS_PER_SB - 4);
            sftl_put16(m + 12, 4);
            sftl_put16(m + 14, 0xffff);
        }
    } else {
        for (unsigned i = 0; i < 4; i++, m += 16, d += SFTL_LBA_SIZE) {
            u32 off = row * 4 + i;
            m[0] = start == HIDDEN ? SFTL_MT_INTERNAL : SFTL_MT_USER;
            sftl_put48(m + 2, first + off);
            sftl_put32(m + 8, off < n ? start + off : SFTL_TOKEN_PAD);
            if (off < n) bytes(d, start + off, 1);
        }
    }
    return 0;
}

static void free_bank(unsigned b, unsigned sb)
{
    for (unsigned i = b; i < ROWS; i += 4) {
        const struct payload *p = live.p[sb][i];
        if (p != &marker) free((void *)p);
        live.p[sb][i] = NULL;
    }
}

static int dense_erase(void *hw, unsigned b, unsigned sb)
{
    REQUIRE(hw == &live && writing && b < 4 && sb < SFTL_NUM_SB - 1);
    if (live.p[sb][b] == &marker) {
        REQUIRE(sb >= FIRST_HOT && sb < FIRST_HOT + N_HOT);
        erased_victim[sb] |= 1u << b;
        if (erased_victim[sb] == 15) reclaims++;
    }
    free_bank(b, sb);
    if (probe) verify_prefix();
    return 0;
}

static void store_page(unsigned sb, unsigned row, const u8 *d, const u8 *m)
{
    REQUIRE(!live.p[sb][row]);
    struct payload *p = malloc(sizeof *p);
    REQUIRE(p);
    memcpy(p->data, d, sizeof p->data);
    memcpy(p->meta, m, sizeof p->meta);
    live.p[sb][row] = p;
}

static int dense_program(void *hw, const struct sftl_prog *p, unsigned n)
{
    REQUIRE(hw == &live && writing && n);
    for (unsigned i = 0; i < n; i++) {
        unsigned sb = p[i].block, row = p[i].page * 4 + p[i].bank;
        REQUIRE(!p[i].slc && p[i].bank < 4 && row < ROWS && sb < SFTL_NUM_SB - 1);
        store_page(sb, row, p[i].data, p[i].meta);
        if (!row && erased_victim[sb] && !reused[sb]) {
            REQUIRE(erased_victim[sb] == 15);
            nreuse++;
            reused[sb] = 1;
        }
        if (!row && p[i].meta[0] == SFTL_MT_CONTEXT) nctx++;
        if (probe && (row < 2 || row >= ROWS - 2 || p[i].meta[0] == SFTL_MT_CONTEXT ||
            row == N_HOT_LBAS - 1 || row == N_HOT_LBAS || (!quick && row < N_HOT_LBAS)))
            verify_prefix();
    }
    return 0;
}

static const struct sftl_ops dense_ops = {dense_read, dense_erase, dense_program};

static void seed(void)
{
    struct sftl fs;
    REQUIRE(!sftl_init(&fs, &dense_ops, &live));
    REQUIRE(!sftl_load_vfl(&fs));
    REQUIRE(SFTL_NUM_SB == media_sb);
    fs.total_lbas = SFTL_TOTAL_LBAS;
    REQUIRE(!sftl_map_init(&fs.map, fs.total_lbas));
    fs.rec[1].type = SFTL_SB_CONTEXT;
    for (unsigned sb = 2; sb < FIRST_HOT; sb++) {
        fs.rec[sb].type = SFTL_SB_ERASED;
        fs.rec[sb].erases = 100; /* Bias reuse toward fresh victims. */
    }
    u32 next = 0;
    for (unsigned sb = 0; sb < media_sb; sb++) {
        if (sb && sb < FIRST_HOT) continue;
        bool hidden = sb + 1 == media_sb;
        /* Spread cold LBAs across the remaining data blocks. Block 0
         * precedes the checkpoint and five spares. */
        u32 remaining = media_sb - 1 - sb - (sb ? 0 : FIRST_HOT - 1);
        u32 n = hidden ? 16 : (HIDDEN - next) / remaining;
        if (sb >= FIRST_HOT && sb < FIRST_HOT + N_HOT) n = N_HOT_LBAS;
        REQUIRE(n && n <= SFTL_LBAS_PER_SB - 4);
        REQUIRE(!hidden || next == HIDDEN);
        spans[sb] = (struct span){next, n};
        fs.rec[sb].type = hidden ? SFTL_SB_OPEN : SFTL_SB_CLOSED;
        fs.rec[sb].btoc_flags = hidden ? 0 : 8;
        fs.rec[sb].valid = n;
        for (unsigned j = 0; j < n; j++)
            REQUIRE(!sftl_map_set(&fs.map, next++, sftl_vba(sb, j)));
        for (unsigned row = 0; row < (hidden ? 4 : ROWS); row++)
            live.p[sb][row] = &marker;
    }
    REQUIRE(next == SFTL_TOTAL_LBAS);
    u8 *d = malloc(SFTL_CTX_MAX_PAGES * SFTL_PAGE_SIZE);
    u8 *m = malloc(SFTL_CTX_MAX_PAGES * SFTL_META_PAGE);
    u32 n = 0;
    REQUIRE(d && m && !sftl_ctx_build(&fs, 1, 1u << 24, d, m, &n) && n == profile);
    for (unsigned i = 0; i < n / 4; i++)
        store_page(1, i, d + i * SFTL_PAGE_SIZE, m + i * SFTL_META_PAGE);
    free(d);
    free(m);
    drop(&fs);
}

static void mount_dense(struct sftl *fs)
{
    REQUIRE(!sftl_init(fs, &dense_ops, &live));
    REQUIRE(!sftl_mount(fs) && fs->total_lbas == SFTL_TOTAL_LBAS);
    REQUIRE(fs->reported_lbas == HIDDEN && fs->mapped_before == SFTL_TOTAL_LBAS);
}

/* Check every mapping, byte-compare every moved sector, every updated
 * sector, all hidden sectors and the boundaries of every cold span. */
static void inspect(struct sftl *fs)
{
    u8 actual[4096], expected[4096];
    u32 total = 0;
    for (unsigned sb = 0; sb < media_sb; sb++) {
        for (u32 j = 0; j < spans[sb].length; j++) {
            u32 lba = spans[sb].start + j;
            u32 v = sftl_map_get(&fs->map, lba);
            REQUIRE(v != SFTL_UNMAPPED && sftl_sb_of(v) < media_sb);
            REQUIRE(lba == total++);
            bool moved = v != sftl_vba(sb, j);
            bool updated = lba >= BASE && lba < BASE + COUNT;
            if (lba >= HIDDEN) REQUIRE(!moved);
            if (!moved && !updated && lba < HIDDEN && j &&
                j + 1 < spans[sb].length && !erased_victim[sb]) {
                REQUIRE(live.p[sb][j / 4] == &marker);
                continue;
            }
            unsigned version = updated ? gen[lba - BASE] : 1;
            REQUIRE(!sftl_read_lba(fs, lba, actual, NULL));
            bytes(expected, lba, version);
            if (memcmp(actual, expected, sizeof actual)) {
                fprintf(stderr, "unexpected bytes at lba=%u wanted generation=%u\n", lba, version);
                REQUIRE(false);
            }
            bytechecked++;
        }
    }
    REQUIRE(total == SFTL_TOTAL_LBAS);
    inspected += total;
}

/* Each probe mounts a fresh read-only view. Resume the original writer
 * after dropping the probe, without changing the medium. */
static void verify_prefix(void)
{
    struct sftl fs;
    cut = ++ncuts;
    bool old = writing;
    writing = false;
    mount_dense(&fs);
    inspect(&fs);
    drop(&fs);
    writing = old;
}

static void exercise(bool corrupt)
{
    struct sftl fs;
    u32 victims[SFTL_MAX_VICTIMS], nv, count;
    u32 list[SFTL_MAX_VICTIMS * SFTL_MAX_PAGES * SFTL_BANKS * SFTL_LBAS_PER_PAGE];
    scenario = "first reclaim";
    mount_dense(&fs);
    inspect(&fs);
    REQUIRE(!sftl_writer_start(&fs, 1));
    REQUIRE(!sftl_gc_plan(&fs, victims, &nv, list, &count));
    REQUIRE(nv == 4 && count == N_HOT_LBAS * nv);
    for (unsigned i = 0; i < nv; i++) REQUIRE(victims[i] == FIRST_HOT + i);
    writing = probe = true;
    REQUIRE(!sftl_gc(&fs));
    writing = probe = false;
    REQUIRE(reclaims == 4 && nctx == 1);
    /* At least the victim bank erases, context and selected relocation pages. */
    REQUIRE(ncuts >= nv * SFTL_BANKS + profile / 4 + (quick ? 4 : N_HOT_LBAS));
    drop(&fs);

    scenario = "low-spare writes";
    unsigned rounds = quick ? 6 : 20;
    for (unsigned i = 0; i < rounds; i++) {
        phase = i;
        u8 data[4096];
        unsigned off = (53 + 47 * i) % COUNT, version = 2 + i;
        mount_dense(&fs);
        inspect(&fs);
        REQUIRE(!sftl_writer_start(&fs, 1));
        unsigned old = nctx;
        bytes(data, BASE + off, version);
        writing = true;
        REQUIRE(!sftl_write(&fs, BASE + off, 1, data));
        if (nctx != old) nauto++;
        gen[off] = version;
        REQUIRE(!sftl_checkpoint(&fs));
        writing = false;
        if (corrupt && !i) {
            u32 v = sftl_map_get(&fs.map, BASE + off);
            u32 b, page, slot;
            REQUIRE(sftl_locate(&fs, v, &b, &page, &slot));
            REQUIRE(b < 4 && page < SFTL_MLC_PAGES);
            struct payload *p = (struct payload *)live.p[sftl_sb_of(v)][4 * page + b];
            REQUIRE(p && p != &marker);
            p->data[slot * SFTL_LBA_SIZE + 1023] ^= 1;
        }
        drop(&fs);
    }
    mount_dense(&fs);
    inspect(&fs);
    REQUIRE(!fs.replay_applied && nauto && nreuse && reclaims > 4);
    drop(&fs);
    fprintf(stderr, "profile=%u dense-LBAs=%u spares=5 reclaim-prefixes=%u "
            "write-cycles=%u automatic-GC-cycles=%u context-writes=%u "
            "seed-victims=%u reused=%u\n", profile, SFTL_TOTAL_LBAS, ncuts, rounds,
            nauto, nctx, reclaims, nreuse);
}

void run_pressure(bool sample, bool corrupt)
{
    quick = sample;
    memset(gen, 1, sizeof gen);
    seed();
    exercise(corrupt);
    for (unsigned sb = 0; sb < media_sb; sb++)
        for (unsigned b = 0; b < 4; b++) free_bank(b, sb);
    memset(spans, 0, sizeof spans);
    memset(erased_victim, 0, sizeof erased_victim);
    memset(reused, 0, sizeof reused);
    nctx = ncuts = nreuse = reclaims = nauto = 0;
    fprintf(stderr, "PASS dense map entries checked=%llu sectors byte-verified=%llu (cumulative)\n",
            inspected, bytechecked);
}
