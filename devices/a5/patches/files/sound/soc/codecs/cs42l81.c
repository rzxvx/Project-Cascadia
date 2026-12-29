// SPDX-License-Identifier: GPL-2.0-only
/* iPad mini 1 (P105AP) capture-only CS42L81. DMIC1A feeds the primary ASP.
 * The SoC supplies 12 MHz MCLK, the codec BCLK and LRCLK.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/spi/spi.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

struct p105_codec {
	struct spi_device *spi;
	struct gpio_desc *select;
	struct clk *mclk;
	struct mutex lock;
	bool powered;
	u8 tx[7] ____cacheline_aligned;
	u8 rx[7] ____cacheline_aligned;
};

struct p105_reg_op {
	u16 reg;
	u8 mask, value;
	u16 delay_ms;
};

/* The A5 controller doesn't drive this board's manual chip select. */
static int p105_xfer(struct p105_codec *codec, u16 reg, bool read,
		     u8 value, unsigned int bytes)
{
	struct spi_transfer xfer = {
		.tx_buf = codec->tx,
		.rx_buf = read ? codec->rx : NULL,
		.len = bytes + 4,
	};
	struct spi_message msg;
	int ret;

	if (!bytes || bytes > 3 || (reg & 0x80))
		return -EINVAL;
	memset(codec->tx, 0, sizeof(codec->tx));
	codec->tx[0] = read ? 0x6d : 0x6c;
	codec->tx[1] = reg >> 8;
	codec->tx[2] = (reg & 0x7f) | (bytes > 1 ? 0x80 : 0);
	codec->tx[3] = bytes - 1;
	if (!read)
		codec->tx[4] = value;

	spi_message_init_with_transfers(&msg, &xfer, 1);
	ret = spi_bus_lock(codec->spi->controller);
	if (ret)
		return ret;
	gpiod_set_value_cansleep(codec->select, 1);
	usleep_range(5, 10);
	ret = spi_sync_locked(codec->spi, &msg);
	gpiod_set_value_cansleep(codec->select, 0);
	spi_bus_unlock(codec->spi->controller);
	if (!ret && msg.actual_length != xfer.len)
		ret = -EIO;
	return ret;
}

static int p105_read(struct p105_codec *codec, u16 reg)
{
	int ret = p105_xfer(codec, reg, true, 0, 1);

	return ret ? ret : codec->rx[4];
}

static int p105_write(struct p105_codec *codec, u16 reg, u8 value)
{
	return p105_xfer(codec, reg, false, value, 1);
}

static int p105_ops(struct p105_codec *codec, const struct p105_reg_op *ops,
		    size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		int ret;
		u8 value = ops[i].value;

		if (ops[i].mask != 0xff) {
			ret = p105_read(codec, ops[i].reg);
			if (ret < 0)
				return ret;
			value = (ret & ~ops[i].mask) | (value & ops[i].mask);
		}
		ret = p105_write(codec, ops[i].reg, value);
		if (ret)
			return ret;
		if (ops[i].delay_ms)
			msleep(ops[i].delay_ms);
	}
	return 0;
}

#include "cs42l81-power.h"

/* With headphones muted and no secondary (XSP/dock) stream, the stock path
 * parks both unused output channels. Preserve the other bits, temporarily
 * releasing the output latch if either channel changes to its idle state. */
static int p105_park_outputs(struct p105_codec *codec)
{
	int old = p105_read(codec, 0x022e);
	int control, ret;

	if (old < 0)
		return old;
	if ((old & 0x18) == 0x18)
		return 0;
	control = p105_read(codec, 0x0201);
	if (control < 0)
		return control;
	if (control & 0x20) {
		ret = p105_write(codec, 0x0201, control & ~0x20);
		if (ret)
			return ret;
	}
	ret = p105_write(codec, 0x022e, old | 0x18);
	if (control & 0x20) {
		int restore = p105_write(codec, 0x0201, control);

		if (!ret)
			ret = restore;
	}
	msleep(20);
	return ret;
}

static int p105_route(struct p105_codec *codec, bool active)
{
	/* Apple input level 120 (the DMIC1A default), unmuted, 48 kHz. */
	static const struct p105_reg_op main_mic[] = {
		{ 0x0205, 0x30, 0x00 }, { 0x011f, 0xff, 0x18 },
		{ 0x0205, 0xc0, 0x00 }, { 0x0120, 0xff, 0x1c },
		{ 0x0204, 0x73, 0x03 }, { 0x0206, 0xff, 0x00 },
		{ 0x0207, 0xff, 0x00 }, { 0x0208, 0xff, 0x04 },
		{ 0x0210, 0x43, 0x03 }, { 0x0212, 0xff, 0x04 },
	};
	const struct p105_reg_op routing[] = {
		/* No analog bias on the internal digital microphone. */
		{ 0x000d, 0x3f, 0x00 },
		{ 0x0203, 0xff, active ? 0xc0 : 0xc4 },
		{ 0x020f, 0xff, 0x04 }, { 0x0223, 0xff, 0x08 },
		{ 0x0224, 0xff, 0x09 }, { 0x0006, 0x04, 0x04 },
		{ 0x0011, 0xc0, 0xc0 }, { 0x0131, 0x01, 0x01 },
	};
	static const struct p105_reg_op enable[] = {
		{ 0x0215, 0xff, 0x80 }, { 0x000e, 0x60, 0x00 },
	};
	const struct p105_reg_op park = { 0x000e, active ? 0x80 : 0xe0, 0xe0 };
	int ret;

	if (active) {
		ret = p105_ops(codec, main_mic, ARRAY_SIZE(main_mic));
		if (ret)
			return ret;
	}
	ret = p105_ops(codec, routing, ARRAY_SIZE(routing));
	if (ret)
		return ret;
	if (active) {
		ret = p105_ops(codec, enable, ARRAY_SIZE(enable));
		if (ret)
			return ret;
	}
	ret = p105_park_outputs(codec);
	if (ret)
		return ret;
	return p105_ops(codec, &park, 1);
}

static int p105_disable(struct p105_codec *codec)
{
	int ret, off;

	if (!codec->powered)
		return 0;
	ret = p105_route(codec, false);
	off = p105_codec_power_off(codec);
	clk_disable_unprepare(codec->mclk);
	codec->powered = false;
	return ret ? ret : off;
}

static int p105_params(struct snd_pcm_substream *stream,
		       struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct p105_codec *codec = dev_get_drvdata(dai->dev);
	int cleanup, ret;

	if (params_rate(params) != 48000 || params_channels(params) != 2 ||
	    params_format(params) != SNDRV_PCM_FORMAT_S16_LE)
		return -EINVAL;
	mutex_lock(&codec->lock);
	if (codec->powered) {
		ret = 0;
		goto unlock;
	}
	ret = clk_prepare_enable(codec->mclk);
	if (ret)
		goto unlock;
	codec->powered = true;
	ret = p105_codec_power_on(codec);
	if (!ret)
		ret = p105_route(codec, false);
	if (!ret)
		ret = p105_route(codec, true);
	if (ret) {
		cleanup = p105_disable(codec);
		if (cleanup)
			dev_warn(&codec->spi->dev, "power-down after setup error: %d\n", cleanup);
	}
unlock:
	mutex_unlock(&codec->lock);
	return ret;
}

static int p105_free(struct snd_pcm_substream *stream, struct snd_soc_dai *dai)
{
	struct p105_codec *codec = dev_get_drvdata(dai->dev);
	int ret;

	mutex_lock(&codec->lock);
	ret = p105_disable(codec);
	mutex_unlock(&codec->lock);
	return ret;
}

static int p105_set_fmt(struct snd_soc_dai *dai, unsigned int format)
{
	unsigned int mask = SND_SOC_DAIFMT_FORMAT_MASK | SND_SOC_DAIFMT_INV_MASK |
			    SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK;

	return (format & mask) == (SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				   SND_SOC_DAIFMT_CBP_CFP) ? 0 : -EINVAL;
}

static const struct snd_soc_dai_ops p105_dai_ops = {
	.hw_params = p105_params,
	.hw_free = p105_free,
	.set_fmt = p105_set_fmt,
};

static struct snd_soc_dai_driver p105_codec_dai = {
	.name = "cs42l81-asp",
	.capture = {
		.stream_name = "Internal Microphone",
		.channels_min = 2, .channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &p105_dai_ops,
};

static const struct snd_soc_component_driver p105_component = {
	.name = "cs42l81",
};

static int p105_probe(struct spi_device *spi)
{
	struct p105_codec *codec;
	int ret;

	if (!of_machine_is_compatible("apple,p105ap"))
		return -ENODEV;
	codec = devm_kzalloc(&spi->dev, sizeof(*codec), GFP_KERNEL);
	if (!codec)
		return -ENOMEM;
	codec->spi = spi;
	mutex_init(&codec->lock);
	codec->select = devm_gpiod_get(&spi->dev, "select", GPIOD_OUT_LOW);
	if (IS_ERR(codec->select))
		return dev_err_probe(&spi->dev, PTR_ERR(codec->select), "chip select\n");
	ret = p105_xfer(codec, 1, true, 0, 3);
	if (ret)
		return dev_err_probe(&spi->dev, ret, "chip ID read\n");
	if (codec->rx[4] != 0x42 || codec->rx[5] != 0xa8 ||
	    (codec->rx[6] & 0xf0) != 0x10)
		return dev_err_probe(&spi->dev, -ENODEV, "unexpected chip ID\n");
	codec->mclk = devm_clk_get(&spi->dev, "mclk");
	if (IS_ERR(codec->mclk))
		return dev_err_probe(&spi->dev, PTR_ERR(codec->mclk), "I2S0 clock unavailable\n");
	if (clk_get_rate(codec->mclk) != 12000000)
		return dev_err_probe(&spi->dev, -EINVAL, "expected 12 MHz MCLK\n");
	spi_set_drvdata(spi, codec);
	return devm_snd_soc_register_component(&spi->dev, &p105_component,
					       &p105_codec_dai, 1);
}

static void p105_remove(struct spi_device *spi)
{
	struct p105_codec *codec = spi_get_drvdata(spi);

	mutex_lock(&codec->lock);
	p105_disable(codec);
	mutex_unlock(&codec->lock);
}

static const struct of_device_id p105_match[] = {
	{ .compatible = "cirrus,cs42l81" }, {}
};
MODULE_DEVICE_TABLE(of, p105_match);
static const struct spi_device_id p105_ids[] = {
	{ "cs42l81", 0 }, {}
};
MODULE_DEVICE_TABLE(spi, p105_ids);

static struct spi_driver p105_driver = {
	.driver = { .name = "cs42l81", .of_match_table = p105_match },
	.id_table = p105_ids,
	.probe = p105_probe, .remove = p105_remove,
};
module_spi_driver(p105_driver);
MODULE_DESCRIPTION("iPad mini CS42L81 built-in microphone");
MODULE_LICENSE("GPL");
