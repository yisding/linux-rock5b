/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA3_H__
#define __RGA3_H__

#include <linux/types.h>

#include "rga_uapi.h"
#include "rga_image.h"

struct rk_rga3_alpha_factor;
struct rk_rga_hw;
struct rk_rga_hw_match;
struct rk_rga_job;
struct rk_rga_task_exec;
struct rk_rga_task_plan;
struct rk_rga_transform;

/*
 * RGA3 fetches a window base on a 16-byte granularity: the low four bits of
 * its *_BASE registers are ignored. A buffer mapped at a base that is not
 * 16-byte aligned (a USERPTR import keeps its sub-page offset in the IOVA)
 * makes the engine read or write the wrong bytes; measured as all-zero output
 * on 2026-12-17. The forward port refuses the same case (its patch 0071).
 */
#define RK_RGA3_BASE_ALIGN	16

struct rk_rga3_format_info {
	u8 pic_format;
	u8 bus_format;
	u8 pixel_width;
	u8 pix_swap;
	u8 yc_swap;
	bool rgb;
	bool yuv;
	bool alpha;
	bool yuv_sp;
	bool yuv420_sp;
	bool yuv10;
};

struct rk_rga3_bitblt_profile {
	struct rk_rga3_format_info src_fmt;
	struct rk_rga3_format_info bg_fmt;
	struct rk_rga3_format_info dst_fmt;
	u32 src_mode;
	u32 bg_mode;
	u32 dst_mode;
	struct rk_rga_transform transform;
	bool alpha_blend;
	bool pattern_blend;
	bool swap_layers;
	bool color_key;
	bool overlap_copy;
};

struct rk_rga3_alpha_factor {
	u8 top;
	u8 bottom;
};

void rk_rga3_read_irq_status(struct rk_rga_hw *hw,
			     struct rk_rga_task_exec *exec);
void rk_rga3_clear_irq(struct rk_rga_hw *hw);
int rk_rga3_soft_reset(struct rk_rga_hw *hw);
int rk_rga3_execution_publish_and_start(struct rk_rga_hw *hw,
					struct rk_rga_task_exec *exec);
int rk_rga3_irq_result(const struct rk_rga_task_exec *exec);
int rk_rga3_format_info(u32 format, bool write,
			struct rk_rga3_format_info *info);
extern const struct rk_rga3_alpha_factor
rk_rga3_alpha_factors[RK_RGA_ALPHA_BLEND_CLEAR + 1];
int rk_rga3_validate_bitblt(const struct rga_req *task,
			    struct rk_rga3_bitblt_profile *profile);
void rk_rga3_swap_blend_layers(struct rk_rga_task_plan *plan);
void rk_rga3_emit_simple_bitblt(struct rk_rga_job *job,
				const struct rk_rga_task_plan *plan);

#if IS_ENABLED(CONFIG_KUNIT)
u32 rk_rga3_start_sys_ctrl(const struct rk_rga_hw_match *match);
int rk_rga3_hw_rd_mode(u32 user_mode, u32 *hw_mode);
int rk_rga3_validate_image(const struct rga_img_info_t *img, bool write);
int rk_rga3_validate_tile_image(const struct rga_img_info_t *img,
				bool input);
int rk_rga3_validate_alpha_blend(const struct rga_req *task);
#endif

#endif /* __RGA3_H__ */
