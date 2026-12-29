/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RKVDEC2_LINK_H__
#define __MPP_RKVDEC2_LINK_H__

#include "mpp.h"

#define RK_MPP_RKVDEC_LINK_WRITE_PARTS	6
#define RK_MPP_RKVDEC_LINK_READ_PARTS	2

struct rk_mpp_rkvdec2_link_part {
	u16 table_word;
	u16 reg_word;
	u16 word_count;
};

struct rk_mpp_rkvdec2_link_info {
	u16 table_words;
	u16 next_word;
	u16 readback_word;
	u16 irq_status_word;
	u8 write_part_count;
	u8 read_part_count;
	struct rk_mpp_rkvdec2_link_part write_parts[RK_MPP_RKVDEC_LINK_WRITE_PARTS];
	struct rk_mpp_rkvdec2_link_part read_parts[RK_MPP_RKVDEC_LINK_READ_PARTS];
	u32 irq_base;
	u32 err_mask;
};

extern const struct rk_mpp_rkvdec2_link_info rk_mpp_rkvdec2_vdpu381_link_info;
size_t
rk_mpp_rkvdec2_link_node_size(const struct rk_mpp_rkvdec2_link_info *info);
bool rk_mpp_rkvdec2_link_irq_decode(u32 irq_val, u32 core_status,
				    u32 *irq_status);
u32 rk_mpp_rkvdec2_link_irq_ack(u32 irq_val);
int
rk_mpp_rkvdec2_fill_link_table(const struct rk_mpp_reg_image *image,
			       const struct rk_mpp_rkvdec2_link_info *info,
			       u32 *table, dma_addr_t table_iova,
			       dma_addr_t next_iova);
u32
rk_mpp_rkvdec2_link_table_irq_status(const struct rk_mpp_rkvdec2_link_info *info,
				     const u32 *table, u32 fallback);
int rk_mpp_rkvdec2_read_ccu_link_table(struct rk_mpp_job *job,
				       const struct rk_mpp_rkvdec2_link_info *info,
				       u32 fallback_irq_status);

#if IS_ENABLED(CONFIG_KUNIT)
int __maybe_unused
rk_mpp_rkvdec2_read_link_table(struct rk_mpp_reg_result *result,
			       const struct rk_mpp_reg_image *image,
			       const struct rk_mpp_rkvdec2_link_info *info,
			       const u32 *table, u32 irq_status);
#endif

#endif /* __MPP_RKVDEC2_LINK_H__ */
