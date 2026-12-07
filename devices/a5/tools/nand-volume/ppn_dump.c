// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only page dump through the PPN driver.
 *
 * The iPhone 4S's package (PPN 1.0.6, 8224-byte pages, 2 LBAs) has no FTL
 * profile in this tree, so nothing can be mounted or written yet.  What its
 * on-media layout is has to be measured first, and this reads pages without
 * any FTL in the way:
 *
 *   insmod /tmp/ppn_dump.ko bank=0 block=0 page=0 len=512 meta=1
 *
 * bank 0..3 (bus << 1 | CAU), block and page as the row is built from them.
 * Always loads (busybox insmod repeats a failed load); the outcome is the
 * "result" parameter and the kernel log, lines "ppn_dump:".
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/vmalloc.h>

#include "apple_ppn.h"
#include "sftl.h"

static unsigned int bank;
module_param(bank, uint, 0444);
static unsigned int block;
module_param(block, uint, 0444);
static unsigned int page;
module_param(page, uint, 0444);
static unsigned int count = 1;
module_param(count, uint, 0444);
MODULE_PARM_DESC(count, "Pages to read, from page on");
static unsigned int len = 256;
module_param(len, uint, 0444);
MODULE_PARM_DESC(len, "Bytes of each page to log, up to one page");
static bool slc;
module_param(slc, bool, 0444);
MODULE_PARM_DESC(slc, "Read the block's SLC pages (the VFL context lives there)");
static unsigned int scan;
module_param(scan, uint, 0444);
MODULE_PARM_DESC(scan, "Blocks to scan from block: one line each, page 0 MLC and SLC");
static bool meta;
module_param(meta, bool, 0444);
static int result = 1;
module_param(result, int, 0444);
MODULE_PARM_DESC(result, "0 = passed, negative errno = failed");

/* Page 0 of each block, MLC then SLC: the status and the first metadata byte. */
static int dump_scan(struct apple_ppn *ppn, u8 *data, u8 *md)
{
	unsigned int b;
	int ret = 0;

	for (b = block; b < block + scan; b++) {
		u8 stm = 0, sts = 0;

		memset(data, 0, SFTL_PAGE_SIZE_MAX);
		memset(md, 0, SFTL_META_PAGE_MAX);
		ret = apple_ppn_read_page(ppn, bank, b, 0, false, data, md, &stm);
		if (ret)
			break;
		pr_info("ppn_dump: bank %u block %u mlc st %#x type %#x %4phN\n",
			bank, b, stm, md[0], data);
		memset(data, 0, SFTL_PAGE_SIZE_MAX);
		memset(md, 0, SFTL_META_PAGE_MAX);
		ret = apple_ppn_read_page(ppn, bank, b, 0, true, data, md, &sts);
		if (ret)
			break;
		pr_info("ppn_dump: bank %u block %u slc st %#x type %#x %4phN\n",
			bank, b, sts, md[0], data);
	}
	return ret;
}

static int __init d_init(void)
{
	struct apple_ppn *ppn = apple_ppn_get();
	u8 *data, *md;
	unsigned int i;
	u8 status = 0;

	if (!ppn) {
		pr_err("ppn_dump: no PPN controller bound\n");
		result = -ENODEV;
		return 0;
	}
	data = vzalloc(SFTL_PAGE_SIZE_MAX);
	md = vzalloc(SFTL_META_PAGE_MAX);
	if (!data || !md) {
		result = -ENOMEM;
		goto out;
	}
	if (len > SFTL_PAGE_SIZE_MAX)
		len = SFTL_PAGE_SIZE_MAX;
	if (scan) {
		result = dump_scan(ppn, data, md);
		goto out;
	}
	for (i = 0; i < count; i++) {
		memset(data, 0, SFTL_PAGE_SIZE_MAX);
		memset(md, 0, SFTL_META_PAGE_MAX);
		result = apple_ppn_read_page(ppn, bank, block, page + i, slc,
					     data, md, &status);
		if (result) {
			pr_err("ppn_dump: bank %u block %u page %u: %d\n",
			       bank, block, page + i, result);
			break;
		}
		pr_info("ppn_dump: bank %u block %u page %u%s status %#x\n",
			bank, block, page + i, slc ? " slc" : "", status);
		print_hex_dump(KERN_INFO, "ppn_dump: ", DUMP_PREFIX_OFFSET, 32, 1,
			       data, len, false);
		if (meta)
			print_hex_dump(KERN_INFO, "ppn_dump meta: ",
				       DUMP_PREFIX_OFFSET, 16, 1, md,
				       SFTL_META_PAGE_MAX, false);
	}
out:
	pr_info("ppn_dump: done %d\n", result);
	vfree(data);
	vfree(md);
	apple_ppn_put(ppn);
	return 0;
}

static void __exit d_exit(void)
{
}

module_init(d_init);
module_exit(d_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Read-only PPN page dump");
