// SPDX-License-Identifier: GPL-2.0-only
/*
 * Mount the FTL core on the bound PPN controller and report what happened.
 *
 * The same core is built into the kernel (apple_ftl), but a built-in cannot be
 * replaced without flashing.  This module carries its own copy, so a change to
 * sftl_* can be tried with insmod on a running phone:
 *
 *   insmod /tmp/ppn_mount.ko
 *   cat /sys/module/ppn_mount/parameters/result   # 0 = mounted
 *
 * apple_ppn must be bound (hold_probe cleared).  Nothing is written: the
 * writer is never started here.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/vmalloc.h>

#include "apple_ppn.h"
#include "sftl.h"

#include "sftl_map.c"
#include "sftl_mount.c"
#include "sftl_format.c"
#include "sftl_write.c"
#include "sftl_lwvm.c"

static int result = 1;
module_param(result, int, 0444);
MODULE_PARM_DESC(result, "0 = mounted, negative errno = failed");

static bool dump;
module_param(dump, bool, 0444);
MODULE_PARM_DESC(dump, "Log LBA 0 and 4095 (the LwVM header and its backup) as hex");

static int m_read(void *hw, unsigned int bank, unsigned int block, unsigned int page,
		  bool slc, u8 *data, u8 *meta, u8 *status)
{
	return apple_ppn_read_page(hw, bank, block, page, slc, data, meta, status);
}

static int m_erase(void *hw, unsigned int bank, unsigned int block)
{
	return apple_ppn_erase(hw, bank, block);
}

static int m_program(void *hw, const struct sftl_prog *pages, unsigned int n)
{
	return apple_ppn_program(hw, pages, n);
}

static const struct sftl_ops m_ops = {
	.read_page = m_read,
	.erase_block = m_erase,
	.program = m_program,
};

static struct sftl fs;

static int __init m_init(void)
{
	struct apple_ppn *ppn = apple_ppn_get();
	struct apple_ppn_geo geo;

	if (!ppn) {
		pr_err("ppn_mount: no PPN controller bound\n");
		result = -ENODEV;
		return 0;
	}
	apple_ppn_geometry(ppn, &geo);
	result = sftl_geo_select(geo.blocks, geo.mlc_pages, geo.slc_pages,
				 geo.lbas_per_page);
	if (result) {
		pr_err("ppn_mount: no profile: %d\n", result);
		goto out_put;
	}
	pr_info("ppn_mount: profile %s, %u SBs of %u LBAs, %u LBAs per %u-byte page\n",
		sftl_geo.name, SFTL_NUM_SB, SFTL_LBAS_PER_SB, SFTL_LBAS_PER_PAGE,
		SFTL_PAGE_SIZE);
	result = sftl_init(&fs, &m_ops, ppn);
	if (result) {
		pr_err("ppn_mount: init: %d\n", result);
		goto out_put;
	}
	result = sftl_mount(&fs);
	if (!result) {
		static struct sftl_lwvm lv;
		u32 i;

		pr_info("ppn_mount: mounted, %u LBAs reported, context sb %u of %u LBAs, replayed %u\n",
			fs.reported_lbas, fs.ctx_sb, fs.ctx_lbas, fs.replay_applied);
		if (dump) {
			u8 *h = vmalloc(SFTL_LBA_SIZE);

			if (h) {
				if (!sftl_read_lba(&fs, 0, h, NULL)) {
					pr_info("ppn_mount: LBA 0\n");
					print_hex_dump(KERN_INFO, "hdr0: ", DUMP_PREFIX_OFFSET,
						       32, 1, h, SFTL_LBA_SIZE, false);
				}
				if (!sftl_read_lba(&fs, 4095, h, NULL)) {
					pr_info("ppn_mount: LBA 4095\n");
					print_hex_dump(KERN_INFO, "hdr1: ", DUMP_PREFIX_OFFSET,
						       32, 1, h, SFTL_LBA_SIZE, false);
				}
				vfree(h);
			}
		}
		result = sftl_lwvm_load(&fs, &lv);
		if (result) {
			pr_err("ppn_mount: LwVM header refused: %d\n", result);
		} else {
			pr_info("ppn_mount: LwVM %u volumes, media %llu bytes\n",
				lv.nparts, (unsigned long long)lv.media_size);
			for (i = 0; i < lv.nparts; i++)
				pr_info("ppn_mount: volume %u = %s, %llu..%llu (%u LBAs), attrs %#llx\n",
					i, lv.part[i].name,
					(unsigned long long)lv.part[i].start,
					(unsigned long long)lv.part[i].end,
					lv.part[i].nlbas,
					(unsigned long long)lv.part[i].attrs);
		}
	} else {
		pr_err("ppn_mount: mount failed: %d\n", result);
	}
	sftl_exit(&fs);
out_put:
	apple_ppn_put(ppn);
	return 0;
}

static void __exit m_exit(void)
{
}

module_init(m_init);
module_exit(m_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Mount the Swiss FTL and report the outcome");
