/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TEST_SFTL_FIXTURE_H
#define TEST_SFTL_FIXTURE_H

#include "sftl.h"

#define ROWS (SFTL_MLC_PAGES * SFTL_BANKS)
#define HIDDEN (SFTL_TOTAL_LBAS - 16)
enum { FIXTURE_BANKS = 4, BASE = 2100000, COUNT = 128 };
struct payload { u8 data[SFTL_PAGE_SIZE], meta[SFTL_META_PAGE]; };
struct image { const struct payload *p[SFTL_MAX_SB][SFTL_MAX_PAGES * FIXTURE_BANKS]; };

/* One synthetic medium per run. The dense test generates untouched pages
 * lazily and delegates SLC and programmed page reads to the same model. */
extern struct image live;
extern u32 media_sb;
extern unsigned profile, phase, cut;
extern const char *scenario;
void check(bool ok, const char *expr, const char *file, int line);
#define REQUIRE(x) check(!!(x), #x, __FILE__, __LINE__)
int read_page(void *hw, unsigned bank, unsigned sb, unsigned page, bool is_slc,
              u8 *data, u8 *meta, u8 *st);
void drop(struct sftl *fs);
void run_pressure(bool quick, bool corrupt);

#endif
