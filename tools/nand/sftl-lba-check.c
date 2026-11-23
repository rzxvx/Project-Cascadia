/*
 * sftl-lba-check -- fast BTOC-based read-only SFTL + LwVM verifier for A6X (p102ap).
 *
 * Scans all 2088 superblocks' BTOC pages (plus any open superblock) in ~3 s,
 * parses the LwVM header at LBA 0, and either:
 *   sftl-lba-check verify <part> <hex_offset> <hex_len>   (raw bytes to stdout)
 *   sftl-lba-check map <extents_file>                     (translate Data extents -> LBA ranges)
 *
 * Read-only: uses only ppn_read_page (no program, no erase).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ppn.h"

#define NLBA       (PPN_DISK_BYTES / 4096)
#define LWVM_CHUNK (32ull << 20)
#define LWVM_HDR   0xf000
#define LWVM_FREE  0xf3ff
#define NONE_LOC   0xffffffffu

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

/* Packed location: (sb << 12) | (idx & 0xfff) where idx = page*32 + slot*4 + chunk (0..4095) */
static uint32_t *lba_loc;
static uint64_t *lba_seq;

static uint8_t page_buf[PPN_PAGE_RAW];
static uint8_t btoc_buf[8 * 4096];

static void record_lba(uint32_t lba, uint64_t seq, uint32_t sb, uint32_t idx)
{
    if (lba >= NLBA)
        return;
    if (seq >= lba_seq[lba]) {
        lba_seq[lba] = seq;
        lba_loc[lba] = (sb << 12) | (idx & 0xfffu);
    }
}

static int read_raw_page(int bus, int cau, int blk, int pg, uint8_t *buf, int len, uint8_t *st)
{
    return ppn_read_page(bus, 0, PPN_ROW(cau, blk, pg), buf, len, st);
}

static void extract_4k(const uint8_t *raw_chunk, uint8_t *out)
{
    memcpy(out, raw_chunk, PPN_META_OFF);
    memcpy(out + PPN_META_OFF, raw_chunk + PPN_META_OFF + 16, 4096 - PPN_META_OFF);
}

static void scan_btoc_all(void)
{
    int closed = 0, open_sbs = 0, erased = 0, retired = 0;
    uint64_t max_seq = 0;

    for (int b = 1; b < PPN_BLOCKS; b++) {
        uint8_t st = 0;
        /* Check slot 7 (bus 1, cau 3) last page (row 127) for BTOC (type 0x1c) */
        if (read_raw_page(1, 3, b, PPN_PAGES - 1, page_buf, PPN_PAGE_RAW, &st) == 0 && PPN_ST_OK(st)) {
            const uint8_t *m = page_buf + PPN_META_OFF;
            if (m[0] == 0x1c) {
                uint64_t base = le48(m + 2);
                uint32_t range = le32(m + 8);
                uint32_t nch = m[12] | ((uint32_t)m[13] << 8);
                if (range < (1u << 20) && base + range > max_seq)
                    max_seq = base + range;
                if (nch != 4 && nch != 8)
                    nch = 4;
                /* Unpack 4 chunks from bus 1 cau 3 */
                for (int k = 0; k < 4; k++)
                    extract_4k(page_buf + k * PPN_CHUNK, btoc_buf + k * 4096);
                if (nch == 8) {
                    uint8_t st2 = 0;
                    if (read_raw_page(0, 3, b, PPN_PAGES - 1, page_buf, PPN_PAGE_RAW, &st2) == 0 && PPN_ST_OK(st2)) {
                        for (int k = 0; k < 4; k++)
                            extract_4k(page_buf + k * PPN_CHUNK, btoc_buf + (4 + k) * 4096);
                    } else {
                        nch = 4;
                    }
                }
                uint32_t max_entries = (nch * 4096) / 16;
                uint32_t idx = 0;
                for (uint32_t e = 0; e < max_entries; e++) {
                    const uint8_t *ent = btoc_buf + e * 16;
                    uint32_t seq_add = le32(ent + 0);
                    uint32_t lba = le32(ent + 8);
                    uint32_t span = le32(ent + 12);
                    if (span == 0)
                        break;
                    for (uint32_t j = 0; j < span; j++) {
                        if (lba < NLBA)
                            record_lba(lba + j, base + seq_add + j, (uint32_t)b, idx);
                        idx++;
                    }
                }
                closed++;
                continue;
            }
        }
        /* Not a closed BTOC SB: check slot 0 page 0 */
        uint8_t st0 = 0;
        if (read_raw_page(0, 0, b, 0, page_buf, 1040, &st0) == 0) {
            if (st0 == PPN_ST_ERASED) {
                erased++;
            } else if (PPN_ST_OK(st0)) {
                /* Open superblock: scan woven pages until erased */
                open_sbs++;
                int done = 0;
                for (int pg = 0; pg < PPN_PAGES && !done; pg++) {
                    for (int s = 0; s < 8 && !done; s++) {
                        uint8_t stp = 0;
                        if (read_raw_page(slot_bus(s), slot_cau(s), b, pg, page_buf,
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
                            const uint8_t *cm = page_buf + k * PPN_CHUNK + PPN_META_OFF;
                            if (cm[0] == 1) {
                                uint64_t seq = le48(cm + 2);
                                uint32_t lba = le32(cm + 8);
                                if (seq > max_seq) max_seq = seq;
                                record_lba(lba, seq, (uint32_t)b, (uint32_t)(pg * 32 + s * 4 + k));
                            }
                        }
                    }
                }
            } else {
                retired++;
            }
        } else {
            retired++;
        }
    }
    fprintf(stderr, "sftl-lba-check: closed=%d open=%d erased=%d other=%d max_seq=%llu\n",
            closed, open_sbs, erased, retired, (unsigned long long)max_seq);
}

static int read_lba(uint32_t lba, uint8_t out[4096])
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
    uint8_t st = 0;
    if (read_raw_page(slot_bus(slot), slot_cau(slot), sb, pg, page_buf, PPN_PAGE_RAW, &st) || !PPN_ST_OK(st)) {
        fprintf(stderr, "read_lba(%u): sb=%d slot=%d pg=%d st=0x%02x failed\n", lba, sb, slot, pg, st);
        return -1;
    }
    const uint8_t *c = page_buf + k * PPN_CHUNK;
    uint32_t got_lba = le32(c + PPN_META_OFF + 8);
    if (got_lba != lba) {
        fprintf(stderr, "read_lba(%u): meta lba mismatch (got %u at sb=%d slot=%d pg=%d k=%d)\n",
                lba, got_lba, sb, slot, pg, k);
        return -1;
    }
    extract_4k(c, out);
    return 0;
}

struct part {
    char name[40];
    uint64_t size;
    uint32_t nchunks;
    uint16_t phys[1024];
};
static struct part parts[12];
static int nparts;

static int lwvm_load(void)
{
    uint8_t h[4096];
    static const uint8_t magic[16] = { 0x6a, 0x90, 0x88, 0xcf, 0x8a, 0xfd, 0x63, 0x0a,
                                       0xe3, 0x51, 0xe2, 0x48, 0x87, 0xe0, 0xb9, 0x8b };
    if (read_lba(0, h) || memcmp(h, magic, 16)) {
        fprintf(stderr, "sftl-lba-check: no LwVM header at LBA 0\n");
        return -1;
    }
    uint32_t n;
    memcpy(&n, h + 0x28, 4);
    const uint8_t *map = h + 0x800;
    for (uint32_t i = 0; i < n && i < 12; i++) {
        struct part *p = &parts[i];
        const uint8_t *r = h + 0x200 + i * 0x80;
        uint64_t begin, end;
        memcpy(&begin, r + 32, 8);
        memcpy(&end, r + 40, 8);
        for (int c = 0; c < 36; c++)
            p->name[c] = (char)r[56 + 2 * c];
        p->name[36] = 0;
        p->nchunks = 0;
        for (int c = 0; c < 1024; c++) {
            uint16_t v = (uint16_t)(map[2 * c] | (map[2 * c + 1] << 8));
            if (v == LWVM_HDR || v == LWVM_FREE || (v >> 12) != i)
                continue;
            if ((v & 0xfff) < 1024)
                p->phys[v & 0xfff] = (uint16_t)c;
            if ((v & 0xfff) + 1u > p->nchunks)
                p->nchunks = (v & 0xfff) + 1u;
        }
        p->size = end - begin;
        if (p->size > (uint64_t)p->nchunks * LWVM_CHUNK)
            p->size = (uint64_t)p->nchunks * LWVM_CHUNK;
        fprintf(stderr, "LwVM part[%u] '%s': %llu MiB (%u chunks)\n",
                i, p->name, (unsigned long long)(p->size >> 20), p->nchunks);
    }
    nparts = (int)(n < 12 ? n : 12);
    return 0;
}

static struct part *part_by_name(const char *name)
{
    for (int i = 0; i < nparts; i++)
        if (!strcmp(parts[i].name, name))
            return &parts[i];
    return NULL;
}

static uint32_t part_off_to_lba(const struct part *p, uint64_t off)
{
    uint32_t chunk = (uint32_t)(off / LWVM_CHUNK);
    uint64_t in_chunk = off % LWVM_CHUNK;
    uint32_t disk_chunk = p->phys[chunk];
    return (uint32_t)(((uint64_t)disk_chunk * LWVM_CHUNK + in_chunk) / 4096);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: sftl-lba-check verify <part> <hex_off> <hex_len> | map <extents_file>\n");
        return 1;
    }
    lba_loc = malloc((size_t)NLBA * sizeof(uint32_t));
    lba_seq = calloc((size_t)NLBA, sizeof(uint64_t));
    if (!lba_loc || !lba_seq) {
        fprintf(stderr, "oom\n");
        return 1;
    }
    memset(lba_loc, 0xff, (size_t)NLBA * sizeof(uint32_t));

    ppn_open();
    if (!ppn_claim(0) || !ppn_claim(1))
        return 1;

    scan_btoc_all();
    if (lwvm_load())
        return 1;

    if (!strcmp(argv[1], "verify") && argc >= 5) {
        struct part *p = part_by_name(argv[2]);
        if (!p) {
            fprintf(stderr, "no partition '%s'\n", argv[2]);
            return 1;
        }
        uint64_t off = strtoull(argv[3], NULL, 16);
        uint64_t len = strtoull(argv[4], NULL, 16);
        uint8_t blk[4096];
        for (uint64_t pos = 0; pos < len; pos += 4096) {
            uint32_t lba = part_off_to_lba(p, off + pos);
            if (read_lba(lba, blk))
                return 1;
            if (fwrite(blk, 1, 4096, stdout) != 4096)
                return 1;
        }
        return 0;
    }

    if (!strcmp(argv[1], "map") && argc >= 3) {
        struct part *p = part_by_name("Data");
        if (!p) {
            fprintf(stderr, "no Data partition\n");
            return 1;
        }
        FILE *f = fopen(argv[2], "r");
        if (!f) {
            perror(argv[2]);
            return 1;
        }
        char line[256];
        uint64_t total_lbas = 0;
        int runs = 0;
        while (fgets(line, sizeof(line), f)) {
            unsigned long long foff, doff, len;
            if (sscanf(line, "EXT %llx %llx %llx", &foff, &doff, &len) != 3)
                continue;
            /* Split across LwVM 32 MiB chunk boundaries */
            uint64_t pos = 0;
            while (pos < len) {
                uint64_t cur = doff + pos;
                uint64_t chunk_rem = LWVM_CHUNK - (cur % LWVM_CHUNK);
                uint64_t take = len - pos;
                if (take > chunk_rem) take = chunk_rem;
                uint32_t lba = part_off_to_lba(p, cur);
                uint32_t n = (uint32_t)(take / 4096);
                if (lba == 0 || (lba + n > 7807000 && lba < 7811092)) {
                    fprintf(stderr, "ERROR: LBA range %u..%u overlaps reserved area!\n", lba, lba + n - 1);
                    return 1;
                }
                printf("LBA %u %u\n", lba, n);
                total_lbas += n;
                runs++;
                pos += take;
            }
        }
        fclose(f);
        fprintf(stderr, "sftl-lba-check: translated %d LBA runs, total %llu LBAs (%llu MiB)\n",
                runs, (unsigned long long)total_lbas, (unsigned long long)(total_lbas * 4096ULL >> 20));
        /* Also count how many closed SBs have ZERO non-linux-disk live LBAs */
        static uint8_t is_linux_lba[NLBA];
        memset(is_linux_lba, 0, sizeof(is_linux_lba));
        f = fopen(argv[2], "r");
        if (f) {
            while (fgets(line, sizeof(line), f)) {
                unsigned long long foff, doff, len;
                if (sscanf(line, "EXT %llx %llx %llx", &foff, &doff, &len) != 3) continue;
                uint64_t pos = 0;
                while (pos < len) {
                    uint64_t cur = doff + pos;
                    uint64_t chunk_rem = LWVM_CHUNK - (cur % LWVM_CHUNK);
                    uint64_t take = len - pos;
                    if (take > chunk_rem) take = chunk_rem;
                    uint32_t lba = part_off_to_lba(p, cur);
                    uint32_t n = (uint32_t)(take / 4096);
                    for (uint32_t j = 0; j < n && lba + j < NLBA; j++)
                        is_linux_lba[lba + j] = 1;
                    pos += take;
                }
            }
            fclose(f);
            static uint16_t sb_ios_live[PPN_BLOCKS];
            static uint16_t sb_lin_live[PPN_BLOCKS];
            memset(sb_ios_live, 0, sizeof(sb_ios_live));
            memset(sb_lin_live, 0, sizeof(sb_lin_live));
            for (uint32_t lba = 0; lba < NLBA; lba++) {
                if (lba_loc[lba] != NONE_LOC) {
                    uint32_t sb = lba_loc[lba] >> 12;
                    if (sb < PPN_BLOCKS) {
                        if (is_linux_lba[lba]) sb_lin_live[sb]++;
                        else sb_ios_live[sb]++;
                    }
                }
            }
            int pure_lin = 0, mixed = 0, pure_ios = 0, dead = 0;
            for (int b = 64; b < PPN_BLOCKS; b++) {
                if (sb_ios_live[b] == 0 && sb_lin_live[b] == 0) dead++;
                else if (sb_ios_live[b] == 0) pure_lin++;
                else if (sb_lin_live[b] == 0) pure_ios++;
                else mixed++;
            }
            fprintf(stderr, "sftl-lba-check: SBs[64..2087]: pure_linux=%d dead=%d mixed=%d pure_ios=%d\n",
                    pure_lin, dead, mixed, pure_ios);
        }
        return 0;
    }

    if (!strcmp(argv[1], "inspect")) {
        struct part *p = part_by_name("Data");
        if (!p) { fprintf(stderr, "no Data\n"); return 1; }
        /* 1. Check linux-test.bin (0x1ed473000, 256 LBAs) sequence numbers */
        uint64_t tmin = ~0ULL, tmax = 0;
        int tmapped = 0;
        for (uint64_t pos = 0; pos < 0x100000ULL; pos += 4096) {
            uint32_t lba = part_off_to_lba(p, 0x1ed473000ULL + pos);
            if (lba < NLBA && lba_loc[lba] != NONE_LOC) {
                tmapped++;
                if (lba_seq[lba] < tmin) tmin = lba_seq[lba];
                if (lba_seq[lba] > tmax) tmax = lba_seq[lba];
            }
        }
        printf("linux-test.bin (256 LBAs): mapped=%d seq=%llu..%llu\n",
               tmapped, (unsigned long long)tmin, (unsigned long long)tmax);

        /* 2. Count live chunks per superblock across all NLBA */
        static uint16_t sb_live[PPN_BLOCKS];
        memset(sb_live, 0, sizeof(sb_live));
        uint64_t total_live = 0;
        for (uint32_t lba = 0; lba < NLBA; lba++) {
            if (lba_loc[lba] != NONE_LOC) {
                uint32_t sb = lba_loc[lba] >> 12;
                if (sb < PPN_BLOCKS) sb_live[sb]++;
                total_live++;
            }
        }
        int c0 = 0, c64 = 0, c512 = 0, chi = 0;
        for (int b = 64; b < PPN_BLOCKS; b++) {
            if (sb_live[b] == 0) c0++;
            else if (sb_live[b] <= 64) c64++;
            else if (sb_live[b] <= 512) c512++;
            else chi++;
        }
        printf("total_live_lbas=%llu (%.1f MiB); SBs[64..2087] by live chunks: zero=%d, 1..64=%d, 65..512=%d, >512=%d\n",
               (unsigned long long)total_live, (double)total_live * 4.0 / 1024.0, c0, c64, c512, chi);
        return 0;
    }

    fprintf(stderr, "bad args\n");
    return 1;
}
