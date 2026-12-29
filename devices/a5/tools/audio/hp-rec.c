/* hp-rec -- record from the CS42L81 through I2S0's RX FIFO, by PIO.
 *
 *   hp-rec -n SECS [-o FILE] [-c RXCON] [-s] [-q]
 *
 * Research tool for docs/research/p105-cs42l81.md, not part of the image.
 * The codec must already be sending (its ASP TX on, inputs powered) and I2S0
 * clocked as a slave (tools/audio/p105-hp-setup.sh plus the input writes).
 * RXCOM is turned on here and off at the end.  Every word read from the RX
 * FIFO (+0x38) while STATUS (+0x3c) bits 13-18 (its level) are not 0 goes to FILE
 * (raw 32-bit little-endian words, as read) -- the slot layout is still
 * being worked out, so nothing is unpacked.  Also printed: the number of
 * words per second, how many were non-zero, their min/max as the high and
 * low 16-bit halves, and a histogram of the STATUS values seen.
 *   -c   RXCON to use (hex; default 0x1019) -- 0x1000, iOS's value for
 *        I2S0, gives only zeros here; bits 2-3 are the width (3 = 16)
 *   -s   write S16_LE PCM instead of raw words: with RXCON 0x100f the
 *        16 sample bits arrive least significant first, in bits 1-16 of
 *        the word, so they are bit-reversed back (heard: the codec's
 *        mic noise floor is then +-1 around a small offset)
 */
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define I2S0 0x34190000u
#define RXCON (0x30 / 4)
#define RXCOM (0x34 / 4)
#define RXFIFO (0x38 / 4)
#define STATUS (0x3c / 4)

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    double secs = 3;
    const char *out = NULL;
    int quiet = 0, s16 = 0, c;
    uint32_t rxcon = 0x1019;
    while ((c = getopt(argc, argv, "n:o:c:sq")) != -1) {
        if (c == 'n') secs = atof(optarg);
        else if (c == 'o') out = optarg;
        else if (c == 'q') quiet = 1;
        else if (c == 's') s16 = 1;
        else if (c == 'c') rxcon = strtoul(optarg, NULL, 16);
        else { fprintf(stderr, "usage: hp-rec -n SECS [-o FILE] [-c RXCON] [-s] [-q]\n"); return 2; }
    }
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("/dev/mem"); return 1; }
    volatile uint32_t *r = mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, I2S0);
    if (r == MAP_FAILED) { perror("mmap"); return 1; }
    FILE *f = out ? fopen(out, "wb") : NULL;
    if (out && !f) { perror(out); return 1; }

    prctl(PR_SET_TIMERSLACK, 1);
    struct sched_param sp = { .sched_priority = 50 };
    syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp);   /* musl's is a stub */

    enum { NST = 16 };
    uint32_t stv[NST]; unsigned long stn[NST]; int nst = 0;
    unsigned long words = 0, nz = 0, empty_polls = 0;
    int maxlvl = 0;
    uint32_t wor = 0, wand = 0xffffffff;
    int16_t hmin = 32767, hmax = -32768, lmin = 32767, lmax = -32768;
    static uint32_t buf[4096]; int nb = 0;

    r[RXCOM] = 0;
    r[RXCON] = rxcon;
    r[STATUS] = 1;
    r[RXCOM] = 0x01feca04;
    double t0 = now(), end = t0 + secs;
    while (now() < end) {
        for (int k = 0; k < 64; k++) {
            uint32_t s = r[STATUS];
            int i;
            for (i = 0; i < nst && stv[i] != s; i++) ;
            if (i == nst && nst < NST) { stv[nst] = s; stn[nst++] = 0; }
            if (i < nst) stn[i]++;
            int lvl = (s >> 13) & 0x3f;
            if (lvl > maxlvl) maxlvl = lvl;
            if (!lvl) { empty_polls++; break; }
            uint32_t w = r[RXFIFO];
            words++;
            if (w) nz++;
            wor |= w; wand &= w;
            int16_t h = w >> 16, l = w & 0xffff;
            if (h < hmin) hmin = h;
            if (h > hmax) hmax = h;
            if (l < lmin) lmin = l;
            if (l > lmax) lmax = l;
            if (f) {
                if (s16) {
                    uint32_t v = (w >> 1) & 0xffff, x = 0;
                    for (int b = 0; b < 16; b++) x |= ((v >> b) & 1) << (15 - b);
                    ((uint16_t *)buf)[nb++] = x;
                    if (nb == 8192) { fwrite(buf, 2, nb, f); nb = 0; }
                } else {
                    buf[nb++] = w;
                    if (nb == 4096) { fwrite(buf, 4, nb, f); nb = 0; }
                }
            }
        }
    }
    double dt = now() - t0;
    r[RXCOM] = 0;
    if (f) { fwrite(buf, s16 ? 2 : 4, nb, f); fclose(f); }
    printf("%lu words in %.2f s = %.0f words/s, %lu non-zero\n", words, dt, words / dt, nz);
    printf("highest FIFO level %d of 64, bits that changed %08x\n", maxlvl, wor ^ wand);
    printf("high half %d..%d, low half %d..%d\n", hmin, hmax, lmin, lmax);
    if (!quiet && nst < 8)
        for (int i = 0; i < nst; i++)
            printf("  STATUS %08x x %lu\n", stv[i], stn[i]);
    return 0;
}
