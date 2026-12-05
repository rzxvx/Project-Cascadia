// SPDX-License-Identifier: GPL-2.0-only
/*
 * apple_ftl's MTD mode: the iPad mini 1's PPN NAND as one MTD device for UBI,
 * for an iPad that runs Linux only (iOS erased).
 *
 * Which blocks.  The VFL tables on the package say what every block is for
 * (spec 3.5); they are read here, never written, so the map is the same at
 * every boot, whatever UBI has done to the rest.
 *   area=ftl       Apple's FTL area: usage 0x0000, below the superblock
 *                  count, never block 0.  Writing it erases iOS, so it also
 *                  needs mtd_confirm=erase-ios.
 *   area=reserved  The VFL's 0xbff0 spares only (six on the reference unit),
 *                  erased and unused by iOS: UBI tried beside a working iOS.
 * Boot, firmware, NVRAM, syscfg, diag, signature, the VFL context and bad
 * blocks are never in the map, so nothing here can address them.
 *
 * Eraseblocks are whole blocks; pages are 16 KiB with no OOB.  SLC mode by
 * default: the package's own SLC rows, half the capacity, and what UBI
 * supports (no paired-page loss on a power cut).  Read status: 0x40 good,
 * 0x42 good but due a refresh (-EUCLEAN, so UBI scrubs the block), 0x49
 * erased (reads 0xff), anything else -EBADMSG.  A block whose page 0 reads
 * retired (0x45) at attach is bad; a block marked bad later stays bad until
 * the next attach (the package retires failing blocks itself).
 *
 * The parameters can be set on the command line or in sysfs; they are read
 * when mtd=1 is written, so a change takes effect at the next attach.
 *
 * mtd_confirm: "erase-ios" lets a writable attach take the FTL area whatever
 * it holds (the one-time install).  "ubi-only" (the boot command line) takes
 * it only when every mapped block is blank or already UBI's (page 0 begins
 * with the EC header magic): an image booted by mistake on an iPad that still
 * has iOS then leaves the NAND alone, instead of UBI writing into it.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mtd/mtd.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include "apple_ppn.h"
#include "apple_ftl_int.h"
#include "sftl.h"
#include "sftl_port.h"
#include "apple_mtd_classify.h"

#define AMTD_RESERVED_USAGE	0xbff0
#define AMTD_MAX_BATCH		16	/* pages per program call */

static char *p_area = "";
module_param_named(mtd_area, p_area, charp, 0644);
MODULE_PARM_DESC(mtd_area, "Blocks for the MTD device: ftl (Apple's FTL area) or reserved (the VFL's spares)");

static bool p_slc = true;
module_param_named(mtd_slc, p_slc, bool, 0644);
MODULE_PARM_DESC(mtd_slc, "Program eraseblocks in SLC mode (default; UBI refuses MLC)");

static bool p_write;
module_param_named(mtd_write, p_write, bool, 0644);
MODULE_PARM_DESC(mtd_write, "Allow program and erase through the MTD device (also needs apple_ppn.allow_write)");

static char *p_confirm = "";
module_param_named(mtd_confirm, p_confirm, charp, 0644);
MODULE_PARM_DESC(mtd_confirm, "erase-ios: write area=ftl whatever it holds (install); ubi-only: only over blank or UBI blocks (boot)");

static unsigned int p_limit;
module_param_named(mtd_limit, p_limit, uint, 0644);
MODULE_PARM_DESC(mtd_limit, "Use at most this many eraseblocks (0 = all), for bring-up");

static bool p_verify = true;
module_param_named(mtd_verify, p_verify, bool, 0644);
MODULE_PARM_DESC(mtd_verify, "Read back every programmed page and compare it");

struct amtd {
	struct mtd_info mtd;
	struct apple_ppn *ppn;
	struct mutex lock;		/* one I/O at a time, and the buffers */
	u32 neb;
	u16 *eb_block;
	u8 *eb_bank;
	unsigned long *bad;
	u32 pages;			/* per eraseblock */
	bool slc;
	bool writable;
	bool ftl_area;
	bool ubi_only;			/* writable only over blank or UBI blocks */
	u8 *buf;			/* AMTD_MAX_BATCH pages */
	u8 *meta;			/* SFTL_META_PAGE per page */
	u8 *vbuf, *vmeta;		/* read-back */
};

static struct amtd *amtd_attached;

bool apple_mtd_attached(void)
{
	return amtd_attached;
}

/* Metadata of every page Linux programs: not a type any Apple layer uses. */
static void amtd_fill_meta(u8 *meta, u32 eb, u32 page)
{
	unsigned int i;

	memset(meta, 0xff, SFTL_META_PAGE);
	for (i = 0; i < SFTL_LBAS_PER_PAGE; i++) {
		u8 *m = meta + i * SFTL_META_LBA;

		m[0] = 0xa5;			/* "Linux MTD" */
		m[1] = 'U';
		sftl_put32(m + 2, eb);
		sftl_put16(m + 6, (u16)page);
		m[8] = (u8)i;
	}
}

static int amtd_locate(struct amtd *m, loff_t ofs, u32 *eb, u32 *page, u32 *poff)
{
	u32 rem;
	u64 e = div_u64_rem(ofs, m->mtd.erasesize, &rem);

	if (e >= m->neb)
		return -EINVAL;
	*eb = (u32)e;
	*page = rem / m->mtd.writesize;
	*poff = rem % m->mtd.writesize;
	return 0;
}

/* Read one page of eraseblock eb into buf; >0 = bitflips (refresh due). */
static int amtd_read_page(struct amtd *m, u32 eb, u32 page, u8 *buf, u8 *meta)
{
	u8 st = 0;
	int ret;

	ret = apple_ppn_read_page(m->ppn, m->eb_bank[eb], m->eb_block[eb], page, m->slc,
				  buf, meta, &st);
	if (ret)
		return ret;
	switch (st) {
	case SFTL_ST_OK:
		return 0;
	case SFTL_ST_REFRESH:
		m->mtd.ecc_stats.corrected++;
		return 1;
	case SFTL_ST_ERASED:
		memset(buf, 0xff, m->mtd.writesize);
		return 0;
	default:
		m->mtd.ecc_stats.failed++;
		pr_warn("apple_mtd: eb %u (bank %u block %u) page %u: status %#x\n", eb,
			m->eb_bank[eb], m->eb_block[eb], page, st);
		return -EBADMSG;
	}
}

static int amtd_read(struct mtd_info *mtd, loff_t from, size_t len, size_t *retlen,
		     u_char *out)
{
	struct amtd *m = mtd->priv;
	int ret = 0, flips = 0;

	*retlen = 0;
	mutex_lock(&m->lock);
	while (len) {
		u32 eb, page, poff, n;

		ret = amtd_locate(m, from, &eb, &page, &poff);
		if (ret)
			break;
		n = min_t(size_t, len, mtd->writesize - poff);
		ret = amtd_read_page(m, eb, page, m->buf, m->meta);
		if (ret < 0)
			break;
		flips = max(flips, ret);
		ret = 0;
		memcpy(out, m->buf + poff, n);
		out += n;
		from += n;
		len -= n;
		*retlen += n;
	}
	mutex_unlock(&m->lock);
	return ret ? ret : flips;
}

static int amtd_write(struct mtd_info *mtd, loff_t to, size_t len, size_t *retlen,
		      const u_char *in)
{
	struct amtd *m = mtd->priv;
	struct sftl_prog prog[AMTD_MAX_BATCH];
	int ret = 0;

	*retlen = 0;
	if (!m->writable)
		return -EROFS;
	if (mtd_mod_by_ws(to, mtd) || len % mtd->writesize)
		return -EINVAL;
	mutex_lock(&m->lock);
	while (len && !ret) {
		u32 eb, page, poff, n = 0, i;

		ret = amtd_locate(m, to, &eb, &page, &poff);
		if (ret)
			break;
		if (test_bit(eb, m->bad)) {
			ret = -EIO;
			break;
		}
		/* A batch never leaves the eraseblock: pages go in order. */
		while (n < AMTD_MAX_BATCH && n * mtd->writesize < len && page + n < m->pages) {
			memcpy(m->buf + n * mtd->writesize, in + n * mtd->writesize, mtd->writesize);
			amtd_fill_meta(m->meta + n * SFTL_META_PAGE, eb, page + n);
			prog[n] = (struct sftl_prog) {
				.bank = m->eb_bank[eb], .slc = m->slc,
				.block = m->eb_block[eb], .page = page + n,
				.data = m->buf + n * mtd->writesize,
				.meta = m->meta + n * SFTL_META_PAGE,
			};
			n++;
		}
		ret = apple_ppn_program(m->ppn, prog, n);
		if (ret) {
			pr_err("apple_mtd: program eb %u (bank %u block %u) pages %u..%u: %d\n", eb,
			       m->eb_bank[eb], m->eb_block[eb], page, page + n - 1, ret);
			ret = -EIO;
			break;
		}
		for (i = 0; p_verify && i < n; i++) {
			int r = amtd_read_page(m, eb, page + i, m->vbuf, m->vmeta);

			if (r < 0 || memcmp(m->vbuf, m->buf + i * mtd->writesize, mtd->writesize)) {
				pr_err("apple_mtd: eb %u page %u does not read back (%d)\n", eb,
				       page + i, r);
				ret = -EIO;
				break;
			}
		}
		if (ret)
			break;
		in += n * mtd->writesize;
		to += n * mtd->writesize;
		len -= n * mtd->writesize;
		*retlen += n * mtd->writesize;
	}
	mutex_unlock(&m->lock);
	return ret;
}

static int amtd_erase(struct mtd_info *mtd, struct erase_info *instr)
{
	struct amtd *m = mtd->priv;
	loff_t ofs = instr->addr;
	int ret = 0;

	if (!m->writable)
		return -EROFS;
	mutex_lock(&m->lock);
	while (ofs < instr->addr + instr->len) {
		u32 eb, page, poff;

		ret = amtd_locate(m, ofs, &eb, &page, &poff);
		if (!ret && (page || poff))
			ret = -EINVAL;
		if (!ret && test_bit(eb, m->bad))
			ret = -EIO;
		if (!ret)
			ret = apple_ppn_erase(m->ppn, m->eb_bank[eb], m->eb_block[eb]);
		if (ret) {
			pr_err("apple_mtd: erase eb %u (bank %u block %u): %d\n", eb,
			       m->eb_bank[eb], m->eb_block[eb], ret);
			instr->fail_addr = ofs;
			ret = -EIO;
			break;
		}
		ofs += mtd->erasesize;
	}
	mutex_unlock(&m->lock);
	return ret;
}

static int amtd_isbad(struct mtd_info *mtd, loff_t ofs)
{
	struct amtd *m = mtd->priv;
	u32 eb, page, poff;

	if (amtd_locate(m, ofs, &eb, &page, &poff))
		return -EINVAL;
	return test_bit(eb, m->bad);
}

static int amtd_markbad(struct mtd_info *mtd, loff_t ofs)
{
	struct amtd *m = mtd->priv;
	u32 eb, page, poff;

	if (amtd_locate(m, ofs, &eb, &page, &poff))
		return -EINVAL;
	pr_warn("apple_mtd: eb %u (bank %u block %u) marked bad (until the next attach)\n", eb,
		m->eb_bank[eb], m->eb_block[eb]);
	set_bit(eb, m->bad);
	return 0;
}

/* The block may be in the map: decided from the VFL's usage word alone. */
static bool amtd_wanted(bool ftl_area, u32 block, u16 usage)
{
	if (block == 0)
		return false;
	if (ftl_area)
		return usage == 0 && block < SFTL_NUM_SB;
	return usage == AMTD_RESERVED_USAGE;
}

static int amtd_build_map(struct amtd *m)
{
	struct sftl *fs;
	u32 bank, block, n = 0, total = 0, foreign = 0, ubi = 0;
	u8 st;
	int ret;

	fs = kvzalloc(sizeof(*fs), GFP_KERNEL);
	if (!fs)
		return -ENOMEM;
	ret = sftl_init(fs, &apple_ftl_glue_ops, m->ppn);
	if (!ret)
		ret = sftl_load_vfl(fs);
	if (ret) {
		pr_err("apple_mtd: VFL tables unreadable: %d\n", ret);
		goto out;
	}
	for (block = 0; block < SFTL_BLOCKS; block++)
		for (bank = 0; bank < SFTL_BANKS; bank++)
			if (amtd_wanted(m->ftl_area, block, fs->usage[bank][block]))
				total++;
	if (p_limit && total > p_limit)
		total = p_limit;
	if (!total) {
		ret = -ENOSPC;
		goto out;
	}
	m->eb_block = kcalloc(total, sizeof(*m->eb_block), GFP_KERNEL);
	m->eb_bank = kcalloc(total, sizeof(*m->eb_bank), GFP_KERNEL);
	m->bad = bitmap_zalloc(total, GFP_KERNEL);
	if (!m->eb_block || !m->eb_bank || !m->bad) {
		ret = -ENOMEM;
		goto out;
	}
	/* Block by block across the banks: neighbouring eraseblocks on both buses. */
	for (block = 0; block < SFTL_BLOCKS && n < total; block++)
		for (bank = 0; bank < SFTL_BANKS && n < total; bank++) {
			if (!amtd_wanted(m->ftl_area, block, fs->usage[bank][block]))
				continue;
			m->eb_block[n] = block;
			m->eb_bank[n] = bank;
			st = 0;
			ret = apple_ppn_read_page(m->ppn, bank, block, 0, m->slc, m->buf, m->meta, &st);
			switch (amtd_classify(ret, st, m->buf)) {
			case AMTD_P0_BAD:
				pr_info("apple_mtd: bank %u block %u is bad (%d, status %#x)\n", bank,
					block, ret, st);
				set_bit(n, m->bad);
				break;
			case AMTD_P0_FOREIGN:
				foreign++;
				break;
			case AMTD_P0_UBI:
				ubi++;
				break;
			case AMTD_P0_BLANK:
				break;
			}
			ret = 0;
			n++;
		}
	m->neb = n;
	pr_info("apple_mtd: page 0 of %u blocks: %u UBI, %u other data, %u blank, %u bad\n", n, ubi,
		foreign, n - ubi - foreign - (u32)bitmap_weight(m->bad, n),
		(u32)bitmap_weight(m->bad, n));
	if (m->writable && m->ubi_only && foreign) {
		pr_err("apple_mtd: %u blocks hold data that is not UBI's (iOS?): mtd_confirm=ubi-only refuses to write; erase-ios is the install's\n",
		       foreign);
		ret = -EPERM;
	}
out:
	sftl_exit(fs);
	kvfree(fs);
	return ret;
}

static void amtd_free(struct amtd *m)
{
	if (!m)
		return;
	if (m->ppn)
		apple_ppn_put(m->ppn);
	kfree(m->eb_block);
	kfree(m->eb_bank);
	bitmap_free(m->bad);
	vfree(m->buf);
	kfree(m->meta);
	vfree(m->vbuf);
	kfree(m->vmeta);
	kfree(m);
}

static int amtd_attach(void)
{
	struct apple_ppn_geo geo;
	struct amtd *m;
	int ret;

	if (amtd_attached)
		return -EBUSY;
	if (apple_ftl_is_mounted())
		return -EBUSY;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	mutex_init(&m->lock);
	if (sysfs_streq(p_area, "ftl")) {
		m->ftl_area = true;
	} else if (!sysfs_streq(p_area, "reserved")) {
		pr_err("apple_mtd: mtd_area must be ftl or reserved\n");
		ret = -EINVAL;
		goto err;
	}
	m->ppn = apple_ppn_get();
	if (!m->ppn) {
		pr_err("apple_mtd: controller is not bound\n");
		ret = -ENODEV;
		goto err;
	}
	apple_ppn_geometry(m->ppn, &geo);
	ret = sftl_geo_select(geo.blocks, geo.mlc_pages, geo.slc_pages);
	if (ret || !geo.supported) {
		pr_err("apple_mtd: package %s is not a supported one\n", geo.firmware);
		ret = -ENODEV;
		goto err;
	}
	m->slc = p_slc;
	m->pages = m->slc ? geo.slc_pages : geo.mlc_pages;
	m->writable = p_write;
	if (m->writable && !apple_ppn_write_allowed(m->ppn)) {
		pr_err("apple_mtd: mtd_write needs apple_ppn.allow_write=1\n");
		ret = -EPERM;
		goto err;
	}
	m->ubi_only = sysfs_streq(p_confirm, "ubi-only");
	if (m->writable && m->ftl_area && !m->ubi_only && !sysfs_streq(p_confirm, "erase-ios")) {
		pr_err("apple_mtd: writing Apple's FTL area erases iOS: needs mtd_confirm=erase-ios (install) or ubi-only (an existing UBI)\n");
		ret = -EPERM;
		goto err;
	}
	m->buf = vmalloc(AMTD_MAX_BATCH * SFTL_PAGE_SIZE);
	m->meta = kmalloc(AMTD_MAX_BATCH * SFTL_META_PAGE, GFP_KERNEL);
	m->vbuf = vmalloc(SFTL_PAGE_SIZE);
	m->vmeta = kmalloc(SFTL_META_PAGE, GFP_KERNEL);
	if (!m->buf || !m->meta || !m->vbuf || !m->vmeta) {
		ret = -ENOMEM;
		goto err;
	}
	ret = amtd_build_map(m);
	if (ret)
		goto err;

	m->mtd.name = m->ftl_area ? "apple-nand" : "apple-nand-reserved";
	m->mtd.type = m->slc ? MTD_NANDFLASH : MTD_MLCNANDFLASH;
	m->mtd.flags = m->writable ? MTD_CAP_NANDFLASH : MTD_CAP_ROM;
	m->mtd.writesize = SFTL_PAGE_SIZE;
	m->mtd.writebufsize = SFTL_PAGE_SIZE;
	m->mtd.erasesize = m->pages * SFTL_PAGE_SIZE;
	m->mtd.size = (u64)m->neb * m->mtd.erasesize;
	m->mtd.oobsize = 0;
	m->mtd.ecc_strength = 1;
	m->mtd.bitflip_threshold = 1;
	m->mtd.owner = THIS_MODULE;
	m->mtd.priv = m;
	m->mtd._read = amtd_read;
	m->mtd._write = amtd_write;
	m->mtd._erase = amtd_erase;
	m->mtd._block_isbad = amtd_isbad;
	m->mtd._block_markbad = amtd_markbad;
	ret = mtd_device_register(&m->mtd, NULL, 0);
	if (ret)
		goto err;
	amtd_attached = m;
	pr_info("apple_mtd: %s: %u eraseblocks of %u KiB (%s), %u bad, %llu MiB, %s\n",
		m->mtd.name, m->neb, m->mtd.erasesize >> 10, m->slc ? "SLC" : "MLC",
		(u32)bitmap_weight(m->bad, m->neb), m->mtd.size >> 20,
		m->writable ? "read-write" : "read-only");
	return 0;
err:
	amtd_free(m);
	return ret;
}

static int amtd_detach(void)
{
	struct amtd *m = amtd_attached;
	int ret;

	if (!m)
		return 0;
	ret = mtd_device_unregister(&m->mtd);	/* -EBUSY while UBI holds it */
	if (ret)
		return ret;
	amtd_attached = NULL;
	amtd_free(m);
	return 0;
}

static int mtd_param_set(const char *val, const struct kernel_param *kp)
{
	bool want;
	int ret;

	ret = kstrtobool(val, &want);
	if (ret)
		return ret;
	mutex_lock(&apple_ftl_lock);
	ret = want ? amtd_attach() : amtd_detach();
	mutex_unlock(&apple_ftl_lock);
	return ret;
}

static int mtd_param_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", amtd_attached ? 1 : 0);
}

static const struct kernel_param_ops mtd_param_ops = {
	.set = mtd_param_set,
	.get = mtd_param_get,
};
module_param_cb(mtd, &mtd_param_ops, NULL, 0644);
MODULE_PARM_DESC(mtd, "Write 1 to create the MTD device (mtd_area=...), 0 to remove it");

void apple_mtd_exit(void)
{
	mutex_lock(&apple_ftl_lock);
	amtd_detach();
	mutex_unlock(&apple_ftl_lock);
}
