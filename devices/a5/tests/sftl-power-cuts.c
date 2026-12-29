// SPDX-License-Identifier: GPL-2.0-only
/*
 * Run with tests/test-sftl-power-cuts.sh [--quick|--sanitize] from devices/a5.
 * The portable writer, map and replay code operate on synthetic pages.
 * No device path or captured image is accepted.
 *
 * Record a batch, overlapping updates and a checkpoint. Replay one
 * physical program or bank erase at a time, testing both a clean cut
 * and a last page reported as unreadable. Each mount must recover
 * the same user bytes as the corresponding prefix of the requests.
 * A rescue can move live pages, so verify the new map on a separate
 * remount before rolling the fixture back for the next cut.
 */
#include "sftl-fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(SFTL_BANKS == 4 && SFTL_LBA_SIZE == 4096 &&
               SFTL_LBAS_PER_PAGE == 4 && SFTL_BATCH_PAGES == 32, "unexpected layout");

#define SIG (sftl_geo.vfl_a - 1)
enum { MAXOPS = SFTL_MAX_PAGES * SFTL_BANKS + SFTL_CTX_MAX_PAGES + 16 };
/* Markers stand in for two header copies, two unrelated volume sectors,
 * and both adjacent sectors. No filesystems, private identifiers or dumps. */
static const u32 guards[] = {0, 4095, 16384, 655360, BASE - 1, BASE + COUNT};
#define NG (sizeof guards / sizeof guards[0])
enum kind { DATA, PAD, BTOC, CTX, ERASE, NKINDS };
struct request { unsigned start, count, gen; };
static const struct request requests[] = {
    {0, 128, 2}, /* maximum sized batch */
    {1, 6, 3}, {63, 2, 4}, {127, 1, 5}, /* overlapping sub-page updates */
};
#define NR (sizeof requests / sizeof requests[0])
struct op {
    enum kind kind;
    unsigned sb, row;
    const struct payload *pg;
    unsigned req, rel;
};
struct oracle { unsigned char gen[COUNT]; };
struct state {
    u64 ctx_weave, next_weave;
    u32 ctx_sb, ctx_lbas, replay;
    u32 vba[COUNT + NG + 16];
};
static struct op journal[MAXOPS];
struct image live;
static struct image baseline, before_continuation;
static struct payload *owned[MAXOPS * 3];
static u8 samples[6][COUNT][4096];
static unsigned allocated, nevents, req_index;
unsigned phase, cut, profile;
static unsigned long trials, mounts, checked, reads, continued;
static u32 loaded_size, loaded_sb;
u32 media_sb;
static bool negative_test;
const char *scenario = "baseline";
static bool writing, recovering;
static enum { OFF, REQUESTS, RECOVERY } tracing;
static unsigned long rescued;
static unsigned touched, touched_sb[MAXOPS];

static const struct payload *failed, *second_failed;
static unsigned fault_sb, fault_row;

void check(bool ok, const char *expr, const char *file, int line)
{
    if (ok) return;
    fprintf(stderr, "FAIL profile=%u scenario=%s cut=%u phase=%u %s:%d %s\n",
            profile, scenario, cut, phase, file, line, expr);
    exit(1);
}

/* Roll back just the superblocks touched by give_up_torn(), including
 * any bank erase. Page payloads are immutable once programmed. */
static void save_block(unsigned sb)
{
    if (!recovering) return;
    for (unsigned i = 0; i < touched; i++)
        if (touched_sb[i] == sb) return;
    REQUIRE(touched < MAXOPS);
    touched_sb[touched++] = sb;
    memcpy(before_continuation.p[sb], live.p[sb], sizeof live.p[sb]);
}

static struct payload *blank(void)
{
    REQUIRE(allocated < MAXOPS * 3);
    struct payload *p = calloc(1, sizeof(*p));
    REQUIRE(p);
    owned[allocated++] = p;
    return p;
}

static void pattern(u8 *out, u32 lba, unsigned gen)
{
    u32 x = 0x4f98c12au ^ lba ^ (gen << 24);
    for (unsigned i = 0; i < 4096; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        out[i] = x & 255;
    }
}

/* Minimal valid SLC log. Four usage tables, one VFL header, and a
 * synthetic signature. Blocks outside the mapped region are reserved. */
static void slc(unsigned bank, unsigned block, unsigned page, u8 *d, u8 *m, u8 *st)
{
    REQUIRE(bank < 4 && page < SFTL_SLC_PAGES);
    memset(d, 0, SFTL_PAGE_SIZE);
    memset(m, 0, SFTL_META_PAGE);
    *st = SFTL_ST_OK;
    if (block == SIG) {
        const u32 signature[] = {0x776d7278,0,6,1,1,0,2,2,0x20000,0,1,0,sftl_geo.sig_word12,2};
        REQUIRE(bank == 0 && page == 0);
        sftl_put32(d + 32, 1);
        sftl_put32(d + 36, 0x600);
        for (unsigned i = 0; i < 14; i++) sftl_put32(d + 128 + 4 * i, signature[i]);
        return;
    }
    REQUIRE(block == sftl_geo.vfl_a || block == sftl_geo.vfl_b);
    if (block != sftl_geo.vfl_a || page > 4) {
        *st = SFTL_ST_ERASED;
        return;
    }
    m[0] = SFTL_MT_VFL;
    sftl_put32(m + 4, ~(u32)page);
    if (page < 4) {
        sftl_put16(m + 1, page);
        for (unsigned sb = media_sb; sb < SFTL_BLOCKS; sb++)
            sftl_put16(d + 2 * sb, sb == SIG && page == 0 ? 0xc101 : 0xffff);
    } else {
        sftl_put16(m + 1, 0xffff);
        sftl_put32(d, 0xffffffffu);
        sftl_put32(d + 4, HIDDEN);
        sftl_put16(d + 12, media_sb);
        sftl_put16(d + 14, media_sb);
        for (unsigned i = 0; i < 4; i++) sftl_put32(d + 0x200 + 32 * i, i);
    }
}

int read_page(void *hw, unsigned bank, unsigned sb, unsigned page, bool is_slc,
              u8 *data, u8 *meta, u8 *st)
{
    struct image *img = hw;
    REQUIRE(img == &live);
    reads++;
    if (is_slc) {
        slc(bank, sb, page, data, meta, st);
        return 0;
    }
    REQUIRE(bank < 4 && sb < SFTL_NUM_SB && page < SFTL_MLC_PAGES);
    unsigned row = page * 4 + bank;
    const struct payload *p = img->p[sb][row];
    if (!p) {
        memset(data, 0xff, SFTL_PAGE_SIZE);
        memset(meta, 0xff, SFTL_META_PAGE);
        *st = SFTL_ST_ERASED;
    } else if (p == failed || p == second_failed) {
        if (p == failed) REQUIRE(sb == fault_sb && row == fault_row);
        /* The device explicitly signals a bad page. Never substitute
         * good data into the failed slot. */
        memset(data, 0xcc, SFTL_PAGE_SIZE);
        memset(meta, 0xcc, SFTL_META_PAGE);
        *st = SFTL_ST_RETIRED;
    } else {
        memcpy(data, p->data, SFTL_PAGE_SIZE);
        memcpy(meta, p->meta, SFTL_META_PAGE);
        *st = SFTL_ST_OK;
    }
    return 0;
}

/* This procedure models persistence. 'program' and 'erase' below are
 * allowed only for capture, recovery or an explicit follow-up write. */
static void apply(const struct op *e)
{
    REQUIRE(e->sb < SFTL_NUM_SB && e->row < ROWS);
    save_block(e->sb);
    if (e->kind == ERASE) {
        REQUIRE(e->row < 4);
        for (unsigned i = e->row; i < ROWS; i += 4) live.p[e->sb][i] = NULL;
    } else {
        REQUIRE(!live.p[e->sb][e->row] && e->pg);
        live.p[e->sb][e->row] = e->pg;
    }
}

static void record(struct op e)
{
    REQUIRE(writing);
    if (tracing) {
        REQUIRE(nevents < MAXOPS);
        journal[nevents++] = e;
    }
    apply(&e);
}

static int program(void *hw, const struct sftl_prog *p, unsigned n)
{
    REQUIRE(hw == &live && writing && n);
    if (tracing == REQUESTS && req_index < NR) {
        const struct request *r = &requests[req_index];
        REQUIRE(n == (r->start % 4 + r->count + 3) / 4);
    }
    for (unsigned i = 0; i < n; i++) {
        REQUIRE(!p[i].slc && p[i].block < SFTL_NUM_SB && p[i].bank < 4);
        REQUIRE(p[i].page < SFTL_MLC_PAGES);
        struct payload *pg = blank();
        memcpy(pg->data, p[i].data, sizeof pg->data);
        memcpy(pg->meta, p[i].meta, sizeof pg->meta);
        enum kind k;
        switch (pg->meta[0]) {
        case SFTL_MT_CONTEXT: k = CTX; break;
        case SFTL_MT_BTOC: k = BTOC; break;
        case SFTL_MT_USER:
            k = sftl_get32(pg->meta + 8) == SFTL_TOKEN_PAD ? PAD : DATA;
            break;
        default: REQUIRE(false); return -EIO;
        }
        if (tracing == REQUESTS) REQUIRE((req_index < NR) == (k == DATA));
        record((struct op){k, p[i].block, 4u * p[i].page + p[i].bank, pg, req_index, i});
    }
    return 0;
}

static int erase(void *hw, unsigned bank, unsigned sb)
{
    REQUIRE(hw == &live && writing && bank < 4 && sb < SFTL_NUM_SB);
    record((struct op){.kind=ERASE, .sb=sb, .row=bank});
    return 0;
}

static const struct sftl_ops ops = { read_page, erase, program };

static void reopen(struct sftl *fs)
{
    REQUIRE(!sftl_init(fs, &ops, &live));
    REQUIRE(!sftl_mount(fs));
    REQUIRE(fs->total_lbas == SFTL_TOTAL_LBAS && fs->reported_lbas == HIDDEN);
    REQUIRE(fs->shape[SFTL_NUM_SB - 1].width == 4 && fs->sig_block == SIG);
}

void drop(struct sftl *fs)
{
    sftl_writer_stop(fs);
    sftl_exit(fs);
}

/* Seed a synthetic older checkpoint. Give the final superblock 16
 * hidden sectors so a geometry mixup cannot pass silently. */
static void bootstrap(void)
{
    const unsigned sb = media_sb - 1;
    struct sftl fs;
    REQUIRE(!sftl_init(&fs, &ops, &live));
    REQUIRE(!sftl_load_vfl(&fs));
    REQUIRE(SFTL_NUM_SB == media_sb);
    fs.total_lbas = SFTL_TOTAL_LBAS;
    REQUIRE(!sftl_map_init(&fs.map, fs.total_lbas));
    fs.ctx_lbas = profile;
    for (unsigned i = 0; i < SFTL_NUM_SB; i++) fs.rec[i].type = SFTL_SB_ERASED;
    fs.rec[1].type = SFTL_SB_CONTEXT;
    fs.rec[sb].type = SFTL_SB_OPEN;
    fs.rec[sb].valid = 16;
    for (unsigned row = 0; row < 4; row++) {
        struct payload *p = blank();
        for (unsigned slot = 0; slot < 4; slot++) {
            unsigned i = row * 4 + slot;
            u8 *m = p->meta + 16 * slot;
            m[0] = SFTL_MT_INTERNAL;
            sftl_put48(m + 2, 1 + i);
            sftl_put32(m + 8, HIDDEN + i);
            pattern(p->data + slot * 4096, HIDDEN + i, 1);
            REQUIRE(!sftl_map_set(&fs.map, HIDDEN + i, sftl_vba(sb, i)));
        }
        live.p[sb][row] = p;
    }
    u8 *d = malloc(SFTL_CTX_MAX_PAGES * SFTL_PAGE_SIZE);
    u8 *m = malloc(SFTL_CTX_MAX_PAGES * SFTL_META_PAGE);
    u32 n = 0;
    REQUIRE(d && m && !sftl_ctx_build(&fs, 1, 100, d, m, &n) && n == profile);
    for (unsigned row = 0; row < n / 4; row++) {
        struct payload *p = blank();
        memcpy(p->data, d + row * sizeof p->data, sizeof p->data);
        memcpy(p->meta, m + row * sizeof p->meta, sizeof p->meta);
        live.p[1][row] = p;
    }
    free(d);
    free(m);
    drop(&fs);
}

static void capture(void)
{
    bootstrap();
    struct sftl fs;
    reopen(&fs);
    REQUIRE(!sftl_writer_start(&fs, 1));
    writing = true;
    for (unsigned i = 0; i < NG; i++) {
        u8 buf[4096];
        pattern(buf, guards[i], 1);
        REQUIRE(!sftl_write(&fs, guards[i], 1, buf));
    }
    REQUIRE(!sftl_write(&fs, BASE, COUNT, (const u8 *)samples[1]));
    REQUIRE(!sftl_checkpoint(&fs));
    drop(&fs);
    reopen(&fs);
    REQUIRE(fs.ctx_lbas == profile && fs.n_ctx == 2);
    REQUIRE(!sftl_writer_start(&fs, 1));
    baseline = live;
    tracing = REQUESTS;
    for (req_index = 0; req_index < NR; req_index++) {
        const struct request *r = &requests[req_index];
        REQUIRE(!sftl_write(&fs, BASE + r->start, r->count, samples[r->gen][r->start]));
    }
    REQUIRE(!sftl_checkpoint(&fs));
    tracing = OFF;
    writing = false;
    drop(&fs);
    live = baseline;
}

/* Derive expected user bytes from the submitted requests independently of
 * the writer's physical page bytes, metadata, map or replay routine. */
static void advance(struct oracle *o, const struct op *e)
{
    if (e->kind != DATA) return;
    REQUIRE(e->req < NR);
    const struct request *r = &requests[e->req];
    const unsigned start = (r->start & ~3u) + 4 * e->rel;
    REQUIRE(start < COUNT);
    for (unsigned i = start; i < start + 4; i++)
        if (r->start <= i && i < r->start + r->count) o->gen[i] = r->gen;
}

static unsigned mapped(const struct sftl_map *map)
{
    unsigned cnt = 0;
    for (unsigned i = 0; i < map->nleaf; i++) {
        if (!map->leaf[i]) continue;
        for (unsigned j = 0; j < 1024; j++)
            cnt += (map->leaf[i][j] != SFTL_UNMAPPED);
    }
    return cnt;
}

static void examine(struct sftl *fs, const struct oracle *o, struct state *s)
{
    s->ctx_weave = fs->ctx_weave;
    s->next_weave = fs->next_weave;
    s->ctx_sb = fs->ctx_sb;
    s->ctx_lbas = fs->ctx_lbas;
    s->replay = fs->replay_applied;
    REQUIRE(mapped(&fs->map) == COUNT + NG + 16);
    for (unsigned i = 0; i < COUNT + NG + 16; i++) {
        u32 lba = i < COUNT ? BASE + i :
                  (i < COUNT + NG ? guards[i - COUNT] : HIDDEN + (i - COUNT - NG));
        u8 actual[4096], expected[4096];
        unsigned gen = i < COUNT ? o->gen[i] : 1;
        pattern(expected, lba, gen);
        u32 v = sftl_map_get(&fs->map, lba);
        REQUIRE(v != SFTL_UNMAPPED && sftl_sb_of(v) < SFTL_NUM_SB);
        if (lba >= HIDDEN) REQUIRE(sftl_sb_of(v) == SFTL_NUM_SB - 1);
        REQUIRE(!sftl_read_lba(fs, lba, actual, NULL));
        if (memcmp(actual, expected, sizeof actual)) {
            fprintf(stderr, "unexpected bytes at lba=%u wanted generation=%u\n", lba, gen);
            REQUIRE(false);
        }
        s->vba[i] = v;
        checked++;
    }
}

static void restore(unsigned mark)
{
    recovering = writing = false;
    while (touched) {
        unsigned sb = touched_sb[--touched];
        memcpy(live.p[sb], before_continuation.p[sb], sizeof live.p[sb]);
    }
    while (allocated > mark) free(owned[--allocated]);
}

static void trial(const struct oracle *o)
{
    struct state first = {0}, second = {0};
    struct sftl fs;
    REQUIRE(!writing);
    phase = 1;
    reopen(&fs);
    examine(&fs, o, &first);
    phase = 2;
    unsigned mark = allocated;
    recovering = writing = failed != NULL;
    REQUIRE(!sftl_writer_start(&fs, 1));
    recovering = writing = false;
    loaded_size = fs.ctx_lbas;
    loaded_sb = fs.ctx_sb;
    REQUIRE(fs.wr && !fs.wr->wedged);
    struct state moved;
    const struct state *current = &first;
    if (touched) {
        examine(&fs, o, &moved);
        current = &moved;
        REQUIRE(!fs.rec[fault_sb].valid);
        rescued++;
    }
    for (unsigned i = 0; i < COUNT + NG + 16; i++) {
        const struct sftl_sb_rec *r = &fs.rec[sftl_sb_of(current->vba[i])];
        REQUIRE(r->valid && (r->type == SFTL_SB_CLOSED || r->type == SFTL_SB_OPEN ||
                              r->type == SFTL_SB_OPEN_ALT));
    }
    drop(&fs);
    if (touched) {
        struct state after;
        reopen(&fs);
        examine(&fs, o, &after);
        REQUIRE(!memcmp(moved.vba, after.vba, sizeof moved.vba));
        drop(&fs);
        restore(mark);
    }
    phase = 3;
    reopen(&fs);
    examine(&fs, o, &second);
    REQUIRE(first.ctx_weave == second.ctx_weave && first.ctx_sb == second.ctx_sb &&
            first.ctx_lbas == second.ctx_lbas && first.next_weave == second.next_weave &&
            first.replay == second.replay && !memcmp(first.vba, second.vba, sizeof first.vba));
    drop(&fs);
    phase = 0;
    trials++;
    mounts += 2;
}

/* On selected readable cuts, fork the model in memory, make another
 * overlapping write, checkpoint it and prove it survives a fresh mount.
 * The recovery path never changes the image used for subsequent cuts. */
static void continue_writing(const struct oracle *o)
{
    const char *saved = scenario;
    scenario = "continuation";
    const unsigned mark = allocated;
    struct oracle after = *o;
    struct sftl fs;
    struct state state;
    u8 data[4096];
    const unsigned offset = 53;
    before_continuation = live;
    REQUIRE(!tracing && !failed && !writing);
    reopen(&fs);
    REQUIRE(!sftl_writer_start(&fs, 1));
    pattern(data, BASE + offset, 6);
    writing = true;
    REQUIRE(!sftl_write(&fs, BASE + offset, 1, data));
    REQUIRE(!sftl_checkpoint(&fs));
    writing = false;
    drop(&fs);
    after.gen[offset] = 6;
    reopen(&fs);
    examine(&fs, &after, &state);
    REQUIRE(state.replay == 0);
    drop(&fs);
    continued++;
    live = before_continuation;
    while (allocated > mark) free(owned[--allocated]);
    scenario = saved;
}

static void serial(bool quick)
{
    unsigned counts[NKINDS] = {0}, did = 0, bad = 0;
    unsigned long initial = rescued;
    struct oracle o;
    memset(&o, 1, sizeof o);
    scenario = "initial";
    cut = 0;
    if (negative_test) {
        /* Flip one byte inside the final hidden LBA, leaving its metadata
         * and success status intact. The monitor must reject these bytes. */
        const unsigned sb = media_sb - 1;
        struct payload *bad_page = blank();
        *bad_page = *live.p[sb][3];
        bad_page->data[SFTL_PAGE_SIZE - 1] ^= 1;
        live.p[sb][3] = bad_page;
    }
    trial(&o);
    for (unsigned i = 0; i < nevents; i++) {
        struct op *e = &journal[i];
        counts[e->kind]++;
        cut = i + 1;
        if (e->kind != ERASE && (e->kind != PAD || !quick)) {
            scenario = "retired";
            failed = e->pg;
            fault_sb = e->sb;
            fault_row = e->row;
            REQUIRE(!live.p[e->sb][e->row]);
            live.p[e->sb][e->row] = failed;
            unsigned long prior = rescued;
            trial(&o);
            /* A torn open block has live LBAs to relocate except at row zero.
             * An unreadable checkpoint never carries live user sectors. */
            REQUIRE(rescued == prior + (e->kind != CTX && e->row != 0));
            live.p[e->sb][e->row] = NULL;
            failed = NULL;
            bad++;
        }
        scenario = "ordered";
        apply(e);
        advance(&o, e);
        if (quick && e->kind == PAD && counts[PAD] != 1 && i % 251) continue;
        trial(&o);
        if (e->kind == CTX) {
            unsigned n = counts[CTX];
            if (n < SFTL_CTX_PAGES) {
                REQUIRE(loaded_sb != e->sb);
            } else {
                REQUIRE(loaded_sb == e->sb && loaded_size == 4 * n);
                if (n > SFTL_CTX_PAGES) {
                    for (unsigned j = 0; j < 4; j++) {
                        const u8 *d = e->pg->data + SFTL_LBA_SIZE * j;
                        REQUIRE(sftl_get32(d) == 0xffffffffu &&
                                sftl_get32(d + 4) == 0xffffffffu);
                    }
                }
            }
        }
        if ((e->kind == DATA &&
            (counts[DATA] == 1 || counts[DATA] == 17 || counts[DATA] == 32 || counts[DATA] == 37)) ||
            (e->kind == PAD && counts[PAD] == 1) || e->kind == BTOC ||
            e->kind == CTX || i + 1 == nevents)
            continue_writing(&o);
        did++;
    }
    REQUIRE(counts[DATA] == 37 && counts[CTX] == profile / 4 &&
            counts[DATA] + counts[PAD] + counts[BTOC] == ROWS && counts[ERASE] == 12);
    REQUIRE(!quick ? did == nevents : did > 0);

    REQUIRE(bad == nevents - counts[ERASE] - (quick ? counts[PAD] : 0));
    fprintf(stderr, "profile=%u log data=%u padding=%u table=%u context=%u bank-erase=%u\n",
            profile, counts[DATA], counts[PAD], counts[BTOC], counts[CTX], counts[ERASE]);
    fprintf(stderr, "ordered=%u unreadable=%u relocated=%lu checkpoint pages=%u..%u\n",
            did + 1, bad, rescued - initial, SFTL_CTX_PAGES, counts[CTX]);
}

/* Out-of-order bank completion is deliberately counterfactual here.
 * Exercise two rows per bank, including holes in the first stripe.
 * Characterize the current prefix rule separately. A page past the
 * first hole is deliberately excluded from the expected data. This
 * does not establish durability for an out-of-order writer. */
static void skewed(void)
{
    unsigned first = 0, tried = 0, hidden = 0;
    while (first < nevents && journal[first].kind == ERASE) first++;
    REQUIRE(first + 8 <= nevents);
    for (unsigned i = 0; i < 8; i++)
        REQUIRE(journal[first+i].kind == DATA && journal[first+i].row == i);
    scenario = "hypothetical-skew";
    live = baseline;
    for (unsigned i = 0; i < first; i++) apply(&journal[i]);
    unsigned sb = journal[first].sb;
    for (unsigned code = 0; code < 81; code++) {
        struct oracle o;
        memset(&o, 1, sizeof o);
        unsigned mask = 0, x = code, prefix = 0;
        for (unsigned b = 0; b < 4; b++, x /= 3) {
            if (x % 3 >= 1) mask |= 1u << b;
            if (x % 3 == 2) mask |= 1u << (4 + b);
        }
        if (!(mask & (mask + 1))) continue;
        cut = mask;
        for (unsigned i = 0; i < 8; i++) {
            if (mask & (1u << i)) {
                apply(&journal[first+i]);
                if (prefix == i) {
                    advance(&o, &journal[first+i]);
                    prefix++;
                } else hidden++;
            }
        }
        trial(&o);
        for (unsigned i = 0; i < 8; i++) live.p[sb][i] = NULL;
        tried++;
    }
    REQUIRE(tried == 72 && hidden == 179);
    fprintf(stderr, "profile=%u hypothetical-skew=%u pages beyond first gap=%u\n",
            profile, tried, hidden);
}

/* Interrupt recovery of a torn checkpoint. The original unreadable
 * page stays retired while we cut each prefix of the recovery writes. */
static void capture_recovery(struct oracle *o)
{
    capture();
    /* Lose power when writing the first padding page. All four data
     * requests have already returned success. Derive the expected bytes
     * from these requests, independent of any relocation or replay. */
    memset(o, 1, sizeof *o);
    for (unsigned i = 0; i < NR; i++)
        memset(o->gen + requests[i].start, requests[i].gen, requests[i].count);
    unsigned data = 0;
    for (unsigned i = 0; i < nevents; i++) {
        struct op *op = &journal[i];
        apply(op);
        if (op->kind == DATA) data++;
        if (op->kind != PAD) continue;
        REQUIRE(data == 37);
        failed = op->pg;
        fault_sb = op->sb;
        fault_row = op->row;
        break;
    }
    REQUIRE(failed && fault_row == 37);
    /* Discard the tail of the earlier checkpoint and capture only
     * the recovery transaction and its subsequent checkpoint. */
    while (allocated && owned[allocated - 1] != failed) free(owned[--allocated]);
    REQUIRE(allocated);
    struct state state;
    struct sftl fs;
    reopen(&fs);
    examine(&fs, o, &state);
    nevents = 0;
    tracing = RECOVERY;
    recovering = writing = true;
    REQUIRE(!sftl_writer_start(&fs, 1));
    REQUIRE(fs.wr->need_commit && !fs.rec[fault_sb].valid);
    REQUIRE(!sftl_checkpoint(&fs));
    drop(&fs);
    tracing = OFF;
    /* Roll back the medium but retain the newly recorded payloads. */
    restore(allocated);
    REQUIRE(nevents == ROWS + 12 + profile / 4);
}

static void retry_cut(const struct oracle *expected, bool corrupt)
{
    struct oracle next = *expected;
    struct state s;
    struct sftl fs;
    u8 data[4096];
    unsigned mark = allocated;
    phase = 1;
    reopen(&fs);
    if (corrupt) {
        u32 vba = sftl_map_get(&fs.map, BASE + 53);
        u32 b, page, slot;
        REQUIRE(sftl_locate(&fs, vba, &b, &page, &slot));
        REQUIRE(b < 4 && page < SFTL_MLC_PAGES && live.p[sftl_sb_of(vba)][page * 4 + b]);
        struct payload *p = blank();
        *p = *live.p[sftl_sb_of(vba)][page * 4 + b];
        p->data[SFTL_LBA_SIZE * slot + 8] ^= 1;
        live.p[sftl_sb_of(vba)][page * 4 + b] = p;
        fs.cache_valid = false;
    }
    examine(&fs, expected, &s);
    phase = 2;
    recovering = writing = true;
    REQUIRE(!sftl_writer_start(&fs, 1));
    REQUIRE(!fs.wr->wedged);
    examine(&fs, expected, &s);
    pattern(data, BASE + 53, 6);
    REQUIRE(!sftl_write(&fs, BASE + 53, 1, data));
    REQUIRE(!sftl_checkpoint(&fs));
    drop(&fs);
    phase = 3;
    writing = false;
    next.gen[53] = 6;
    reopen(&fs);
    examine(&fs, &next, &s);
    REQUIRE(!s.replay);
    drop(&fs);
    restore(mark);
    phase = 0;
    trials++;
}

static void repeated_cuts(bool quick)
{
    unsigned counts[NKINDS] = {0}, ordered = 0, torn = 0;
    struct oracle o;
    scenario = "first tear";
    capture_recovery(&o);
    for (unsigned i = 0; i < nevents; i++) {
        struct op *e = &journal[i];
        cut = i + 1;
        apply(e);
        if (quick && e->kind == PAD && counts[PAD] && (i % 251) && e->row + 2 != ROWS)
            continue;
        counts[e->kind]++;
        if (e->kind != ERASE) {
            scenario = "second unreadable";
            second_failed = e->pg;
            retry_cut(&o, false);
            second_failed = NULL;
            torn++;
        }
        scenario = "second ordered";
        retry_cut(&o, negative_test && e->kind == DATA && e->row == 16);
        ordered++;
    }
    REQUIRE(quick ? counts[PAD] >= 2 : ordered == nevents);
    REQUIRE(counts[DATA] == 32 && counts[ERASE] == 12 && counts[BTOC] == 1 &&
            counts[CTX] == profile / 4 && ordered == torn + 12);
    fprintf(stderr, "profile=%u repeated-cuts=%u ordered=%u retired=%u "
            "boundaries data=%u padding=%u table=%u context=%u bank-erase=%u\n",
            profile, ordered + torn, ordered, torn, counts[DATA], counts[PAD],
            counts[BTOC], counts[CTX], counts[ERASE]);
    failed = NULL;
}

int main(int argc, char **argv)
{
    REQUIRE(argc == 2 || argc == 3);
    bool retry = !strcmp(argv[1], "retry");
    bool pressure = !strcmp(argv[1], "pressure");
    REQUIRE(retry || pressure || !strcmp(argv[1], "cuts"));
    negative_test = argc == 3 && !strcmp(argv[2], "--negative-control");
    bool quick = negative_test || (argc == 3 && !strcmp(argv[2], "--quick"));
    REQUIRE(quick || argc == 2);
    for (unsigned i = 1; i < 6; i++)
        for (unsigned j = 0; j < COUNT; j++) pattern(samples[i][j], BASE+j, i);
    const char fw080100p[16] = "080100P";
    const char reference[16] = "040472P_HYNIX_B_";
    REQUIRE(!sftl_geo_select_package(1064, 256, 128, reference));
    REQUIRE(SFTL_TREE_PAD == 32);
    REQUIRE(sftl_ctx_tree_lbas(16) == 32 && sftl_ctx_tree_lbas(33) == 48);
    for (unsigned layout = 0; layout < 3; layout++) {
        int ret = layout == 2 ? sftl_geo_select_package(1064, 256, 128, fw080100p) :
                  layout == 1 ? sftl_geo_select(2088, 128, 64) :
                                sftl_geo_select(1064, 256, 128);
        REQUIRE(!ret);
        if (layout == 2) {
            REQUIRE(SFTL_TREE_PAD == 16);
            REQUIRE(sftl_ctx_tree_lbas(16) == 16 && sftl_ctx_tree_lbas(17) == 32 &&
                    sftl_ctx_tree_lbas(32) == 32 && sftl_ctx_tree_lbas(33) == 48);
        }
        /* Exercise VFL overrides on the 1064-block profiles. */
        media_sb = layout == 2 ? 1054 : layout == 1 ? SFTL_NUM_SB : 1056;
        profile = SFTL_CTX_TREE_VBA + SFTL_TREE_PAD;
        if (layout == 2) REQUIRE(profile == 40);
        fprintf(stderr, "layout=%s superblocks=%u\n", sftl_geo.name, media_sb);
        if (pressure) {
            run_pressure(quick, negative_test);
        } else if (retry) {
            repeated_cuts(quick);
        } else {
            capture();
            serial(quick);
            skewed();
        }
        restore(0);
        nevents = cut = phase = 0;
        memset(&live, 0, sizeof live);
        memset(&baseline, 0, sizeof baseline);
        scenario = "baseline";
    }
    if (pressure) return 0;
    if (retry) {
        REQUIRE(checked == (3 * trials + 3) * (COUNT + NG + 16));
        fprintf(stderr, "PASS follow-up write, checkpoint and remount after %lu second cuts, "
                "%lu sector checks\n", trials, checked);
        return 0;
    }
    REQUIRE(mounts == 2 * trials && continued == 57 &&
            checked == (mounts + continued + 2 * rescued) * (COUNT + NG + 16));
    fprintf(stderr, "successful follow-up write, checkpoint and remount cases=%lu\n", continued);
    fprintf(stderr, "PASS %s cuts=%lu cut-mounts=%lu checked-4KiB-sectors=%lu reads=%lu\n",
            quick ? "sample" : "full", trials, mounts, checked, reads);
    return 0;
}
