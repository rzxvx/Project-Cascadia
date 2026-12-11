// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only raw dump of the PPN NAND through apple_ppn, in the layout of the
 * earlier dumps (w0c): per bus, CAU and block range one file of raw pages as
 * they cross the bus, block-major, MLC rows, and one status byte per page.
 * 16 KiB pages: 16448 bytes, per 4 KiB unit 1024 data, 16 metadata, 3072
 * data.  8 KiB pages: 8224 bytes, 1024 data, 16 metadata, 7168 data and 16
 * spare bytes (apple_ppn returns them as the second metadata record).
 *
 *   echo "BUS CAU FIRST_BLOCK NBLOCKS" > /dev/ppndump   select a region
 *   cat /dev/ppndump    > busB-cauC.bS.bin             its raw pages
 *   cat /dev/ppndump_st > busB-cauC.bS.bin.st          the statuses read
 *
 * Nothing here programs or erases.
 */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "apple_ppn.h"

#define RAW_PAGE_MAX	16448u
#define DATA_PAGE	16384u	/* buffer sizes: the largest page */
#define META_PAGE	64u
/* the package's geometry, read from apple_ppn at load */
static unsigned int PAGES = 256, SLC_PAGES = 128, BLOCKS = 1064, CAUS = 2;
static unsigned int RAW_PAGE = RAW_PAGE_MAX;
/* Read-only geometry for dump.sh; values are replaced at module load. */
module_param_named(mlc_pages, PAGES, uint, 0444);
module_param_named(slc_pages, SLC_PAGES, uint, 0444);
module_param_named(blocks, BLOCKS, uint, 0444);
module_param_named(caus, CAUS, uint, 0444);
module_param_named(raw_page_bytes, RAW_PAGE, uint, 0444);
static unsigned int r_pages = 256;	/* pages per block of the region: MLC, or SLC rows */
static bool r_slc;
#define ST_FAILED_READ	0xee	/* status byte written when the read itself failed */

static struct apple_ppn *ppn;
static DEFINE_MUTEX(dump_lock);
static unsigned int r_bus, r_cau, r_first, r_count;
static u8 *statuses;			/* r_count * PAGES */
static u8 *raw, *data, *meta;
static long cached = -1;
static unsigned long failed;

/* data + meta -> raw, in the order the page crosses the bus */
static void relayout(void)
{
	unsigned int u;

	if (RAW_PAGE == 8224u) {
		memcpy(raw, data, 1024);
		memcpy(raw + 1024, meta, 16);
		memcpy(raw + 1040, data + 1024, 7168);
		memcpy(raw + 8208, meta + 16, 16);
		return;
	}
	for (u = 0; u < 4; u++) {
		u8 *r = raw + u * 4112;

		memcpy(r, data + u * 4096, 1024);
		memcpy(r + 1024, meta + u * 16, 16);
		memcpy(r + 1040, data + u * 4096 + 1024, 3072);
	}
}

static int load_page(unsigned long idx)
{
	unsigned int block = r_first + idx / r_pages, page = idx % r_pages;
	u8 st = 0;
	int ret;

	if ((long)idx == cached)
		return 0;
	ret = apple_ppn_read_page(ppn, r_cau * 2 + r_bus, block, page, r_slc, data, meta, &st);
	if (ret) {
		memset(data, 0, DATA_PAGE);
		memset(meta, 0, META_PAGE);
		st = ST_FAILED_READ;
		failed++;
		pr_warn("ppndump: bus %u cau %u block %u page %u: read %d\n",
			r_bus, r_cau, block, page, ret);
	}
	relayout();
	statuses[idx] = st;
	cached = idx;
	return 0;
}

static ssize_t dump_read(struct file *f, char __user *buf, size_t len, loff_t *pos)
{
	unsigned long total, idx, off;
	size_t done = 0;
	ssize_t ret = 0;

	mutex_lock(&dump_lock);
	if (!statuses) {
		ret = -EINVAL;
		goto out;
	}
	total = (unsigned long)r_count * r_pages * RAW_PAGE;
	while (done < len && *pos < total) {
		size_t n;

		/* *pos < total, which fits an unsigned long: no 64-bit division */
		idx = (unsigned long)*pos / RAW_PAGE;
		off = (unsigned long)*pos % RAW_PAGE;
		load_page(idx);
		n = min_t(size_t, len - done, RAW_PAGE - off);
		if (copy_to_user(buf + done, raw + off, n)) {
			ret = -EFAULT;
			goto out;
		}
		done += n;
		*pos += n;
		if (fatal_signal_pending(current))
			break;
	}
	ret = done;
out:
	mutex_unlock(&dump_lock);
	return ret;
}

static ssize_t dump_write(struct file *f, const char __user *buf, size_t len, loff_t *pos)
{
	char tmp[64];
	unsigned int b, c, first, n, slc = 0;

	if (len >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = 0;
	if (sscanf(tmp, "%u %u %u %u %u", &b, &c, &first, &n, &slc) < 4 || slc > 1 ||
	    b > 1 || c >= CAUS ||
	    !n || first >= BLOCKS || n > BLOCKS - first)
		return -EINVAL;
	mutex_lock(&dump_lock);
	vfree(statuses);
	statuses = vzalloc(n * (slc ? SLC_PAGES : PAGES));
	r_pages = slc ? SLC_PAGES : PAGES;
	r_slc = slc;
	r_bus = b;
	r_cau = c;
	r_first = first;
	r_count = statuses ? n : 0;
	cached = -1;
	failed = 0;
	mutex_unlock(&dump_lock);
	pr_info("ppndump: region bus %u cau %u blocks %u..%u%s\n", b, c, first, first + n - 1, slc ? " (SLC rows)" : "");
	return statuses ? len : -ENOMEM;
}

static ssize_t st_read(struct file *f, char __user *buf, size_t len, loff_t *pos)
{
	ssize_t ret;

	mutex_lock(&dump_lock);
	if (!statuses) {
		ret = -EINVAL;
	} else {
		ret = simple_read_from_buffer(buf, len, pos, statuses, r_count * r_pages);
		if (*pos >= r_count * r_pages && failed)
			pr_warn("ppndump: %lu pages of this region failed to read\n", failed);
	}
	mutex_unlock(&dump_lock);
	return ret;
}

static const struct file_operations dump_fops = {
	.owner = THIS_MODULE,
	.read = dump_read,
	.write = dump_write,
	.llseek = default_llseek,
};

static const struct file_operations st_fops = {
	.owner = THIS_MODULE,
	.read = st_read,
	.llseek = default_llseek,
};

static struct miscdevice dump_dev = {
	.minor = MISC_DYNAMIC_MINOR, .name = "ppndump", .fops = &dump_fops, .mode = 0600,
};
static struct miscdevice st_dev = {
	.minor = MISC_DYNAMIC_MINOR, .name = "ppndump_st", .fops = &st_fops, .mode = 0400,
};

static int __init dump_init(void)
{
	int ret;

	ppn = apple_ppn_get();
	if (!ppn)
		return -ENODEV;
	{
		struct apple_ppn_geo geo;

		apple_ppn_geometry(ppn, &geo);
		PAGES = geo.mlc_pages;
		SLC_PAGES = geo.slc_pages;
		BLOCKS = geo.blocks;
		CAUS = geo.caus;
		RAW_PAGE = geo.units == 2 ? 8224u : RAW_PAGE_MAX;
		pr_info("ppndump: package %s, %u CAUs x %u blocks x %u pages of %u bytes\n",
			geo.firmware, CAUS, BLOCKS, PAGES, RAW_PAGE);
	}
	raw = kmalloc(RAW_PAGE_MAX, GFP_KERNEL);
	data = kmalloc(DATA_PAGE, GFP_KERNEL);
	meta = kmalloc(META_PAGE, GFP_KERNEL);
	ret = (raw && data && meta) ? 0 : -ENOMEM;
	if (!ret)
		ret = misc_register(&dump_dev);
	if (!ret) {
		ret = misc_register(&st_dev);
		if (ret)
			misc_deregister(&dump_dev);
	}
	if (ret) {
		kfree(raw);
		kfree(data);
		kfree(meta);
		apple_ppn_put(ppn);
	}
	return ret;
}

static void __exit dump_exit(void)
{
	misc_deregister(&st_dev);
	misc_deregister(&dump_dev);
	vfree(statuses);
	kfree(raw);
	kfree(data);
	kfree(meta);
	apple_ppn_put(ppn);
}

module_init(dump_init);
module_exit(dump_exit);
MODULE_DESCRIPTION("Read-only raw dump of the A5 PPN NAND");
MODULE_LICENSE("GPL");
