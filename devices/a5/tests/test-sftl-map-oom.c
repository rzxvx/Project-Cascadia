// SPDX-License-Identifier: GPL-2.0-only
/*
 * From devices/a5, using synthetic mappings and a mock program callback:
 * d=patches/files/drivers/mtd/nand/apple
 * cc -std=c11 -O2 -I"$d" tests/test-sftl-map-oom.c "$d/sftl_format.c" \
 *    "$d/sftl_mount.c" "$d/sftl_write.c" -o test-map && ./test-map
 */
#undef NDEBUG
#include <assert.h>
#include "sftl.h"
#include "sftl_port.h"

static unsigned attempts, fail_at, programs;

static void *map_alloc(size_t bytes)
{
	if (fail_at && ++attempts == fail_at)
		return NULL;
	return calloc(1, bytes);
}

/* Inject failure only in the map, without changing the production allocator. */
#define sftl_alloc map_alloc
#include "sftl_map.c"
#undef sftl_alloc

static int program(void *hw, const struct sftl_prog *p, unsigned n)
{
	assert(!hw && n == 2 && p[0].block == 1 && p[1].block == 1);
	programs++;
	return 0;
}

static void cross_leaf(unsigned fail)
{
	static const struct sftl_ops ops = { .program = program };
	static const u8 data[2 * SFTL_LBA_SIZE];
	struct sftl_sb_rec records[SFTL_MAX_SB] = {0};
	struct sftl_btoc_entry entries[8];
	u8 pool[2 * SFTL_PAGE_SIZE], meta[2 * SFTL_META_PAGE];
	u8 bad[(SFTL_MAX_SB + 7) / 8] = {0};
	u32 logical[8], physical[8], i;
	struct sftl_writer w = {
		.pool = pool, .meta_pool = meta, .bad_map = bad, .verify_every = 16,
		.pend_lba = logical, .pend_vba = physical, .entries = entries,
		.fr = { .sb = 1, .capacity = SFTL_LBAS_PER_SB }
	};
	struct sftl fs = {
		.ops = &ops, .wr = &w, .rec = records,
		.reported_lbas = 2048, .total_lbas = 2048
	};

	fs.shape[1].width = 4;
	fs.shape[1].bank[1] = 1;
	records[1].type = SFTL_SB_OPEN;
	for (i = 2; i < 2 + SFTL_SPARE_FLOOR; i++) {
		records[i].type = SFTL_SB_ERASED;
		fs.shape[i].width = 4;
	}
	fail_at = attempts = programs = 0;
	assert(!sftl_map_init(&fs.map, fs.total_lbas));
	fail_at = fail;
	assert(sftl_write(&fs, 1023, 2, data) == -ENOMEM);
	assert(attempts == fail && !programs && !w.wedged && !w.dirty);
	assert(!w.pend_n && !w.npages && !w.fr.next && !fs.next_weave);
	assert(!records[1].valid);
	assert(sftl_map_get(&fs.map, 1023) == SFTL_UNMAPPED);
	assert(sftl_map_get(&fs.map, 1024) == SFTL_UNMAPPED);

	fail_at = 0;
	assert(!sftl_write(&fs, 1023, 2, data));
	assert(programs == 1 && records[1].valid == 2);
	assert(sftl_map_get(&fs.map, 1023) == sftl_vba(1, 3));
	assert(sftl_map_get(&fs.map, 1024) == sftl_vba(1, 4));
	assert(sftl_map_get(&fs.map, 1022) == SFTL_UNMAPPED);
	assert(sftl_map_get(&fs.map, 1025) == SFTL_UNMAPPED);
	sftl_map_free(&fs.map);
}

int main(void)
{
	assert(!sftl_geo_select(1064, 256, 128));
	cross_leaf(1);
	cross_leaf(2);
	assert(!sftl_geo_select(2088, 128, 64));
	cross_leaf(1);
	cross_leaf(2);
	puts("PASS first and second map allocation failures and retries");
	return 0;
}
