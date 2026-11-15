/*
 * pstate: A6X PMGR CPU performance-state experiments (p102ap).
 *
 *   pstate show           registers only, no writes
 *   pstate try IDX [ms]   select CPU perf-state index IDX (2 = 600 MHz ... 5 = 1392 MHz),
 *                         measure the clock for about ms, then ALWAYS switch back to the
 *                         original index.  Dumps PMU registers before/during/after and
 *                         prints what changed (to see whether the CPU buck moved).
 *
 * 0x3f101700 is the selector (iOS AppleS5L8950XPerformanceController, setPerformanceState):
 * bit 31 busy; CPU = domain 1 = 3-bit fields [14:12] [18:16] [22:20], index = state + 2;
 * flags other than "1" write all three fields and set request bit 25.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ioctl.h>

#define PMGR_PAGE	0x3f101000UL
#define SEL_OFF		0x700
#define BUSY		0x80000000u
#define CPU_MASK	((7u << 12) | (7u << 16) | (7u << 20))
#define REQ_ALL		0x02000000u
#define I2C_SLAVE_FORCE 0x0706

static volatile unsigned *pg;
static int i2c = -1;

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static unsigned rsel(void) { return pg[SEL_OFF / 4]; }

static int wait_idle(double timeout_s)
{
	double t0 = now();
	while (rsel() & BUSY)
		if (now() - t0 > timeout_s)
			return -1;
	return 0;
}

static unsigned idx_of(unsigned v) { return (v >> 20) & 7; }

static int set_idx(unsigned idx)
{
	unsigned cur, nv, f;

	if (wait_idle(0.5))
		return -1;
	cur = rsel();
	f = (idx << 12) | (idx << 16) | (idx << 20);
	nv = ((cur | REQ_ALL) & ~CPU_MASK) | (f & CPU_MASK);
	pg[SEL_OFF / 4] = nv;
	return wait_idle(0.5);
}

static double mhz(double secs)
{
	double t = now(), t1;
	unsigned x = 1;
	long n = 0;
	do {
		for (int i = 0; i < 2000000; i++)
			__asm__ volatile("add %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1\n\t"
					 "add %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1" : "+r"(x));
		n += 2000000;
		t1 = now();
	} while (t1 - t < secs);
	return n * 8.0 / (t1 - t) / 1e6;
}

static int pmu_dump(unsigned char *out)
{
	unsigned char b;
	int r;

	for (r = 0; r < 256; r++) {
		b = r;
		if (write(i2c, &b, 1) != 1 || read(i2c, &b, 1) != 1)
			return -1;
		out[r] = b;
	}
	return 0;
}

static void pmu_diff(const char *tag, const unsigned char *a, const unsigned char *b)
{
	int r, n = 0;

	for (r = 0; r < 256; r++)
		if (a[r] != b[r]) {
			printf("  PMU %s: reg %02x %02x -> %02x\n", tag, r, a[r], b[r]);
			n++;
		}
	if (!n)
		printf("  PMU %s: no register changed\n", tag);
}

static void show(void)
{
	static const unsigned o[] = { 0x1000, 0x1004, 0x1010, 0x1080, 0x1200, 0x1204, 0x1604, 0x1700,
				      0x1704, 0x1708, 0x170c, 0x1710, 0x171c, 0x1720, 0x1724, 0x1728 };
	unsigned i;

	for (i = 0; i < sizeof(o) / sizeof(o[0]); i++)
		printf("%04x=%08x ", o[i], pg[(o[i] & 0xfff) / 4]);
	printf("\ncpu idx=%u\n", idx_of(rsel()));
}

int main(int argc, char **argv)
{
	static unsigned char pa[256], pb[256], pc[256];
	unsigned orig, want;
	double ms = 1500, f0, f1, f2;
	int fd, pmu_ok;

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) { perror("/dev/mem"); return 1; }
	pg = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, PMGR_PAGE);
	if (pg == MAP_FAILED) { perror("mmap"); return 1; }
	if (argc < 2 || !strcmp(argv[1], "show")) { show(); return 0; }
	if (strcmp(argv[1], "try") || argc < 3) { fprintf(stderr, "usage: pstate show | try IDX [ms]\n"); return 2; }

	want = strtoul(argv[2], 0, 0);
	if (argc > 3)
		ms = strtod(argv[3], 0);
	if (want < 2 || want > 5) { fprintf(stderr, "IDX must be 2..5\n"); return 2; }
	mlockall(MCL_CURRENT | MCL_FUTURE);
	signal(SIGHUP, SIG_IGN);

	i2c = open("/dev/i2c-0", O_RDWR);
	pmu_ok = i2c >= 0 && ioctl(i2c, I2C_SLAVE_FORCE, 0x3c) >= 0 && !pmu_dump(pa);

	orig = idx_of(rsel());
	printf("selector before: %08x (cpu idx %u)\n", rsel(), orig);
	f0 = mhz(0.4);
	printf("clock before: %.0f MHz\n", f0);
	fflush(stdout);

	if (set_idx(want)) {
		printf("set idx %u: busy did not clear, selector %08x; reverting\n", want, rsel());
		set_idx(orig);
		return 3;
	}
	printf("selector after set: %08x (cpu idx %u)\n", rsel(), idx_of(rsel()));
	fflush(stdout);
	usleep(20000);
	if (pmu_ok)
		pmu_dump(pb);
	f1 = mhz(ms / 1000.0);
	printf("clock at idx %u: %.0f MHz\n", want, f1);
	fflush(stdout);

	if (set_idx(orig))
		printf("REVERT: busy did not clear, selector %08x\n", rsel());
	usleep(20000);
	f2 = mhz(0.4);
	if (pmu_ok)
		pmu_dump(pc);
	printf("selector after revert: %08x (cpu idx %u), clock %.0f MHz\n", rsel(), idx_of(rsel()), f2);
	if (pmu_ok) {
		pmu_diff("during vs before", pa, pb);
		pmu_diff("after  vs before", pa, pc);
	} else
		printf("  (PMU dump unavailable)\n");
	return 0;
}
