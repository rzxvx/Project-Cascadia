/* sftlstore -- a 16 MB persistent store for Linux on the iPad 4's NAND, kept as one ordinary SFTL superblock.
 *
 * iOS's FTL (AppleSwissPPNFTL) accepts a superblock written by us (docs/research/p102-nand.md, "iOS accepts a
 * Linux-written superblock"): a closed superblock = 4092 chunks of 4 KB with 16-byte metadata (type 1, stream flag,
 * 48-bit sequence, LBA, sequence>>16) woven over the 8 dies, plus a 4-chunk BTOC in the last page.  The store is the LBA
 * range STORE_LBA .. STORE_LBA+4091: inside the FTL's 7812500 LBAs but past the last chunk LwVM maps, so no iOS
 * partition uses it.  Newest superblock (highest sequence) wins; a write builds a complete new superblock in a free
 * one, verifies every page, and only then erases the older copies, so a power cut leaves the previous version.
 *
 *   sftlstore info            list the store superblocks found (read-only)
 *   sftlstore read FILE       newest version -> FILE (16760832 bytes)        (read-only)
 *   sftlstore write FILE      FILE (exactly 16760832 bytes) becomes the newest version      [PPNW_I_UNDERSTAND]
 *   sftlstore forget          erase every store superblock (maintenance/tests)               [PPNW_I_UNDERSTAND]
 *
 * `read` falls back to recovery when no store superblock exists: if iOS's garbage collector moved the chunks, they are
 * collected through every closed superblock's BTOC (newest sequence per LBA) -- see recover().
 *
 * Needs iBEC's NAND init to have run (like nandctl/iosnand), and nothing else on the NAND buses.  Build:
 *   arm-linux-gnueabihf-gcc -static -O2 -DPPN_A6X -D_FILE_OFFSET_BITS=64 -o sftlstore sftlstore.c ppn.c
 */
#define PPNW_LIB
#include "ppnw.c"

#define STORE_LBA   7807000u
#define STORE_N     4092
#define STORE_BYTES ((size_t)STORE_N * 4096)
#define NSLOT       8

static uint8_t sbimg[NSLOT][PPN_PAGES][PPN_PAGE_RAW] __attribute__((aligned(4)));
static uint8_t payload[STORE_BYTES];
static uint8_t scan_buf[PPN_PAGE_RAW] __attribute__((aligned(4)));

static int slot_bus(int s) { return s % 2; }
static int slot_cau(int s) { return s / 2; }

struct sbinfo {
    int closed, store, good;     /* store: its one run is the store's LBAs; good: and the header is exactly ours */
    uint64_t base, range;
};

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le48(const uint8_t *p) { return le32(p) | (uint64_t)(p[4] | p[5] << 8) << 32; }

/* the BTOC page of superblock b (bus1, CAU3, page 127): closed? one run of the store? */
static int sb_info(int blk, struct sbinfo *o)
{
    uint8_t st = 0;
    memset(o, 0, sizeof(*o));
    if (ppn_read_page(1, 0, PPN_ROW(3, blk, 127), scan_buf, 1040, &st) || !PPN_ST_OK(st))
        return 0;
    const uint8_t *m = scan_buf + PPN_META_OFF;
    if (m[0] != 0x1c)
        return 0;
    o->closed = 1;
    o->base = le48(m + 2);
    o->range = le32(m + 8);
    uint32_t nch = m[12] | m[13] << 8;
    if (le32(scan_buf) == 0 && le32(scan_buf + 8) == STORE_LBA && le32(scan_buf + 12) == STORE_N &&
        le32(scan_buf + 28) == 0) {
        o->store = 1;
        o->good = nch == 4 && o->range == STORE_N && m[1] == ((4 << 1) | 1) && m[10] == 0 && m[11] == 0 &&
                  m[14] == 0xff && m[15] == 0xff;
    }
    return 1;
}

static int slot_erased_page0(int blk, int s)
{
    uint8_t st = 0;
    if (ppn_read_page(slot_bus(s), 0, PPN_ROW(slot_cau(s), blk, 0), scan_buf, 1040, &st))
        return 0;
    return st == PPN_ST_ERASED;
}

struct scan {
    int stores[PPN_BLOCKS], nstores;
    int cand[PPN_BLOCKS], ncand;
    uint64_t maxend;
};
static struct scan sc;

static int scan_all(void)
{
    memset(&sc, 0, sizeof(sc));
    for (int b = MIN_BLOCK; b < PPN_BLOCKS; b++) {
        struct sbinfo si;
        if (sb_info(b, &si)) {
            if (si.range < (1u << 20) && si.base + si.range > sc.maxend)
                sc.maxend = si.base + si.range;
            if (si.store)
                sc.stores[sc.nstores++] = b;
        } else if (slot_erased_page0(b, 0)) {
            sc.cand[sc.ncand++] = b;      /* page 127 of the BTOC die is not a BTOC and page 0 is erased */
        }
    }
    return 0;
}

static int store_base(int blk, uint64_t *base)
{
    struct sbinfo si;
    if (!sb_info(blk, &si) || !si.store || !si.good)
        return -1;
    *base = si.base;
    return 0;
}

static int newest_store(uint64_t *base)
{
    int best = -1;
    for (int i = 0; i < sc.nstores; i++) {
        uint64_t b;
        if (store_base(sc.stores[i], &b))
            continue;
        if (best < 0 || b > *base) {
            best = sc.stores[i];
            *base = b;
        }
    }
    return best;
}

static int read_store(int blk, uint64_t base, uint8_t *out)
{
    for (int pg = 0; pg < PPN_PAGES; pg++)
        for (int s = 0; s < NSLOT; s++) {
            uint8_t st = 0;
            if (ppn_read_page(slot_bus(s), 0, PPN_ROW(slot_cau(s), blk, pg), scan_buf, PPN_PAGE_RAW, &st) ||
                !PPN_ST_OK(st)) {
                fprintf(stderr, "sftlstore: read of block %d slot %d page %d failed (status 0x%02x)\n", blk, s, pg, st);
                return -1;
            }
            for (int k = 0; k < 4; k++) {
                int i = (pg * NSLOT + s) * 4 + k;
                if (i >= STORE_N)
                    continue;
                const uint8_t *c = scan_buf + k * PPN_CHUNK, *m = c + PPN_META_OFF;
                if (m[0] != 1 || le48(m + 2) != base + i || le32(m + 8) != STORE_LBA + i) {
                    fprintf(stderr, "sftlstore: chunk %d of block %d has unexpected metadata\n", i, blk);
                    return -1;
                }
                memcpy(out + (size_t)i * 4096, c, 1024);
                memcpy(out + (size_t)i * 4096 + 1024, c + PPN_META_OFF + 16, 3072);
            }
        }
    return 0;
}

static void build_images(uint64_t seq)
{
    memset(sbimg, 0xff, sizeof(sbimg));
    for (int i = 0; i < 4096; i++) {
        int pg = i / 32, s = (i / 4) % NSLOT, k = i % 4;
        uint8_t *c = sbimg[s][pg] + k * PPN_CHUNK, *m = c + PPN_META_OFF;
        if (i < STORE_N) {
            uint64_t q = seq + i;
            uint32_t lba = STORE_LBA + i;
            m[0] = 1;
            m[1] = 1;               /* stream flag of sequential-run superblocks */
            for (int j = 0; j < 6; j++)
                m[2 + j] = q >> (8 * j);
            for (int j = 0; j < 4; j++) {
                m[8 + j] = lba >> (8 * j);
                m[12 + j] = (q >> 16) >> (8 * j);
            }
            memcpy(c, payload + (size_t)i * 4096, 1024);
            memcpy(c + PPN_META_OFF + 16, payload + (size_t)i * 4096 + 1024, 3072);
        } else {
            m[0] = 0x1c;
            m[1] = (4 << 1) | 1;
            for (int j = 0; j < 6; j++)
                m[2 + j] = seq >> (8 * j);
            m[8] = STORE_N & 0xff;
            m[9] = STORE_N >> 8;
            m[10] = m[11] = 0;
            m[12] = 4;
            m[13] = 0;
            m[14] = m[15] = 0xff;
            memset(c, 0, 1024);
            memset(c + PPN_META_OFF + 16, 0, 3072);
            if (k == 0) {
                uint32_t e[4] = { 0, (uint32_t)(seq >> 16), STORE_LBA, STORE_N };
                memcpy(c, e, 16);
            }
        }
    }
}

static int erase_sb(int blk)
{
    int bad = 0;
    for (int s = 0; s < NSLOT; s++)
        if (erase_block(slot_bus(s), slot_cau(s), blk))
            bad = 1;
    return bad;
}

static int sb_fully_erased(int blk)
{
    for (int s = 0; s < NSLOT; s++)
        if (block_erased(slot_bus(s), slot_cau(s), blk))
            return 0;
    return 1;
}


/* ---- recovery: the store's chunks, wherever the FTL (iOS's garbage collector) moved them ------------------------
 * Every closed superblock's BTOC lists its chunks in order as runs {seqAdd, hi, lba, span}; chunk number i of the
 * superblock is the i-th chunk of that list (user data, stats chunks lba 0x7735a3 and tokens lba 0xffff000x all take
 * a slot), and its sequence is base + seqAdd + offset.  The live copy of an LBA is the one with the highest sequence.
 * Checked against the metadata page table on 5.5 million chunks (docs/research/p102-nand.md).  Superblocks that are
 * still open (no BTOC) are not looked at. */
struct loc {
    uint64_t seq;
    int blk, idx;           /* idx: chunk number inside the superblock */
};
static struct loc best[STORE_N];

static void btoc_page(int bus, int blk, uint8_t *data /* 4096 */, uint8_t *meta /* 16 */)
{
    uint8_t st = 0;
    static uint8_t pg[PPN_PAGE_RAW] __attribute__((aligned(4)));
    if (ppn_read_page(bus, 0, PPN_ROW(3, blk, 127), pg, PPN_PAGE_RAW, &st) || !PPN_ST_OK(st)) {
        memset(data, 0, 4 * 4096);
        memset(meta, 0xff, 16);
        return;
    }
    for (int k = 0; k < 4; k++) {
        memcpy(data + k * 4096, pg + k * PPN_CHUNK, 1024);
        memcpy(data + k * 4096 + 1024, pg + k * PPN_CHUNK + PPN_META_OFF + 16, 3072);
    }
    memcpy(meta, pg + PPN_META_OFF, 16);
}

static int collect_sb(int blk)
{
    static uint8_t d[2 * 4 * 4096], m1[16], m0[16], junk[16];
    btoc_page(1, blk, d + 4 * 4096, m1);
    if (m1[0] != 0x1c)
        return 0;
    uint64_t base = le48(m1 + 2);
    uint32_t nch = m1[12] | m1[13] << 8;
    const uint8_t *e = d + 4 * 4096;
    size_t n = 1024;
    if (nch == 8) {
        btoc_page(0, blk, d, m0);
        e = d;
        n = 2048;
    } else if (nch != 4) {
        return 0;
    }
    (void)junk;
    uint32_t idx = 0;
    for (size_t i = 0; i < n; i++, e += 16) {
        uint32_t sa = le32(e), lba = le32(e + 8), span = le32(e + 12);
        if (!span)
            break;
        if (lba < STORE_LBA + STORE_N && lba + span > STORE_LBA) {
            for (uint32_t j = 0; j < span; j++) {
                uint32_t l = lba + j;
                if (l < STORE_LBA || l >= STORE_LBA + STORE_N)
                    continue;
                uint64_t q = base + sa + j;
                struct loc *b = &best[l - STORE_LBA];
                if (q > b->seq) {
                    b->seq = q;
                    b->blk = blk;
                    b->idx = idx + j;
                }
            }
        }
        idx += span;
    }
    return 1;
}

static int recover(uint8_t *out)
{
    memset(best, 0, sizeof(best));
    int sbs = 0;
    for (int b = MIN_BLOCK; b < PPN_BLOCKS; b++)
        sbs += collect_sb(b);
    int missing = 0, blocks = 0, last = -1;
    for (int i = 0; i < STORE_N; i++) {
        if (!best[i].seq)
            missing++;
        else if (best[i].blk != last) {
            blocks++;
            last = best[i].blk;
        }
    }
    printf("recovery: %d closed superblocks scanned, %d of %d store chunks found (%d missing)\n", sbs,
           STORE_N - missing, STORE_N, missing);
    if (missing)
        return -1;
    int cblk = -1, cpg = -1, cs = -1;
    for (int i = 0; i < STORE_N; i++) {
        int blk = best[i].blk, ix = best[i].idx, pg = ix / 32, s = (ix / 4) % NSLOT, k = ix % 4;
        if (blk != cblk || pg != cpg || s != cs) {
            uint8_t st = 0;
            if (ppn_read_page(slot_bus(s), 0, PPN_ROW(slot_cau(s), blk, pg), scan_buf, PPN_PAGE_RAW, &st) ||
                !PPN_ST_OK(st)) {
                fprintf(stderr, "sftlstore: recovery read of block %d slot %d page %d failed\n", blk, s, pg);
                return -1;
            }
            cblk = blk;
            cpg = pg;
            cs = s;
        }
        const uint8_t *c = scan_buf + k * PPN_CHUNK, *m = c + PPN_META_OFF;
        if (m[0] != 1 || le48(m + 2) != best[i].seq || le32(m + 8) != STORE_LBA + i) {
            fprintf(stderr, "sftlstore: recovered chunk %d (block %d, number %d) has unexpected metadata\n", i, blk, ix);
            return -1;
        }
        memcpy(out + (size_t)i * 4096, c, 1024);
        memcpy(out + (size_t)i * 4096 + 1024, c + PPN_META_OFF + 16, 3072);
    }
    printf("recovered from relocated chunks (%d superblocks)\n", blocks);
    return 0;
}

static int do_write(void)
{
    uint64_t cur = 0;
    int curblk = newest_store(&cur);
    uint64_t end = sc.maxend;
    if (curblk >= 0 && cur + STORE_N > end)
        end = cur + STORE_N;
    uint64_t seq = end + 32768;      /* well above everything, iOS carries on from the largest sequence it sees */
    int pick = -1;
    unsigned start = (unsigned)time(NULL) * 2654435761u;
    for (int t = 0; t < sc.ncand && pick < 0; t++) {
        int b = sc.cand[(start + t) % sc.ncand];
        if (sb_fully_erased(b))
            pick = b;
    }
    if (pick < 0) {
        fprintf(stderr, "sftlstore: no fully erased superblock found\n");
        return 1;
    }
    printf("writing superblock %d, sequence %llu (previous: block %d seq %llu)\n", pick, (unsigned long long)seq,
           curblk, (unsigned long long)cur);
    build_images(seq);
    int failed = 0;
    for (int order = 0; order < NSLOT && !failed; order++) {
        int s = order == NSLOT - 1 ? 7 : order;       /* the BTOC die last: slot 7 already is last */
        for (int pg = 0; pg < PPN_PAGES && !failed; pg++) {
            uint8_t st = 0;
            if (program_page(slot_bus(s), slot_cau(s), pick, pg, sbimg[s][pg], 0) ||
                ppn_read_page(slot_bus(s), 0, PPN_ROW(slot_cau(s), pick, pg), scan_buf, PPN_PAGE_RAW, &st) ||
                st != 0x40 || memcmp(scan_buf, sbimg[s][pg], PPN_PAGE_RAW)) {
                fprintf(stderr, "sftlstore: slot %d page %d failed (status 0x%02x)\n", s, pg, st);
                failed = 1;
            }
        }
    }
    if (failed) {
        fprintf(stderr, "sftlstore: write failed, erasing the partial superblock %d\n", pick);
        int e = erase_sb(pick);
        fprintf(stderr, "sftlstore: cleanup %s; previous version %s\n", e ? "FAILED" : "ok",
                curblk >= 0 ? "untouched" : "none");
        return 1;
    }
    printf("new superblock verified; erasing older copies\n");
    int bad = 0;
    for (int i = 0; i < sc.nstores; i++)
        if (sc.stores[i] != pick)
            bad |= erase_sb(sc.stores[i]);
    printf("done%s\n", bad ? " (an old copy did not erase cleanly, it will be retried next time)" : "");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || (strcmp(argv[1], "info") && strcmp(argv[1], "forget") && argc != 3)) {
        fprintf(stderr, "usage: sftlstore info | read FILE | write FILE | forget\n");
        return 1;
    }
    int w = !strcmp(argv[1], "write"), r = !strcmp(argv[1], "read"), info = !strcmp(argv[1], "info"),
        forget = !strcmp(argv[1], "forget");
    if (!w && !r && !info && !forget) {
        fprintf(stderr, "usage: sftlstore info | read FILE | write FILE\n");
        return 1;
    }
    if ((w || forget) && gate())
        return 1;
    if (w) {
        FILE *f = fopen(argv[2], "rb");
        if (!f || fread(payload, 1, STORE_BYTES, f) != STORE_BYTES || fgetc(f) != EOF) {
            fprintf(stderr, "sftlstore: %s must be exactly %zu bytes\n", argv[2], STORE_BYTES);
            return 1;
        }
        fclose(f);
    }
    ppn_open();
    if (!ppn_claim(0) || !ppn_claim(1))
        return 1;
    scan_all();
    uint64_t base = 0;
    int cur = newest_store(&base);
    if (forget) {
        int bad = 0;
        for (int i = 0; i < sc.nstores; i++)
            bad |= erase_sb(sc.stores[i]);
        printf("erased %d store superblock(s)%s\n", sc.nstores, bad ? ", SOME FAILED" : "");
        return bad;
    }
    if (info) {
        printf("%d closed store superblock(s), %d erased candidate(s), highest sequence end %llu\n", sc.nstores,
               sc.ncand, (unsigned long long)sc.maxend);
        for (int i = 0; i < sc.nstores; i++) {
            uint64_t b = 0;
            store_base(sc.stores[i], &b);
            printf("  block %d seq %llu%s\n", sc.stores[i], (unsigned long long)b, sc.stores[i] == cur ? " (newest)" : "");
        }
        return 0;
    }
    if (r) {
        if (cur < 0) {
            if (recover(payload)) {
                fprintf(stderr, "sftlstore: no store yet\n");
                return 2;
            }
        } else if (read_store(cur, base, payload)) {
            return 1;
        }
        FILE *f = fopen(argv[2], "wb");
        if (!f || fwrite(payload, 1, STORE_BYTES, f) != STORE_BYTES || fclose(f)) {
            perror(argv[2]);
            return 1;
        }
        printf("read block %d seq %llu -> %s\n", cur, (unsigned long long)base, argv[2]);
        return 0;
    }
    return do_write();
}
