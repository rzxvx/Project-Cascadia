/* hp-play -- play S16_LE stereo 48 kHz PCM from stdin through I2S0 to the
 * CS42L81's headphones, by PIO into I2S0's TX FIFO.
 *
 *   hp-play [-p lo|hi|both] [-s US] [-t HZ SECS]  < pcm
 *
 * Research tool for docs/research/p105-cs42l81.md, not part of the image.
 * The port must already be up (tools/audio/p105-hp-setup.sh): codec, I2S0 as
 * a clock slave with TXCOM on.  The FIFO is one 32-bit word per channel, 64
 * words deep (STATUS 0x3c bits 7-12 = level): ~0.65 ms of audio, so this runs
 * SCHED_FIFO and tops the FIFO up every ~100 us.
 *   -p   where a sample goes in its word: the low half, the high half or both
 *   -s   microseconds to sleep while the FIFO is full (default 100; 0 spins)
 *   -t   a sine of HZ for SECS instead of stdin (-12 dBFS)
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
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
#define TXFIFO (0x10 / 4)
#define STATUS (0x3c / 4)
#define LEVEL(s) (((s) >> 7) & 0x3f)
#define HIGH_WATER 48          /* words: keep the FIFO between this and full */

static volatile uint32_t *r;
static int pack = 2;           /* 0 lo, 1 hi, 2 both */
static unsigned long underruns;
static long nap_us = 100;       /* -s US: how long to sleep when the FIFO is full; 0 spins */

static uint32_t word(int16_t s)
{
    uint32_t v = (uint16_t)s;
    return pack == 0 ? v : pack == 1 ? v << 16 : (v << 16 | v);
}

static void sleep_us(long us)
{
    struct timespec t = { 0, us * 1000 };
    nanosleep(&t, 0);
}

/* push n stereo frames, waiting for room */
static void push(const int16_t *f, size_t n)
{
    for (size_t i = 0; i < n;) {
        unsigned lvl = LEVEL(r[STATUS]);
        if (lvl == 0 && i)
            underruns++;
        if (lvl >= HIGH_WATER) {
            if (nap_us)
                sleep_us(nap_us);
            continue;
        }
        unsigned room = (62 - lvl) / 2;
        while (room-- && i < n) {
            r[TXFIFO] = word(f[2 * i]);
            r[TXFIFO] = word(f[2 * i + 1]);
            i++;
        }
    }
}

int main(int argc, char **argv)
{
    double hz = 0, secs = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc) {
            i++;
            pack = !strcmp(argv[i], "lo") ? 0 : !strcmp(argv[i], "hi") ? 1 : 2;
        } else if (!strcmp(argv[i], "-s") && i + 1 < argc) {
            nap_us = atol(argv[++i]);
        } else if (!strcmp(argv[i], "-t") && i + 2 < argc) {
            hz = atof(argv[++i]);
            secs = atof(argv[++i]);
        } else {
            fprintf(stderr, "usage: hp-play [-p lo|hi|both] [-t HZ SECS] < s16le-stereo-48k\n");
            return 1;
        }
    }
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("/dev/mem"); return 1; }
    r = mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, I2S0);
    if (r == MAP_FAILED) { perror("mmap"); return 1; }

    prctl(PR_SET_TIMERSLACK, 1);   /* nanosleep's default 50 us slack is a third of the FIFO */
    struct sched_param sp = { .sched_priority = 50 };
    /* musl's sched_setscheduler() is a stub returning ENOSYS: call the kernel */
    if (syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp))
        perror("SCHED_FIFO (continuing without)");

    int16_t buf[2 * 480];
    unsigned long frames = 0;
    if (hz > 0) {
        double ph = 0, step = 2 * M_PI * hz / 48000;
        unsigned long total = (unsigned long)(secs * 48000);
        while (frames < total) {
            for (int i = 0; i < 480; i++, ph += step) {
                int16_t s = (int16_t)(8192 * sin(ph));
                buf[2 * i] = buf[2 * i + 1] = s;
            }
            push(buf, 480);
            frames += 480;
        }
    } else {
        size_t have = 0;
        for (;;) {
            ssize_t got = read(0, (char *)buf + have, sizeof buf - have);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0)
                break;
            have += got;
            size_t n = have / 4;
            push(buf, n);
            frames += n;
            memmove(buf, (char *)buf + n * 4, have - n * 4);
            have -= n * 4;
        }
    }
    /* drain with a little silence so the last samples leave the FIFO */
    memset(buf, 0, sizeof buf);
    push(buf, 96);
    fprintf(stderr, "hp-play: %lu frames, %lu underruns\n", frames, underruns);
    return 0;
}
