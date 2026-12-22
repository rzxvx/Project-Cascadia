// SPDX-License-Identifier: GPL-2.0-only
/*
 * Give the writer a frontier whose cached capacity exceeds its bank shape.
 * From devices/a5, in a shell:
 *   ap=patches/files/drivers/mtd/nand/apple
 *   cc -std=c11 -O2 -I"$ap" tests/test-sftl-address.c "$ap"/sftl_format.c \
 *      "$ap"/sftl_map.c "$ap"/sftl_mount.c "$ap"/sftl_write.c -o test-address
 *   ./test-address
 */
#include <stdio.h>
#include <stdlib.h>
#include "sftl.h"

static int unexpected_program(void *hw, const struct sftl_prog *pages, unsigned n)
{
	(void)hw;
	(void)pages;
	(void)n;
	fputs("unexpected program()\n", stderr);
	exit(1);
}

static int unexpected_erase(void *hw, unsigned bank, unsigned block)
{
	(void)hw;
	(void)bank;
	(void)block;
	fputs("unexpected erase_block()\n", stderr);
	exit(1);
}

enum operation { DATA, PADDING, TABLE };

static void check(enum operation op)
{
	static const struct sftl_ops ops = {
		.program = unexpected_program,
		.erase_block = unexpected_erase,
	};
	struct sftl_sb_rec rec[SFTL_MAX_SB] = { 0 };
	struct sftl_btoc_entry entries[SFTL_LBAS_PER_PAGE];
	u8 bad[(SFTL_MAX_SB + 7) / 8] = { 0 };
	u8 data[SFTL_PAGE_SIZE] = { 0 }, pool[SFTL_PAGE_SIZE], meta[SFTL_META_PAGE];
	u8 table[2 * SFTL_PAGE_SIZE];
	u32 lba[SFTL_LBAS_PER_PAGE], vba[SFTL_LBAS_PER_PAGE];
	struct sftl_writer w = {
		.pool = pool, .meta_pool = meta, .btoc_img = table, .entries = entries,
		.pend_lba = lba, .pend_vba = vba, .bad_map = bad,
	};
	struct sftl fs = {
		.ops = &ops, .wr = &w, .rec = rec, .reported_lbas = SFTL_LBAS_PER_PAGE,
	};
	u32 next, sb;
	int ret;

	/* Keep enough spare blocks to avoid triggering collection on write. */
	for (sb = 1; sb <= SFTL_SPARE_FLOOR; sb++) {
		fs.shape[sb].width = SFTL_BANKS;
		rec[sb].type = SFTL_SB_ERASED;
	}
	/* One page for the table, optionally one for data or padding. */
	next = SFTL_LBAS_PER_SB - (op == TABLE ? 1 : 2) * SFTL_LBAS_PER_PAGE;
	w.fr = (struct sftl_frontier) {
		.sb = 0, .first_set = true, .capacity = SFTL_LBAS_PER_SB, .next = next,
	};
	fs.shape[0].width = SFTL_BANKS - 1;
	ret = op == DATA ? sftl_write(&fs, 0, SFTL_LBAS_PER_PAGE, data) :
			   sftl_writer_seal(&fs);
	if (ret != -EIO || !w.wedged || w.npages || w.pend_n || w.fr.next != next ||
	    fs.next_weave || sftl_checkpoint(&fs) != -EIO ||
	    sftl_write(&fs, 0, SFTL_LBAS_PER_PAGE, data) != -EIO) {
		fprintf(stderr, "address check failed: blocks=%u operation=%d ret=%d\n",
			SFTL_BLOCKS, op, ret);
		exit(1);
	}
}

int main(void)
{
	for (int i = 0; i < 2; i++) {
		if (i ? sftl_geo_select(2088, 128, 64, 2) : sftl_geo_select(1064, 256, 128, 2))
			return 1;
		check(DATA);
		check(PADDING);
		check(TABLE);
	}
	puts("PASS: invalid data, padding and table addresses on both geometries");
	return 0;
}
