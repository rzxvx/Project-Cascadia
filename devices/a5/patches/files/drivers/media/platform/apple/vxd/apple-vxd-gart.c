// SPDX-License-Identifier: GPL-2.0
/*
 * Apple VXD - the core's own two-level memory translation unit ("GART")
 *
 * The vxd node has no iommu-parent; instead AppleD5500 programs a page
 * table hierarchy of its own (AppleD5500::initialize_gart [E]):
 *
 *   - directory table: 1024 x 4-byte entries, one per 4 MiB of device VA,
 *     in a 4 KiB buffer allocated 64 KiB aligned
 *   - page tables:     1024 x 4-byte entries, one per 4 KiB of device VA,
 *     num_pts consecutive 4 KiB tables
 *   - a dummy page filling every unmapped directory/page slot
 *   - entries: ((PA >> 8) & 0xfffffff0) | 1 on the 40-bit physical address
 *   - the directory table address is programmed through MTX_MMU_DIR_ADR
 *     (0x1020) as (PA >> 8) in ProcessorInitialise [E]
 *
 * GART pages are 4 KiB whatever the kernel page size: every table walk
 * below steps VXD_GART_PAGE_SIZE, never PAGE_SIZE (the device kernel runs
 * 16 KiB pages).
 *
 * Page tables are allocated on demand in PAGE_SIZE chunks (covering up to
 * variant->num_gart_pts 4 KiB tables = 4 GiB of 32-bit device VA) and
 * identity-map the low 32 bits of every DMA address, so mapping works across
 * the full 4 GiB RAM range on 3–4 GiB devices without requiring a large
 * contiguous DMA allocation at probe time.  The tables are dma_alloc_coherent
 * memory, so no cache maintenance is needed when they change.
 * The A6 uses an allocated VA and stores the 32-bit physical page address
 * in each entry. The directory base is programmed unshifted.
 */
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/genalloc.h>
#include <linux/slab.h>

#include "apple-vxd.h"

/*
 * Coherent buffer with a bus-address alignment beyond PAGE_SIZE.  The
 * direct allocator hands out naturally aligned blocks in practice, so the
 * exact size is tried first; only a misaligned result is retried with
 * enough slack to align inside it.
 */
int apple_vxd_dma_alloc_aligned(struct apple_vxd_dev *vxd, size_t size,
				size_t align, struct apple_vxd_dma_buf *buf)
{
	struct device *dev = vxd->dev;
	size_t off;

	if (WARN_ON(!size || !is_power_of_2(align)))
		return -EINVAL;

	memset(buf, 0, sizeof(*buf));
	buf->raw_size = PAGE_ALIGN(size);
	buf->raw_vaddr = dma_alloc_coherent(dev, buf->raw_size, &buf->raw_dma,
					    GFP_KERNEL);
	if (!buf->raw_vaddr)
		return -ENOMEM;

	if (buf->raw_dma & (align - 1)) {
		dma_free_coherent(dev, buf->raw_size, buf->raw_vaddr,
				  buf->raw_dma);
		buf->raw_size = PAGE_ALIGN(size + align);
		buf->raw_vaddr = dma_alloc_coherent(dev, buf->raw_size,
						    &buf->raw_dma, GFP_KERNEL);
		if (!buf->raw_vaddr)
			return -ENOMEM;
	}

	off = ALIGN(buf->raw_dma, align) - buf->raw_dma;
	buf->vaddr = buf->raw_vaddr + off;
	buf->dma = buf->raw_dma + off;
	buf->size = size;
	return 0;
}

void apple_vxd_dma_free_aligned(struct apple_vxd_dev *vxd,
				struct apple_vxd_dma_buf *buf)
{
	if (buf->raw_vaddr)
		dma_free_coherent(vxd->dev, buf->raw_size, buf->raw_vaddr,
				  buf->raw_dma);
	memset(buf, 0, sizeof(*buf));
}

#define VXD_GART_PTS_PER_PAGE		(PAGE_SIZE / VXD_GART_PT_SIZE)

/* A directory or page-table entry for physical address @phys. */
static u32 vxd_gart_pte(struct apple_vxd_dev *vxd, dma_addr_t phys)
{
	if (vxd_is_msvdx(vxd))
		return ((u32)phys & 0xfffff000) | VXD_GART_PTE_VALID;
	return VXD_GART_PTE(phys);
}

static unsigned int vxd_gart_pa_bits(struct apple_vxd_dev *vxd)
{
	return vxd_is_msvdx(vxd) ? 32 : VXD_GART_PA_BITS;
}

/* @addr + @size - 1 within the variant's physical address range. */
static bool vxd_gart_pa_ok(struct apple_vxd_dev *vxd, dma_addr_t addr,
			   size_t size)
{
	return !(upper_32_bits((u64)addr + size - 1) >> (vxd_gart_pa_bits(vxd) - 32));
}


int apple_vxd_gart_init(struct apple_vxd_dev *vxd)
{
	struct apple_vxd_gart *gart = &vxd->gart;
	struct device *dev = vxd->dev;
	u32 num_pts = min_t(u32, vxd->variant->num_gart_pts, VXD_GART_DIR_ENTRIES);
	u32 num_groups = DIV_ROUND_UP(num_pts, VXD_GART_PTS_PER_PAGE);
	u32 i;
	int ret;

	BUILD_BUG_ON(PAGE_SIZE < VXD_GART_PT_SIZE ||
		     (PAGE_SIZE % VXD_GART_PT_SIZE) != 0);

	mutex_init(&gart->lock);
	INIT_LIST_HEAD(&gart->mappings);

	ret = apple_vxd_dma_alloc_aligned(vxd,
					  VXD_GART_DIR_ENTRIES * sizeof(u32),
					  VXD_GART_DIR_ALIGN, &gart->dir_buf);
	if (ret)
		goto err;
	gart->dir = gart->dir_buf.vaddr;
	gart->dir_dma = gart->dir_buf.dma;

	gart->dummy = dma_alloc_coherent(dev, PAGE_SIZE, &gart->dummy_dma,
					 GFP_KERNEL);
	if (!gart->dummy) {
		ret = -ENOMEM;
		goto err_free_dir;
	}

	gart->fallback_pt = dma_alloc_coherent(dev, PAGE_SIZE,
					       &gart->fallback_pt_dma,
					       GFP_KERNEL);
	if (!gart->fallback_pt) {
		ret = -ENOMEM;
		goto err_free_dummy;
	}

	if (!vxd_gart_pa_ok(vxd, gart->dir_dma, VXD_GART_PT_SIZE) ||
	    !vxd_gart_pa_ok(vxd, gart->dummy_dma, PAGE_SIZE) ||
	    !vxd_gart_pa_ok(vxd, gart->fallback_pt_dma, PAGE_SIZE)) {
		dev_err(dev, "GART tables above the %u-bit PA range\n",
			vxd_gart_pa_bits(vxd));
		ret = -ERANGE;
		goto err_free_fallback;
	}

	gart->pt_groups = kcalloc(num_groups, sizeof(*gart->pt_groups), GFP_KERNEL);
	gart->pt_dmas = kcalloc(num_groups, sizeof(*gart->pt_dmas), GFP_KERNEL);
	if (!gart->pt_groups || !gart->pt_dmas) {
		ret = -ENOMEM;
		goto err_free_arrays;
	}
	gart->num_pts = num_pts;
	gart->num_groups = num_groups;

	if (vxd_is_msvdx(vxd)) {
		const struct apple_vxd_variant *v = vxd->variant;

		gart->va_pool = gen_pool_create(VXD_GART_PAGE_SHIFT, -1);
		if (!gart->va_pool) {
			ret = -ENOMEM;
			goto err_free_arrays;
		}
		ret = gen_pool_add(gart->va_pool, v->va_start, v->va_end - v->va_start, -1);
		if (ret) {
			gen_pool_destroy(gart->va_pool);
			goto err_free_arrays;
		}
	}

	/*
	 * Fill a dedicated read-only fallback leaf table with valid PTEs to
	 * dummy_dma so untouched directory slots resolve to dummy_dma without
	 * faulting or reusing dummy_dma itself as a page table.
	 */
	for (i = 0; i < VXD_GART_PT_ENTRIES; i++)
		gart->fallback_pt[i] = vxd_gart_pte(vxd, gart->dummy_dma);
	/* Ensure page-table writes are visible before publishing the directory entry. */
	wmb();

	for (i = 0; i < VXD_GART_DIR_ENTRIES; i++)
		gart->dir[i] = vxd_gart_pte(vxd, gart->fallback_pt_dma);
	/* Drain non-coherent directory writes before VXD accesses the GART. */
	dma_wmb();

	return 0;

err_free_arrays:
	kfree(gart->pt_groups);
	kfree(gart->pt_dmas);
err_free_fallback:
	dma_free_coherent(dev, PAGE_SIZE, gart->fallback_pt,
			  gart->fallback_pt_dma);
err_free_dummy:
	dma_free_coherent(dev, PAGE_SIZE, gart->dummy, gart->dummy_dma);
err_free_dir:
	apple_vxd_dma_free_aligned(vxd, &gart->dir_buf);
err:
	memset(gart, 0, sizeof(*gart));
	return ret;
}

void apple_vxd_gart_fini(struct apple_vxd_dev *vxd)
{
	struct apple_vxd_gart *gart = &vxd->gart;
	struct device *dev = vxd->dev;
	u32 g;

	WARN_ON(gart->pt_groups && !list_empty(&gart->mappings));

	/* gen_pool_destroy() BUG()s on live allocations: leak the pool then. */
	if (gart->va_pool && list_empty(&gart->mappings))
		gen_pool_destroy(gart->va_pool);
	if (gart->pt_groups) {
		for (g = 0; g < gart->num_groups; g++) {
			if (gart->pt_groups[g])
				dma_free_coherent(dev, PAGE_SIZE,
						  gart->pt_groups[g],
						  gart->pt_dmas[g]);
		}
		kfree(gart->pt_groups);
		kfree(gart->pt_dmas);
	}
	if (gart->fallback_pt)
		dma_free_coherent(dev, PAGE_SIZE, gart->fallback_pt,
				  gart->fallback_pt_dma);
	if (gart->dummy)
		dma_free_coherent(dev, PAGE_SIZE, gart->dummy, gart->dummy_dma);
	apple_vxd_dma_free_aligned(vxd, &gart->dir_buf);
	memset(gart, 0, sizeof(*gart));
}

/* Ensure the PAGE_SIZE chunk backing directory slot @dir_idx is allocated. */
static int vxd_gart_ensure_pt(struct apple_vxd_dev *vxd, u32 dir_idx)
{
	struct apple_vxd_gart *gart = &vxd->gart;
	u32 group = dir_idx / VXD_GART_PTS_PER_PAGE;
	u32 base_dir = group * VXD_GART_PTS_PER_PAGE;
	dma_addr_t dma;
	u32 *chunk;
	u32 i;

	if (dir_idx >= gart->num_pts)
		return -ENOSPC;
	if (gart->pt_groups[group])
		return 0;

	chunk = dma_alloc_coherent(vxd->dev, PAGE_SIZE, &dma, GFP_KERNEL);
	if (!chunk)
		return -ENOMEM;

	if (!vxd_gart_pa_ok(vxd, dma, PAGE_SIZE)) {
		dma_free_coherent(vxd->dev, PAGE_SIZE, chunk, dma);
		dev_err(vxd->dev, "GART page table above the %u-bit PA range\n",
			vxd_gart_pa_bits(vxd));
		return -ERANGE;
	}

	for (i = 0; i < PAGE_SIZE / sizeof(u32); i++)
		chunk[i] = vxd_gart_pte(vxd, gart->dummy_dma);

	/* Page-table entries must be visible before directory entries point at them. */
	wmb();
	for (i = 0; i < VXD_GART_PTS_PER_PAGE && base_dir + i < gart->num_pts; i++)
		gart->dir[base_dir + i] = vxd_gart_pte(vxd, dma + (dma_addr_t)i * VXD_GART_PT_SIZE);

	gart->pt_groups[group] = chunk;
	gart->pt_dmas[group] = dma;
	return 0;
}

/* Slot of device VA @va in the page-table chunk. */
static u32 *vxd_gart_slot(struct apple_vxd_gart *gart, u32 va)
{
	u32 dir_idx = va >> 22;		/* 4 MiB per page table */
	u32 ent_idx = (va >> VXD_GART_PAGE_SHIFT) & (VXD_GART_PT_ENTRIES - 1);
	u32 group = dir_idx / VXD_GART_PTS_PER_PAGE;
	u32 sub = dir_idx % VXD_GART_PTS_PER_PAGE;

	if (dir_idx >= gart->num_pts || !gart->pt_groups[group])
		return NULL;
	return &gart->pt_groups[group][sub * VXD_GART_PT_ENTRIES + ent_idx];
}

int apple_vxd_gart_map_at(struct apple_vxd_dev *vxd, dma_addr_t dma,
			  size_t size, u32 va_base,
			  struct apple_vxd_mapping *map)
{
	struct apple_vxd_gart *gart = &vxd->gart;
	u32 npages, first_dir, last_dir, dir_idx, i;
	int ret;

	memset(map, 0, sizeof(*map));
	INIT_LIST_HEAD(&map->list);

	if (!size || !IS_ALIGNED(size, VXD_GART_PAGE_SIZE) ||
	    !IS_ALIGNED(dma, VXD_GART_PAGE_SIZE) ||
	    !IS_ALIGNED(va_base, VXD_GART_PAGE_SIZE) ||
	    !vxd_gart_pa_ok(vxd, dma, size))
		return -EINVAL;

	npages = size >> VXD_GART_PAGE_SHIFT;
	if ((u64)va_base + size > (u64)gart->num_pts << 22) {
		/* Device aperture beyond the mapped window. */
		dev_err(vxd->dev,
			"GART: VA %#x (DMA %pad+0x%zx) maps outside the %u page-table window\n",
			va_base, &dma, size, gart->num_pts);
		return -ENOSPC;
	}

	first_dir = va_base >> 22;
	last_dir = (u32)(((u64)va_base + size - 1) >> 22);

	mutex_lock(&gart->lock);
	for (dir_idx = first_dir; dir_idx <= last_dir; dir_idx++) {
		ret = vxd_gart_ensure_pt(vxd, dir_idx);
		if (ret) {
			mutex_unlock(&gart->lock);
			return ret;
		}
	}
	for (i = 0; i < npages; i++)
		*vxd_gart_slot(gart, va_base + (i << VXD_GART_PAGE_SHIFT)) =
			vxd_gart_pte(vxd, dma + ((dma_addr_t)i << VXD_GART_PAGE_SHIFT));
	/* Drain non-coherent GART writes before another CPU submits jobs to VXD. */
	dma_wmb();
	map->dma = dma;
	map->size = size;
	map->va = va_base;
	list_add_tail(&map->list, &gart->mappings);
	gart->dirty = true;
	mutex_unlock(&gart->lock);
	return 0;
}

/*
 * D5500: the identity window (VA = low 32 bits of the DMA address).
 * MSVDX: a VA from the allocator, 64 KiB aligned (the command buffers need
 * it, and the window has room for it).
 */
int apple_vxd_gart_map(struct apple_vxd_dev *vxd, dma_addr_t dma, size_t size,
		       struct apple_vxd_mapping *map)
{
	struct genpool_data_align align = { .align = SZ_64K };
	unsigned long va;
	int ret;

	if (!vxd->gart.va_pool)
		return apple_vxd_gart_map_at(vxd, dma, size, (u32)dma, map);

	if (!size || !IS_ALIGNED(size, VXD_GART_PAGE_SIZE))
		return -EINVAL;
	va = gen_pool_alloc_algo(vxd->gart.va_pool, size,
				 gen_pool_first_fit_align, &align);
	if (!va) {
		dev_err(vxd->dev, "GART: no %zu-byte hole left in the %#x..%#x window\n",
			size, vxd->variant->va_start, vxd->variant->va_end);
		return -ENOSPC;
	}
	ret = apple_vxd_gart_map_at(vxd, dma, size, va, map);
	if (ret)
		gen_pool_free(vxd->gart.va_pool, va, size);
	return ret;
}

void apple_vxd_gart_unmap(struct apple_vxd_dev *vxd, struct apple_vxd_mapping *map)
{
	struct apple_vxd_gart *gart = &vxd->gart;
	u32 npages, i;
	u32 *slot;

	if (!map->size)
		return;

	mutex_lock(&gart->lock);
	npages = map->size >> VXD_GART_PAGE_SHIFT;
	for (i = 0; i < npages; i++) {
		slot = vxd_gart_slot(gart, map->va + (i << VXD_GART_PAGE_SHIFT));
		if (slot)
			*slot = vxd_gart_pte(vxd, gart->dummy_dma);
	}
	/* Drain non-coherent GART clears before another CPU invalidates VXD MMU. */
	dma_wmb();
	list_del(&map->list);
	gart->dirty = true;
	if (gart->va_pool)
		gen_pool_free(gart->va_pool, map->va, map->size);
	mutex_unlock(&gart->lock);
	memset(map, 0, sizeof(*map));
}

/*
 * A zeroed coherent buffer, 4 KiB aligned (every MSVDX base-address
 * register drops the low 12 bits), GART-mapped for its lifetime.
 */
int apple_vxd_dev_buf_alloc(struct apple_vxd_dev *vxd, size_t size,
			    struct apple_vxd_dev_buf *buf)
{
	int ret;

	ret = apple_vxd_dma_alloc_aligned(vxd, ALIGN(size, VXD_GART_PAGE_SIZE),
					  VXD_GART_PAGE_SIZE, &buf->mem);
	if (ret)
		return ret;
	memset(buf->mem.vaddr, 0, buf->mem.size);

	ret = apple_vxd_gart_map(vxd, buf->mem.dma, buf->mem.size, &buf->map);
	if (ret) {
		apple_vxd_dma_free_aligned(vxd, &buf->mem);
		return ret;
	}
	buf->va = buf->map.va;
	return 0;
}

void apple_vxd_dev_buf_free(struct apple_vxd_dev *vxd,
			    struct apple_vxd_dev_buf *buf)
{
	if (!buf->mem.raw_vaddr)
		return;
	apple_vxd_gart_unmap(vxd, &buf->map);
	apple_vxd_dma_free_aligned(vxd, &buf->mem);
	buf->va = 0;
}
