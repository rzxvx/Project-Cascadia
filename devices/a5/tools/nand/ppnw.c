/* ppnw -- EXPERIMENTAL write-side probe for the iPad 4's PPN NAND.  Separate from nandctl/iosnand on purpose:
 * those two are structurally read-only (opcode allowlist in ppn.c); this one has its own, tiny, write allowlist
 * and a pile of refusals, and it exists to learn the program / erase sequences, nothing more.
 *
 * Where the sequences come from: iBEC.dec (p102), h2fmi_ppn_erase_blocks (0x9ff080f0), h2fmi_ppn_write_bootpage
 * (0x9ff07ea4) and fmiss_ppn_write_multi (0x9ff0af08), run under unicorn (tools/p102/kcre/ibec-emu/) so the exact
 * FMC/FMI register stream was captured rather than guessed:
 *   erase  : CMD 0x6a (0x67 for all but the last block of a batch) + 4 address bytes + 0xd7  (RW_CTRL 0xb),
 *            then CMD 0x79 + status poll, then 77 7D status, then 77.
 *   program: CMD 0x8a + 4 address bytes (RW_CTRL 9), the 16448 raw bytes in, CMD 0x17, CMD 0x79 + status poll.
 *            (multi-page programs are `87 <count>` ... ; not used here)
 *   status : after 79 the byte is 0x40 | progress bits (0x62 after a program, 0x64 after an erase were seen on
 *            good operations); only bit 4 (general error) and bit 0 (program/erase failed) mean failure.  The
 *            77 7D operation status that follows reads 0x40.
 *
 * Rules this tool enforces (it refuses, it does not warn):
 *   - nothing runs unless PPNW_I_UNDERSTAND=erase-and-program-one-block is in the environment;
 *   - one block per invocation, no loops, no retries;
 *   - the target block must read back as ENTIRELY erased (all 128 pages status 0x49, all 0xff) before anything
 *     is sent, and must be >= 64 (blocks near 0 hold the boot area / flash partition table);
 *   - after a program the block is erased again and verified erased; if that fails it says so loudly.
 * An erased block is a block the FTL holds in its free pool: putting it back as it was leaves iOS's view unchanged.
 *
 *   ppnw check BUS CAU BLK            read-only: is BLK fully erased?
 *   ppnw erase BUS CAU BLK            erase an ALREADY ERASED block (tests the erase sequence, changes nothing)
 *   ppnw cycle BUS CAU BLK            program page 0, read it back, erase the block, verify
 *   ppnw full BUS CAU BLK             the same with all 128 pages, in order, each read back and compared
 *   ppnw image BUS CAU BLK FILE       program all 128 pages from FILE (128 x 16448 raw bytes) into an ERASED block,
 *                                     read each back and compare, and LEAVE it programmed (nothing is erased)
 *   ppnw unimage BUS CAU BLK FILE     the way back: the block must hold exactly FILE (every page compared); then
 *                                     erase it and verify it is fully erased
 *
 * Build: arm-linux-gnueabihf-gcc -static -Os -DPPN_A6X -D_FILE_OFFSET_BITS=64 -o ppnw ppnw.c ppn.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ppn.h"

#define R PPN_R
#define W PPN_W
#define fmi ppn_fmi
#define fmc ppn_fmc

#define MIN_BLOCK 64

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000ull + ts.tv_nsec / 1000;
}

static int wait_done(volatile uint32_t *b, uint32_t off, uint32_t mask, uint32_t want, uint32_t ms)
{
    uint64_t t0 = now_us();
    while ((R(b, off) & mask) != want) {
        if (now_us() - t0 > ms * 1000ull) {
            fprintf(stderr, "ppnw: timeout: reg +0x%x = 0x%08x, want 0x%x/0x%x\n", off, R(b, off), mask, want);
            return -1;
        }
    }
    W(b, off & ~3u, want);
    return 0;
}

/* The write allowlist.  First byte, second byte (0 = none).  Anything else exits. */
static const uint8_t WRITE_OPS[][2] = {
    { 0x8a, 0 },        /* program page (boot-page style single page) */
    { 0x17, 0 },        /* program confirm */
    { 0x6a, 0xd7 },     /* erase block, last of a batch */
    { 0x79, 0 },        /* wait / status */
    { 0x77, 0x7d },     /* operation status */
    { 0x77, 0 },        /* end of operation */
    { 0x0a, 0x37 },     /* page read */
    { 0x7a, 0 },        /* data out */
};

static void send(int bus, uint8_t op, uint8_t op2)
{
    for (size_t i = 0; i < sizeof(WRITE_OPS) / sizeof(WRITE_OPS[0]); i++)
        if (WRITE_OPS[i][0] == op && WRITE_OPS[i][1] == op2) {
            W(fmc[bus], FMC_CMD, op | op2 << 8);
            return;
        }
    fprintf(stderr, "ppnw: refusing opcodes %02x %02x\n", op, op2);
    exit(2);
}

static void clear_irqs(int bus)
{
    W(fmc[bus], FMC_INTMASK, 0);
    W(fmi[bus], FMI_INTEN, 0);
    W(fmc[bus], FMC_STATUS, 0x31ffff);
    W(fmi[bus], FMI_STATUS, 0xf);
}

static int cmd1(int bus, uint8_t op)
{
    send(bus, op, 0);
    W(fmc[bus], FMC_RW_CTRL, 1);
    return wait_done(fmc[bus], FMC_STATUS, 1, 1, 100);
}

/* cmd, 4 address bytes: RW_CTRL 9 (h2fmi 0x9ff08064), or with a second command 0xb (0x9ff07c5c). */
static int cmd_addr(int bus, uint8_t op, uint8_t op2, uint32_t row)
{
    send(bus, op, op2);
    W(fmc[bus], FMC_ADDR0, row);
    W(fmc[bus], FMC_ADDRNUM, 3);
    uint32_t rw = op2 ? 0xb : 9;
    W(fmc[bus], FMC_RW_CTRL, rw);
    return wait_done(fmc[bus], FMC_STATUS, rw, rw, 100);
}

/* h2fmi_get_nand_status (0x9ff08270): let the FMC poll the status byte until bit 6 is up. */
static int poll_status(int bus, uint8_t *st, uint32_t ms)
{
    clear_irqs(bus);
    W(fmi[bus], FMI_INTEN, 0x100);
    W(fmc[bus], FMC_IF_CTRL, R(fmc[bus], FMC_IF_CTRL) & ~0x100000u);
    W(fmc[bus], FMC_STATUS_MASK, 0x4040);
    W(fmc[bus], FMC_DATANUM, 0);
    W(fmc[bus], FMC_INTMASK, 0x20);
    W(fmc[bus], FMC_RW_CTRL, 0x50);
    uint64_t t0 = now_us();
    while (!(R(fmc[bus], FMC_STATUS) & 0x20))
        if (now_us() - t0 > ms * 1000ull) {
            fprintf(stderr, "ppnw: status timeout: FMC+0x44 0x%08x byte 0x%02x\n", R(fmc[bus], FMC_STATUS),
                    R(fmc[bus], FMC_NAND_STATUS) & 0xff);
            W(fmc[bus], FMC_RW_CTRL, 0);
            clear_irqs(bus);
            return -1;
        }
    *st = R(fmc[bus], FMC_NAND_STATUS);
    W(fmc[bus], FMC_RW_CTRL, 0);
    clear_irqs(bus);
    return 0;
}

/* 77 7D then poll (h2fmi_ppn_get_operation_status, 0x9ff07a10) */
static int op_status(int bus, uint8_t *st)
{
    send(bus, 0x77, 0x7d);
    W(fmc[bus], FMC_RW_CTRL, 3);
    if (wait_done(fmc[bus], FMC_STATUS, 3, 3, 100))
        return -1;
    return poll_status(bus, st, 2000);
}

/* host -> NAND by PIO, 1 KB at a time (the mirror of ppn.c's data out; h2fmi_pio_write_sector writes the FIFO
 * words after one wait for FIFO space). */
static int data_in(int bus, const uint8_t *buf, uint32_t len)
{
    for (uint32_t off = 0; off < len;) {
        uint32_t n = len - off > 0x400 ? 0x400 : len - off;
        W(fmi[bus], FMI_CONFIG, 5);
        W(fmi[bus], FMI_PIO_CONFIG, (n << 8 & 0x7fc00) | 1);
        W(fmi[bus], FMI_CONTROL, 5);
        uint64_t t0 = now_us();
        while (!(R(fmi[bus], FMI_DMA_STATUS) & 0x18))
            if (now_us() - t0 > 100000) {
                fprintf(stderr, "ppnw: FIFO never had room (FMI+0x1c = 0x%08x)\n", R(fmi[bus], FMI_DMA_STATUS));
                return -1;
            }
        for (uint32_t i = 0; i < n / 4; i++) {
            uint32_t w;
            memcpy(&w, buf + off + i * 4, 4);
            W(fmi[bus], FMI_DATA, w);
        }
        if (wait_done(fmi[bus], FMI_STATUS, 2, 2, 100))
            return -1;
        off += n;
    }
    return 0;
}

static void end_op(int bus)
{
    W(fmi[bus], FMI_CONTROL, 6);
    cmd1(bus, 0x77);
    W(fmc[bus], FMC_CE_CTRL, 0);
}

/* ---- the checks ----------------------------------------------------------- */

static uint8_t page[PPN_PAGE_RAW] __attribute__((aligned(4)));

/* 0 = every page of the block is erased and all 0xff; -1 anything else (printed) */
static int block_erased(int bus, int cau, int blk)
{
    for (int pg = 0; pg < PPN_PAGES; pg++) {
        uint8_t st = 0;
        if (ppn_read_page(bus, 0, PPN_ROW(cau, blk, pg), page, PPN_PAGE_RAW, &st)) {
            fprintf(stderr, "ppnw: read of page %d failed (status 0x%02x)\n", pg, st);
            return -1;
        }
        if (st != PPN_ST_ERASED) {
            fprintf(stderr, "ppnw: block %d page %d is not erased (status 0x%02x)\n", blk, pg, st);
            return -1;
        }
        for (int i = 0; i < PPN_PAGE_RAW; i++)
            if (page[i] != 0xff) {
                fprintf(stderr, "ppnw: block %d page %d status says erased but byte %d = 0x%02x\n", blk, pg, i, page[i]);
                return -1;
            }
    }
    return 0;
}

static int erase_block(int bus, int cau, int blk)
{
    uint8_t st = 0;
    int ret = -1;
    W(fmc[bus], FMC_CE_CTRL, 1);
    clear_irqs(bus);
    if (cmd_addr(bus, 0x6a, 0xd7, PPN_ROW(cau, blk, 0)))
        goto out;
    if (cmd1(bus, 0x79) || poll_status(bus, &st, 5000))
        goto out;
    printf("  erase: after 79, status 0x%02x\n", st);
    if (st & 0x11) {            /* iBEC: bit 4 = general error, bit 0 = failed */
        printf("  erase: error bits set\n");
        goto out;
    }
    if (op_status(bus, &st))
        goto out;
    printf("  erase: operation status 0x%02x\n", st);
    ret = st == 0x40 ? 0 : -1;
out:
    end_op(bus);
    return ret;
}

static int program_page(int bus, int cau, int blk, int pg, const uint8_t *raw, int verbose)
{
    uint8_t st = 0;
    int ret = -1;
    W(fmc[bus], FMC_CE_CTRL, 1);
    W(fmi[bus], FMI_CONTROL, 6);
    clear_irqs(bus);
    if (cmd_addr(bus, 0x8a, 0, PPN_ROW(cau, blk, pg)))
        goto out;
    if (data_in(bus, raw, PPN_PAGE_RAW))
        goto out;
    if (cmd1(bus, 0x17))
        goto out;
    if (cmd1(bus, 0x79) || poll_status(bus, &st, 5000))
        goto out;
    if (verbose)
        printf("  program: after 79, status 0x%02x\n", st);
    if (st & 0x11) {            /* iBEC (0x9ff07f8e..): bit 4 = general error, bit 0 = program error */
        printf("  program page %d: error bits set (0x%02x)\n", pg, st);
        goto out;
    }
    ret = (st & 0x40) ? 0 : -1;
out:
    end_op(bus);
    return ret;
}

static int gate(void)
{
    const char *e = getenv("PPNW_I_UNDERSTAND");
    if (!e || strcmp(e, "erase-and-program-one-block")) {
        fprintf(stderr, "ppnw: refusing: set PPNW_I_UNDERSTAND=erase-and-program-one-block (see the header)\n");
        return -1;
    }
    return 0;
}

static uint8_t imgbuf[PPN_PAGES][PPN_PAGE_RAW] __attribute__((aligned(4)));

static int load_image(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return -1;
    }
    size_t n = fread(imgbuf, 1, sizeof(imgbuf), f);
    int extra = fgetc(f);
    fclose(f);
    if (n != sizeof(imgbuf) || extra != EOF) {
        fprintf(stderr, "ppnw: %s must be exactly %zu bytes\n", path, sizeof(imgbuf));
        return -1;
    }
    return 0;
}

/* image: erased block + FILE -> programmed block, every page compared.  unimage: block must equal FILE, then erase. */
static int image_main(int unimage, int bus, int cau, int blk, const char *path)
{
    if (load_image(path))
        return 1;
    if (gate())
        return 1;
    ppn_open();
    if (!ppn_claim(bus))
        return 1;
    if (!unimage) {
        printf("bus %d cau %d block %d: checking it is fully erased\n", bus, cau, blk);
        if (block_erased(bus, cau, blk)) {
            printf("NOT erased: not touching it\n");
            return 1;
        }
        for (int pg = 0; pg < PPN_PAGES; pg++) {
            uint8_t st = 0;
            if (program_page(bus, cau, blk, pg, imgbuf[pg], 0)) {
                printf("program of page %d FAILED; block left as it is (use unimage with the same FILE to erase)\n", pg);
                return 1;
            }
            if (ppn_read_page(bus, 0, PPN_ROW(cau, blk, pg), page, PPN_PAGE_RAW, &st) || st != 0x40 ||
                memcmp(page, imgbuf[pg], PPN_PAGE_RAW)) {
                printf("page %d: read back status 0x%02x, DATA DIFFERS or read failed\n", pg, st);
                return 1;
            }
        }
        printf("programmed and verified all 128 pages\n");
        return 0;
    }
    printf("bus %d cau %d block %d: checking it holds exactly the image\n", bus, cau, blk);
    for (int pg = 0; pg < PPN_PAGES; pg++) {
        uint8_t st = 0;
        if (ppn_read_page(bus, 0, PPN_ROW(cau, blk, pg), page, PPN_PAGE_RAW, &st) || st != 0x40 ||
            memcmp(page, imgbuf[pg], PPN_PAGE_RAW)) {
            printf("page %d differs from the image (status 0x%02x): not erasing\n", pg, st);
            return 1;
        }
    }
    int r = erase_block(bus, cau, blk);
    printf("erase %s\n", r ? "REPORTED AN ERROR" : "ok");
    int e = block_erased(bus, cau, blk);
    printf("block afterwards: %s\n", e ? "NOT FULLY ERASED" : "fully erased");
    return r || e;
}

#ifndef PPNW_LIB
int main(int argc, char **argv)
{
    if (argc == 6 && (!strcmp(argv[1], "image") || !strcmp(argv[1], "unimage"))) {
        int bus = atoi(argv[2]), cau = atoi(argv[3]), blk = atoi(argv[4]);
        if (bus < 0 || bus >= PPN_BUSES || cau < 0 || cau >= PPN_CAUS || blk < MIN_BLOCK || blk >= PPN_BLOCKS) {
            fprintf(stderr, "ppnw: refusing: bus 0..%d, cau 0..%d, block %d..%d\n", PPN_BUSES - 1, PPN_CAUS - 1,
                    MIN_BLOCK, PPN_BLOCKS - 1);
            return 1;
        }
        return image_main(!strcmp(argv[1], "unimage"), bus, cau, blk, argv[5]);
    }
    if (argc != 5) {
        fprintf(stderr, "usage: ppnw check|erase|cycle|full BUS CAU BLK | image|unimage BUS CAU BLK FILE\n");
        return 1;
    }
    int bus = atoi(argv[2]), cau = atoi(argv[3]), blk = atoi(argv[4]);
    if (bus < 0 || bus >= PPN_BUSES || cau < 0 || cau >= PPN_CAUS || blk < MIN_BLOCK || blk >= PPN_BLOCKS) {
        fprintf(stderr, "ppnw: refusing: bus 0..%d, cau 0..%d, block %d..%d\n", PPN_BUSES - 1, PPN_CAUS - 1,
                MIN_BLOCK, PPN_BLOCKS - 1);
        return 1;
    }
    int check = !strcmp(argv[1], "check"), erase = !strcmp(argv[1], "erase"), cycle = !strcmp(argv[1], "cycle"),
        full = !strcmp(argv[1], "full");
    if (!check && !erase && !cycle && !full) {
        fprintf(stderr, "usage: ppnw check|erase|cycle|full BUS CAU BLK\n");
        return 1;
    }
    if (!check && gate())
        return 1;
    ppn_open();
    if (!ppn_claim(bus))
        return 1;

    printf("bus %d cau %d block %d: checking it is fully erased\n", bus, cau, blk);
    if (block_erased(bus, cau, blk)) {
        printf("NOT erased: not touching it\n");
        return 1;
    }
    printf("fully erased (128 pages, status 0x49, all 0xff)\n");
    if (check)
        return 0;

    if (erase) {
        printf("erasing the (already erased) block\n");
        int r = erase_block(bus, cau, blk);
        printf("erase %s\n", r ? "REPORTED AN ERROR" : "ok");
        int e = block_erased(bus, cau, blk);
        printf("block afterwards: %s\n", e ? "NOT fully erased!" : "fully erased");
        return r || e;
    }

    /* cycle: a recognisable raw page: 4 x (1024 data, 16 meta, 3072 data).  The metadata type byte is 0x00 (not
     * 0x01 user data, not 0x02 FTL context, not 0xff) so nothing mistakes it for a live LBA. */
    static uint8_t raw[PPN_PAGE_RAW] __attribute__((aligned(4)));
    for (int i = 0; i < PPN_PAGE_RAW; i++)
        raw[i] = (uint8_t)(i * 7 + (i >> 8));
    for (int k = 0; k < 4; k++)
        memset(raw + k * PPN_CHUNK + PPN_META_OFF, 0, 16);
    if (full) {
        /* every page, in order (the PPN wants a block filled sequentially), each read back at once */
        static uint8_t raw2[PPN_PAGE_RAW] __attribute__((aligned(4)));
        int failed = 0;
        uint64_t t0 = now_us();
        for (int pg = 0; pg < PPN_PAGES && !failed; pg++) {
            memcpy(raw2, raw, PPN_PAGE_RAW);
            for (int i = 0; i < PPN_PAGE_RAW; i += 251)
                raw2[i] ^= (uint8_t)pg;
            if (program_page(bus, cau, blk, pg, raw2, 0)) {
                failed = 1;
                break;
            }
            uint8_t st2 = 0;
            if (ppn_read_page(bus, 0, PPN_ROW(cau, blk, pg), page, PPN_PAGE_RAW, &st2) || st2 != 0x40 ||
                memcmp(page, raw2, PPN_PAGE_RAW)) {
                printf("  page %d: read back status 0x%02x, %s\n", pg, st2, memcmp(page, raw2, PPN_PAGE_RAW) ? "DATA DIFFERS" : "data identical");
                failed = 1;
            }
        }
        printf("programmed and verified %s, %.2f s\n", failed ? "UP TO A FAILURE" : "all 128 pages", (now_us() - t0) / 1e6);
        printf("erasing the block again\n");
        int er2 = erase_block(bus, cau, blk);
        printf("erase %s\n", er2 ? "REPORTED AN ERROR" : "ok");
        int e2 = block_erased(bus, cau, blk);
        printf("block afterwards: %s\n", e2 ? "NOT FULLY ERASED -- stop, do not boot iOS before looking at this" : "fully erased, as before");
        return failed || er2 || e2;
    }
    printf("programming page 0\n");
    int pr = program_page(bus, cau, blk, 0, raw, 1);
    printf("program %s\n", pr ? "REPORTED AN ERROR" : "ok");
    uint8_t st = 0;
    int rr = ppn_read_page(bus, 0, PPN_ROW(cau, blk, 0), page, PPN_PAGE_RAW, &st);
    printf("read back: status 0x%02x, %s\n", st, rr ? "read failed" : memcmp(page, raw, PPN_PAGE_RAW) ? "DATA DIFFERS" : "data identical");
    if (!rr && memcmp(page, raw, PPN_PAGE_RAW)) {
        int bad = 0, first = -1;
        for (int i = 0; i < PPN_PAGE_RAW; i++)
            if (page[i] != raw[i]) {
                bad++;
                if (first < 0)
                    first = i;
            }
        printf("  %d bytes differ, first at %d\n", bad, first);
    }
    printf("erasing the block again\n");
    int er = erase_block(bus, cau, blk);
    printf("erase %s\n", er ? "REPORTED AN ERROR" : "ok");
    int e = block_erased(bus, cau, blk);
    printf("block afterwards: %s\n", e ? "NOT FULLY ERASED -- stop, do not boot iOS before looking at this" : "fully erased, as before");
    return pr || rr || er || e;
}
#endif /* PPNW_LIB: sftlstore.c includes this file for the program / erase primitives */
