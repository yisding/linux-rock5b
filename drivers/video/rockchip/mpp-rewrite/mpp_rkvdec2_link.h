/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RKVDEC2_LINK_H__
#define __MPP_RKVDEC2_LINK_H__

#include "mpp.h"

/* A descriptor in words, as the VDPU381 of the RK3588 has it. */
#define RK_MPP_RKVDEC_LINK_TABLE_WORDS		218
#define RK_MPP_RKVDEC_LINK_NEXT_WORD		0
#define RK_MPP_RKVDEC_LINK_READBACK_WORD	1
#define RK_MPP_RKVDEC_LINK_STATUS_WORD		180
/* The hardware reads nodes that are aligned to this. */
#define RK_MPP_RKVDEC_LINK_NODE_ALIGN		256
#define RK_MPP_RKVDEC_LINK_NODE_SIZE \
	ALIGN(RK_MPP_RKVDEC_LINK_TABLE_WORDS * sizeof(u32), \
	      RK_MPP_RKVDEC_LINK_NODE_ALIGN)

bool rk_mpp_rkvdec2_link_irq_decode(u32 irq_val, u32 core_status,
				    u32 *irq_status);
u32 rk_mpp_rkvdec2_link_irq_ack(u32 irq_val);
int rk_mpp_rkvdec2_fill_link_table(const struct rk_mpp_reg_image *image,
				   u32 *table, dma_addr_t table_iova,
				   dma_addr_t next_iova);
int rk_mpp_rkvdec2_read_link_table(struct rk_mpp_job *job, const u32 *table);

#endif /* __MPP_RKVDEC2_LINK_H__ */
