// SPDX-License-Identifier: GPL-2.0-only
/* LBA map: a directory of lazily allocated leaves. */
#include "sftl.h"
#include "sftl_port.h"

int sftl_map_init(struct sftl_map *m, u32 lbas)
{
	m->nleaf = (lbas + SFTL_LEAF_MASK) >> SFTL_LEAF_SHIFT;
	m->leaf = sftl_alloc(m->nleaf * sizeof(*m->leaf));
	return m->leaf ? 0 : -ENOMEM;
}

void sftl_map_free(struct sftl_map *m)
{
	u32 i;

	if (!m->leaf)
		return;
	for (i = 0; i < m->nleaf; i++)
		sftl_free(m->leaf[i]);
	sftl_free(m->leaf);
	m->leaf = NULL;
}

/* First mapped LBA in [lba, end), or end. A missing leaf is one hole. */
u32 sftl_map_next_mapped(const struct sftl_map *m, u32 lba, u32 end)
{
	while (lba < end) {
		const u32 *leaf = m->leaf[lba >> SFTL_LEAF_SHIFT];
		u32 off = lba & SFTL_LEAF_MASK;
		u32 n = SFTL_LEAF_ENTRIES - off;
		u32 i;

		if (n > end - lba)
			n = end - lba;
		if (leaf)
			for (i = 0; i < n; i++)
				if (leaf[off + i] != SFTL_UNMAPPED)
					return lba + i;
		lba += n;
	}
	return end;
}

int sftl_map_set(struct sftl_map *m, u32 lba, u32 vba)
{
	u32 **slot = &m->leaf[lba >> SFTL_LEAF_SHIFT];

	if (!*slot) {
		u32 i;

		if (vba == SFTL_UNMAPPED)
			return 0;
		*slot = sftl_alloc(SFTL_LEAF_ENTRIES * sizeof(u32));
		if (!*slot)
			return -ENOMEM;
		for (i = 0; i < SFTL_LEAF_ENTRIES; i++)
			(*slot)[i] = SFTL_UNMAPPED;
	}
	(*slot)[lba & SFTL_LEAF_MASK] = vba;
	return 0;
}

u32 sftl_map_count_mapped(const struct sftl_map *m, u32 lbas)
{
	u32 lba, n = 0;

	for (lba = 0; lba < lbas; lba++)
		if (sftl_map_get(m, lba) != SFTL_UNMAPPED)
			n++;
	return n;
}
