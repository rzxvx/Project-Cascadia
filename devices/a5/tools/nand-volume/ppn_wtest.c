// SPDX-License-Identifier: GPL-2.0-only
/*
 * Prove the 4S package's program and erase on one block: erase it, read it
 * back (all 0xff), program one page, read it back and compare, erase again.
 *
 * Use a retired block (2042..2047 on the iPhone 4S) -- the FTL never reads
 * one, so a pattern left behind cannot affect any volume.  Needs the
 * controller bound with allow_write=1 and a package apple_ppn reports as
 * supported.
 *
 *   insmod ppn_wtest.ko bank=0 block=2042 slc=0 page=0
 *   cat /sys/module/ppn_wtest/parameters/result    # 0 = passed
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/vmalloc.h>

#include "apple_ppn.h"
#include "sftl.h"

static uint bank;
static uint block = 2042;
static uint page;
static bool slc;

module_param(bank, uint, 0444);
module_param(block, uint, 0444);
module_param(page, uint, 0444);
module_param(slc, bool, 0444);

static bool scan;
module_param(scan, bool, 0444);
MODULE_PARM_DESC(scan, "Only report whether every page of the block reads 0xff");

static bool require_erased = true;
module_param(require_erased, bool, 0444);
MODULE_PARM_DESC(require_erased, "Refuse to erase a block that still holds data");

static int result = 1;
module_param(result, int, 0444);
MODULE_PARM_DESC(result, "0 = erase, program and read-back all passed");

static void erase_check(const u8 *p, unsigned int n, const char *what)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		if (p[i] != 0xff) {
			pr_err("ppn_wtest: %s: byte %u is %#x, not 0xff\n", what, i, p[i]);
			return;
		}
	}
	pr_info("ppn_wtest: %s: all 0xff\n", what);
}

static int __init wtest_init(void)
{
	struct apple_ppn *ppn = apple_ppn_get();
	struct apple_ppn_geo geo;
	struct sftl_prog prog;
	u8 *data, *meta, *rdata, *rmeta, *rstatus;
	unsigned int data_len, meta_len, i;
	int ret;

	if (!ppn)
		return -ENODEV;
	apple_ppn_geometry(ppn, &geo);
	pr_info("ppn_wtest: package %s, %u-byte pages (%u LBAs), supported %d, allow_write %d\n",
		geo.firmware, geo.page_bytes, geo.lbas_per_page, geo.supported,
		apple_ppn_write_allowed(ppn));
	if (block >= geo.blocks || page >= geo.mlc_pages) {
		pr_err("ppn_wtest: bank %u block %u page %u outside %u x %u\n",
		       bank, block, page, geo.blocks, geo.mlc_pages);
		ret = -EINVAL;
		goto out;
	}

	/*
	 * The controller interface moves data_len = lbas_per_page x 4096 bytes
	 * of data and lbas_per_page x 16 of metadata per page; page_bytes adds
	 * the per-LBA metadata to that total and is only for the row arithmetic.
	 */
	data_len = geo.lbas_per_page * SFTL_LBA_SIZE;
	meta_len = geo.lbas_per_page * SFTL_META_LBA;
	data = vmalloc(data_len);
	meta = vmalloc(meta_len);
	rdata = vmalloc(data_len);
	rmeta = vmalloc(meta_len);
	rstatus = vmalloc(64);
	if (!data || !meta || !rdata || !rmeta || !rstatus) {
		ret = -ENOMEM;
		goto out;
	}

	/*
	 * 0. The block must already hold nothing.  This is what makes the test
	 * safe: an erased block has no data to lose, so erase, program and erase
	 * again cannot change anything the FTL or iOS can see.
	 */
	for (i = 0; i < geo.mlc_pages; i++) {
		unsigned int j;

		ret = apple_ppn_read_page(ppn, bank, block, i, slc, rdata, rmeta, rstatus);
		if (ret) {
			pr_err("ppn_wtest: read page %u while scanning: %d\n", i, ret);
			goto free;
		}
		for (j = 0; j < data_len + meta_len; j++) {
			u8 v = j < data_len ? rdata[j] : rmeta[j - data_len];

			if (v != 0xff) {
				pr_err("ppn_wtest: block %u is not empty: page %u byte %u is %#x\n",
				       block, i, j, v);
				if (require_erased) {
					ret = -EBUSY;
					goto free;
				}
				goto not_empty;
			}
		}
	}
	pr_info("ppn_wtest: block %u: all %u pages read 0xff\n", block, geo.mlc_pages);
	if (scan) {
		ret = 0;
		goto free;
	}
not_empty:
	/* 1. erase, then read back: an erased page is all 0xff. */
	ret = apple_ppn_erase(ppn, bank, block);
	if (ret) {
		pr_err("ppn_wtest: erase bank %u block %u: %d\n", bank, block, ret);
		goto free;
	}
	ret = apple_ppn_read_page(ppn, bank, block, page, slc, rdata, rmeta, rstatus);
	if (ret) {
		pr_err("ppn_wtest: read after erase: %d\n", ret);
		goto free;
	}
	erase_check(rdata, data_len, "erased page");

	/* 2. program one page with a pattern that cannot be erased data. */
	memset(data, 0xa5, data_len);
	memset(meta, 0, meta_len);
	for (i = 0; i < meta_len; i++)
		meta[i] = 0x10;			/* a user-data meta type */
	prog.bank = bank;
	prog.slc = slc;
	prog.block = block;
	prog.page = page;
	prog.data = data;
	prog.meta = meta;
	ret = apple_ppn_program(ppn, &prog, 1);
	if (ret) {
		pr_err("ppn_wtest: program bank %u block %u page %u: %d\n",
		       bank, block, page, ret);
		goto free;
	}

	/* 3. read it back and compare, data and metadata. */
	ret = apple_ppn_read_page(ppn, bank, block, page, slc, rdata, rmeta, rstatus);
	if (ret) {
		pr_err("ppn_wtest: read after program: %d\n", ret);
		goto free;
	}
	if (memcmp(data, rdata, data_len) || memcmp(meta, rmeta, meta_len)) {
		for (i = 0; i < data_len; i++)
			if (data[i] != rdata[i])
				break;
		pr_err("ppn_wtest: read-back mismatch: data byte %u %#x != %#x\n",
		       i, rdata[i], data[i]);
		ret = -EIO;
		goto free;
	}
	pr_info("ppn_wtest: program verified, %u data bytes and %u metadata bytes\n",
		data_len, meta_len);

	/* 4. leave the block erased, as it was found. */
	ret = apple_ppn_erase(ppn, bank, block);
	if (ret)
		pr_err("ppn_wtest: final erase: %d\n", ret);
	else
		pr_info("ppn_wtest: block %u erased again\n", block);
free:
	vfree(data);
	vfree(meta);
	vfree(rdata);
	vfree(rmeta);
	vfree(rstatus);
out:
	result = ret;
	apple_ppn_put(ppn);
	return 0;
}

static void __exit wtest_exit(void) { }

module_init(wtest_init);
module_exit(wtest_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("iPhone 4S NAND program/erase proof on one block");
