/*
 * sftlbd -- SFTL-compatible read/write NBD block device over a preallocated
 * iOS Data file on the A6X iPad 4 (p102ap).
 *
 * Safety invariants:
 *   - Strictly fenced to ONLY the SFTL LBAs belonging to the preallocated
 *     iOS file (/private/var/linux-disk.img, mapped via F_LOG2PHYS_EXT + LwVM).
 *   - Never touches LBA 0 (LwVM header), System, HFS+ metadata, or /persist.
 *   - Never erases any superblock b < 64 or any superblock with sb_ios_live[b] > 0.
 *   - Writes standard 4092-chunk SFTL superblocks with 4-chunk BTOC (slot 7 last),
 *     identical in format to sftlstore.c (verified accepted by iOS 8.4.1).
 *
 * Usage:
 *   sftlbd info <extents_file>                 (read-only census)
 *   sftlbd reclaim-dead <extents_file> [max]   (erase dead SBs: ios_live=0, lin_live=0)
 *   sftlbd reclaim-init <extents_file> [max]   (ONE-TIME before mkfs: erase pure-linux SBs)
 *   sftlbd serve <extents_file> [/dev/nbd0]    (read/write NBD block device)
 *
 * Build:
 *   arm-linux-gnueabihf-gcc -static -O2 -Wall -DPPN_A6X -D_FILE_OFFSET_BITS=64 \
 *       -o sftlbd tools/nand/sftlbd.c tools/nand/ppn.c
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/nbd.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PPNW_LIB
#define send ppnw_send
#include "ppnw.c"
#undef send

#define NLBA        (PPN_DISK_BYTES / 4096)
#define LWVM_CHUNK  (32ull << 20)
#define LWVM_HDR    0xf000
#define LWVM_FREE   0xf3ff
#define NONE_LOC    0xffffffffu
#define SB_CHUNKS   4092
#define PAD_RESERVE 4096    /* first 4096 virtual LBAs (16 MiB) reserved for contiguous BTOC padding */
#define NSLOT       8
#define MAX_RUNS    1020    /* 4-chunk BTOC holds 1024 entries; leave room for pad run + terminator */

enum {
    SB_OTHER  = 0,
    SB_ERASED = 1,
    SB_CLOSED = 2,
    SB_OPEN   = 3,
};

static inline int slot_bus(int s) { return s & 1; }
static inline int slot_cau(int s) { return s >> 1; }

static inline uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t le48(const uint8_t *p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40);
}

/* Global SFTL state */
static uint32_t *lba_loc;             /* NLBA entries: (sb << 12) | idx, or NONE_LOC */
static uint8_t  *is_linux_lba;        /* NLBA bytes: 1 if owned by our container */
static uint32_t *virt_to_lba;         /* n_virt entries: virtual 4K block -> SFTL LBA */
static uint32_t  n_virt;              /* exposed virtual 4K blocks */
static uint32_t  pad_lba_base;        /* contiguous 4092-LBA padding range */

static uint8_t   sb_state[PPN_BLOCKS];
static uint16_t  sb_ios_live[PPN_BLOCKS];
static uint16_t  sb_lin_live[PPN_BLOCKS];
static uint64_t  max_seq;

/* Buffers for superblock programming & scanning */
static uint8_t sbimg[NSLOT][PPN_PAGES][PPN_PAGE_RAW] __attribute__((aligned(4)));
static uint8_t scan_buf[PPN_PAGE_RAW] __attribute__((aligned(4)));
static uint8_t btoc_raw[2 * 4 * 4096];

/* Small LRU page read cache (64 pages = 1 MiB) */
#define PCACHE_N 64
struct pcache_ent {
    uint32_t key; /* (sb << 10) | (slot << 7) | pg, +1; 0 = empty */
    uint8_t  data[PPN_PAGE_RAW] __attribute__((aligned(4)));
};
static struct pcache_ent pcache[PCACHE_N];
static uint32_t pcache_next;

static void pcache_invalidate(void)
{
    for (int i = 0; i < PCACHE_N; i++)
        pcache[i].key = 0;
}

/* Write-back dirty cache: up to SB_CHUNKS (4092) dirty 4 KiB blocks */
#define DIRTY_HASH_SZ 8192 /* power of 2, > 2 * SB_CHUNKS */
struct dirty_ent {
    uint32_t lba;
    uint8_t  data[4096];
};
static struct dirty_ent *dirty_pool;  /* SB_CHUNKS entries (~16 MiB) */
static int dirty_count;
static int dirty_ht[DIRTY_HASH_SZ];   /* hash table: index into dirty_pool, or -1 */

static void dirty_init(void)
{
    dirty_pool = malloc((size_t)(SB_CHUNKS + 64) * sizeof(struct dirty_ent));
    if (!dirty_pool) {
        fprintf(stderr, "sftlbd: oom allocating dirty_pool\n");
        exit(1);
    }
    dirty_count = 0;
    for (int i = 0; i < DIRTY_HASH_SZ; i++)
        dirty_ht[i] = -1;
}

static inline uint32_t lba_hash(uint32_t lba)
{
    return (lba * 2654435761u) & (DIRTY_HASH_SZ - 1);
}

static int dirty_find(uint32_t lba)
{
    uint32_t h = lba_hash(lba);
    for (int step = 0; step < DIRTY_HASH_SZ; step++) {
        int idx = dirty_ht[(h + step) & (DIRTY_HASH_SZ - 1)];
        if (idx < 0)
            return -1;
        if (dirty_pool[idx].lba == lba)
            return idx;
    }
    return -1;
}

static void dirty_rebuild_ht(void)
{
    for (int i = 0; i < DIRTY_HASH_SZ; i++)
        dirty_ht[i] = -1;
    for (int i = 0; i < dirty_count; i++) {
        uint32_t h = lba_hash(dirty_pool[i].lba);
        while (dirty_ht[h] >= 0)
            h = (h + 1) & (DIRTY_HASH_SZ - 1);
        dirty_ht[h] = i;
    }
}

static void dirty_put(uint32_t lba, const uint8_t data[4096])
{
    int idx = dirty_find(lba);
    if (idx >= 0) {
        memcpy(dirty_pool[idx].data, data, 4096);
        return;
    }
    idx = dirty_count++;
    dirty_pool[idx].lba = lba;
    memcpy(dirty_pool[idx].data, data, 4096);
    uint32_t h = lba_hash(lba);
    while (dirty_ht[h] >= 0)
        h = (h + 1) & (DIRTY_HASH_SZ - 1);
    dirty_ht[h] = idx;
}

/* ---- Low-level PPN helpers ---- */

static void extract_4k(const uint8_t *raw_chunk, uint8_t *out)
{
    memcpy(out, raw_chunk, PPN_META_OFF);
    memcpy(out + PPN_META_OFF, raw_chunk + PPN_META_OFF + 16, 4096 - PPN_META_OFF);
}

static int read_page_cached(int sb, int slot, int pg, uint8_t **out_ptr)
{
    uint32_t key = ((uint32_t)sb << 10) | ((uint32_t)slot << 7) | (uint32_t)pg;
    for (int i = 0; i < PCACHE_N; i++) {
        if (pcache[i].key == key + 1) {
            *out_ptr = pcache[i].data;
            return 0;
        }
    }
    unsigned p = pcache_next++ % PCACHE_N;
    uint8_t st = 0;
    pcache[p].key = 0;
    if (ppn_read_page(slot_bus(slot), 0, PPN_ROW(slot_cau(slot), sb, pg),
                      pcache[p].data, PPN_PAGE_RAW, &st) || !PPN_ST_OK(st)) {
        fprintf(stderr, "sftlbd: read_page sb=%d slot=%d pg=%d failed (st=0x%02x)\n", sb, slot, pg, st);
        return -1;
    }
    pcache[p].key = key + 1;
    *out_ptr = pcache[p].data;
    return 0;
}

static int read_lba_nand(uint32_t lba, uint8_t out[4096])
{
    if (lba >= NLBA || lba_loc[lba] == NONE_LOC) {
        memset(out, 0, 4096);
        return 0;
    }
    uint32_t loc = lba_loc[lba];
    int sb = (int)(loc >> 12);
    int idx = (int)(loc & 0xfffu);
    int pg = idx / 32;
    int slot = (idx % 32) / 4;
    int k = idx % 4;
    uint8_t *pgdata = NULL;
    if (read_page_cached(sb, slot, pg, &pgdata))
        return -1;
    const uint8_t *c = pgdata + k * PPN_CHUNK;
    uint32_t got = le32(c + PPN_META_OFF + 8);
    if (got != lba) {
        fprintf(stderr, "sftlbd: meta lba mismatch: want %u got %u at sb=%d slot=%d pg=%d k=%d\n",
                lba, got, sb, slot, pg, k);
        return -1;
    }
    extract_4k(c, out);
    return 0;
}

static int sb_fully_erased(int blk)
{
    for (int s = 0; s < NSLOT; s++) {
        uint8_t st0 = 0, st1 = 0;
        if (ppn_read_page(slot_bus(s), 0, PPN_ROW(slot_cau(s), blk, 0), scan_buf, 1040, &st0) ||
            st0 != PPN_ST_ERASED)
            return 0;
        if (ppn_read_page(slot_bus(s), 0, PPN_ROW(slot_cau(s), blk, PPN_PAGES - 1), scan_buf, 1040, &st1) ||
            st1 != PPN_ST_ERASED)
            return 0;
    }
    return 1;
}
static int erase_sb_safe(int blk)
{
    if (blk < MIN_BLOCK || blk >= PPN_BLOCKS) {
        fprintf(stderr, "sftlbd: REFUSING erase of out-of-range blk %d\n", blk);
        return -1;
    }
    if (sb_ios_live[blk] != 0) {
        fprintf(stderr, "sftlbd: REFUSING erase of blk %d with %u iOS live chunks!\n",
                blk, sb_ios_live[blk]);
        return -1;
    }
    int bad = 0;
    for (int s = 0; s < NSLOT; s++) {
        if (erase_block(slot_bus(s), slot_cau(s), blk))
            bad = 1;
    }
    if (bad || !sb_fully_erased(blk)) {
        fprintf(stderr, "sftlbd: erase_sb %d failed or not fully erased\n", blk);
        sb_state[blk] = SB_OTHER;
        return -1;
    }
    sb_state[blk] = SB_ERASED;
    sb_lin_live[blk] = 0;
    pcache_invalidate();
    return 0;
}

/* ---- Startup BTOC scan + LwVM ---- */

static void btoc_read_page(int bus, int blk, uint8_t *data_16k, uint8_t *meta_16)
{
    uint8_t st = 0;
    if (ppn_read_page(bus, 0, PPN_ROW(3, blk, PPN_PAGES - 1), scan_buf, PPN_PAGE_RAW, &st) || !PPN_ST_OK(st)) {
        memset(data_16k, 0, 4 * 4096);
        memset(meta_16, 0xff, 16);
        return;
    }
    for (int k = 0; k < 4; k++)
        extract_4k(scan_buf + k * PPN_CHUNK, data_16k + k * 4096);
    memcpy(meta_16, scan_buf + PPN_META_OFF, 16);
}

static void scan_all_sbs(void)
{
    uint64_t *lba_seq = calloc((size_t)NLBA, sizeof(uint64_t));
    if (!lba_seq) {
        fprintf(stderr, "sftlbd: oom lba_seq\n");
        exit(1);
    }
    memset(lba_loc, 0xff, (size_t)NLBA * sizeof(uint32_t));
    memset(sb_state, SB_OTHER, sizeof(sb_state));
    max_seq = 0;

    int closed = 0, open_sbs = 0, erased = 0, other = 0;
    uint8_t m1[16], m0[16];

    for (int b = 1; b < PPN_BLOCKS; b++) {
        btoc_read_page(1, b, btoc_raw + 4 * 4096, m1);
        if (m1[0] == 0x1c) {
            uint64_t base = le48(m1 + 2);
            uint32_t range = le32(m1 + 8);
            uint32_t nch = m1[12] | ((uint32_t)m1[13] << 8);
            if (range < (1u << 20) && base + range > max_seq)
                max_seq = base + range;
            const uint8_t *ent = btoc_raw + 4 * 4096;
            uint32_t max_e = 1024;
            if (nch == 8) {
                btoc_read_page(0, b, btoc_raw, m0);
                ent = btoc_raw;
                max_e = 2048;
            } else if (nch != 4) {
                sb_state[b] = SB_OTHER;
                other++;
                continue;
            }
            uint32_t idx = 0;
            for (uint32_t e = 0; e < max_e; e++, ent += 16) {
                uint32_t sa = le32(ent + 0);
                uint32_t lba = le32(ent + 8);
                uint32_t span = le32(ent + 12);
                if (!span)
                    break;
                if (lba < NLBA) {
                    for (uint32_t j = 0; j < span; j++) {
                        uint32_t l = lba + j;
                        if (l < NLBA) {
                            uint64_t q = base + sa + j;
                            if (q >= lba_seq[l]) {
                                lba_seq[l] = q;
                                lba_loc[l] = ((uint32_t)b << 12) | ((idx + j) & 0xfffu);
                            }
                        }
                    }
                }
                idx += span;
            }
            sb_state[b] = SB_CLOSED;
            closed++;
            continue;
        }

        /* Not closed BTOC: check slot 0 page 0 */
        uint8_t st0 = 0;
        if (ppn_read_page(0, 0, PPN_ROW(0, b, 0), scan_buf, 1040, &st0) == 0) {
            if (st0 == PPN_ST_ERASED) {
                sb_state[b] = SB_ERASED;
                erased++;
            } else if (PPN_ST_OK(st0)) {
                sb_state[b] = SB_OPEN;
                open_sbs++;
                int done = 0;
                for (int pg = 0; pg < PPN_PAGES && !done; pg++) {
                    for (int s = 0; s < NSLOT && !done; s++) {
                        uint8_t stp = 0;
                        if (ppn_read_page(slot_bus(s), 0, PPN_ROW(slot_cau(s), b, pg), scan_buf,
                                          3 * PPN_CHUNK + PPN_META_OFF + 16, &stp)) {
                            done = 1;
                            break;
                        }
                        if (stp == PPN_ST_ERASED) {
                            done = 1;
                            break;
                        }
                        if (!PPN_ST_OK(stp))
                            continue;
                        for (int k = 0; k < 4; k++) {
                            const uint8_t *cm = scan_buf + k * PPN_CHUNK + PPN_META_OFF;
                            if (cm[0] == 1) {
                                uint64_t q = le48(cm + 2);
                                uint32_t l = le32(cm + 8);
                                if (q > max_seq) max_seq = q;
                                if (l < NLBA && q >= lba_seq[l]) {
                                    lba_seq[l] = q;
                                    lba_loc[l] = ((uint32_t)b << 12) | (uint32_t)(pg * 32 + s * 4 + k);
                                }
                            }
                        }
                    }
                }
            } else {
                sb_state[b] = SB_OTHER;
                other++;
            }
        } else {
            sb_state[b] = SB_OTHER;
            other++;
        }
    }
    free(lba_seq);
    fprintf(stderr, "sftlbd: scan done: closed=%d open=%d erased=%d other=%d max_seq=%llu\n",
            closed, open_sbs, erased, other, (unsigned long long)max_seq);
}

struct lwvm_part {
    char name[40];
    uint64_t size;
    uint32_t nchunks;
    uint16_t phys[1024];
};
static struct lwvm_part data_part;

static int lwvm_load_data(void)
{
    uint8_t h[4096];
    static const uint8_t magic[16] = { 0x6a, 0x90, 0x88, 0xcf, 0x8a, 0xfd, 0x63, 0x0a,
                                       0xe3, 0x51, 0xe2, 0x48, 0x87, 0xe0, 0xb9, 0x8b };
    if (read_lba_nand(0, h) || memcmp(h, magic, 16)) {
        fprintf(stderr, "sftlbd: no LwVM header at LBA 0\n");
        return -1;
    }
    uint32_t n;
    memcpy(&n, h + 0x28, 4);
    const uint8_t *map = h + 0x800;
    for (uint32_t i = 0; i < n && i < 12; i++) {
        struct lwvm_part p;
        memset(&p, 0, sizeof(p));
        const uint8_t *r = h + 0x200 + i * 0x80;
        uint64_t begin, end;
        memcpy(&begin, r + 32, 8);
        memcpy(&end, r + 40, 8);
        for (int c = 0; c < 36; c++)
            p.name[c] = (char)r[56 + 2 * c];
        p.name[36] = 0;
        for (int c = 0; c < 1024; c++) {
            uint16_t v = (uint16_t)(map[2 * c] | (map[2 * c + 1] << 8));
            if (v == LWVM_HDR || v == LWVM_FREE || (v >> 12) != i)
                continue;
            if ((v & 0xfff) < 1024)
                p.phys[v & 0xfff] = (uint16_t)c;
            if ((v & 0xfff) + 1u > p.nchunks)
                p.nchunks = (v & 0xfff) + 1u;
        }
        p.size = end - begin;
        if (p.size > (uint64_t)p.nchunks * LWVM_CHUNK)
            p.size = (uint64_t)p.nchunks * LWVM_CHUNK;
        if (!strcmp(p.name, "Data")) {
            data_part = p;
            return 0;
        }
    }
    fprintf(stderr, "sftlbd: Data partition not found in LwVM\n");
    return -1;
}

static uint32_t data_off_to_lba(uint64_t off)
{
    uint32_t chunk = (uint32_t)(off / LWVM_CHUNK);
    uint64_t in_chunk = off % LWVM_CHUNK;
    uint32_t disk_chunk = data_part.phys[chunk];
    return (uint32_t)(((uint64_t)disk_chunk * LWVM_CHUNK + in_chunk) / 4096);
}

static int load_extents(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        return -1;
    }
    /* First pass: total blocks */
    char line[256];
    uint64_t total_bytes = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long foff, doff, len;
        if (sscanf(line, "EXT %llx %llx %llx", &foff, &doff, &len) == 3)
            total_bytes += len;
    }
    uint64_t total_lbas = total_bytes / 4096;
    if (total_lbas <= PAD_RESERVE) {
        fprintf(stderr, "sftlbd: extent file too small (%llu LBAs)\n", (unsigned long long)total_lbas);
        fclose(f);
        return -1;
    }

    n_virt = (uint32_t)(total_lbas - PAD_RESERVE);
    virt_to_lba = malloc((size_t)n_virt * sizeof(uint32_t));
    if (!virt_to_lba) {
        fprintf(stderr, "sftlbd: oom virt_to_lba\n");
        fclose(f);
        return -1;
    }
    memset(is_linux_lba, 0, NLBA);

    rewind(f);
    uint64_t idx = 0;
    uint32_t pad_first = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long foff, doff, len;
        if (sscanf(line, "EXT %llx %llx %llx", &foff, &doff, &len) != 3)
            continue;
        for (uint64_t pos = 0; pos < len; pos += 4096) {
            uint32_t lba = data_off_to_lba(doff + pos);
            if (lba == 0 || lba >= NLBA || (lba >= 7807000 && lba < 7811092)) {
                fprintf(stderr, "sftlbd: FATAL: LBA %u overlaps reserved area!\n", lba);
                fclose(f);
                return -1;
            }
            if (is_linux_lba[lba]) {
                fprintf(stderr, "sftlbd: FATAL: duplicate LBA %u in extents!\n", lba);
                fclose(f);
                return -1;
            }
            is_linux_lba[lba] = 1;
            if (idx < PAD_RESERVE) {
                if (idx == 0) pad_first = lba;
                else if (lba != pad_first + (uint32_t)idx) {
                    fprintf(stderr, "sftlbd: FATAL: first %d LBAs not contiguous for pad!\n", PAD_RESERVE);
                    fclose(f);
                    return -1;
                }
            } else {
                virt_to_lba[idx - PAD_RESERVE] = lba;
            }
            idx++;
        }
    }
    fclose(f);
    pad_lba_base = pad_first;

    /* Compute per-SB live counts */
    memset(sb_ios_live, 0, sizeof(sb_ios_live));
    memset(sb_lin_live, 0, sizeof(sb_lin_live));
    for (uint32_t lba = 0; lba < NLBA; lba++) {
        if (lba_loc[lba] != NONE_LOC) {
            uint32_t sb = lba_loc[lba] >> 12;
            if (sb < PPN_BLOCKS) {
                if (is_linux_lba[lba])
                    sb_lin_live[sb]++;
                else
                    sb_ios_live[sb]++;
            }
        }
    }
    fprintf(stderr, "sftlbd: exposed %u blocks (%u MiB), pad_lba_base=%u\n",
            n_virt, (unsigned)((uint64_t)n_virt * 4096ULL >> 20), pad_lba_base);
    return 0;
}

static void print_census(void)
{
    int erased = 0, dead = 0, pure_lin = 0, mixed = 0, pure_ios = 0;
    for (int b = MIN_BLOCK; b < PPN_BLOCKS; b++) {
        if (sb_state[b] == SB_ERASED) {
            erased++;
        } else if (sb_state[b] == SB_CLOSED) {
            if (sb_ios_live[b] == 0 && sb_lin_live[b] == 0) dead++;
            else if (sb_ios_live[b] == 0) pure_lin++;
            else if (sb_lin_live[b] == 0) pure_ios++;
            else mixed++;
        }
    }
    fprintf(stderr, "sftlbd: census [64..%d]: erased=%d dead=%d pure_linux=%d mixed=%d pure_ios=%d\n",
            PPN_BLOCKS - 1, erased, dead, pure_lin, mixed, pure_ios);
}

/* ---- Superblock allocation, GC & flush ---- */

static int pick_free_sb(void)
{
    /* 1. Try already-erased SBs */
    for (int b = MIN_BLOCK; b < PPN_BLOCKS; b++) {
        if (sb_state[b] == SB_ERASED) {
            if (sb_fully_erased(b))
                return b;
            sb_state[b] = SB_OTHER;
        }
    }
    /* 2. Erase a dead closed SB (ios_live == 0 && lin_live == 0) */
    for (int b = MIN_BLOCK; b < PPN_BLOCKS; b++) {
        if (sb_state[b] == SB_CLOSED && sb_ios_live[b] == 0 && sb_lin_live[b] == 0) {
            if (erase_sb_safe(b) == 0)
                return b;
        }
    }
    return -1;
}

static int count_free_and_dead(void)
{
    int n = 0;
    for (int b = MIN_BLOCK; b < PPN_BLOCKS; b++) {
        if (sb_state[b] == SB_ERASED)
            n++;
        else if (sb_state[b] == SB_CLOSED && sb_ios_live[b] == 0 && sb_lin_live[b] == 0)
            n++;
    }
    return n;
}

struct chunk_item {
    uint32_t lba;
    int      pool_idx; /* >= 0: dirty_pool[pool_idx]; -1: zero pad */
};

static int cmp_chunk_item(const void *a, const void *b)
{
    uint32_t la = ((const struct chunk_item *)a)->lba;
    uint32_t lb = ((const struct chunk_item *)b)->lba;
    return (la > lb) - (la < lb);
}

static int flush_one_sb(void)
{
    if (dirty_count == 0)
        return 0;

    int pick = pick_free_sb();
    if (pick < 0) {
        fprintf(stderr, "sftlbd: NO FREE OR DEAD SUPERBLOCKS LEFT!\n");
        return -1;
    }

    /* Sort dirty entries by LBA so sequential runs coalesce in BTOC */
    static struct chunk_item items[SB_CHUNKS];
    int total = dirty_count;
    for (int i = 0; i < total; i++) {
        items[i].lba = dirty_pool[i].lba;
        items[i].pool_idx = i;
    }
    qsort(items, (size_t)total, sizeof(items[0]), cmp_chunk_item);

    /* Take as many items as fit in <= MAX_RUNS BTOC runs */
    int take = 0;
    int runs = 0;
    for (int i = 0; i < total && take < SB_CHUNKS; i++) {
        int new_run = (take == 0) || (items[i].lba != items[take - 1].lba + 1);
        if (new_run && runs >= MAX_RUNS)
            break;
        if (new_run)
            runs++;
        items[take++] = items[i];
    }

    /* Pad remaining slots up to SB_CHUNKS with contiguous pad_lba_base */
    int npad = SB_CHUNKS - take;
    for (int p = 0; p < npad; p++) {
        items[take + p].lba = pad_lba_base + (uint32_t)p;
        items[take + p].pool_idx = -1;
    }

    uint64_t seq = max_seq + 1;
    max_seq = seq + SB_CHUNKS - 1;

    /* Build all 8 dies' raw pages + 4-chunk BTOC */
    memset(sbimg, 0xff, sizeof(sbimg));
    static uint8_t btoc_flat[4 * 4096];
    memset(btoc_flat, 0, sizeof(btoc_flat));

    uint32_t btoc_ent = 0;
    int i = 0;
    while (i < SB_CHUNKS) {
        uint32_t run_lba = items[i].lba;
        uint32_t run_sa = (uint32_t)i;
        uint32_t span = 1;
        while (i + (int)span < SB_CHUNKS && items[i + (int)span].lba == run_lba + span)
            span++;
        uint32_t e[4] = {
            run_sa,
            (uint32_t)((seq + run_sa) >> 16),
            run_lba,
            span,
        };
        memcpy(btoc_flat + btoc_ent * 16, e, 16);
        btoc_ent++;
        i += (int)span;
    }

    for (int idx = 0; idx < 4096; idx++) {
        int pg = idx / 32, s = (idx / 4) % NSLOT, k = idx % 4;
        uint8_t *c = sbimg[s][pg] + k * PPN_CHUNK;
        uint8_t *m = c + PPN_META_OFF;
        if (idx < SB_CHUNKS) {
            uint64_t q = seq + (uint64_t)idx;
            uint32_t lba = items[idx].lba;
            m[0] = 1;
            m[1] = 1;
            for (int j = 0; j < 6; j++)
                m[2 + j] = (uint8_t)(q >> (8 * j));
            for (int j = 0; j < 4; j++) {
                m[8 + j] = (uint8_t)(lba >> (8 * j));
                m[12 + j] = (uint8_t)((q >> 16) >> (8 * j));
            }
            if (items[idx].pool_idx >= 0) {
                const uint8_t *src = dirty_pool[items[idx].pool_idx].data;
                memcpy(c, src, PPN_META_OFF);
                memcpy(c + PPN_META_OFF + 16, src + PPN_META_OFF, 4096 - PPN_META_OFF);
            } else {
                memset(c, 0, PPN_META_OFF);
                memset(c + PPN_META_OFF + 16, 0, 4096 - PPN_META_OFF);
            }
        } else {
            /* 4-chunk BTOC on slot 7 page 127 */
            m[0] = 0x1c;
            m[1] = (4 << 1) | 1;
            for (int j = 0; j < 6; j++)
                m[2 + j] = (uint8_t)(seq >> (8 * j));
            m[8] = SB_CHUNKS & 0xff;
            m[9] = SB_CHUNKS >> 8;
            m[10] = 0;
            m[11] = 0;
            m[12] = 4;
            m[13] = 0;
            m[14] = 0xff;
            m[15] = 0xff;
            const uint8_t *bsrc = btoc_flat + k * 4096;
            memcpy(c, bsrc, PPN_META_OFF);
            memcpy(c + PPN_META_OFF + 16, bsrc + PPN_META_OFF, 4096 - PPN_META_OFF);
        }
    }

    /* Program dies 0..6 first, then BTOC die (slot 7) LAST */
    for (int s = 0; s < NSLOT; s++) {
        for (int pg = 0; pg < PPN_PAGES; pg++) {
            if (program_page(slot_bus(s), slot_cau(s), pick, pg, sbimg[s][pg], 0)) {
                fprintf(stderr, "sftlbd: program_page failed sb=%d slot=%d pg=%d\n", pick, s, pg);
                sb_state[pick] = SB_OTHER;
                return -1;
            }
        }
    }

    /* Update live map and per-SB live counts */
    sb_state[pick] = SB_CLOSED;
    sb_ios_live[pick] = 0;
    sb_lin_live[pick] = 0;
    for (int idx = 0; idx < SB_CHUNKS; idx++) {
        uint32_t lba = items[idx].lba;
        if (lba_loc[lba] != NONE_LOC) {
            uint32_t old_sb = lba_loc[lba] >> 12;
            if (old_sb < PPN_BLOCKS && sb_lin_live[old_sb] > 0)
                sb_lin_live[old_sb]--;
        }
        lba_loc[lba] = ((uint32_t)pick << 12) | (uint32_t)idx;
        sb_lin_live[pick]++;
    }
    pcache_invalidate();

    /* Compact remaining dirty entries (if MAX_RUNS cap left some) */
    if (take == total) {
        dirty_count = 0;
        for (int h = 0; h < DIRTY_HASH_SZ; h++)
            dirty_ht[h] = -1;
    } else {
        static uint8_t flushed_flag[SB_CHUNKS];
        memset(flushed_flag, 0, (size_t)total);
        for (int k = 0; k < take; k++)
            flushed_flag[items[k].pool_idx] = 1;
        int w = 0;
        for (int k = 0; k < total; k++) {
            if (!flushed_flag[k]) {
                if (w != k)
                    dirty_pool[w] = dirty_pool[k];
                w++;
            }
        }
        dirty_count = w;
        dirty_rebuild_ht();
    }

    fprintf(stderr, "sftlbd: flushed sb=%d seq=%llu data=%d pad=%d runs=%u free_or_dead=%d\n",
            pick, (unsigned long long)seq, take, npad, btoc_ent, count_free_and_dead());
    return 0;
}

/* Pack live chunks from multiple sparse pure-linux SBs into dirty_pool until
 * we free at least `target_free` superblocks (always net-positive on free SBs!). */
static int gc_reclaim(int target_free)
{
    int freed_total = 0;
    uint8_t tmp[4096];

    while (count_free_and_dead() < target_free) {
        /* Collect a batch of sparse pure-linux SBs whose total live chunks <= SB_CHUNKS */
        int victims[64];
        int nvictims = 0;
        int sum_live = 0;

        /* Pick lowest-live SBs first */
        static uint8_t picked[PPN_BLOCKS];
        memset(picked, 0, sizeof(picked));
        while (nvictims < 64) {
            int best = -1;
            uint16_t best_live = 0xffff;
            for (int b = MIN_BLOCK; b < PPN_BLOCKS; b++) {
                if (picked[b]) continue;
                if (sb_state[b] == SB_CLOSED && sb_ios_live[b] == 0 &&
                    sb_lin_live[b] > 0 && sb_lin_live[b] < SB_CHUNKS - 64) {
                    if (sb_lin_live[b] < best_live) {
                        best_live = sb_lin_live[b];
                        best = b;
                    }
                }
            }
            if (best < 0)
                break;
            if (nvictims > 0 && sum_live + best_live > SB_CHUNKS)
                break;
            picked[best] = 1;
            victims[nvictims++] = best;
            sum_live += best_live;
        }
        if (nvictims == 0)
            break;

        fprintf(stderr, "sftlbd: GC batch: %d victim SBs, %d total live chunks\n", nvictims, sum_live);
        for (int v = 0; v < nvictims; v++) {
            int blk = victims[v];
            for (uint32_t lba = 0; lba < NLBA; lba++) {
                if (!is_linux_lba[lba] || lba_loc[lba] == NONE_LOC)
                    continue;
                if ((int)(lba_loc[lba] >> 12) != blk)
                    continue;
                if (dirty_find(lba) >= 0)
                    continue;
                if (dirty_count >= SB_CHUNKS) {
                    if (flush_one_sb())
                        return -1;
                }
                if (read_lba_nand(lba, tmp))
                    return -1;
                dirty_put(lba, tmp);
            }
        }
        if (dirty_count > 0 && flush_one_sb())
            return -1;
        int batch_freed = 0;
        for (int v = 0; v < nvictims; v++) {
            if (sb_lin_live[victims[v]] == 0 && erase_sb_safe(victims[v]) == 0) {
                batch_freed++;
                freed_total++;
            }
        }
        if (batch_freed == 0)
            break;
    }
    return freed_total > 0 ? 0 : -1;
}
static int flush_all_dirty(void)
{
    while (dirty_count > 0) {
        if (count_free_and_dead() <= 4)
            gc_reclaim(12);
        if (flush_one_sb())
            return -1;
    }
    return 0;
}

/* ---- NBD server ---- */

static volatile sig_atomic_t stop_req;
static int bulk_mode;
static void on_sig(int s) { (void)s; stop_req = 1; }

static int read_full(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int do_read_blocks(uint64_t from, uint8_t *buf, uint32_t len)
{
    if ((from & 4095) || (len & 4095))
        return -1;
    uint32_t v = (uint32_t)(from >> 12);
    uint32_t n = len >> 12;
    if ((uint64_t)v + n > n_virt)
        return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t lba = virt_to_lba[v + i];
        int di = dirty_find(lba);
        if (di >= 0) {
            memcpy(buf + (size_t)i * 4096, dirty_pool[di].data, 4096);
        } else if (read_lba_nand(lba, buf + (size_t)i * 4096)) {
            return -1;
        }
    }
    return 0;
}

static int do_write_blocks(uint64_t from, const uint8_t *buf, uint32_t len)
{
    if ((from & 4095) || (len & 4095))
        return -1;
    uint32_t v = (uint32_t)(from >> 12);
    uint32_t n = len >> 12;
    if ((uint64_t)v + n > n_virt)
        return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t lba = virt_to_lba[v + i];
        dirty_put(lba, buf + (size_t)i * 4096);
        if (dirty_count >= SB_CHUNKS) {
            if (count_free_and_dead() <= 4)
                gc_reclaim(12);
            if (flush_one_sb())
                return -1;
        }
    }
    return 0;
}

static int serve_nbd(const char *dev)
{
    int nbd = open(dev, O_RDWR);
    if (nbd < 0) {
        perror(dev);
        return 1;
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
        perror("socketpair");
        close(nbd);
        return 1;
    }
    ioctl(nbd, NBD_CLEAR_SOCK);
    if (ioctl(nbd, NBD_SET_BLKSIZE, 4096UL) ||
        ioctl(nbd, NBD_SET_SIZE_BLOCKS, (unsigned long)n_virt) ||
        ioctl(nbd, NBD_SET_TIMEOUT, 120UL) ||
        ioctl(nbd, NBD_SET_FLAGS, (unsigned long)(NBD_FLAG_HAS_FLAGS | NBD_FLAG_SEND_FLUSH)) ||
        ioctl(nbd, NBD_SET_SOCK, sv[0])) {
        perror("nbd ioctl");
        close(sv[0]);
        close(sv[1]);
        close(nbd);
        return 1;
    }

    pid_t child = fork();
    if (child == 0) {
        close(sv[1]);
        ioctl(nbd, NBD_DO_IT);
        ioctl(nbd, NBD_CLEAR_QUE);
        ioctl(nbd, NBD_CLEAR_SOCK);
        _exit(0);
    }
    close(sv[0]);
    int sock = sv[1];

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    fprintf(stderr, "sftlbd: serving %s (%u MiB, rw, flush supported)\n",
            dev, (unsigned)((uint64_t)n_virt * 4096ULL >> 20));

    static uint8_t sbuf[1 << 20];
    while (!stop_req) {
        struct pollfd pf = { sock, POLLIN, 0 };
        int pr = poll(&pf, 1, 1000);
        if (pr <= 0)
            continue;
        struct nbd_request rq;
        struct nbd_reply rp = { htonl(NBD_REPLY_MAGIC), 0, { 0 } };
        if (read_full(sock, &rq, sizeof(rq)) || ntohl(rq.magic) != NBD_REQUEST_MAGIC)
            break;
        memcpy(rp.handle, rq.handle, sizeof(rp.handle));
        uint32_t type = ntohl(rq.type) & 0xffff;
        uint32_t len = ntohl(rq.len);
        uint64_t from = be64toh(rq.from);

        uint8_t *buf = sbuf;
        if (type == NBD_CMD_READ) {
            if (len > sizeof(sbuf) && !(buf = malloc(len)))
                rp.error = htonl(ENOMEM);
            else if (do_read_blocks(from, buf, len))
                rp.error = htonl(EIO);
            int werr = write_full(sock, &rp, sizeof(rp)) || (!rp.error && write_full(sock, buf, len));
            if (buf != sbuf) free(buf);
            if (werr) break;
        } else if (type == NBD_CMD_WRITE) {
            if (len > sizeof(sbuf) && !(buf = malloc(len))) {
                /* drain payload */
                for (uint32_t left = len; left; ) {
                    uint32_t n = left < sizeof(sbuf) ? left : sizeof(sbuf);
                    if (read_full(sock, sbuf, n)) goto out;
                    left -= n;
                }
                rp.error = htonl(ENOMEM);
            } else {
                if (read_full(sock, buf, len)) {
                    if (buf != sbuf) free(buf);
                    break;
                }
                if (do_write_blocks(from, buf, len))
                    rp.error = htonl(EIO);
                if (buf != sbuf) free(buf);
            }
            if (write_full(sock, &rp, sizeof(rp)))
                break;
        } else if (type == NBD_CMD_FLUSH) {
            if (!bulk_mode && flush_all_dirty())
                rp.error = htonl(EIO);
            if (write_full(sock, &rp, sizeof(rp)))
                break;
        } else if (type == NBD_CMD_DISC) {
            flush_all_dirty();
            break;
        } else {
            rp.error = htonl(EINVAL);
            if (write_full(sock, &rp, sizeof(rp)))
                break;
        }
    }

out:
    fprintf(stderr, "sftlbd: shutting down, flushing %d dirty chunks...\n", dirty_count);
    flush_all_dirty();
    ioctl(nbd, NBD_DISCONNECT);
    close(sock);
    waitpid(child, NULL, 0);
    close(nbd);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr,
                "usage: sftlbd info <extents_file>\n"
                "       sftlbd reclaim-dead <extents_file> [max]\n"
                "       sftlbd reclaim-init <extents_file> [max]\n"
                "       sftlbd serve <extents_file> [/dev/nbd0]\n");
        return 1;
    }
    const char *cmd = argv[1];
    const char *ext_path = argv[2];

    lba_loc = malloc((size_t)NLBA * sizeof(uint32_t));
    is_linux_lba = malloc((size_t)NLBA);
    if (!lba_loc || !is_linux_lba) {
        fprintf(stderr, "sftlbd: oom\n");
        return 1;
    }

    ppn_open();
    if (!ppn_claim(0) || !ppn_claim(1))
        return 1;

    scan_all_sbs();
    if (lwvm_load_data())
        return 1;
    if (load_extents(ext_path))
        return 1;
    print_census();

    if (!strcmp(cmd, "info"))
        return 0;

    if (!strcmp(cmd, "reclaim-dead") || !strcmp(cmd, "reclaim-init")) {
        int allow_pure_lin = !strcmp(cmd, "reclaim-init");
        int max_n = argc >= 4 ? atoi(argv[3]) : 9999;
        int done = 0;
        for (int b = MIN_BLOCK; b < PPN_BLOCKS && done < max_n; b++) {
            if (sb_state[b] != SB_CLOSED || sb_ios_live[b] != 0)
                continue;
            if (!allow_pure_lin && sb_lin_live[b] != 0)
                continue;
            if (erase_sb_safe(b) == 0)
                done++;
        }
        fprintf(stderr, "sftlbd: %s erased %d superblocks\n", cmd, done);
        print_census();
        return 0;
    }

    if (!strcmp(cmd, "serve") || !strcmp(cmd, "serve-bulk")) {
        bulk_mode = !strcmp(cmd, "serve-bulk");
        dirty_init();
        const char *dev = argc >= 4 ? argv[3] : "/dev/nbd0";
        return serve_nbd(dev);
    }

    fprintf(stderr, "sftlbd: unknown command '%s'\n", cmd);
    return 1;
}
