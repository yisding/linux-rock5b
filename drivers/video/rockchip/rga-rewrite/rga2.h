/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA2_H__
#define __RGA2_H__

#include <linux/types.h>

#include "rga_uapi.h"
#include "rga_image.h"

struct device;
struct rk_rga_engine;
struct rk_rga_hw;
struct rk_rga_img_layout;
struct rk_rga_mapping;
struct rk_rga_run;
struct rk_rga_plan;
struct rk_rga_transform;
struct sg_table;
union rk_rga_profile;

extern const struct rk_rga_engine rk_rga2_engine;

/* What RGA2 reads and writes has a page table each. */
enum rk_rga2_mmu_channel {
	RK_RGA2_MMU_SRC0,
	RK_RGA2_MMU_SRC1,
	RK_RGA2_MMU_DST,
	RK_RGA2_MMU_ELS,
	RK_RGA2_MMU_CHANNEL_COUNT,
};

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

/**
 * struct rk_rga2_format - a pixel format as RGA2 reads or writes it
 * @info: what does not depend on the engine
 * @code: in the format field of an info word
 * @rb_swap: the swap bits of the same word
 * @alpha_swap: see @rb_swap
 * @uv_swap: see @rb_swap
 */
struct rk_rga2_format {
	const struct rk_rga_format_info *info;
	u8 code;
	bool rb_swap;
	bool alpha_swap;
	bool uv_swap;
};

/**
 * struct rk_rga2_axis - what one axis of the scaler has to do
 * @mode: RK_RGA2_SCALE_*
 * @factor: for the factor register
 * @active: source pixels to fetch
 * @bilinear: use the bilinear filter
 */
struct rk_rga2_axis {
	u32 mode;
	u32 factor;
	u32 active;
	bool bilinear;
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
	struct rk_rga2_format src_fmt;
	struct rk_rga2_format pat_fmt;
	struct rk_rga2_format dst_fmt;
	struct rk_rga_img_layout src_layout;
	struct rk_rga_img_layout pat_layout;
	struct rk_rga_img_layout dst_layout;
	struct rk_rga_transform transform;
	struct rk_rga2_axis x;
	struct rk_rga2_axis y;
	enum rk_rga2_feature feature;
	u32 rop_ctrl;	/* of RK_RGA2_FEATURE_ROP */
	u32 dither;	/* bits of DST_INFO */
};

struct rk_rga2_fill_profile {
	struct rk_rga2_format dst_fmt;
	struct rk_rga_img_layout dst_layout;
};

struct rk_rga2_palette_profile {
	struct rk_rga2_format dst_fmt;
	struct rk_rga_img_layout src_layout;
	struct rk_rga_img_layout dst_layout;
};

int rk_rga2_map_image(struct rk_rga_hw *hw, struct rk_rga_run *run,
		      enum rk_rga_image which,
		      const struct rk_rga_img_layout *layout,
		      const struct rk_rga_mapping *const planes[RK_RGA_PLANES]);
void rk_rga2_unmap(struct rk_rga_hw *hw, struct rk_rga_run *run);
int rk_rga2_find_format(u32 format, bool write, struct rk_rga2_format *fmt);
bool rk_rga2_format_uses_lut(u32 format);
int rk_rga2_check_img_base_align(const struct rga_img_info_t *img,
				 bool write);
int rk_rga2_validate(const struct rga_req *task, union rk_rga_profile *profile);
void rk_rga2_emit(const struct rk_rga_plan *plan, u32 *cmd);

#if IS_ENABLED(CONFIG_KUNIT)
u32 rk_rga2_pre_intr_read_line(const struct rga_pre_intr_info *intr);
u32 rk_rga2_pre_intr_write_line(const struct rga_pre_intr_info *intr);
u32 rk_rga2_pre_intr_int_enable(const struct rga_pre_intr_info *intr);
u32 rk_rga2_pre_intr_sys_ctrl(const struct rga_pre_intr_info *intr);
int rk_rga2_mmu_append_sgt(struct sg_table *sgt, size_t offset,
			   size_t length, u32 *page_table,
			   u32 capacity, u32 *page_count,
			   u32 *head_offset);
int rk_rga2_mmu_fill_img(const struct rk_rga_img_layout *layout,
			 const struct rk_rga_mapping *const planes[RK_RGA_PLANES],
			 u32 *page_table, u32 capacity, u32 *page_count,
			 u64 base[RK_RGA_PLANES]);
u32 rk_rga2_line_irq_ack(u32 intr);
bool rk_rga2_dither_flags_allowed(const struct rga_req *task);
bool rk_rga2_task_uses_rop(const struct rga_req *task);
bool rk_rga2_rop_bitblt_allowed(const struct rga_req *task);
int rk_rga2_validate_rop(const struct rga_req *task, u32 *rop_ctrl);
int rk_rga2_validate_bitblt(const struct rga_req *task,
			    struct rk_rga2_bitblt_profile *profile);
void rk_rga2_emit_mmu(const struct rk_rga_plan *plan, u32 *cmd);
int rk_rga2_validate_quantize(const struct rga_req *task);
int rk_rga2_plan_axis(u32 src, u32 dst, u8 interp, struct rk_rga2_axis *axis);
int rk_rga2_plan_scaler(const struct rga_req *task,
			struct rk_rga2_bitblt_profile *profile);
void
rk_rga2_select_dst_addresses(const struct rga_img_info_t *dst,
			     const struct rk_rga2_format *fmt,
			     const struct rk_rga_transform *transform,
			     u32 stride, u32 uv_stride,
			     __u64 *y_addr, __u64 *u_addr, __u64 *v_addr);
u32 rk_rga2_pack_nn_quantize(__s16 r, __s16 g, __s16 b);
u32 rk_rga2_alpha_bitmap_ctrl1(void);
u32 rk_rga2_osd_alpha_ctrl1(void);
#endif

#endif /* __RGA2_H__ */
