// SPDX-License-Identifier: GPL-2.0-only
/*
 * From devices/a5, using synthetic mappings only:
 * d=patches/files/drivers/mtd/nand/apple
 * cc -std=c11 -O2 -I"$d" tests/test-sftl-runs.c "$d/sftl_map.c" \
 *    "$d/sftl_format.c" -o test-runs && ./test-runs
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "sftl.h"

/* sftl_format.c also contains context helpers that use this profile. */
struct sftl_geo sftl_geo;

int main(void)
{
	struct sftl fs = { .total_lbas = 4099 };
	struct sftl_map *m = &fs.map;
	u8 buf[2 * SFTL_LBA_SIZE];
	const u32 expected[] = {
		0, 0xfffffff0u, SFTL_UNMAPPED, 1022, 200, 3,
		SFTL_UNMAPPED, 3073, 700, 1, 0xffffffffu
	};
	u32 i, runs, used;

	assert(!sftl_map_init(m, fs.total_lbas));
	assert(sftl_map_next_mapped(m, 0, 4099) == 4099);
	/* A contiguous run across two leaves, then an emptied leaf, a
	 * missing leaf and one entry at the end of a partial leaf. */
	for (i = 0; i < 3; i++)
		assert(!sftl_map_set(m, 1022 + i, 200 + i));
	assert(!sftl_map_set(m, 2048, 500));
	assert(!sftl_map_set(m, 2048, SFTL_UNMAPPED));
	assert(!sftl_map_set(m, 4098, 700));
	assert(sftl_map_next_mapped(m, 1022, 1022) == 1022);
	assert(sftl_map_next_mapped(m, 1024, 4099) == 1024);
	assert(sftl_map_next_mapped(m, 1025, 3200) == 3200);
	assert(sftl_map_next_mapped(m, 1025, 4097) == 4097);
	assert(sftl_map_next_mapped(m, 1025, 4099) == 4098);
	assert(!sftl_tree_serialize(&fs, buf, 1, &runs, &used));
	assert(runs == 4 && used == 1);
	for (i = 0; i < sizeof(expected) / sizeof(*expected); i++)
		assert(sftl_get32(buf + 4 * i) == expected[i]);

	/* Run 512 must start in a second tree LBA. */
	fs.total_lbas = 512;
	for (i = 0; i < fs.total_lbas; i += 2)
		assert(!sftl_map_set(m, i, i));
	assert(sftl_tree_serialize(&fs, buf, 1, &runs, &used) == -ENOSPC);
	assert(!sftl_tree_serialize(&fs, buf, 2, &runs, &used));
	assert(runs == 512 && used == 2);
	assert(sftl_get32(buf + SFTL_LBA_SIZE) == 511);
	assert(sftl_get32(buf + SFTL_LBA_SIZE + 8) == SFTL_UNMAPPED);
	assert(sftl_get32(buf + SFTL_LBA_SIZE + 12) == 1);
	sftl_map_free(m);
	puts("synthetic map run checks passed");
	return 0;
}
