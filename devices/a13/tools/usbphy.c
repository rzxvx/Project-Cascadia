/*
 * usbphy: put the A13 atc-phy (/arm-io/atc-phy, reg0 0x239000000, reg1 0x239000060) into USB2 DEVICE mode the way iOS's
 * AppleT8027TypeCPhy::configureUSB2 does (found by RE of the iOS 16.4 kext, verified live 2026-12-13: UDC "not attached" -> "configured").
 * m1n1/Linux only powered the PHY on and left reg0 low bits = 4 (isolation). Usage: usbphy [orientation 0|1]   (default 0)
 * Freestanding aarch64 (raw syscalls, no libc):
 *   aarch64-linux-gnu-gcc -O2 -static -nostdlib -ffreestanding -fno-stack-protector -o usbphy usbphy.c
 */
typedef unsigned int u32; typedef unsigned long u64; typedef unsigned char u8;
#define SYS_openat 56
#define SYS_close 57
#define SYS_write 64
#define SYS_nanosleep 101
#define SYS_mmap 222
#define SYS_exit 93
static long sc(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c,
		      x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f;
	__asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
	return x0;
}
static void usleep_(u64 us) { u64 ts[2] = { us / 1000000, (us % 1000000) * 1000 }; sc(SYS_nanosleep, (long)ts, 0, 0, 0, 0, 0); }
static volatile u32 *r0, *r1;	/* r1 = reg1 (PHY +0x60) */
static void exit_reset(void)	/* AppleT8027TypeCPhy::exitResetUSB2 */
{
	r1[0] &= ~1u; usleep_(1000);
	r1[7] = 904; usleep_(10);
	r1[7] = 9096; usleep_(10);
	r1[7] = 904;
}
static void puts_(const char *s) { long n = 0; while (s[n]) n++; sc(SYS_write, 1, (long)s, n, 0, 0, 0); }
void _start(void)
{
	long *sp; __asm__ volatile("mov %0, sp" : "=r"(sp));
	int argc = (int)sp[0]; char **argv = (char **)(sp + 1);
	int orient = (argc > 1 && argv[1][0] == '1') ? 1 : 0;
	long fd = sc(SYS_openat, -100, (long)"/dev/mem", 0x101002 /* O_RDWR|O_SYNC */, 0, 0, 0);
	if (fd < 0) { puts_("usbphy: open /dev/mem failed\n"); sc(SYS_exit, 1, 0, 0, 0, 0, 0); }
	long m = sc(SYS_mmap, 0, 0x1000, 3 /* RW */, 1 /* SHARED */, fd, 0x239000000L);
	if (m < 0 && m > -4096) { puts_("usbphy: mmap failed\n"); sc(SYS_exit, 1, 0, 0, 0, 0, 0); }
	r0 = (volatile u32 *)m; r1 = (volatile u32 *)(m + 0x60);

	r1[0] |= 3; r1[0] &= 0xFFFFFFC9u; usleep_(20); exit_reset();			/* power on */
	r1[0] |= 0x10; r1[0] &= ~8u;							/* mode DEVICE */
	*r0 = ((*r0 & ~7u) | (((u32)orient << 19) >> 18)) ^ 2;
	r1[2] = (r1[2] & ~0xf7777fffu) | (0x27373bf3u & 0xf7777fffu);			/* tunable-device */
	r1[3] = (r1[3] & ~0x00070ff4u) | (0x00020c44u & 0x00070ff4u);
	r1[0] |= 1; usleep_(20); exit_reset();
	r1[1] |= 2; r1[1] |= 0x30;
	puts_("usbphy: device mode set\n");
	sc(SYS_exit, 0, 0, 0, 0, 0, 0);
}
