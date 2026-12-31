// SPDX-License-Identifier: GPL-2.0-only
/*
 * A read-only, synthetic P105 mount. The test exercises the real VFL scan,
 * context selection, tree reader, replay and first mapped LBA. No dump, device,
 * kernel modules, writer, erase or program callbacks are involved.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "sftl.h"

enum fault {
	GOOD, REFRESH, READ_ERROR, BAD_STATUS, BAD_TAG, BAD_WEAVE,
	SHORT_COVERAGE, BAD_TREE, SCAN_ERROR, REFILL_TIMEOUT,
};

enum { OLD = 31, NEW = 42, DATA = 12 };
struct layout {
	u32 blocks, pages, superblocks, tree_start, tree_length;
};
struct disk {
	struct layout l;
	enum fault fault;
	u32 target, hits, scans, data_reads;
	bool older;
};

/* A single VFL log in bank 0, with every bank available for each SB. */
static void vfl(struct disk *d, u32 page, u8 *data, u8 *meta, u8 *st)
{
	u32 i;

	if (page > SFTL_BANKS)
		return;
	*st = SFTL_ST_OK;
	meta[0] = SFTL_MT_VFL;
	sftl_put32(meta + 4, ~page);
	sftl_put16(meta + 1, page == SFTL_BANKS ? 0xffff : page);
	memset(data, 0, SFTL_PAGE_SIZE);
	if (page != SFTL_BANKS)
		return;
	sftl_put32(data, 0xffffffffu);
	sftl_put32(data + 4, 3906250);
	sftl_put16(data + 12, d->l.superblocks);
	sftl_put16(data + 14, d->l.superblocks);
	for (i = 0; i < SFTL_BANKS; i++)
		sftl_put32(data + 0x200 + 32 * i, i);
}

static void context(struct disk *d, u32 sb, u32 start, u8 *data, u8 *meta, u8 *st)
{
	/* Stored layouts for the 40/56 and 48 LBA contexts, independent of
	 * sftl_geo's own section sizing. Section 4 is the tree. */
	static const u8 small[] = { 1, 2, 3, 5, 5, 6 };
	static const u8 large[] = { 1, 2, 3, 3, 5, 5, 5, 6 };
	const u8 *flags = d->l.tree_start == 24 ? small : large;
	u32 i, base = sb == NEW ? 300 : 100;

	if (start >= d->l.tree_start + d->l.tree_length)
		return;
	*st = SFTL_ST_OK;
	if (start < d->l.tree_start)
		memset(data, 0, SFTL_PAGE_SIZE);
	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++) {
		u8 *m = meta + i * SFTL_META_LBA;

		m[0] = SFTL_MT_CONTEXT;
		m[1] = start < d->l.tree_start ? flags[start / 4] : 4;
		sftl_put48(m + 2, base + start + i);
	}
	if (start == d->l.tree_start) {
		sftl_put32(data, 0);
		sftl_put32(data + 4, 0xfffffff0u);
		sftl_put32(data + 8, sftl_vba(DATA, 0));
		sftl_put32(data + 12, 1);
		sftl_put32(data + 16, SFTL_UNMAPPED);
		sftl_put32(data + 20, 3906265);
	}
}

static int read_page(void *hw, u32 bank, u32 sb, u32 page, bool slc,
		     u8 *data, u8 *meta, u8 *st)
{
	struct disk *d = hw;
	u32 row = page * SFTL_BANKS + bank;

	assert(bank < SFTL_BANKS && sb < d->l.blocks);
	assert(page < d->l.pages / (slc ? 2 : 1));
	if (d->fault == REFILL_TIMEOUT && !slc && sb == DATA && row == 1) {
		/* rx_unit() can fail after copying the first FIFO sector.
		 * The LBA tag at meta + 8 still belongs to the old page. */
		memset(data, 0xa5, 1024);
		memset(meta, 0, 4);
		return -ETIMEDOUT;
	}
	memset(data, 0xff, SFTL_PAGE_SIZE);
	memset(meta, 0xff, SFTL_META_PAGE);
	*st = SFTL_ST_ERASED;
	if (slc) {
		if (bank == 0 && sb == d->l.blocks - 2)
			vfl(d, page, data, meta, st);
	} else if (sb == DATA && !row) {
		d->data_reads++;
		*st = SFTL_ST_OK;
		meta[0] = SFTL_MT_USER;
		sftl_put48(meta + 2, 9);
		sftl_put32(meta + 8, 0);
		memcpy(data, "test", 4);
	} else if (sb == NEW || (sb == OLD && d->older)) {
		context(d, sb, row * 4, data, meta, st);
		if (sb != NEW)
			return 0;
		/* First probe of row zero belongs to the candidate scan. */
		if (!row && d->scans++ == 0)
			return d->fault == SCAN_ERROR ? -EIO : 0;
		if (row != d->target)
			return 0;
		d->hits++;
		switch (d->fault) {
		case READ_ERROR: return -EIO;
		case BAD_STATUS: *st = SFTL_ST_RETIRED; break;
		case REFRESH: *st = SFTL_ST_REFRESH; break;
		case BAD_TAG: meta[1] ^= 1; break;
		case BAD_WEAVE: meta[2] ^= 1; break;
		case SHORT_COVERAGE: sftl_put32(data + 20, 3906264); break;
		case BAD_TREE: sftl_put32(data + 4, 0); break;
		default: break;
		}
	}
	return 0;
}

static unsigned int cases;

static void check(struct layout l, enum fault fault, u32 row, bool older, int expected)
{
	const struct sftl_ops ops = { .read_page = read_page };
	struct disk disk = { .l = l, .fault = fault, .target = row, .older = older };
	struct sftl fs;
	u8 data[SFTL_LBA_SIZE];
	int ret;

	assert(sftl_geo_select(l.blocks, l.pages, l.pages / 2) == 0);
	assert(sftl_init(&fs, &ops, &disk) == 0);
	ret = sftl_mount(&fs);
	assert(disk.hits == (fault == SCAN_ERROR ? 0 : 1));
	assert(SFTL_NUM_SB == l.superblocks);
	if (expected < 0) {
		assert(ret == expected);
	} else {
		assert(ret == 0);
		assert(fs.ctx_sb == (u32)expected);
		assert(fs.ctx_lbas == l.tree_start + l.tree_length);
		assert(fs.mapped_before == 1);
		assert(sftl_read_lba(&fs, 0, data, NULL) == 0);
		assert(memcmp(data, "test", 4) == 0);
		if (fault == REFILL_TIMEOUT) {
			u8 again[SFTL_LBA_SIZE];
			u32 reads = disk.data_reads;

			assert(sftl_read_vba(&fs, sftl_vba(DATA, SFTL_LBAS_PER_PAGE),
					     NULL, NULL) == -ETIMEDOUT);
			assert(sftl_read_lba(&fs, 0, again, NULL) == 0);
			assert(memcmp(again, data, sizeof(data)) == 0);
			assert(sftl_read_lba(&fs, 0, again, NULL) == 0);
			assert(disk.data_reads == reads + 1);
		}
	}
	sftl_exit(&fs);
	cases++;
}

int main(void)
{
	const struct layout fresh = { 1064, 256, 1055, 24, 16 };
	const struct layout profiles[] = {
		{ 1064, 256, 1056, 24, 16 }, /* VFL overrides geometry default */
		{ 1064, 256, 1055, 24, 32 },
		{ 1056, 256, 1047, 24, 16 },
		{ 2088, 128, 2079, 32, 16 },
	};
	u32 i;

	for (i = 0; i < sizeof(profiles) / sizeof(profiles[0]); i++) {
		check(profiles[i], GOOD, 0, false, NEW);
		check(profiles[i], REFILL_TIMEOUT, 0, false, NEW);
	}
	check(fresh, GOOD, 0, false, NEW);
	check(fresh, REFRESH, 8, false, NEW);
	check(fresh, SCAN_ERROR, 0, false, -EIO);
	/* Include the first probe beyond the minimum tree. A transport
	 * failure there is different from reading an erased page. */
	for (i = 0; i <= 10; i++)
		check(fresh, READ_ERROR, i, false, -ENOENT);
	check(fresh, BAD_STATUS, 3, false, -ENOENT);
	check(fresh, BAD_TAG, 4, false, -ENOENT);
	check(fresh, BAD_WEAVE, 7, false, -ENOENT);
	check(fresh, SHORT_COVERAGE, 6, false, -ENOENT);
	check(fresh, BAD_TREE, 6, false, -ENOENT);
	check(fresh, GOOD, 5, true, NEW);
	check(fresh, READ_ERROR, 5, true, OLD);
	check(fresh, BAD_WEAVE, 2, true, OLD);
	printf("%u synthetic context checks passed\n", cases);
	return 0;
}
