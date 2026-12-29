/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA2_H__
#define __RGA2_H__

#include <linux/types.h>

#include "rga_uapi.h"
#include "rga_image.h"

struct device;
struct rk_rga_hw;
struct rk_rga_hw_match;
struct rk_rga_img_imports;
struct rk_rga_img_layout;
struct rk_rga_job;
struct rk_rga_task_exec;
struct rk_rga_task_plan;
struct rk_rga_transform;
struct sg_table;

/*
 * Every RGA2 page table is framed by guard entries on both sides. They point
 * at per-channel sink pages instead of being left zero or absent, so an engine
 * access that strays outside the computed extent lands in a page the driver
 * owns and checks, not at physical page 0 or in whatever memory surrounds the
 * table. The vendor drivers carve tables from a shared pool, where such an
 * access would hit another table's valid entries instead.
 */
#define RK_RGA2_MMU_GUARD_ENTRIES	1024U
#define RK_RGA2_MMU_SINK_SIDES		2
#define RK_RGA2_MMU_SINK_PAGES \
	(RK_RGA2_MMU_CHANNEL_COUNT * RK_RGA2_MMU_SINK_SIDES)
#define RK_RGA2_MMU_SINK_POISON		0x6b

struct rk_rga2_mmu_table {
	struct device *dev;
	void *vaddr;
	dma_addr_t dma;
	size_t size;
	u32 page_count;
	bool guarded;
};

struct rk_rga2_format_info {
	u8 hw_format;
	u8 pixel_width;
	u8 plane_width;
	u8 x_div;
	u8 y_div;
	bool rb_swap;
	bool alpha_swap;
	bool uv_swap;
	bool yuv;
	bool yuv400;
	bool yuv10;
	bool alpha;
	bool y4;
	bool y4_lut;
	bool packed_yuv420;
	bool packed_yuv422;
	bool planar_420;
};

/* RGA2 runs at most one of these per task. */
enum rk_rga2_feature {
	RK_RGA2_FEATURE_NONE,
	RK_RGA2_FEATURE_MOSAIC,
	RK_RGA2_FEATURE_ALPHA_BITMAP,
	RK_RGA2_FEATURE_QUANTIZE,
	RK_RGA2_FEATURE_COLOR_KEY,
	RK_RGA2_FEATURE_GAUSS,
	RK_RGA2_FEATURE_OSD,
	RK_RGA2_FEATURE_ROP,
};

struct rk_rga2_bitblt_profile {
	struct rk_rga2_format_info src_fmt;
	struct rk_rga2_format_info pat_fmt;
	struct rk_rga2_format_info dst_fmt;
	struct rk_rga_img_layout src_layout;
	struct rk_rga_img_layout pat_layout;
	struct rk_rga_img_layout dst_layout;
	struct rk_rga_transform transform;
	enum rk_rga2_feature feature;
};

struct rk_rga2_fill_profile {
	struct rk_rga2_format_info dst_fmt;
	struct rk_rga_img_layout dst_layout;
};

struct rk_rga2_palette_profile {
	struct rk_rga2_format_info dst_fmt;
	struct rk_rga_img_layout src_layout;
	struct rk_rga_img_layout dst_layout;
};

void rk_rga_task_exec_release_rga2_mmu(struct rk_rga_task_exec *exec);
bool
rk_rga2_img_uses_userptr_mmu(struct rk_rga_job *job,
			     const struct rk_rga_img_imports *imports,
			     struct rk_rga_hw *hw);
int rk_rga2_prepare_img_mmu(struct rk_rga_job *job,
			    struct rga_img_info_t *img,
			    const struct rk_rga_img_imports *imports,
			    const struct rk_rga_img_layout *layout,
			    struct rk_rga_hw *hw,
			    enum rk_rga2_mmu_channel channel);
void rk_rga2_read_irq_status(struct rk_rga_hw *hw,
			     struct rk_rga_task_exec *exec);
void rk_rga2_clear_irq(struct rk_rga_hw *hw);
void rk_rga2_clear_line_irq(struct rk_rga_hw *hw);
int rk_rga2_soft_reset(struct rk_rga_hw *hw);
int rk_rga2_execution_publish_and_start(struct rk_rga_hw *hw,
					struct rk_rga_task_exec *exec);
int rk_rga2_irq_result(const struct rk_rga_task_exec *exec);
void rk_rga2_log_parse_error(struct rk_rga_hw *hw,
			     const struct rk_rga_task_exec *exec);
int rk_rga2_format_info(u32 format, bool write,
			struct rk_rga2_format_info *info);
int rk_rga2_check_img_base_align(const struct rga_img_info_t *img,
				 bool write);
u32 rk_rga2_rop_ctrl(u16 rop_code);
int rk_rga2_validate_color_fill(const struct rga_req *task,
				struct rk_rga2_fill_profile *profile);
int rk_rga2_validate_color_palette(const struct rga_req *task,
				   struct rk_rga2_palette_profile *profile);
int rk_rga2_validate_update_palette(const struct rga_req *task);
int rk_rga2_validate_bitblt(const struct rga_req *task,
			    struct rk_rga2_bitblt_profile *profile);
void rk_rga2_emit_color_palette(struct rk_rga_job *job,
				const struct rk_rga_task_plan *plan);
void rk_rga2_emit_update_palette(struct rk_rga_job *job,
				 const struct rk_rga_task_plan *plan);
void rk_rga2_emit_simple_bitblt(struct rk_rga_job *job,
				const struct rk_rga_task_plan *plan);
void rk_rga2_emit_color_fill(struct rk_rga_job *job,
			     const struct rk_rga_task_plan *plan);
void rk_rga2_emit_mmu(struct rk_rga_job *job);

#if IS_ENABLED(CONFIG_KUNIT)
u32 rk_rga2_pre_intr_read_line(const struct rga_pre_intr_info *intr);
u32 rk_rga2_pre_intr_write_line(const struct rga_pre_intr_info *intr);
u32 rk_rga2_pre_intr_int_enable(const struct rga_pre_intr_info *intr);
u32 rk_rga2_pre_intr_sys_ctrl(const struct rga_pre_intr_info *intr);
int rk_rga2_mmu_append_sgt(struct sg_table *sgt, size_t offset,
			   size_t length, u32 *page_table,
			   u32 capacity, u32 *page_count,
			   u32 *head_offset);
int rk_rga2_mmu_fill_img(struct rk_rga_job *job,
			 struct rga_img_info_t *img,
			 const struct rk_rga_img_imports *imports,
			 const struct rk_rga_img_layout *layout,
			 struct rk_rga_hw *hw, u32 *page_table,
			 u32 capacity, u32 *page_count);
u32 rk_rga2_line_irq_ack(u32 intr);
u32 rk_rga2_start_sys_ctrl(const struct rk_rga_hw_match *match);
bool rk_rga2_dither_flags_allowed(const struct rga_req *task);
bool rk_rga2_task_uses_rop(const struct rga_req *task);
bool rk_rga2_rop_bitblt_allowed(const struct rga_req *task);
int rk_rga2_validate_rop(const struct rga_req *task);
int rk_rga2_validate_quantize(const struct rga_req *task);
int rk_rga2_check_scale_axis(u32 src, u32 dst, u8 interp);
int rk_rga2_check_scale(const struct rga_req *task);
void
rk_rga2_select_dst_addresses(const struct rga_img_info_t *dst,
			     const struct rk_rga2_format_info *fmt,
			     const struct rk_rga_transform *transform,
			     u32 stride, u32 uv_stride,
			     __u64 *y_addr, __u64 *u_addr, __u64 *v_addr);
void rk_rga2_scale_factor(u32 src, u32 dst, u8 interp, u32 *mode,
			  u32 *factor, bool *filter, u32 *active_src);
u32 rk_rga2_pack_nn_quantize(__s16 r, __s16 g, __s16 b);
u32 rk_rga2_alpha_bitmap_ctrl1(void);
u32 rk_rga2_osd_alpha_ctrl1(void);
#endif

#endif /* __RGA2_H__ */
