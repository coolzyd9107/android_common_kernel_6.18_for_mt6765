/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _C4_VCODEC_M4U_H
#define _C4_VCODEC_M4U_H

#include <linux/dma-direction.h>
#include <linux/types.h>
struct dma_buf;
struct page;

int c4_m4u_map_pages(struct page **pages, unsigned int count, u32 *iova_out);
void c4_m4u_unmap_pages(u32 iova, unsigned int count);
void c4_m4u_sync_pages(struct page **pages, unsigned int count,
		       enum dma_data_direction dir, bool for_cpu);
int c4_vcodec_power_get(bool is_enc);
void c4_vcodec_power_put(bool is_enc);
int c4_mdp_power_get(void);
void c4_mdp_power_put(void);
int c4_ion_dmabuf_to_iova(struct dma_buf *db, u32 *iova_out);

#endif /* _C4_VCODEC_M4U_H */
