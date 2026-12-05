/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What page 0 of a block says about it, for apple_mtd's map: blank, UBI's
 * (the EC header magic), other data (iOS), or bad.  Shared with the offline
 * tests (tools/nand-offline), which run it on a dump of iOS's media.
 */
#ifndef APPLE_MTD_CLASSIFY_H
#define APPLE_MTD_CLASSIFY_H

#define AMTD_UBI_EC_MAGIC	"UBI#"

enum amtd_page0 { AMTD_P0_BLANK, AMTD_P0_UBI, AMTD_P0_FOREIGN, AMTD_P0_BAD };

static inline enum amtd_page0 amtd_classify(int ret, u8 status, const u8 *data)
{
	if (ret || status == SFTL_ST_RETIRED)
		return AMTD_P0_BAD;
	if (status == SFTL_ST_ERASED)
		return AMTD_P0_BLANK;
	if ((status == SFTL_ST_OK || status == SFTL_ST_REFRESH) &&
	    !memcmp(data, AMTD_UBI_EC_MAGIC, 4))
		return AMTD_P0_UBI;
	return AMTD_P0_FOREIGN;
}

#endif
