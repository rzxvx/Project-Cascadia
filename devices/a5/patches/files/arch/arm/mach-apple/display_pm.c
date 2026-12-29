// SPDX-License-Identifier: GPL-2.0-only
/*
 * The iPad mini 1's display pipe after suspend to RAM.
 *
 * iBoot sets the pipe up and Linux scans out its framebuffer
 * (simple-framebuffer): ADFE, the display front end that fetches the
 * framebuffer (0x3a100000); CLCD, the timing generator (0x39200000) with
 * its dither block (0x39300000); DSIM, the MIPI-DSI host -- Samsung's,
 * the Exynos one (0x39500000); and the panel on four DSI lanes, its power
 * (an LDO on GPIO 35) and reset (GPIO 36).
 *
 * A real sleep (arch/arm/mach-apple/pm.c) powers the SoC off and all of
 * it comes back at its reset values, and the panel unpowered.  So: what
 * iBoot programmed is read back from the hardware at boot, and after a
 * real sleep it is written again in the order iBoot's display bring-up
 * uses, the panel is powered and reset, and woken with the standard MIPI
 * DCS commands (exit_sleep_mode, set_display_on).
 *
 * The gamma tables (red, green, blue: this panel's calibration, which
 * iBoot installs) are read back too, as iOS's AppleCLCD does at start --
 * the index in CLCD+0x34, the entry in +0x3c, with the correction off --
 * and written again as iBoot does: +0x34 the table with auto-increment,
 * 256 entries to +0x38.
 *
 *   apple_display.reinit=1   do it now (on a running display: the panel
 *                            is powered off and the pipe set up again)
 *   apple_display.regs       the registers: live, and what was saved
 *   apple_display.resumes    how many times it was done after a sleep
 *   apple_display.gamma      the gamma tables saved at boot
 *
 * And in the device's gamma/ directory, the curves as 257 points (0..1023)
 * each: red, green, blue -- the ones in use, writable, applied at once
 * and after every sleep; boot_red, boot_green, boot_blue -- iBoot's, this
 * panel's calibration; reset -- write anything: iBoot's again.
 * tools/display-tune.sh makes curves from those.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/suspend.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "apple_display."

unsigned int apple_s5l_soc_sleeps(void);	/* arch/arm/mach-apple/pm.c */

/* CLCD */
#define CLCD_CTRL		0x00
#define  CLCD_CTRL_RESET	BIT(8)
#define CLCD_GAMMA_EN		0x2c	/* bit 0 on; iOS clears bits 0 and 3 for off */
#define  CLCD_GAMMA_OFF_MASK	(BIT(0) | BIT(3))
#define CLCD_GAMMA_INDEX	0x34	/* table << 12 | entry; bit 16: the writes auto-increment */
#define  CLCD_GAMMA_KEEP	0xfffe0f00	/* the bits iOS keeps */
#define  CLCD_GAMMA_WRITE	BIT(16)
#define  CLCD_GAMMA_TABLE(t)	((4 + (t)) << 12)	/* 4, 5, 6: red, green, blue */
#define CLCD_GAMMA_WDATA	0x38	/* two 10-bit points, bit 31 set */
#define  CLCD_GAMMA_WVALID	BIT(31)
#define CLCD_GAMMA_RDATA	0x3c
#define GAMMA_N			256
#define CLCD_ENABLE		0x50
#define  CLCD_ENABLE_ON		BIT(0)
#define  CLCD_IDLE		BIT(1)
#define CLCD_POLARITY		0x54	/* reads back as the scan position above bit 9 */
#define  CLCD_POLARITY_MASK	GENMASK(3, 0)
#define CLCD_HTIMING		0x58
#define  CLCD_TIMING_LATCH	BIT(30)
#define CLCD_NREGS		(0x64 / 4)

/* DSIM: the register names are the Exynos ones (samsung-dsim) */
#define DSIM_STATUS		0x00
#define  DSIM_STOP_STATE_DAT(x)	((x) & 0xf)
#define  DSIM_STOP_STATE_CLK	BIT(8)
#define  DSIM_ULPS_DAT(x)	(((x) & 0xf) << 4)
#define  DSIM_ULPS_CLK		BIT(9)
#define  DSIM_TX_READY_HS_CLK	BIT(10)
#define  DSIM_SWRST_DONE	BIT(20)
#define  DSIM_PLL_STABLE	BIT(31)
#define DSIM_SWRST		0x04
#define DSIM_CLKCTRL		0x08
#define  DSIM_TX_REQUEST_HSCLK	BIT(31)
#define  DSIM_LANE_ESC_CLK_ALL	GENMASK(24, 19)	/* the lanes' escape clocks, the byte clock */
#define DSIM_CONFIG		0x10
#define  DSIM_LANE_EN_DATA	GENMASK(6, 1)
#define DSIM_ESCMODE		0x14
#define  DSIM_TX_ULPS_CLK_EXIT	BIT(0)
#define  DSIM_TX_ULPS_CLK	BIT(1)
#define  DSIM_TX_ULPS_EXIT	BIT(2)
#define  DSIM_TX_ULPS_DAT	BIT(3)
#define  DSIM_CMD_LPDT_LP	BIT(7)
#define  DSIM_FORCE_STOP_STATE	BIT(20)
#define DSIM_MDRESOL		0x18
#define  DSIM_MAIN_STAND_BY	BIT(31)
#define DSIM_INTSRC		0x2c
#define DSIM_PKTHDR		0x34
#define DSIM_FIFOTHLD		0x40
#define DSIM_FIFOCTRL		0x44
#define  DSIM_FIFO_INIT_ALL	0x1f
#define  DSIM_SFR_HEADER_EMPTY	BIT(22)
#define  DSIM_SFR_PAYLOAD_EMPTY	BIT(20)
#define DSIM_PLLCTRL		0x4c
#define  DSIM_PLL_EN		BIT(23)
#define DSIM_PLLTMR		0x50
#define DSIM_PHYACCHR		0x54
#define DSIM_NREGS		(0x70 / 4)

#define MIPI_DSI_DCS_SHORT_WRITE	0x05
#define MIPI_DCS_EXIT_SLEEP_MODE	0x11
#define MIPI_DCS_SET_DISPLAY_ON		0x29

/* ADFE: the registers iBoot sets up, and one framebuffer layer each 0x1000 */
static const u16 adfe_regs[] = { 0x104c, 0x1030, 0x205c, 0x2060, 0x105c, 0x2068, 0x2078, 0x2088, 0x2064 };
static const u8 layer_regs[] = { 0x40, 0x44, 0x48, 0x4c, 0x50, 0x54, 0x58, 0x5c, 0x90, 0x80, 0x84, 0x88, 0x8c, 0x60, 0x70 };
#define ADFE_LAYER(n)		(0x4000 + (n) * 0x1000)
#define ADFE_LAYER_EN		BIT(0)
#define ADFE_BLEND		0x2040
#define ADFE_GO			0x1038
#define  ADFE_GO_UPDATE		BIT(8)
#define ADFE_NLAYERS		2

struct dpm {
	struct device *dev;
	void __iomem *clcd, *dith, *dsim, *adfe;
	struct gpio_desc *ldo, *reset;
	u32 clcd_s[CLCD_NREGS], dith_s[2], dsim_s[DSIM_NREGS];
	u32 adfe_s[ARRAY_SIZE(adfe_regs)], layer_s[ADFE_NLAYERS][ARRAY_SIZE(layer_regs)], blend_s;
	u32 gamma_s[3][GAMMA_N];	/* iBoot's, as read at boot */
	u32 gamma_cur[3][GAMMA_N];	/* in use: iBoot's, or set from gamma/ */
	unsigned int sleeps;
	bool valid;		/* the display was running at boot */
	bool gamma;		/* iBoot left gamma correction on, and its tables were read */
	struct notifier_block pm_nb;
	struct mutex lock;
};

static struct dpm *the_dpm;
static unsigned int resumes;
module_param(resumes, uint, 0444);

#define S_CLCD(r)	(d->clcd_s[(r) / 4])
#define S_DSIM(r)	(d->dsim_s[(r) / 4])

static int dpm_poll(struct dpm *d, void __iomem *reg, u32 mask, u32 want, const char *what)
{
	u32 v;
	int ret = readl_poll_timeout(reg, v, (v & mask) == want, 10, 50000);

	if (ret)
		dev_warn(d->dev, "%s: timed out (%08x, mask %08x want %08x)\n", what, v, mask, want);
	return ret;
}

/* The layers: apple-sgx's KMS moves layer 0's base to the buffer it shows,
 * so they are read again before each sleep. */
static void dpm_save_layers(struct dpm *d)
{
	int i, l;

	for (l = 0; l < ADFE_NLAYERS; l++)
		for (i = 0; i < ARRAY_SIZE(layer_regs); i++)
			d->layer_s[l][i] = readl(d->adfe + ADFE_LAYER(l) + layer_regs[i]);
	d->blend_s = readl(d->adfe + ADFE_BLEND);
}

static void dpm_save(struct dpm *d)
{
	int i;

	for (i = 0; i < CLCD_NREGS; i++)
		d->clcd_s[i] = readl(d->clcd + 4 * i);
	d->dith_s[0] = readl(d->dith);
	d->dith_s[1] = readl(d->dith + 4);
	for (i = 0; i < DSIM_NREGS; i++)
		d->dsim_s[i] = readl(d->dsim + 4 * i);
	for (i = 0; i < ARRAY_SIZE(adfe_regs); i++)
		d->adfe_s[i] = readl(d->adfe + adfe_regs[i]);
	dpm_save_layers(d);
}

/* as AppleCLCD::readGammaTableFromRegisters: the correction off for it */
static void dpm_save_gamma(struct dpm *d)
{
	u32 en = readl(d->clcd + CLCD_GAMMA_EN), idx = readl(d->clcd + CLCD_GAMMA_INDEX);
	u32 base = idx & CLCD_GAMMA_KEEP & ~CLCD_GAMMA_WRITE;
	unsigned int t, i, nz = 0;

	if (!(en & BIT(0)))
		return;
	writel(en & ~CLCD_GAMMA_OFF_MASK, d->clcd + CLCD_GAMMA_EN);
	for (t = 0; t < 3; t++)
		for (i = 0; i < GAMMA_N; i++) {
			writel(base | CLCD_GAMMA_TABLE(t) | i, d->clcd + CLCD_GAMMA_INDEX);
			d->gamma_s[t][i] = readl(d->clcd + CLCD_GAMMA_RDATA);
			nz |= d->gamma_s[t][i];
		}
	writel(idx, d->clcd + CLCD_GAMMA_INDEX);
	writel(en, d->clcd + CLCD_GAMMA_EN);
	d->gamma = nz != 0;
	memcpy(d->gamma_cur, d->gamma_s, sizeof(d->gamma_cur));
}

static void dpm_write_gamma(struct dpm *d)
{
	unsigned int t, i;

	for (t = 0; t < 3; t++) {
		writel(CLCD_GAMMA_WRITE | CLCD_GAMMA_TABLE(t), d->clcd + CLCD_GAMMA_INDEX);
		for (i = 0; i < GAMMA_N; i++)
			writel(d->gamma_cur[t][i] | CLCD_GAMMA_WVALID, d->clcd + CLCD_GAMMA_WDATA);
	}
	writel(0, d->clcd + CLCD_GAMMA_INDEX);
}

/* as iBoot's clcd_install_gamma_table */
static void dpm_load_gamma(struct dpm *d)
{
	if (!d->gamma) {
		writel(0, d->clcd + CLCD_GAMMA_EN);
		return;
	}
	dpm_write_gamma(d);
	writel(S_CLCD(CLCD_GAMMA_EN), d->clcd + CLCD_GAMMA_EN);
}

static void dsim_dcs_short(struct dpm *d, u8 cmd)
{
	writel(MIPI_DSI_DCS_SHORT_WRITE | cmd << 8, d->dsim + DSIM_PKTHDR);
	dpm_poll(d, d->dsim + DSIM_FIFOCTRL, DSIM_SFR_HEADER_EMPTY | DSIM_SFR_PAYLOAD_EMPTY,
		 DSIM_SFR_HEADER_EMPTY | DSIM_SFR_PAYLOAD_EMPTY, "DCS command sent");
	usleep_range(100, 200);
}

/* the front end and the timing generator, as iBoot leaves them */
static void dpm_pipe(struct dpm *d)
{
	int i, l;

	for (i = 0; i < ARRAY_SIZE(adfe_regs); i++)
		writel(d->adfe_s[i], d->adfe + adfe_regs[i]);

	writel(CLCD_CTRL_RESET, d->clcd + CLCD_CTRL);
	dpm_poll(d, d->clcd + CLCD_CTRL, CLCD_CTRL_RESET, 0, "CLCD reset");
	udelay(1);
	writel(S_CLCD(0x00), d->clcd + 0x00);
	writel(S_CLCD(0x04), d->clcd + 0x04);
	writel(S_CLCD(0x14), d->clcd + 0x14);
	writel(S_CLCD(0x18), d->clcd + 0x18);
	writel(d->dith_s[1], d->dith + 4);
	writel(d->dith_s[0], d->dith);
	writel(0, d->clcd + CLCD_ENABLE);
	writel(S_CLCD(CLCD_POLARITY) & CLCD_POLARITY_MASK, d->clcd + CLCD_POLARITY);
	writel(S_CLCD(CLCD_HTIMING) | CLCD_TIMING_LATCH, d->clcd + CLCD_HTIMING);
	writel(S_CLCD(CLCD_HTIMING) & ~CLCD_TIMING_LATCH, d->clcd + CLCD_HTIMING);
	writel(S_CLCD(0x5c), d->clcd + 0x5c);
	writel(S_CLCD(0x60), d->clcd + 0x60);
	dpm_load_gamma(d);

	for (l = 0; l < ADFE_NLAYERS; l++) {
		if (!(d->layer_s[l][0] & ADFE_LAYER_EN))
			continue;
		for (i = 0; i < ARRAY_SIZE(layer_regs); i++)
			writel(d->layer_s[l][i], d->adfe + ADFE_LAYER(l) + layer_regs[i]);
	}
	writel(d->blend_s, d->adfe + ADFE_BLEND);
	writel(readl(d->adfe + ADFE_GO) | ADFE_GO_UPDATE, d->adfe + ADFE_GO);
}

/* the DSI host: its PLL, a reset, the timings, and the lanes out of ULPS
 * into stop state */
static void dpm_dsim(struct dpm *d)
{
	u32 clk = S_DSIM(DSIM_CLKCTRL) & ~DSIM_TX_REQUEST_HSCLK;
	u32 cfg = S_DSIM(DSIM_CONFIG);
	u32 lanes = (cfg & DSIM_LANE_EN_DATA) >> 1 & 0xf;

	writel(clk & ~DSIM_LANE_ESC_CLK_ALL, d->dsim + DSIM_CLKCTRL);
	writel(S_DSIM(DSIM_PLLCTRL) & ~DSIM_PLL_EN, d->dsim + DSIM_PLLCTRL);
	if (S_DSIM(DSIM_PLLCTRL) & DSIM_PLL_EN) {
		writel(S_DSIM(DSIM_PHYACCHR), d->dsim + DSIM_PHYACCHR);
		writel(S_DSIM(DSIM_PLLTMR), d->dsim + DSIM_PLLTMR);
		writel(S_DSIM(DSIM_PLLCTRL), d->dsim + DSIM_PLLCTRL);
		dpm_poll(d, d->dsim + DSIM_STATUS, DSIM_PLL_STABLE, DSIM_PLL_STABLE, "DSI PLL");
	}
	writel(1, d->dsim + DSIM_SWRST);
	dpm_poll(d, d->dsim + DSIM_STATUS, DSIM_SWRST_DONE, DSIM_SWRST_DONE, "DSIM reset");
	writel(S_DSIM(0x6c), d->dsim + 0x6c);

	writel(S_DSIM(DSIM_MDRESOL) & ~DSIM_MAIN_STAND_BY, d->dsim + DSIM_MDRESOL);
	writel(S_DSIM(0x1c), d->dsim + 0x1c);
	writel(S_DSIM(0x20), d->dsim + 0x20);
	writel(S_DSIM(0x24), d->dsim + 0x24);
	writel(S_DSIM(0x28), d->dsim + 0x28);
	/* every lane on through the ULPS round, as iBoot has them; the
	 * panel's own lane count after it */
	writel(cfg | DSIM_LANE_EN_DATA, d->dsim + DSIM_CONFIG);
	writel(clk | DSIM_LANE_ESC_CLK_ALL, d->dsim + DSIM_CLKCTRL);
	writel(DSIM_FIFO_INIT_ALL, d->dsim + DSIM_FIFOCTRL);
	writel(S_DSIM(DSIM_FIFOTHLD), d->dsim + DSIM_FIFOTHLD);

	writel(DSIM_FORCE_STOP_STATE | DSIM_CMD_LPDT_LP, d->dsim + DSIM_ESCMODE);
	usleep_range(1000, 1500);
	writel(DSIM_CMD_LPDT_LP, d->dsim + DSIM_ESCMODE);
	dpm_poll(d, d->dsim + DSIM_STATUS, DSIM_STOP_STATE_CLK | DSIM_STOP_STATE_DAT(0xf),
		 DSIM_STOP_STATE_CLK | DSIM_STOP_STATE_DAT(0xf), "DSI lanes in stop state");
	writel(DSIM_CMD_LPDT_LP | DSIM_TX_ULPS_DAT | DSIM_TX_ULPS_CLK, d->dsim + DSIM_ESCMODE);
	dpm_poll(d, d->dsim + DSIM_STATUS, DSIM_ULPS_CLK | DSIM_ULPS_DAT(0xf),
		 DSIM_ULPS_CLK | DSIM_ULPS_DAT(0xf), "DSI lanes in ULPS");

	writel(cfg, d->dsim + DSIM_CONFIG);
	writel(clk, d->dsim + DSIM_CLKCTRL);
	writel(readl(d->dsim + DSIM_ESCMODE) | DSIM_TX_ULPS_EXIT | DSIM_TX_ULPS_CLK_EXIT,
	       d->dsim + DSIM_ESCMODE);
	dpm_poll(d, d->dsim + DSIM_STATUS, DSIM_ULPS_CLK | DSIM_ULPS_DAT(lanes), 0, "DSI lanes out of ULPS");
	writel(readl(d->dsim + DSIM_ESCMODE) & ~(DSIM_TX_ULPS_EXIT | DSIM_TX_ULPS_CLK_EXIT),
	       d->dsim + DSIM_ESCMODE);
	usleep_range(1000, 1500);
	writel(readl(d->dsim + DSIM_ESCMODE) & ~(DSIM_TX_ULPS_DAT | DSIM_TX_ULPS_CLK),
	       d->dsim + DSIM_ESCMODE);
	dpm_poll(d, d->dsim + DSIM_STATUS, DSIM_STOP_STATE_CLK | DSIM_STOP_STATE_DAT(lanes),
		 DSIM_STOP_STATE_CLK | DSIM_STOP_STATE_DAT(lanes), "DSI lanes ready");
}

static void sleep_until(ktime_t t)
{
	s64 us = ktime_us_delta(t, ktime_get());

	if (us > 0)
		usleep_range(us, us + 500);
}

static void dpm_reinit(struct dpm *d, const char *why)
{
	ktime_t t;

	mutex_lock(&d->lock);
	dev_info(d->dev, "display: setting it up again (%s)\n", why);

	/* the panel off, whatever it was; a running display's layers as
	 * they are now (apple-sgx's KMS may have moved layer 0) */
	if (readl(d->clcd + CLCD_ENABLE) & CLCD_ENABLE_ON) {
		dpm_save_layers(d);
		writel(readl(d->clcd + CLCD_ENABLE) & ~CLCD_ENABLE_ON, d->clcd + CLCD_ENABLE);
		dpm_poll(d, d->clcd + CLCD_ENABLE, CLCD_IDLE, CLCD_IDLE, "CLCD stopped");
	}
	gpiod_direction_output(d->reset, 0);
	gpiod_direction_output(d->ldo, 0);
	msleep(50);

	dpm_pipe(d);

	gpiod_set_value(d->ldo, 1);
	t = ktime_get();
	usleep_range(100, 200);
	writel(0xffffffff, d->dsim + DSIM_INTSRC);
	dpm_dsim(d);
	sleep_until(ktime_add_ms(t, 10));
	gpiod_set_value(d->reset, 1);
	usleep_range(7000, 8000);

	dsim_dcs_short(d, MIPI_DCS_EXIT_SLEEP_MODE);
	writel(readl(d->dsim + DSIM_CLKCTRL) | DSIM_TX_REQUEST_HSCLK, d->dsim + DSIM_CLKCTRL);
	dpm_poll(d, d->dsim + DSIM_STATUS, DSIM_TX_READY_HS_CLK, DSIM_TX_READY_HS_CLK, "DSI HS clock");
	t = ktime_get();
	msleep(25);
	writel(readl(d->clcd + CLCD_ENABLE) | CLCD_ENABLE_ON, d->clcd + CLCD_ENABLE);
	sleep_until(ktime_add_ms(t, 100));
	dsim_dcs_short(d, MIPI_DCS_SET_DISPLAY_ON);
	writel(readl(d->dsim + DSIM_MDRESOL) | DSIM_MAIN_STAND_BY, d->dsim + DSIM_MDRESOL);

	dev_info(d->dev, "display: done (DSIM status %08x, CLCD %08x)\n",
		 readl(d->dsim + DSIM_STATUS), readl(d->clcd + CLCD_ENABLE));
	mutex_unlock(&d->lock);
}

static int dpm_pm_notify(struct notifier_block *nb, unsigned long ev, void *unused)
{
	struct dpm *d = container_of(nb, struct dpm, pm_nb);
	unsigned int n;

	if (!d->valid)
		return NOTIFY_DONE;
	if (ev == PM_SUSPEND_PREPARE) {
		mutex_lock(&d->lock);
		if (readl(d->clcd + CLCD_ENABLE) & CLCD_ENABLE_ON)
			dpm_save_layers(d);
		mutex_unlock(&d->lock);
		return NOTIFY_OK;
	}
	if (ev != PM_POST_SUSPEND)
		return NOTIFY_DONE;
	n = apple_s5l_soc_sleeps();
	if (n != d->sleeps) {
		d->sleeps = n;
		resumes++;
		dpm_reinit(d, "after suspend to RAM");
	}
	return NOTIFY_OK;
}

static int reinit_set(const char *val, const struct kernel_param *kp)
{
	bool on;
	int ret = kstrtobool(val, &on);

	if (ret)
		return ret;
	if (!the_dpm)
		return -ENODEV;
	if (on)
		dpm_reinit(the_dpm, "asked");
	return 0;
}

static const struct kernel_param_ops reinit_ops = { .set = reinit_set };
module_param_cb(reinit, &reinit_ops, NULL, 0200);

static int regs_get(char *buf, const struct kernel_param *kp)
{
	struct dpm *d = the_dpm;
	int n = 0, i, l;

	if (!d)
		return -ENODEV;
#define ROW(name, base, off, saved) \
	n += scnprintf(buf + n, PAGE_SIZE - n, "%s+%04x %08x %08x\n", name, off, readl((base) + (off)), saved)
	for (i = 0; i < CLCD_NREGS; i++)
		ROW("clcd", d->clcd, 4 * i, d->clcd_s[i]);
	ROW("dith", d->dith, 0, d->dith_s[0]);
	ROW("dith", d->dith, 4, d->dith_s[1]);
	for (i = 0; i < DSIM_NREGS; i++)
		ROW("dsim", d->dsim, 4 * i, d->dsim_s[i]);
	for (i = 0; i < ARRAY_SIZE(adfe_regs); i++)
		ROW("adfe", d->adfe, adfe_regs[i], d->adfe_s[i]);
	for (l = 0; l < ADFE_NLAYERS; l++)
		for (i = 0; i < ARRAY_SIZE(layer_regs); i++)
			ROW("adfe", d->adfe, ADFE_LAYER(l) + layer_regs[i], d->layer_s[l][i]);
	ROW("adfe", d->adfe, ADFE_BLEND, d->blend_s);
#undef ROW
	return n;
}

static const struct kernel_param_ops regs_ops = { .get = regs_get };
module_param_cb(regs, &regs_ops, NULL, 0400);

static int gamma_get(char *buf, const struct kernel_param *kp)
{
	struct dpm *d = the_dpm;
	int n = 0, t, i;

	if (!d)
		return -ENODEV;
	for (t = 0; t < 3; t++) {
		n += scnprintf(buf + n, PAGE_SIZE - n, "%c:", "rgb"[t]);
		for (i = 0; i < GAMMA_N; i += 16)	/* every 16th: the page is 4 KiB */
			n += scnprintf(buf + n, PAGE_SIZE - n, " %08x", d->gamma_s[t][i]);
		n += scnprintf(buf + n, PAGE_SIZE - n, " | %08x\n", d->gamma_s[t][GAMMA_N - 1]);
	}
	return n;
}
static const struct kernel_param_ops gamma_ops = { .get = gamma_get };
module_param_cb(gamma, &gamma_ops, NULL, 0444);

/* --- gamma/: the curves, live ------------------------------------------- */

/* a table's words are pairs of 10-bit points, t[i] << 10 | t[i + 1] */
static unsigned int curve_point(const u32 *w, unsigned int i)
{
	return i < GAMMA_N ? (w[i] >> 10) & 0x3ff : w[GAMMA_N - 1] & 0x3ff;
}

static ssize_t curve_show(const u32 *w, char *buf)
{
	int n = 0, i;

	for (i = 0; i <= GAMMA_N; i++)
		n += sysfs_emit_at(buf, n, "%u%c", curve_point(w, i), i == GAMMA_N ? '\n' : ' ');
	return n;
}

/* on a running display: the correction off while the tables are written */
static void dpm_gamma_live(struct dpm *d)
{
	u32 en;

	if (!(readl(d->clcd + CLCD_ENABLE) & CLCD_ENABLE_ON))
		return;		/* written with the rest after the sleep */
	en = readl(d->clcd + CLCD_GAMMA_EN);
	writel(en & ~CLCD_GAMMA_OFF_MASK, d->clcd + CLCD_GAMMA_EN);
	dpm_write_gamma(d);
	writel(S_CLCD(CLCD_GAMMA_EN), d->clcd + CLCD_GAMMA_EN);
}

static ssize_t curve_store(struct dpm *d, unsigned int t, const char *buf, size_t count)
{
	unsigned int *p, i = 0;
	const char *s = buf;
	ssize_t ret = -EINVAL;

	p = kmalloc_array(GAMMA_N + 1, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	while (i <= GAMMA_N) {
		char tok[8];
		int len;

		s = skip_spaces(s);
		len = strcspn(s, " \t\n,");
		if (!len || len >= sizeof(tok))
			break;
		memcpy(tok, s, len);
		tok[len] = 0;
		if (kstrtouint(tok, 10, &p[i]) || p[i] > 1023)
			goto out;
		i++;
		s += len;
		if (*s == ',')
			s++;
	}
	if (i != GAMMA_N + 1 || *skip_spaces(s))
		goto out;	/* 257 points, 0..1023 */
	mutex_lock(&d->lock);
	for (i = 0; i < GAMMA_N; i++)
		d->gamma_cur[t][i] = p[i] << 10 | p[i + 1];
	dpm_gamma_live(d);
	mutex_unlock(&d->lock);
	ret = count;
out:
	kfree(p);
	return ret;
}

#define GAMMA_ATTRS(name, t)							\
static ssize_t name##_show(struct device *dev, struct device_attribute *a, char *buf) \
{										\
	return curve_show(((struct dpm *)dev_get_drvdata(dev))->gamma_cur[t], buf); \
}										\
static ssize_t name##_store(struct device *dev, struct device_attribute *a,	\
			    const char *buf, size_t count)			\
{										\
	struct dpm *d = dev_get_drvdata(dev);					\
										\
	return d->gamma ? curve_store(d, t, buf, count) : -ENODEV;		\
}										\
static DEVICE_ATTR_RW(name);							\
static ssize_t boot_##name##_show(struct device *dev, struct device_attribute *a, char *buf) \
{										\
	return curve_show(((struct dpm *)dev_get_drvdata(dev))->gamma_s[t], buf); \
}										\
static DEVICE_ATTR_RO(boot_##name)

GAMMA_ATTRS(red, 0);
GAMMA_ATTRS(green, 1);
GAMMA_ATTRS(blue, 2);

static ssize_t reset_store(struct device *dev, struct device_attribute *a,
			   const char *buf, size_t count)
{
	struct dpm *d = dev_get_drvdata(dev);

	if (!d->gamma)
		return -ENODEV;
	mutex_lock(&d->lock);
	memcpy(d->gamma_cur, d->gamma_s, sizeof(d->gamma_cur));
	dpm_gamma_live(d);
	mutex_unlock(&d->lock);
	return count;
}
static DEVICE_ATTR_WO(reset);

static struct attribute *dpm_gamma_attrs[] = {
	&dev_attr_red.attr, &dev_attr_green.attr, &dev_attr_blue.attr,
	&dev_attr_boot_red.attr, &dev_attr_boot_green.attr, &dev_attr_boot_blue.attr,
	&dev_attr_reset.attr,
	NULL
};
static const struct attribute_group dpm_gamma_group = {
	.name = "gamma",
	.attrs = dpm_gamma_attrs,
};
static const struct attribute_group *dpm_groups[] = { &dpm_gamma_group, NULL };

static int dpm_probe(struct platform_device *pdev)
{
	struct dpm *d;

	d = devm_kzalloc(&pdev->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->dev = &pdev->dev;
	mutex_init(&d->lock);
	d->clcd = devm_platform_ioremap_resource(pdev, 0);
	d->dith = devm_platform_ioremap_resource(pdev, 1);
	d->dsim = devm_platform_ioremap_resource(pdev, 2);
	d->adfe = devm_platform_ioremap_resource(pdev, 3);
	if (IS_ERR(d->clcd) || IS_ERR(d->dith) || IS_ERR(d->dsim) || IS_ERR(d->adfe))
		return -ENOMEM;
	d->ldo = devm_gpiod_get(&pdev->dev, "lcd-ldo", GPIOD_ASIS);
	if (IS_ERR(d->ldo))
		return dev_err_probe(&pdev->dev, PTR_ERR(d->ldo), "lcd-ldo gpio\n");
	d->reset = devm_gpiod_get(&pdev->dev, "lcd-reset", GPIOD_ASIS);
	if (IS_ERR(d->reset))
		return dev_err_probe(&pdev->dev, PTR_ERR(d->reset), "lcd-reset gpio\n");

	dpm_save(d);
	dpm_save_gamma(d);
	/* (the DSI byte clock may come from the PLL or bypass it: iBoot
	 * bypasses it here, CLKCTRL bit 27) */
	d->valid = S_CLCD(CLCD_ENABLE) & CLCD_ENABLE_ON;
	if (!d->valid)
		dev_warn(&pdev->dev, "the display was not running at boot: not set up again after a sleep\n");
	d->sleeps = apple_s5l_soc_sleeps();
	d->pm_nb.notifier_call = dpm_pm_notify;
	register_pm_notifier(&d->pm_nb);
	platform_set_drvdata(pdev, d);
	the_dpm = d;
	dev_info(&pdev->dev, "saved iBoot's display set-up (DSIM clock %08x, CLCD timing %08x %08x; gamma %s)\n",
		 S_DSIM(DSIM_CLKCTRL), S_CLCD(0x58), S_CLCD(0x5c),
		 d->gamma ? "read" : (S_CLCD(CLCD_GAMMA_EN) & BIT(0)) ? "on, read back as zeros" : "off");
	return 0;
}

static const struct of_device_id dpm_of_match[] = {
	{ .compatible = "apple,s5l8942x-display-pm" },
	{ }
};

static struct platform_driver dpm_driver = {
	.probe = dpm_probe,
	.driver = {
		.name = "apple-display-pm",
		.of_match_table = dpm_of_match,
		.suppress_bind_attrs = true,
		.dev_groups = dpm_groups,
	},
};
builtin_platform_driver(dpm_driver);
