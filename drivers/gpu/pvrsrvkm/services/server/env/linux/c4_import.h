/* SPDX-License-Identifier: MIT OR GPL-2.0-only */
#ifndef C4_IMPORT_H
#define C4_IMPORT_H
#include <linux/dma-buf.h>
#include <linux/iosys-map.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>

/* Importer callers do not own the dma_resv lock. The PVR factory mutex
 * serializes its PMR hash only. Keep all attachment calls symmetric.
 */
static inline void c4_import_unmap(struct dma_buf_attachment *att,
				   struct sg_table *table)
{
	dma_buf_unmap_attachment_unlocked(att, table, DMA_BIDIRECTIONAL);
}

/* PMRs use whole pages. Count mapped lengths, never orig_nents or
 * unmerged sg->length. Do not create a PMR for an opaque/empty table.
 */
static inline bool c4_import_layout(struct sg_table *table, size_t bytes)
{
	struct scatterlist *s;
	unsigned int i;

	if (!bytes || !table->sgl || !table->nents)
		return false;
	for_each_sgtable_dma_sg(table, s, i) {
		size_t n = sg_dma_len(s);

		if (!n || n > bytes || !PAGE_ALIGNED(n) ||
		    !PAGE_ALIGNED(sg_dma_address(s)))
			return false;
		bytes -= n;
	}
	return bytes == 0;
}

static inline struct sg_table *
c4_import_map(struct dma_buf_attachment *att, size_t bytes)
{
	struct sg_table *table;

	table = dma_buf_map_attachment_unlocked(att, DMA_BIDIRECTIONAL);
	if (IS_ERR_OR_NULL(table))
		return table ? table : ERR_PTR(-EIO);
	if (!c4_import_layout(table, bytes)) {
		c4_import_unmap(att, table);
		return ERR_PTR(-EINVAL);
	}
	return table;
}

/* Keep the mapping valid throughout begin/end: c4_ion invalidates and
 * flushes the vmap alias in its CPU callbacks. PMR expects ordinary RAM.
 */
static inline int c4_import_cpu_begin(struct dma_buf *db, struct iosys_map *map)
{
	int err = dma_buf_vmap_unlocked(db, map);

	if (err)
		return err;
	if (map->is_iomem)
		err = -EOPNOTSUPP;
	else
		err = dma_buf_begin_cpu_access(db, DMA_BIDIRECTIONAL);
	if (err)
		dma_buf_vunmap_unlocked(db, map);
	return err;
}

static inline int c4_import_cpu_end(struct dma_buf *db, struct iosys_map *map)
{
	int err;

	do {
		err = dma_buf_end_cpu_access(db, DMA_BIDIRECTIONAL);
	} while (err == -EAGAIN || err == -EINTR);
	dma_buf_vunmap_unlocked(db, map);
	return err;
}

static inline int c4_import_fill(struct dma_buf *db, int value)
{
	struct iosys_map map;
	int err = c4_import_cpu_begin(db, &map);

	if (err)
		return err;
	iosys_map_memset(&map, 0, value, db->size);
	return c4_import_cpu_end(db, &map);
}
#endif
