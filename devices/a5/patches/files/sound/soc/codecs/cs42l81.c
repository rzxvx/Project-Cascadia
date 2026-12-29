// SPDX-License-Identifier: GPL-2.0-only
/*
 * Cirrus Logic CS42L81, the iPad mini 1's (P105) headphone and microphone
 * codec, on SPI2.  Apple's part: no datasheet is public, and its register
 * map is its own (16-bit addresses, page << 8 | offset).  What this driver
 * writes is what iOS 8.4.1's AppleCS42L81Audio writes, recorded by running
 * that driver in an emulator (tools/audio/p105-cs42l81-emu.py), plus what was
 * found on the device by ear and by loopback -- all in
 * docs/research/p105-cs42l81.md.  Registers are named by number.
 *
 * The bus.  One full-duplex transfer a command: 0x6c (write) or 0x6d
 * (read), the page, the offset | 0x80 (auto-increment), the count - 1, then
 * the data -- a read's come back in the same transfer, after the header.
 *
 * The port.  As on iOS, the codec's audio serial port (ASP) is the clock
 * master (0x000f = 0x8c) and the SoC's I2S0 the slave in both directions,
 * 2 x 16-bit I2S at 48 kHz from a 12 MHz MCLK that I2S0 supplies ("mclk";
 * probing waits for it).  The codec sends nothing as a clock slave.
 *
 * Power.  The codec is set up at probe and stays up: its Mikey block, which
 * sees the headphone plug, needs it powered, and so does the headset switch
 * between the jack and the codec.  The init is iOS's cold one (with its
 * soft reset, 0x9901 = 0xa5 then 0), its 48 kHz rate setup, its headphone
 * and microphone paths -- except that its last step, the headset switch
 * opened (state 0), is replaced by state 1: with the switch open, nothing
 * reaches the jack.
 *
 * Controls:
 *   "Headphone Playback Volume"  0x0225, a signed attenuation in 0.5 dB
 *                                steps (measured by loopback): 0..128 =
 *                                -64..0 dB, 0 muted.  The analog stage after
 *                                it (0x0227/0x0228) is fixed at 0x6f: bit 6
 *                                must stay set -- clear, the output is far
 *                                louder (heard: dangerously) -- and bits 5:4
 *                                and 3:0 are coarse and fine gains, 0x6f
 *                                about the loudest that is comfortable.
 *   "Mic Capture Volume"         iOS's input volume (control 0x16f) through
 *                                iOS's own mapping: v <= 0x6b gives 0x0208
 *                                (ASP) and 0x0212 (XSP) = 0xa0 + v, above it
 *                                the +20 dB preamp boost (0x0204 bits 0-1)
 *                                and 0xa0 + v + 0xec; 1 dB a step, so 0..127 =
 *                                -96..+31 dB.  The built-in microphone (the
 *                                ADT's dmic1a-intmic), mono, on both channels.
 *
 * The jack: register 0x0077 bit 7 is set while a plug is in, once the Mikey
 * block is set up (0x75 0x73 0x71 0x76, in the init).  Its interrupt is not
 * wired here; the jack is polled twice a second and reported as headphones.
 * A headset's microphone (MIC2) is not supported yet.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>
#include <sound/jack.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#define CS42L81_CMD_WRITE	0x6c
#define CS42L81_CMD_READ	0x6d

#define CS42L81_ID		0x0001	/* 0x0001..0x0003: 42 a8 10 */
#define CS42L81_PLUG		0x0077	/* bit 7: a plug is in */
#define CS42L81_HP_VOL		0x0225
#define CS42L81_HP_ANA_L	0x0227
#define CS42L81_HP_ANA_R	0x0228
#define CS42L81_HP_ANA		0x6f	/* bit 6 set, always */
#define CS42L81_MIC_BOOST	0x0204	/* 0x04 | boost (3) */
#define CS42L81_MIC_VOL_ASP	0x0208
#define CS42L81_MIC_VOL_XSP	0x0212

#define CS42L81_HP_VOL_MAX	128	/* 0 dB */
#define CS42L81_HP_VOL_DEFAULT	108	/* -10 dB */
#define CS42L81_MIC_VOL_MAX	127	/* +31 dB */
#define CS42L81_MIC_VOL_DEFAULT	116	/* +20 dB: the boost, digital 0 dB */

struct cs42l81_step {
	u16 reg;
	u8 val;
	u8 delay_ms;		/* after the write */
};

/*
 * iOS's cold initHardware(0), setSampleRate(48000), the headphones'
 * setOutputActive(1) and the built-in microphone's setInputActive(1) (control
 * 368 = 'imic', the input mutes off), in its order, repeats left out; the
 * levels and the headset switch follow separately.
 */
static const struct cs42l81_step cs42l81_init_seq[] = {
	/* initHardware: the soft reset, then page 0, the Mikey, page 2, c8/c9 */
	{ 0x9901, 0xa5, 10 },
	{ 0x9901, 0x00 },
	{ 0x0007, 0x00 }, { 0x000f, 0x80 }, { 0x0012, 0x0c }, { 0x0011, 0xc0 },
	{ 0x0075, 0x9f }, { 0x0073, 0xc0 }, { 0x0071, 0xe0 }, { 0x0076, 0x8f },
	{ 0x0006, 0x24 }, { 0x0201, 0xe0 }, { 0x0219, 0x00 },
	{ 0xc81f, 0xff }, { 0xc85f, 0x0f }, { 0xc96f, 0x0e },
	{ 0x0221, 0x20 }, { 0x0223, 0x08 }, { 0x0224, 0x09 },
	{ 0x0204, 0x04 }, { 0x0210, 0x04 }, { 0x0230, 0x0c },
	/* setSampleRate(48000): the ASP clock master, 12 MHz MCLK */
	{ 0x000f, 0x8c }, { 0x012e, 0xcc }, { 0x012f, 0xcc }, { 0x0123, 0x0c },
	{ 0x0222, 0x0c }, { 0x0205, 0x8c }, { 0x0211, 0x0c }, { 0x022f, 0x0c },
	{ 0x0203, 0xc4 }, { 0x020f, 0x04 }, { 0x0223, 0x08 }, { 0x0224, 0x09 },
	{ 0x0006, 0x24 }, { 0x0011, 0xc0 }, { 0x0131, 0x01 }, { 0x022e, 0x18 },
	{ 0x000e, 0xe0 },
	/* setOutputActive(1): the headphones (000e bit 7 clear) */
	{ 0x000e, 0x40 }, { 0x0201, 0xe0 }, { 0x0220, 0x08 }, { 0x022e, 0x18 },
	{ 0x0226, 0x00 }, { 0x0232, 0x19, 60 },
	/* setInputActive(1): the built-in mic, both directions on (000e = 0) */
	{ 0x0205, 0x8c }, { 0x011f, 0x18 }, { 0x0205, 0x0c }, { 0x0120, 0x1c },
	{ 0x0206, 0x00 }, { 0x0207, 0x00 }, { 0x0210, 0x04 },
	{ 0x0203, 0xc0 }, { 0x020f, 0x04 }, { 0x0231, 0x35 },
	{ 0x0223, 0x08 }, { 0x0224, 0x09 }, { 0x0006, 0x24 }, { 0x0011, 0xc0 },
	{ 0x0131, 0x01 }, { 0x0215, 0x80 }, { 0x000e, 0x00 }, { 0x022e, 0x10 },
	{ 0x0232, 0x19 },
	/*
	 * The headset switch (AppleCS42L81Mikey, vtable +0x448), state 1:
	 * the jack connected.  iOS's own last step is state 0 (0a=00 09=20).
	 * Then the ADT's hs-switch-workaround (vtable +0x4c8): 0x0220 bit 6
	 * clear (it is, above) and 0x9906 = 0.
	 */
	{ 0x000a, 0xa6 }, { 0x0009, 0x00 }, { 0x000c, 0x00 },
	{ 0x9906, 0x00 },
	/* the analog stage, both channels */
	{ CS42L81_HP_ANA_L, CS42L81_HP_ANA }, { CS42L81_HP_ANA_R, CS42L81_HP_ANA },
};

struct cs42l81 {
	struct device *dev;
	struct spi_device *spi;
	struct clk *mclk;
	struct mutex lock;		/* the bus, and the levels */
	unsigned int hp_vol;		/* 0..128 */
	unsigned int mic_vol;		/* 0..127 */
	struct snd_soc_jack jack;
	struct delayed_work jack_work;
	bool jack_in;
	bool up;
};

/*
 * Bring-up switches, settable on the command line
 * (snd_soc_cs42l81.enable=0) or at run time in
 * /sys/module/snd_soc_cs42l81/parameters.  With enable off the codec is left
 * alone at boot; `echo spi1.0 > /sys/bus/spi/drivers/cs42l81/bind` (SPI2 is
 * Linux's spi1) then starts it by hand.  trace prints every register write before it is
 * made, so a write that upsets the machine is the last line on the console.
 * reset off skips the soft reset (0x9901) at the head of the sequence.
 */
static bool enable = true;
module_param(enable, bool, 0644);
MODULE_PARM_DESC(enable, "bind at boot (off: wait for a manual bind)");
static bool trace;
module_param(trace, bool, 0644);
MODULE_PARM_DESC(trace, "print every register write");
static bool reset = true;
module_param(reset, bool, 0644);
MODULE_PARM_DESC(reset, "soft-reset the codec first (0x9901)");

/* --- the bus -------------------------------------------------------------- */

static int cs42l81_write(struct cs42l81 *c, u16 reg, u8 val)
{
	u8 tx[5] = { CS42L81_CMD_WRITE, reg >> 8, (reg & 0x7f) | 0x80, 0, val };

	if (trace)
		dev_info(c->dev, "w %04x = %02x\n", reg, val);
	return spi_write(c->spi, tx, sizeof(tx));
}

static int cs42l81_read(struct cs42l81 *c, u16 reg, u8 *val)
{
	u8 tx[5] = { CS42L81_CMD_READ, reg >> 8, (reg & 0x7f) | 0x80, 0, 0 };
	u8 rx[5];
	struct spi_transfer t = {
		.tx_buf = tx,
		.rx_buf = rx,
		.len = sizeof(tx),
	};
	int ret;

	ret = spi_sync_transfer(c->spi, &t, 1);
	if (!ret)
		*val = rx[4];
	return ret;
}

static int cs42l81_run(struct cs42l81 *c, const struct cs42l81_step *s, unsigned int n)
{
	int ret;

	for (; n--; s++) {
		if (!reset && s->reg == 0x9901)
			continue;
		ret = cs42l81_write(c, s->reg, s->val);
		if (ret) {
			dev_err(c->dev, "writing %04x: %d\n", s->reg, ret);
			return ret;
		}
		if (s->delay_ms)
			msleep(s->delay_ms);
	}
	return 0;
}

/* --- levels --------------------------------------------------------------- */

static int cs42l81_set_hp_vol(struct cs42l81 *c)
{
	/* 128 = 0x00 (0 dB) ... 0 = 0x80 (-64 dB, treated as muted) */
	return cs42l81_write(c, CS42L81_HP_VOL, (c->hp_vol - CS42L81_HP_VOL_MAX) & 0xff);
}

static int cs42l81_set_mic_vol(struct cs42l81 *c)
{
	unsigned int v = c->mic_vol;
	bool boost = v > 0x6b;
	u8 dig = (0xa0 + v + (boost ? 0xec : 0)) & 0xff;
	int ret;

	ret = cs42l81_write(c, CS42L81_MIC_BOOST, 0x04 | (boost ? 3 : 0));
	ret = ret ?: cs42l81_write(c, CS42L81_MIC_VOL_ASP, dig);
	return ret ?: cs42l81_write(c, CS42L81_MIC_VOL_XSP, dig);
}

static int cs42l81_vol_info(struct snd_kcontrol *kc, struct snd_ctl_elem_info *ui)
{
	ui->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	ui->count = 1;
	ui->value.integer.min = 0;
	ui->value.integer.max = kc->private_value;
	return 0;
}

static unsigned int *cs42l81_vol_field(struct cs42l81 *c, struct snd_kcontrol *kc)
{
	return kc->private_value == CS42L81_HP_VOL_MAX ? &c->hp_vol : &c->mic_vol;
}

static int cs42l81_vol_get(struct snd_kcontrol *kc, struct snd_ctl_elem_value *uc)
{
	struct snd_soc_component *comp = snd_kcontrol_chip(kc);
	struct cs42l81 *c = snd_soc_component_get_drvdata(comp);

	mutex_lock(&c->lock);
	uc->value.integer.value[0] = *cs42l81_vol_field(c, kc);
	mutex_unlock(&c->lock);
	return 0;
}

static int cs42l81_vol_put(struct snd_kcontrol *kc, struct snd_ctl_elem_value *uc)
{
	struct snd_soc_component *comp = snd_kcontrol_chip(kc);
	struct cs42l81 *c = snd_soc_component_get_drvdata(comp);
	long v = uc->value.integer.value[0];
	unsigned int *field;
	int ret = 0;

	if (v < 0 || v > kc->private_value)
		return -EINVAL;
	mutex_lock(&c->lock);
	field = cs42l81_vol_field(c, kc);
	if (*field == v) {
		mutex_unlock(&c->lock);
		return 0;
	}
	*field = v;
	if (c->up)
		ret = field == &c->hp_vol ? cs42l81_set_hp_vol(c) : cs42l81_set_mic_vol(c);
	mutex_unlock(&c->lock);
	return ret ?: 1;
}

static const DECLARE_TLV_DB_SCALE(cs42l81_hp_tlv, -6400, 50, 1);
static const DECLARE_TLV_DB_SCALE(cs42l81_mic_tlv, -9600, 100, 0);

#define CS42L81_VOL(xname, max, xtlv) {					\
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = (xname),		\
	.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |			\
		  SNDRV_CTL_ELEM_ACCESS_TLV_READ,			\
	.info = cs42l81_vol_info, .get = cs42l81_vol_get,		\
	.put = cs42l81_vol_put, .tlv.p = (xtlv), .private_value = (max) }

static const struct snd_kcontrol_new cs42l81_controls[] = {
	CS42L81_VOL("Headphone Playback Volume", CS42L81_HP_VOL_MAX, cs42l81_hp_tlv),
	CS42L81_VOL("Mic Capture Volume", CS42L81_MIC_VOL_MAX, cs42l81_mic_tlv),
};

/* --- the jack ------------------------------------------------------------- */

static void cs42l81_jack_work(struct work_struct *w)
{
	struct cs42l81 *c = container_of(to_delayed_work(w), struct cs42l81, jack_work);
	u8 v;
	int ret;

	mutex_lock(&c->lock);
	ret = cs42l81_read(c, CS42L81_PLUG, &v);
	mutex_unlock(&c->lock);
	if (!ret && !!(v & 0x80) != c->jack_in) {
		c->jack_in = v & 0x80;
		dev_dbg(c->dev, "headphones %s\n", c->jack_in ? "in" : "out");
		snd_soc_jack_report(&c->jack, c->jack_in ? SND_JACK_HEADPHONE : 0,
				    SND_JACK_HEADPHONE);
	}
	queue_delayed_work(system_power_efficient_wq, &c->jack_work,
			   msecs_to_jiffies(500));
}

/* --- the DAI ---------------------------------------------------------------- */

static int cs42l81_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	if (params_rate(params) != 48000 || params_width(params) != 16)
		return -EINVAL;
	return 0;
}

static int cs42l81_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	/* what iOS runs, and all that has been seen to work */
	if ((fmt & SND_SOC_DAIFMT_FORMAT_MASK) != SND_SOC_DAIFMT_I2S ||
	    (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_CBP_CFP)
		return -EINVAL;
	return 0;
}

static const struct snd_soc_dai_ops cs42l81_dai_ops = {
	.hw_params = cs42l81_hw_params,
	.set_fmt = cs42l81_set_fmt,
};

static struct snd_soc_dai_driver cs42l81_dai = {
	.name = "cs42l81-asp",
	.playback = {
		.stream_name = "ASP Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.capture = {
		.stream_name = "ASP Capture",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.symmetric_rate = 1,
	.ops = &cs42l81_dai_ops,
};

static const struct snd_soc_dapm_widget cs42l81_widgets[] = {
	SND_SOC_DAPM_AIF_IN("ASP RX", "ASP Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("ASP TX", "ASP Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUTPUT("HP"),
	SND_SOC_DAPM_INPUT("DMIC1A"),
};

static const struct snd_soc_dapm_route cs42l81_routes[] = {
	{ "HP", NULL, "ASP RX" },
	{ "ASP TX", NULL, "DMIC1A" },
};

/* --- the component ------------------------------------------------------------ */

static int cs42l81_check_id(struct cs42l81 *c)
{
	static const u8 want[] = { 0x42, 0xa8, 0x10 };
	u8 id[3];
	int i, ret;

	for (i = 0; i < 3; i++) {
		ret = cs42l81_read(c, CS42L81_ID + i, &id[i]);
		if (ret)
			return ret;
	}
	if (memcmp(id, want, sizeof(id))) {
		dev_err(c->dev, "not a CS42L81: ID %02x %02x %02x\n", id[0], id[1], id[2]);
		return -ENODEV;
	}
	return 0;
}

static int cs42l81_component_probe(struct snd_soc_component *comp)
{
	struct cs42l81 *c = snd_soc_component_get_drvdata(comp);
	int ret;

	if (trace)
		dev_info(c->dev, "MCLK on\n");
	ret = clk_prepare_enable(c->mclk);
	if (ret)
		return dev_err_probe(c->dev, ret, "no MCLK\n");

	mutex_lock(&c->lock);
	if (trace)
		dev_info(c->dev, "reading the ID\n");
	ret = cs42l81_check_id(c);
	if (trace && !ret)
		dev_info(c->dev, "ID ok, the init sequence\n");
	ret = ret ?: cs42l81_run(c, cs42l81_init_seq, ARRAY_SIZE(cs42l81_init_seq));
	ret = ret ?: cs42l81_set_hp_vol(c);
	ret = ret ?: cs42l81_set_mic_vol(c);
	c->up = !ret;
	mutex_unlock(&c->lock);
	if (ret) {
		clk_disable_unprepare(c->mclk);
		return ret;
	}

	ret = snd_soc_card_jack_new(comp->card, "Headphone", SND_JACK_HEADPHONE, &c->jack);
	if (ret)
		dev_warn(c->dev, "no jack device (%d); the jack is still followed\n", ret);
	INIT_DELAYED_WORK(&c->jack_work, cs42l81_jack_work);
	queue_delayed_work(system_power_efficient_wq, &c->jack_work, 0);
	dev_info(c->dev, "CS42L81 up: headphones and the built-in microphone\n");
	return 0;
}

/*
 * iOS's powerDown (12H321 0x8078636c), its 0x19 volume writes taken as the
 * mute: the analog stages down, then the power-down request (0x0006 bits
 * 0 and 2), PDN_DONE (0x002f bit 7) waited for, 0x0006 bit 6, and the soft
 * reset, so that the codec sleeps in its reset state.
 */
static void cs42l81_power_down(struct cs42l81 *c)
{
	static const u16 ana[] = { 0x0227, 0x0228, 0x0229, 0x022a };
	unsigned int i, n;
	u8 v = 0;

	for (i = 0; i < ARRAY_SIZE(ana); i++)
		cs42l81_write(c, ana[i], 0x40);
	cs42l81_write(c, CS42L81_HP_VOL, 0x80);
	cs42l81_write(c, 0x0226, 0x80);
	cs42l81_write(c, 0x0232, 0x19);
	cs42l81_write(c, 0x0220, 0x28);
	cs42l81_write(c, 0x022e, 0x18);
	cs42l81_read(c, 0x002f, &v);		/* a stale PDN_DONE cleared */
	cs42l81_read(c, 0x0006, &v);
	cs42l81_write(c, 0x0006, v | 0x05);
	for (n = 0; n < 100; n++) {
		if (cs42l81_read(c, 0x002f, &v) || (v & 0x80))
			break;
		msleep(10);
	}
	if (!(v & 0x80))
		dev_warn(c->dev, "power-down: no PDN_DONE after %u ms\n", n * 10);
	else
		dev_info(c->dev, "power-down: PDN_DONE after %u ms\n", n * 10);
	cs42l81_read(c, 0x0006, &v);
	cs42l81_write(c, 0x0006, v | 0x40);
	msleep(10);
	cs42l81_write(c, 0x9901, 0xa5);
}

/*
 * The headphones down without a pop, before the codec's MCLK or power goes:
 * a codec left running clunks as either goes, and the soft reset of a
 * running one is louder still.
 */
static void cs42l81_quiet(struct cs42l81 *c, const char *why)
{
	mutex_lock(&c->lock);
	cs42l81_power_down(c);
	mutex_unlock(&c->lock);
	dev_dbg(c->dev, "%s: the codec powered down\n", why);
}

static void cs42l81_component_remove(struct snd_soc_component *comp)
{
	struct cs42l81 *c = snd_soc_component_get_drvdata(comp);

	if (!c->up)
		return;
	cancel_delayed_work_sync(&c->jack_work);
	cs42l81_quiet(c, "unbind");			/* before MCLK goes */
	mutex_lock(&c->lock);
	c->up = false;
	mutex_unlock(&c->lock);
	clk_disable_unprepare(c->mclk);
}

/*
 * Suspend to RAM: the codec loses its set-up with the SoC's power (and its
 * MCLK for the sleep: s5l-audio writes that again before this runs).  It is
 * quieted first, and after the sleep set up again as at probe -- the
 * sequence's soft reset first -- with its levels, and the jack looked at.
 */
static int cs42l81_component_suspend(struct snd_soc_component *comp)
{
	struct cs42l81 *c = snd_soc_component_get_drvdata(comp);

	if (!c->up)
		return 0;
	cancel_delayed_work_sync(&c->jack_work);
	cs42l81_quiet(c, "suspend");
	return 0;
}

static int cs42l81_component_resume(struct snd_soc_component *comp)
{
	struct cs42l81 *c = snd_soc_component_get_drvdata(comp);
	int ret;

	if (!c->up)
		return 0;
	mutex_lock(&c->lock);
	ret = cs42l81_check_id(c);
	ret = ret ?: cs42l81_run(c, cs42l81_init_seq, ARRAY_SIZE(cs42l81_init_seq));
	ret = ret ?: cs42l81_set_hp_vol(c);
	ret = ret ?: cs42l81_set_mic_vol(c);
	mutex_unlock(&c->lock);
	if (ret)
		dev_err(c->dev, "set-up after the sleep: %d\n", ret);
	queue_delayed_work(system_power_efficient_wq, &c->jack_work, 0);
	return ret;
}

static const struct snd_soc_component_driver cs42l81_component = {
	.name = "cs42l81",
	.probe = cs42l81_component_probe,
	.suspend = cs42l81_component_suspend,
	.resume = cs42l81_component_resume,
	.remove = cs42l81_component_remove,
	.controls = cs42l81_controls,
	.num_controls = ARRAY_SIZE(cs42l81_controls),
	.dapm_widgets = cs42l81_widgets,
	.num_dapm_widgets = ARRAY_SIZE(cs42l81_widgets),
	.dapm_routes = cs42l81_routes,
	.num_dapm_routes = ARRAY_SIZE(cs42l81_routes),
	.endianness = 1,
};

/*
 * A codec register by hand, for bring-up: `echo 000e e0 > reg` writes,
 * `echo 000e > reg` reads it into the log.  Only the codec, on its own bus.
 */
static ssize_t reg_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct cs42l81 *c = dev_get_drvdata(dev);
	unsigned int reg, val;
	u8 v;
	int n, ret;

	if (!c || !c->up)
		return -ENODEV;
	n = sscanf(buf, "%x %x", &reg, &val);
	if (n < 1 || reg > 0xffff || (n == 2 && val > 0xff))
		return -EINVAL;
	mutex_lock(&c->lock);
	if (n == 2) {
		ret = cs42l81_write(c, reg, val);
		v = val;
	} else {
		ret = cs42l81_read(c, reg, &v);
	}
	mutex_unlock(&c->lock);
	if (ret)
		return ret;
	dev_info(dev, "reg %04x %s %02x\n", reg, n == 2 ? "<-" : "=", v);
	return count;
}
static DEVICE_ATTR_WO(reg);

static struct attribute *cs42l81_attrs[] = {
	&dev_attr_reg.attr,
	NULL
};
ATTRIBUTE_GROUPS(cs42l81);

static int cs42l81_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct cs42l81 *c;

	if (!enable) {
		dev_info(dev, "left alone (snd_soc_cs42l81.enable=0): bind by hand to start it\n");
		return -ENODEV;
	}
	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->dev = dev;
	c->spi = spi;
	c->hp_vol = CS42L81_HP_VOL_DEFAULT;
	c->mic_vol = CS42L81_MIC_VOL_DEFAULT;
	mutex_init(&c->lock);
	spi_set_drvdata(spi, c);

	/* I2S0's 12 MHz: until the audio node is up, wait */
	c->mclk = devm_clk_get(dev, "mclk");
	if (IS_ERR(c->mclk))
		return dev_err_probe(dev, PTR_ERR(c->mclk), "no mclk\n");

	return devm_snd_soc_register_component(dev, &cs42l81_component, &cs42l81_dai, 1);
}

/* A reboot or power-off: down as for a sleep, or the headphones clunk */
static void cs42l81_spi_shutdown(struct spi_device *spi)
{
	struct cs42l81 *c = spi_get_drvdata(spi);

	if (!c || !c->up)
		return;
	cancel_delayed_work_sync(&c->jack_work);
	cs42l81_quiet(c, "shutdown");
}

static const struct of_device_id cs42l81_of_match[] = {
	{ .compatible = "cirrus,cs42l81" },
	{ }
};
MODULE_DEVICE_TABLE(of, cs42l81_of_match);

static const struct spi_device_id cs42l81_id[] = {
	{ "cs42l81" },
	{ }
};
MODULE_DEVICE_TABLE(spi, cs42l81_id);

static struct spi_driver cs42l81_spi_driver = {
	.driver = {
		.name = "cs42l81",
		.of_match_table = cs42l81_of_match,
		.dev_groups = cs42l81_groups,
	},
	.probe = cs42l81_spi_probe,
	.shutdown = cs42l81_spi_shutdown,
	.id_table = cs42l81_id,
};
module_spi_driver(cs42l81_spi_driver);

MODULE_DESCRIPTION("Cirrus Logic CS42L81 codec (iPad mini 1), iOS's sequences");
MODULE_LICENSE("GPL");
