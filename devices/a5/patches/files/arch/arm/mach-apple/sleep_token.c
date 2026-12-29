// SPDX-License-Identifier: GPL-2.0
/*
 * The sleep token LLB checks before it takes a wake as a resume.
 *
 * LLB (its resume path) reads 16 bytes at +0x90 of the reset page and, on
 * a production-fused SoC, accepts them only if they are
 *	K = AES-CBC-encrypt(UID key, iv 0, "iBootSleepValid\0")
 *	T = AES-128-CBC-encrypt(K, iv 0, "iBootSleepValid\0")
 * iBEC writes T when it boots a kernel the usual way; a kdfu boot puts the
 * staging loader on that page instead, so Linux makes T itself, with the
 * same AES engine (the UID key never leaves it) and leaves it there for
 * pm.c to put back at suspend.
 *
 * The engine is fed by two CDMA channels, as LLB drives it:
 *   AES 0x37801000: +0x00 control, +0x10..0x1c IV, +0x20..0x3c key;
 *	0x37800000: key-disable bits (bit 0 UID, 1 GID0, 2 GID1).
 *	control = encrypt 0x10100 | CBC 0x20000 | keylen << 18
 *		  | user key 0x100000 | key select << 21
 *   CDMA 0x37000000: +0x00 / +0x08 channel clock set / clear, +0x10 status;
 *	channel n at 0x37000000 + n * 0x1000: +0x00 control (2 = reset,
 *	0x021c0080 | dir << 8 = set up, |= 1 = go; busy while bits 17:16
 *	read 1), +0x0c length, +0x14 descriptor (physical).
 *	descriptor: next, config (0x02030103 in, 0x02000103 out), buffer,
 *	length;
 *	the next one has config 0 (end).  Channel 1 feeds the engine (dir
 *	1), channel 2 takes its output (dir 0).
 *
 * /sys/module/apple_token/parameters/run: 1 = check the engine against
 * FIPS-197's AES-128 example; 2 = that, then make the token.
 */
#include <linux/delay.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/string.h>
#include <asm/cacheflush.h>
#include <asm/outercache.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "apple_token."

#define CDMA_BASE	0x37000000
#define CDMA_SIZE	0x3000
#define AES_BASE	0x37800000
#define AES_SIZE	0x2000

#define CDMA_CLK_SET	0x00
#define CDMA_CLK_CLR	0x08
#define CDMA_CLK_STAT	0x10
#define CH_CTRL		0x00
#define CH_LEN		0x0c
#define CH_DESC		0x14

#define AES_KEYDIS	0x0000
#define AES_CTRL	0x1000
#define AES_IV		0x1010
#define AES_KEY		0x1020

#define AES_ENC_CBC	0x30100
#define AES_USER_KEY	0x100000

#define CH_IN		1
#define CH_OUT		2

/* buffer layout in one page */
#define OFF_DESC_IN	0x00
#define OFF_DESC_OUT	0x40
#define OFF_SRC		0x100
#define OFF_DST		0x140

static const u8 plain[16] = "iBootSleepValid";

static u8 token[16];
static bool token_ok;
static char state[80] = "not run";
static DEFINE_MUTEX(lock);

const u8 *apple_s5l_sleep_token(void) { return token_ok ? token : NULL; }

static void dma_flush(void *p, size_t len)
{
	__cpuc_flush_dcache_area(p, len);
	outer_flush_range(virt_to_phys(p), virt_to_phys(p) + len);
}

static void ch_setup(void __iomem *cdma, unsigned int ch, u32 *desc,
		     phys_addr_t buf, u32 len, u32 dir)
{
	void __iomem *c = cdma + ch * 0x1000;

	writel(2, c + CH_CTRL);
	memset(desc, 0, 0x40);
	desc[0] = virt_to_phys(desc + 8);	/* the end descriptor */
	desc[1] = dir ? 0x02030103 : 0x02000103;
	desc[2] = buf;
	desc[3] = len;
	dma_flush(desc, 0x40);
	writel(len, c + CH_LEN);
	writel(virt_to_phys(desc), c + CH_DESC);
	writel(0x021c0080 | dir << 8, c + CH_CTRL);
}

static int ch_wait(void __iomem *cdma, unsigned int ch, u32 *ctrl)
{
	void __iomem *c = cdma + ch * 0x1000;
	unsigned int i;

	for (i = 0; i < 1000; i++) {
		*ctrl = readl(c + CH_CTRL);
		if ((*ctrl & 0x30000) != 0x10000)
			return 0;
		udelay(10);
	}
	return -ETIMEDOUT;
}

static void ch_clock(void __iomem *cdma, unsigned int ch, bool on)
{
	if (!!(readl(cdma + CDMA_CLK_STAT) & BIT(ch)) != on)
		writel(BIT(ch), cdma + (on ? CDMA_CLK_SET : CDMA_CLK_CLR));
}

/* One 16-byte AES-CBC encrypt, iv 0: with key (128-bit) or, key NULL, the
 * UID key.  0, or -errno with what happened in state. */
static int aes_encrypt16(void __iomem *cdma, void __iomem *aes, u8 *page,
			 const u8 *key, const u8 *in, u8 *out)
{
	u32 *din = (u32 *)(page + OFF_DESC_IN), *dout = (u32 *)(page + OFF_DESC_OUT);
	u8 *src = page + OFF_SRC, *dst = page + OFF_DST;
	u32 ctrl = AES_ENC_CBC, c1 = 0, c2 = 0, k[4];
	int i, r1, r2;

	if (!key && (readl(aes + AES_KEYDIS) & BIT(0))) {
		snprintf(state, sizeof(state), "UID key disabled (%08x)",
			 readl(aes + AES_KEYDIS));
		return -EPERM;
	}
	memcpy(src, in, 16);
	memset(dst, 0, 16);
	dma_flush(src, 0x80);

	ch_clock(cdma, CH_IN, true);
	ch_clock(cdma, CH_OUT, true);
	for (i = 0; i < 4; i++)
		writel(0, aes + AES_IV + 4 * i);
	if (key) {
		memcpy(k, key, 16);
		for (i = 0; i < 4; i++)
			writel(k[i], aes + AES_KEY + 4 * i);
		memzero_explicit(k, sizeof(k));
		ctrl |= AES_USER_KEY;
	}
	writel(ctrl, aes + AES_CTRL);
	ch_setup(cdma, CH_IN, din, virt_to_phys(src), 16, 1);
	ch_setup(cdma, CH_OUT, dout, virt_to_phys(dst), 16, 0);
	writel(readl(cdma + CH_IN * 0x1000) | 1, cdma + CH_IN * 0x1000);
	writel(readl(cdma + CH_OUT * 0x1000) | 1, cdma + CH_OUT * 0x1000);
	r1 = ch_wait(cdma, CH_IN, &c1);
	r2 = ch_wait(cdma, CH_OUT, &c2);

	for (i = 0; i < 8; i++)
		writel(0, aes + AES_KEY + 4 * i);
	ch_clock(cdma, CH_IN, false);
	ch_clock(cdma, CH_OUT, false);

	outer_inv_range(virt_to_phys(dst), virt_to_phys(dst) + 16);
	__cpuc_flush_dcache_area(dst, 16);
	memcpy(out, dst, 16);
	memzero_explicit(dst, 16);
	dma_flush(dst, 16);
	if (r1 || r2) {
		snprintf(state, sizeof(state), "CDMA timeout: ch1 %08x ch2 %08x",
			 c1, c2);
		return -ETIMEDOUT;
	}
	pr_info("apple-token: AES done (control %08x, ch1 %08x, ch2 %08x)\n",
		ctrl, c1, c2);
	return 0;
}

static int token_run(int what)
{
	/* FIPS-197 appendix C.1 */
	static const u8 fkey[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
				     0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
	static const u8 fin[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
				    0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
	static const u8 fout[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
				     0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
	void __iomem *cdma, *aes;
	u8 *page, out[16], kk[16];
	int ret;

	cdma = ioremap(CDMA_BASE, CDMA_SIZE);
	aes = ioremap(AES_BASE, AES_SIZE);
	page = (u8 *)__get_free_page(GFP_KERNEL | __GFP_ZERO);
	if (!cdma || !aes || !page) {
		snprintf(state, sizeof(state), "no memory");
		ret = -ENOMEM;
		goto out;
	}
	ret = aes_encrypt16(cdma, aes, page, fkey, fin, out);
	if (ret)
		goto out;
	if (memcmp(out, fout, 16)) {
		snprintf(state, sizeof(state), "self-test wrong: %16phN", out);
		ret = -EIO;
		goto out;
	}
	snprintf(state, sizeof(state), "self-test ok");
	if (what < 2)
		goto out;

	ret = aes_encrypt16(cdma, aes, page, NULL, plain, kk);
	if (!ret)
		ret = aes_encrypt16(cdma, aes, page, kk, plain, out);
	memzero_explicit(kk, sizeof(kk));
	if (ret)
		goto out;
	memcpy(token, out, 16);
	token_ok = true;
	snprintf(state, sizeof(state), "token %16phN", token);
out:
	pr_info("apple-token: %s\n", state);
	if (page) {
		memzero_explicit(page, PAGE_SIZE);
		free_page((unsigned long)page);
	}
	if (aes)
		iounmap(aes);
	if (cdma)
		iounmap(cdma);
	return ret;
}

static int run_set(const char *val, const struct kernel_param *kp)
{
	int what, ret;

	ret = kstrtoint(val, 0, &what);
	if (ret)
		return ret;
	if (what < 1 || what > 2)
		return -EINVAL;
	if (!of_machine_is_compatible("apple,s5l8942x"))
		return -ENODEV;
	mutex_lock(&lock);
	ret = token_run(what);
	mutex_unlock(&lock);
	return ret;
}

static int run_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%s\n", state);
}

static const struct kernel_param_ops run_ops = {
	.set = run_set,
	.get = run_get,
};
module_param_cb(run, &run_ops, NULL, 0644);
