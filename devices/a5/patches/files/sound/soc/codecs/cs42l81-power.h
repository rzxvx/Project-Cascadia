// SPDX-License-Identifier: GPL-2.0-only
#ifndef P105_CS42L81_POWER_H
#define P105_CS42L81_POWER_H

/*
 * iPad2,5 internal capture, CS42L81, 12 MHz MCLK, 48 kHz stereo I2S.
 * Register operations follow 12H321 AppleCS42L81Audio hardware init,
 * sample-rate and shutdown paths. Accessory detection is independent.
 * Caller holds the codec mutex and supplies MCLK throughout each function.
 */
static inline int p105_codec_power_on(struct p105_codec *codec)
{
	static const struct p105_reg_op reset[] = {
		{ 0x9901, 0xff, 0xa5, 10 },
		{ 0x9901, 0xff, 0x00, 0 },
	};
	static const u16 status[] = {
		0x002e, 0x002f, 0x0033, 0x007b, 0x007c, 0x0106, 0x0528,
	};
	static const struct p105_reg_op rev_a0[] = {
		{ 0x0006, 0x80, 0x80, 0 },
	};
	static const struct p105_reg_op init[] = {
		{ 0x0007, 0x80, 0x00, 0 },
		{ 0x000f, 0xcf, 0x80, 0 }, /* Codec supplies serial clocks. */
		{ 0x0012, 0xc0, 0x00, 0 },
		{ 0x0011, 0x10, 0x00, 0 },

		{ 0x0006, 0x05, 0x04, 0 },
		{ 0x0201, 0xff, 0xe0, 0 },
		{ 0x0219, 0xff, 0x00, 0 },
		{ 0xc81f, 0xff, 0xff, 0 },
		{ 0xc85f, 0xff, 0x0f, 0 },
		{ 0xc96f, 0xff, 0x0e, 0 },
		{ 0x0221, 0x20, 0x20, 0 },
		{ 0x0223, 0xff, 0x08, 0 },
		{ 0x0224, 0xff, 0x09, 0 },
		{ 0x0204, 0x04, 0x04, 0 },
		{ 0x0210, 0x04, 0x04, 0 },
		{ 0x0230, 0xff, 0x0c, 0 },

		/* Sample-rate code 0x0c: 48000 Hz. */
		{ 0x000f, 0x0f, 0x0c, 0 },
		{ 0x012e, 0xff, 0xcc, 0 },
		{ 0x012f, 0xff, 0xcc, 0 },
		{ 0x0123, 0xff, 0x0c, 0 },
		{ 0x0222, 0xff, 0x0c, 0 },
		{ 0x0205, 0x0f, 0x0c, 0 },
		{ 0x0211, 0x0f, 0x0c, 0 },
		{ 0x022f, 0xff, 0x0c, 0 },
	};
	size_t i;
	int ret;

	ret = p105_ops(codec, reset, ARRAY_SIZE(reset));
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(status); i++) {
		ret = p105_read(codec, status[i]);
		if (ret < 0)
			return ret;
	}
	ret = p105_read(codec, 0x0005);
	if (ret < 0)
		return ret;
	if (ret == 0xa0) {
		ret = p105_ops(codec, rev_a0, ARRAY_SIZE(rev_a0));
		if (ret)
			return ret;
	}
	return p105_ops(codec, init, ARRAY_SIZE(init));
}

static inline int p105_codec_power_off(struct p105_codec *codec)
{
	static const struct p105_reg_op quiet[] = {
		{ 0x0227, 0xff, 0x40, 0 },
		{ 0x0228, 0xff, 0x40, 0 },
		{ 0x0229, 0xff, 0x40, 0 },
		{ 0x022a, 0xff, 0x40, 0 },
		{ 0x0225, 0xff, 0x19, 0 },
		{ 0x0226, 0xff, 0x19, 0 },
		{ 0x0232, 0xff, 0x19, 0 },
		{ 0x0220, 0xff, 0x28, 0 },
		{ 0x022e, 0xff, 0x18, 0 },
	};
	static const struct p105_reg_op request[] = {
		{ 0x0006, 0x05, 0x05, 0 },
	};
	static const struct p105_reg_op finish[] = {
		{ 0x0006, 0x40, 0x40, 10 },
		{ 0x9901, 0xff, 0xa5, 0 },
	};
	int i, ret, poll_result = -ETIMEDOUT;

	ret = p105_ops(codec, quiet, ARRAY_SIZE(quiet));
	if (ret)
		return ret;
	ret = p105_read(codec, 0x002f); /* Clear previously latched status. */
	if (ret < 0)
		return ret;
	ret = p105_ops(codec, request, ARRAY_SIZE(request));
	if (ret)
		return ret;
	for (i = 0; i < 100; i++) {
		ret = p105_read(codec, 0x002f);
		if (ret < 0)
			return ret;
		if (ret & 0x80) {
			poll_result = 0;
			break;
		}
		msleep(10);
	}
	/* Stock still performs these two operations after a status timeout. */
	ret = p105_ops(codec, finish, ARRAY_SIZE(finish));
	return ret ? ret : poll_result;
}
#endif
