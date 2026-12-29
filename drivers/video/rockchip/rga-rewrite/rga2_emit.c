// SPDX-License-Identifier: GPL-2.0-only
/*
 * The command words of RGA2.
 *
 * Writes only to the run's command buffer.  Cannot fail: rga2_validate.c has
 * refused what has no encoding here.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga2_regs.h"

static void rk_rga2_image_offsets(const struct rga_img_info_t *img,
				  const struct rk_rga2_format_info *fmt,
				  const struct rk_rga_img_layout *layout,
				  u32 *y_offset, u32 *uv_offset)
{
	u32 x = (u32)img->x_offset * fmt->pixel_width;
	u32 uv_x;

	if (fmt->y4)
		x /= 2;
	/*
	 * x_offset is a pixel count (ABI.rst) while the row stride is a byte
	 * stride, so a compact 10-bit raster has to convert.  RGA2 rejects
	 * incompact 10-bit sources, so yuv10 here always means 10 bits per
	 * pixel -- the same x_offset * pixel_depth / 8 the BSP applies in
	 * rga2_reg_info.c.
	 */
	if (fmt->yuv10)
		x = x * 10 / 8;
	*y_offset = img->y_offset * layout->yrgb_stride + x;

	*uv_offset = 0;
	if (fmt->plane_width) {
		uv_x = img->x_offset / fmt->x_div * fmt->plane_width;
		if (fmt->yuv10)
			uv_x = uv_x * 10 / 8;
		*uv_offset = img->y_offset / fmt->y_div * layout->uv_stride +
			     uv_x;
	}
}

/*
 * The base address is the corner the engine writes first.  It mirrors before
 * it turns, so a quarter turn starts at the other end of the row.
 */
VISIBLE_IF_KUNIT void
rk_rga2_select_dst_addresses(const struct rga_img_info_t *dst,
			     const struct rk_rga2_format_info *fmt,
			     const struct rk_rga_transform *transform,
			     u32 stride, u32 uv_stride,
			     __u64 *y_addr, __u64 *u_addr, __u64 *v_addr)
{
	bool bottom = transform->y_mirror;
	bool right = transform->x_mirror != transform->rot_90;
	u32 row_end = (dst->act_w - 1) * fmt->pixel_width;
	u64 uv = 0;

	if (fmt->y4)
		row_end = dst->act_w / 2 - 1;
	else if (fmt->packed_yuv422 || fmt->packed_yuv420)
		row_end = dst->act_w * 2 - 1;

	if (bottom && fmt->packed_yuv420) {
		/* As in the vendor driver, the last row counts whole pixels. */
		*y_addr = dst->yrgb_addr + dst->x_offset +
			  (u64)(dst->y_offset + dst->act_h - 1) * stride;
		row_end = dst->act_w - 1;
	} else if (bottom) {
		*y_addr += (u64)(dst->act_h - 1) * stride;
	}
	if (right)
		*y_addr += row_end;

	if (!fmt->plane_width)
		return;
	if (bottom)
		uv += (u64)(dst->act_h / fmt->y_div - 1) * uv_stride;
	if (right)
		uv += dst->act_w / fmt->x_div * fmt->plane_width - 1;
	*u_addr += uv;
	*v_addr += uv;
}

static void rk_rga2_scale_down_bilinear_protect(u32 src, u32 dst,
						u32 *factor,
						u32 *active_src)
{
	u32 offset = (1 << RK_RGA2_BILINEAR_PREC) >> 1;
	u32 param = ((u64)src << RK_RGA2_BILINEAR_PREC) / dst;
	u64 final_coor;
	u64 final_limit = (u64)(src - 1) << RK_RGA2_BILINEAR_PREC;
	u32 final_steps;

	/*
	 * The last destination point must fall strictly between two source
	 * pixels, and inside the source; land on one and the step is too big.
	 */
	for (;;) {
		final_coor = offset + (u64)param * (dst - 1);
		if (final_coor < final_limit &&
		    (final_coor & ((1 << RK_RGA2_BILINEAR_PREC) - 1)))
			break;
		param--;
	}

	final_steps = DIV_ROUND_UP_ULL(final_coor,
				       1 << RK_RGA2_BILINEAR_PREC);
	*factor = param | (offset << 16);
	*active_src = final_steps + 1;
}

static u32 rk_rga2_scale_down_average_factor(u32 src, u32 dst)
{
	u32 param = div_u64((u64)dst << 16, src) + 1;

	while (param && (u64)param * (src - 1) > (u64)dst << 16)
		param--;

	return param;
}

VISIBLE_IF_KUNIT void rk_rga2_scale_factor(u32 src, u32 dst, u8 interp, u32 *mode,
					   u32 *factor, bool *filter, u32 *active_src)
{
	*filter = src != dst && interp == RK_RGA2_INTERP_LINEAR;
	*active_src = src;
	if (src == dst) {
		*mode = RK_RGA2_SCALE_BYPASS;
		*factor = 0;
	} else if (src < dst) {
		*mode = RK_RGA2_SCALE_UP;
		*factor = ((src - 1) << 16) / (dst - 1) << 16;
	} else {
		*mode = RK_RGA2_SCALE_DOWN;
		if (*filter)
			rk_rga2_scale_down_bilinear_protect(src, dst, factor,
							    active_src);
		else
			*factor = rk_rga2_scale_down_average_factor(src, dst);
	}
}

/* 10-bit and 4:4:4 semiplanar images need the scaler in the path. */
static bool rk_rga2_format_needs_force_tile(const struct rk_rga2_format_info *fmt)
{
	return fmt->yuv10 || (fmt->plane_width && fmt->x_div == 1);
}

static bool rk_rga2_plan_needs_force_tile(const struct rga_req *task,
				     const struct rk_rga2_bitblt_profile *profile,
				     u32 dst_w, u32 dst_h)
{
	const struct rk_rga_transform *transform = &profile->transform;

	if (task->src.act_w != dst_w || task->src.act_h != dst_h)
		return false;
	if (transform->turns || transform->mirror)
		return false;

	return rk_rga2_format_needs_force_tile(&profile->src_fmt) ||
	       rk_rga2_format_needs_force_tile(&profile->dst_fmt);
}

static void rk_rga2_emit_src(struct rk_rga_job *job,
			     const struct rga_req *task,
			     const struct rk_rga2_bitblt_profile *profile)
{
	const struct rk_rga2_format_info *src_fmt = &profile->src_fmt;
	const struct rk_rga_img_layout *layout = &profile->src_layout;
	const struct rk_rga_transform *transform = &profile->transform;
	bool color_key = profile->feature == RK_RGA2_FEATURE_COLOR_KEY;
	u32 y_offset;
	u32 uv_offset;
	/* The scaler runs before the turn. */
	u32 dst_w = transform->rot_90 ? task->dst.act_h : task->dst.act_w;
	u32 dst_h = transform->rot_90 ? task->dst.act_w : task->dst.act_h;
	u32 h_mode;
	u32 v_mode;
	u32 x_factor;
	u32 y_factor;
	u32 src_info;
	__u64 y_addr;
	u32 u_addr = 0;
	u32 v_addr = 0;
	bool h_filter;
	bool v_filter;
	u32 active_w;
	u32 active_h;

	rk_rga2_image_offsets(&task->src, src_fmt, layout, &y_offset,
			      &uv_offset);
	rk_rga2_scale_factor(task->src.act_w, dst_w, task->interp.horiz,
			     &h_mode, &x_factor, &h_filter, &active_w);
	rk_rga2_scale_factor(task->src.act_h, dst_h, task->interp.verti,
			     &v_mode, &y_factor, &v_filter, &active_h);
	if (rk_rga2_plan_needs_force_tile(task, profile, dst_w, dst_h)) {
		h_mode = RK_RGA2_SCALE_FORCE_TILE;
		v_mode = RK_RGA2_SCALE_FORCE_TILE;
		x_factor = 0;
		y_factor = 0;
		h_filter = false;
		v_filter = false;
		active_w = task->src.act_w;
		active_h = task->src.act_h;
	}

	/*
	 * The RGA2 vertical scale-up bicubic filter runs out of a fixed line
	 * buffer.  The BSP forces bilinear once the line feeding it reaches
	 * RK_RGA2_VSP_BICUBIC_LIMIT pixels (rga2_reg_info.c) rather than
	 * programming a mode the scaler cannot execute.  RK_RGA2_INTERP_AVERAGE
	 * is excluded because the BSP switch has no case for it and leaves the
	 * selection unclamped.  Force-tile never yields SCALE_UP, so this
	 * cannot undo the block above.
	 */
	if (v_mode == RK_RGA2_SCALE_UP && !v_filter &&
	    task->interp.verti != RK_RGA2_INTERP_AVERAGE &&
	    !((h_mode == RK_RGA2_SCALE_DOWN &&
	       dst_w < RK_RGA2_VSP_BICUBIC_LIMIT) ||
	      task->src.act_w < RK_RGA2_VSP_BICUBIC_LIMIT))
		v_filter = true;

	src_info = FIELD_PREP(RK_RGA2_SRC_RB_SWAP, src_fmt->rb_swap) |
		   FIELD_PREP(RK_RGA2_SRC_ALPHA_SWAP, src_fmt->alpha_swap) |
		   FIELD_PREP(RK_RGA2_SRC_UV_SWAP, src_fmt->uv_swap) |
		   FIELD_PREP(RK_RGA2_SRC_CSC_MODE, task->yuv2rgb_mode) |
		   FIELD_PREP(RK_RGA2_SRC_ROT_MODE,
			      transform->turns) |
		   FIELD_PREP(RK_RGA2_SRC_MIR_MODE,
			      transform->mirror) |
		   FIELD_PREP(RK_RGA2_SRC_HSCL_MODE, h_mode) |
		   FIELD_PREP(RK_RGA2_SRC_VSCL_MODE, v_mode);
	if (h_filter) {
		if (h_mode == RK_RGA2_SCALE_UP)
			src_info |= RK_RGA2_SRC_HSP_MODE_SEL;
		else if (h_mode == RK_RGA2_SCALE_DOWN)
			src_info |= RK_RGA2_SRC_HSD_MODE_SEL;
	}
	if (v_filter) {
		if (v_mode == RK_RGA2_SCALE_UP)
			src_info |= RK_RGA2_SRC_VSP_MODE_SEL;
		else if (v_mode == RK_RGA2_SCALE_DOWN)
			src_info |= RK_RGA2_SRC_VSD_MODE_SEL;
	}
	if (src_fmt->yuv10)
		src_info |= RK_RGA2_SRC_YUV10_EN |
			    RK_RGA2_SRC_YUV10_ROUND_EN;
	if (color_key)
		src_info |= FIELD_PREP(RK_RGA2_SRC_TRANS_MODE,
				       task->src_trans_mode) |
			    FIELD_PREP(RK_RGA2_SRC_TRANS_ENABLE,
				       task->src_trans_mode >> 1);

	src_info |= FIELD_PREP(RK_RGA2_SRC_FORMAT, src_fmt->hw_format);
	y_addr = task->src.yrgb_addr + y_offset;
	if (src_fmt->plane_width) {
		u_addr = lower_32_bits(task->src.uv_addr + uv_offset);
		v_addr = lower_32_bits(task->src.v_addr + uv_offset);
	} else if (src_fmt->yuv400) {
		u_addr = lower_32_bits(y_addr);
		v_addr = u_addr;
	}

	rk_rga_cmd_write(job, RK_RGA2_SRC_INFO_OFFSET, src_info);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE0_OFFSET,
			 lower_32_bits(y_addr));
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE1_OFFSET, u_addr);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE2_OFFSET, v_addr);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE3_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA2_SRC_VIR_INFO_OFFSET,
			 layout->yrgb_stride >> 2);
	rk_rga_cmd_write(job, RK_RGA2_SRC_ACT_INFO_OFFSET,
			 (active_w - 1) | ((active_h - 1) << 16));
	rk_rga_cmd_write(job, RK_RGA2_SRC_X_FACTOR_OFFSET, x_factor);
	rk_rga_cmd_write(job, RK_RGA2_SRC_Y_FACTOR_OFFSET, y_factor);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BG_COLOR_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA2_SRC_FG_COLOR_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA2_SRC_TR_COLOR0_OFFSET,
			 color_key ? task->color_key_min : 0);
	rk_rga_cmd_write(job, RK_RGA2_SRC_TR_COLOR1_OFFSET,
			 color_key ? task->color_key_max : 0);
}

static void rk_rga2_emit_dst(struct rk_rga_job *job,
			     const struct rga_req *task,
			     const struct rk_rga2_format_info *dst_fmt,
			     const struct rk_rga_img_layout *layout,
			     const struct rk_rga2_format_info *pat_fmt,
			     const struct rk_rga_img_layout *pat_layout,
			     enum rk_rga2_feature feature,
			     const struct rk_rga_transform *transform)
{
	const struct rga_img_info_t *dst = &task->dst;
	u32 y_offset;
	u32 uv_offset;
	u32 dst_info;
	u32 src1_stride = 0;
	__u64 y_addr;
	__u64 u_addr = 0;
	__u64 v_addr = 0;

	rk_rga2_image_offsets(dst, dst_fmt, layout, &y_offset, &uv_offset);

	y_addr = dst->yrgb_addr + y_offset;
	if (dst_fmt->plane_width) {
		u_addr = dst->uv_addr + uv_offset;
		v_addr = dst->v_addr + uv_offset;
	}
	rk_rga2_select_dst_addresses(dst, dst_fmt, transform,
				     layout->yrgb_stride, layout->uv_stride,
				     &y_addr, &u_addr, &v_addr);

	dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, dst_fmt->hw_format) |
		   FIELD_PREP(RK_RGA2_DST_RB_SWAP, dst_fmt->rb_swap) |
		   FIELD_PREP(RK_RGA2_DST_ALPHA_SWAP, dst_fmt->alpha_swap) |
		   FIELD_PREP(RK_RGA2_DST_UV_SWAP, dst_fmt->uv_swap) |
		   FIELD_PREP(RK_RGA2_DST_CSC_MODE,
			      (task->yuv2rgb_mode >> 2) & 0x3) |
		   FIELD_PREP(RK_RGA2_DST_CSC_CLIP,
			      (task->yuv2rgb_mode >> 4) & 0x1);
	if (task->full_csc.flag & RK_RGA_FULL_CSC_ENABLE)
		dst_info |= RK_RGA2_DST_FULL_CSC_EN;
	if (dst_fmt->yuv400)
		dst_info |= RK_RGA2_DST_YUV400_EN;
	if (dst_fmt->y4)
		dst_info |= RK_RGA2_DST_Y4_EN;
	if (dst_fmt->y4_lut)
		dst_info |=
			FIELD_PREP(RK_RGA2_DST_DITHER_DOWN_EN,
				   task->alpha_rop_flag >> 5) |
			FIELD_PREP(RK_RGA2_DST_DITHER_MODE,
				   task->dither_mode);
	else if (rk_rga_format_is_565(task->dst.format) &&
		 (task->alpha_rop_flag & RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN))
		dst_info |= RK_RGA2_DST_DITHER_DOWN_EN;
	if (feature == RK_RGA2_FEATURE_QUANTIZE)
		dst_info |= RK_RGA2_DST_NN_QUANTIZE_EN;
	if (pat_fmt) {
		src1_stride = pat_layout->yrgb_stride;
		dst_info |= FIELD_PREP(RK_RGA2_DST_SRC1_FORMAT,
				       pat_fmt->hw_format) |
			    FIELD_PREP(RK_RGA2_DST_SRC1_RB_SWAP,
				       pat_fmt->rb_swap) |
			    FIELD_PREP(RK_RGA2_DST_SRC1_ALPHA_SWAP,
				       pat_fmt->alpha_swap);
		if (feature == RK_RGA2_FEATURE_ALPHA_BITMAP)
			dst_info |= RK_RGA2_DST_SRC1_A1555_ALPHA_EN;
	}

	rk_rga_cmd_write(job, RK_RGA2_DST_INFO_OFFSET, dst_info);
	rk_rga_cmd_write(job, RK_RGA2_DST_BASE0_OFFSET, lower_32_bits(y_addr));
	if (dst_fmt->planar_420 && !dst_fmt->uv_swap) {
		rk_rga_cmd_write(job, RK_RGA2_DST_BASE1_OFFSET,
				 lower_32_bits(v_addr));
		rk_rga_cmd_write(job, RK_RGA2_DST_BASE2_OFFSET,
				 lower_32_bits(u_addr));
	} else {
		rk_rga_cmd_write(job, RK_RGA2_DST_BASE1_OFFSET,
				 lower_32_bits(u_addr));
		rk_rga_cmd_write(job, RK_RGA2_DST_BASE2_OFFSET,
				 lower_32_bits(v_addr));
	}
	rk_rga_cmd_write(job, RK_RGA2_DST_VIR_INFO_OFFSET,
			 (layout->yrgb_stride >> 2) | ((src1_stride >> 2) << 16));
	rk_rga_cmd_write(job, RK_RGA2_DST_ACT_INFO_OFFSET,
			 ((u32)dst->act_w - 1) |
			 (((u32)dst->act_h - 1) << 16));
	if (dst_fmt->y4_lut) {
		rk_rga_cmd_write(job, RK_RGA2_DST_Y4MAP_LUT0_OFFSET,
				 (u16)task->gr_color.gr_x_r |
				 ((u32)(u16)task->gr_color.gr_x_g << 16));
		rk_rga_cmd_write(job, RK_RGA2_DST_Y4MAP_LUT1_OFFSET,
				 (u16)task->gr_color.gr_y_r |
				 ((u32)(u16)task->gr_color.gr_y_g << 16));
	}
}

VISIBLE_IF_KUNIT u32 rk_rga2_pack_nn_quantize(__s16 r, __s16 g, __s16 b)
{
	return ((u32)r & RK_RGA2_NN_QUANTIZE_MASK) |
	       (((u32)g & RK_RGA2_NN_QUANTIZE_MASK) << 10) |
	       (((u32)b & RK_RGA2_NN_QUANTIZE_MASK) << 20);
}

static void rk_rga2_emit_color_palette(struct rk_rga_job *job,
				       const struct rk_rga_plan *plan)
{
	const struct rga_req *task = &plan->req;
	const struct rk_rga2_palette_profile *profile =
		&plan->profile.rga2_palette;
	static const struct rk_rga_transform no_transform;
	u32 src_stride;
	u32 src_offset;
	u32 src_info;

	src_stride = profile->src_layout.yrgb_stride;
	src_offset = task->src.y_offset * src_stride +
		     (task->src.x_offset >> (3 - task->palette_mode));

	src_info = FIELD_PREP(RK_RGA2_SRC_FORMAT,
			      task->palette_mode | 0xc) |
		   FIELD_PREP(RK_RGA2_SRC_CP_ENDIAN,
			      task->endian_mode & 0x1);

	rk_rga_cmd_write(job, RK_RGA2_MODE_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				    RK_RGA_RENDER_COLOR_PALETTE) |
			 RK_RGA2_MODE_INTR_CF_E);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE0_OFFSET,
			 lower_32_bits(task->src.yrgb_addr + src_offset));
	rk_rga_cmd_write(job, RK_RGA2_SRC_INFO_OFFSET, src_info);
	rk_rga_cmd_write(job, RK_RGA2_SRC_VIR_INFO_OFFSET, src_stride >> 2);
	rk_rga_cmd_write(job, RK_RGA2_SRC_ACT_INFO_OFFSET,
			 ((u32)task->src.act_w - 1) |
			 (((u32)task->src.act_h - 1) << 16));
	rk_rga_cmd_write(job, RK_RGA2_SRC_FG_COLOR_OFFSET, task->fg_color);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BG_COLOR_OFFSET, task->bg_color);

	rk_rga2_emit_dst(job, task, &profile->dst_fmt, &profile->dst_layout,
			 NULL, NULL, RK_RGA2_FEATURE_NONE, &no_transform);
}

static void rk_rga2_emit_update_palette(struct rk_rga_job *job,
					const struct rk_rga_plan *plan)
{
	const struct rga_req *task = &plan->req;

	rk_rga_cmd_write(job, RK_RGA2_MODE_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				    RK_RGA2_HW_RENDER_UPDATE_PALETTE) |
			 RK_RGA2_MODE_INTR_CF_E);
	/* Validation pins the table to 16x16 at the pattern origin. */
	rk_rga_cmd_write(job, RK_RGA2_PAT_CON_OFFSET,
			 ((u32)task->pat.act_w - 1) |
			 (((u32)task->pat.act_h - 1) << 8));
	rk_rga_cmd_write(job, RK_RGA2_FADING_CTRL_OFFSET,
			 (u32)task->fading.g << 8);
	rk_rga_cmd_write(job, RK_RGA2_MASK_BASE_OFFSET,
			 lower_32_bits(task->pat.yrgb_addr));
}

static u32 rk_rga2_alpha_ctrl0(const struct rga_req *task)
{
	return FIELD_PREP(RK_RGA2_ALPHA_ROP_0, task->alpha_rop_flag) |
	       FIELD_PREP(RK_RGA2_ALPHA_ROP_SEL, task->alpha_rop_flag >> 1) |
	       FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, task->alpha_rop_mode);
}

/* The engine blends colour (M0) and alpha (M1) by the same rule here. */
static u32 rk_rga2_alpha_ctrl1(u32 src_color, u32 dst_factor, u32 src_factor,
			       u32 dst_blend, u32 src_blend)
{
	return FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_COLOR_M0,
			  RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_COLOR_M0, src_color) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_FACTOR_M0, dst_factor) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M0, src_factor) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M0, dst_blend) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M0, src_blend) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_ALPHA_M0,
			  RK_RGA2_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_M0,
			  RK_RGA2_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_FACTOR_M1, dst_factor) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M1, src_factor) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M1, dst_blend) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M1, src_blend) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_ALPHA_M1,
			  RK_RGA2_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_M1,
			  RK_RGA2_ALPHA_STRAIGHT);
}

VISIBLE_IF_KUNIT u32 rk_rga2_alpha_bitmap_ctrl1(void)
{
	return rk_rga2_alpha_ctrl1(RK_RGA2_ALPHA_NO_PRE_MULTIPLIED,
				   RK_RGA2_ALPHA_ONE,
				   RK_RGA2_ALPHA_OPPOSITE_INVERSE,
				   RK_RGA2_ALPHA_PER_PIXEL,
				   RK_RGA2_ALPHA_PER_PIXEL);
}

VISIBLE_IF_KUNIT u32 rk_rga2_osd_alpha_ctrl1(void)
{
	return rk_rga2_alpha_ctrl1(RK_RGA2_ALPHA_PRE_MULTIPLIED,
				   RK_RGA2_ALPHA_ONE,
				   RK_RGA2_ALPHA_OPPOSITE_INVERSE,
				   RK_RGA2_ALPHA_PER_PIXEL,
				   RK_RGA2_ALPHA_PER_PIXEL);
}

static void rk_rga2_emit_src1_base(struct rk_rga_job *job,
				   const struct rga_img_info_t *img,
				   const struct rk_rga2_format_info *fmt,
				   const struct rk_rga_img_layout *layout)
{
	u32 y_offset;
	u32 uv_offset;

	rk_rga2_image_offsets(img, fmt, layout, &y_offset, &uv_offset);
	rk_rga_cmd_write(job, RK_RGA2_SRC_BASE3_OFFSET,
			 lower_32_bits(img->yrgb_addr + y_offset));
}

static void
rk_rga2_emit_color_key(struct rk_rga_job *job,
		       const struct rga_req *task)
{
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
			 rk_rga2_alpha_ctrl0(task));
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET,
			 rk_rga2_alpha_ctrl1(RK_RGA2_ALPHA_NO_PRE_MULTIPLIED,
					     RK_RGA2_ALPHA_ZERO,
					     RK_RGA2_ALPHA_ONE,
					     RK_RGA2_ALPHA_PER_PIXEL,
					     RK_RGA2_ALPHA_PER_PIXEL));
}

static void rk_rga2_emit_alpha_bitmap(struct rk_rga_job *job,
				      const struct rga_req *task,
				      const struct rk_rga2_format_info *pat_fmt,
				      const struct rk_rga_img_layout *pat_layout)
{
	rk_rga2_emit_src1_base(job, &task->pat, pat_fmt, pat_layout);

	rk_rga_cmd_write(job, RK_RGA2_SRC_BG_COLOR_OFFSET,
			 (u32)task->rgba5551_alpha.alpha0 << 24);
	rk_rga_cmd_write(job, RK_RGA2_SRC_FG_COLOR_OFFSET,
			 (u32)task->rgba5551_alpha.alpha1 << 24);
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
			 rk_rga2_alpha_ctrl0(task));
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET,
			 rk_rga2_alpha_bitmap_ctrl1());
}

static void rk_rga2_emit_osd(struct rk_rga_job *job,
			     const struct rga_req *task,
			     const struct rk_rga2_format_info *pat_fmt,
			     const struct rk_rga_img_layout *pat_layout)
{
	const struct rga_osd_mode_ctrl *mode = &task->osd_info.mode_ctrl;
	const struct rga_osd_invert_factor *cal = &task->osd_info.cal_factor;
	u32 fix_width = mode->block_fix_width / 2 - 1;
	u32 ctrl0;
	u32 ctrl1;

	rk_rga2_emit_src1_base(job, &task->pat, pat_fmt, pat_layout);

	ctrl0 = FIELD_PREP(RK_RGA2_OSD_CTRL0_MODE, mode->mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_DIRECTION,
			   mode->direction_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_WIDTH_MODE,
			   mode->width_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_BLOCK_COUNT,
			   mode->block_num - 1) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_FLAGS_INDEX,
			   mode->flags_index) |
		FIELD_PREP(RK_RGA2_OSD_CTRL0_FIX_WIDTH, fix_width);
	ctrl1 = FIELD_PREP(RK_RGA2_OSD_CTRL1_COLOR_MODE,
			   mode->color_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_FLAGS_MODE,
			   mode->invert_flags_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_DEFAULT_COLOR,
			   mode->default_color_sel) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_MODE,
			   mode->invert_mode) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_THRESH,
			   mode->invert_thresh) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_A,
			   mode->invert_enable) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_Y,
			   mode->invert_enable >> 1) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_C,
			   mode->invert_enable >> 2) |
		FIELD_PREP(RK_RGA2_OSD_CTRL1_UNFIX_INDEX,
			   mode->unfix_index);

	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
			 rk_rga2_alpha_ctrl0(task));
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET,
			 rk_rga2_osd_alpha_ctrl1());
	rk_rga_cmd_write(job, RK_RGA2_OSD_CTRL0_OFFSET, ctrl0);
	rk_rga_cmd_write(job, RK_RGA2_OSD_CTRL1_OFFSET, ctrl1);
	rk_rga_cmd_write(job, RK_RGA2_OSD_INVERSION_CAL0_OFFSET,
			 ((u32)cal->crb_max << 24) |
			 ((u32)cal->crb_min << 16) |
			 ((u32)cal->yg_max << 8) |
			 cal->yg_min);
	rk_rga_cmd_write(job, RK_RGA2_OSD_INVERSION_CAL1_OFFSET,
			 ((u32)cal->alpha_max << 8) | cal->alpha_min);
	rk_rga_cmd_write(job, RK_RGA2_OSD_LAST_FLAGS0_OFFSET,
			 task->osd_info.last_flags0);
	rk_rga_cmd_write(job, RK_RGA2_OSD_LAST_FLAGS1_OFFSET,
			 task->osd_info.last_flags1);

	if (mode->color_mode) {
		u32 color0 = task->osd_info.bpp2_info.color0.value & 0xffffff;
		u32 color1 = task->osd_info.bpp2_info.color1.value & 0xffffff;

		rk_rga_cmd_write(job, RK_RGA2_OSD_COLOR0_OFFSET, color0);
		rk_rga_cmd_write(job, RK_RGA2_OSD_COLOR1_OFFSET, color1);
	}
}

static void rk_rga2_emit_simple_bitblt(struct rk_rga_job *job,
				       const struct rk_rga_plan *plan)
{
	const struct rga_req *task = &plan->req;
	const struct rk_rga2_bitblt_profile *profile =
		&plan->profile.rga2_bitblt;
	bool uses_pat;

	rk_rga_cmd_write(job, RK_RGA2_MODE_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				    RK_RGA_RENDER_BITBLT) |
			 FIELD_PREP(RK_RGA2_MODE_BITBLT_MODE,
				    !!task->bsfilter_flag) |
			 /*
			  * BSP rga2_reg_info.c derives alpha_zero_key from
			  * alpha_rop_mode >> 4; librga's imcolorkey sets it
			  * through NormalRgaSetSrcTransModeInfo(zero_mode_en).
			  * Every other accepted RGA2 profile pins
			  * alpha_rop_mode to 0 or 1, so this is a no-op
			  * outside the color-key path.
			  */
			 FIELD_PREP(RK_RGA2_MODE_ALPHA_ZERO_KEY,
				    (task->alpha_rop_mode >> 4) & 0x1) |
			 RK_RGA2_MODE_INTR_CF_E |
			 FIELD_PREP(RK_RGA2_MODE_OSD_EN, profile->feature ==
				    RK_RGA2_FEATURE_OSD) |
			 FIELD_PREP(RK_RGA2_MODE_MOSAIC_EN, profile->feature ==
				    RK_RGA2_FEATURE_MOSAIC) |
			 FIELD_PREP(RK_RGA2_MODE_SRC_GAUSS_EN, profile->feature ==
				    RK_RGA2_FEATURE_GAUSS));

	rk_rga2_emit_src(job, task, profile);
	uses_pat = profile->feature == RK_RGA2_FEATURE_ALPHA_BITMAP ||
		   profile->feature == RK_RGA2_FEATURE_OSD;
	rk_rga2_emit_dst(job, task, &profile->dst_fmt, &profile->dst_layout,
			 uses_pat ? &profile->pat_fmt : NULL,
			 &profile->pat_layout, profile->feature,
			 &profile->transform);

	switch (profile->feature) {
	case RK_RGA2_FEATURE_ALPHA_BITMAP:
		rk_rga2_emit_alpha_bitmap(job, task, &profile->pat_fmt,
					  &profile->pat_layout);
		break;
	case RK_RGA2_FEATURE_OSD:
		rk_rga2_emit_osd(job, task, &profile->pat_fmt,
				 &profile->pat_layout);
		break;
	case RK_RGA2_FEATURE_COLOR_KEY:
		rk_rga2_emit_color_key(job, task);
		break;
	case RK_RGA2_FEATURE_ROP:
		rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
				 rk_rga2_alpha_ctrl0(task) |
				 FIELD_PREP(RK_RGA2_ALPHA_ROP_ENDIAN,
					    (task->endian_mode >> 1) & 0x1));
		rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET, 0);
		rk_rga_cmd_write(job, RK_RGA2_ROP_CTRL0_OFFSET,
				 rk_rga2_rop_ctrl(task->rop_code));
		rk_rga_cmd_write(job, RK_RGA2_ROP_CTRL1_OFFSET, 0);
		break;
	case RK_RGA2_FEATURE_GAUSS:
		/*
		 * The vendor defaults the gauss path's source global alpha to
		 * opaque when the caller does not enable a global alpha, so
		 * an unset flag cannot zero the blurred output's alpha.
		 */
		rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET,
				 FIELD_PREP(RK_RGA2_ALPHA_SRC_GLOBAL,
					    task->feature.global_alpha_en ?
					    task->fg_global_alpha : 0xff));
		rk_rga_cmd_write(job, RK_RGA2_GAUSS_COE_OFFSET,
				 job->gauss_coeffs[job->current_task]);
		break;
	case RK_RGA2_FEATURE_QUANTIZE:
		rk_rga_cmd_write(job, RK_RGA2_DST_QUANTIZE_SCALE_OFFSET,
			rk_rga2_pack_nn_quantize(task->gr_color.gr_x_r,
						 task->gr_color.gr_x_g,
						 task->gr_color.gr_x_b));
		rk_rga_cmd_write(job, RK_RGA2_DST_QUANTIZE_OFFSET_OFFSET,
			rk_rga2_pack_nn_quantize(task->gr_color.gr_y_r,
						 task->gr_color.gr_y_g,
						 task->gr_color.gr_y_b));
		break;
	case RK_RGA2_FEATURE_MOSAIC:
		rk_rga_cmd_write(job, RK_RGA2_MOSAIC_MODE_OFFSET,
				 task->mosaic_info.mode & 0x7);
		break;
	case RK_RGA2_FEATURE_NONE:
		break;
	}
}

static u32 rk_rga2_pack_gr(__s16 x, __s16 y)
{
	return (u16)x | ((u32)(u16)y << 16);
}

static void rk_rga2_emit_color_fill(struct rk_rga_job *job,
				    const struct rk_rga_plan *plan)
{
	const struct rga_req *task = &plan->req;
	const struct rk_rga2_fill_profile *profile =
		&plan->profile.rga2_fill;
	static const struct rk_rga_transform no_transform;
	u32 mode;

	mode = FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
			  RK_RGA_RENDER_COLOR_FILL) |
	       RK_RGA2_MODE_INTR_CF_E;

	rk_rga_cmd_write(job, RK_RGA2_MODE_CTRL_OFFSET, mode);
	rk_rga_cmd_write(job, RK_RGA2_SRC_FG_COLOR_OFFSET, task->fg_color);
	rk_rga_cmd_write(job, RK_RGA2_CF_GR_A_OFFSET,
			 rk_rga2_pack_gr(task->gr_color.gr_x_a,
					 task->gr_color.gr_y_a));
	rk_rga_cmd_write(job, RK_RGA2_CF_GR_B_OFFSET,
			 rk_rga2_pack_gr(task->gr_color.gr_x_b,
					 task->gr_color.gr_y_b));
	rk_rga_cmd_write(job, RK_RGA2_CF_GR_G_OFFSET,
			 rk_rga2_pack_gr(task->gr_color.gr_x_g,
					 task->gr_color.gr_y_g));
	rk_rga_cmd_write(job, RK_RGA2_CF_GR_R_OFFSET,
			 rk_rga2_pack_gr(task->gr_color.gr_x_r,
					 task->gr_color.gr_y_r));

	rk_rga2_emit_dst(job, task, &profile->dst_fmt, &profile->dst_layout,
			 NULL, NULL, RK_RGA2_FEATURE_NONE, &no_transform);

	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL0_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA2_ALPHA_CTRL1_OFFSET, 0);
}

VISIBLE_IF_KUNIT void rk_rga2_emit_mmu(struct rk_rga_job *job,
				       const struct rk_rga_plan *plan)
{
	struct rk_rga_run *run = rk_rga_job_run(job);
	struct rk_rga2_mmu_table *src0;
	struct rk_rga2_mmu_table *src1;
	struct rk_rga2_mmu_table *dst;
	struct rk_rga2_mmu_table *els;
	u32 ctrl = 0;

	if (!run->mem.rga2_mmu)
		return;
	src0 = &run->mem.rga2_mmu[RK_RGA2_MMU_SRC0];
	src1 = &run->mem.rga2_mmu[RK_RGA2_MMU_SRC1];
	dst = &run->mem.rga2_mmu[RK_RGA2_MMU_DST];
	els = &run->mem.rga2_mmu[RK_RGA2_MMU_ELS];

	/* RGA2 alpha mode reads destination through the src1 MMU channel. */
	if (dst->vaddr && (plan->req.alpha_rop_flag & BIT(0)) &&
	    !plan->req.bsfilter_flag)
		src1 = dst;

	if (src0->vaddr)
		ctrl |= BIT(0);
	if (src1->vaddr)
		ctrl |= BIT(4);
	if (dst->vaddr)
		ctrl |= BIT(8);
	if (els->vaddr)
		ctrl |= BIT(12);

	/* Publish coherent page-table writes before the command can be queued. */
	dma_wmb();
	rk_rga_cmd_write(job, RK_RGA2_MMU_CTRL1_OFFSET, ctrl);
	rk_rga_cmd_write(job, RK_RGA2_MMU_SRC_BASE_OFFSET,
			 src0->vaddr ? lower_32_bits(src0->dma) >> 4 : 0);
	rk_rga_cmd_write(job, RK_RGA2_MMU_SRC1_BASE_OFFSET,
			 src1->vaddr ? lower_32_bits(src1->dma) >> 4 : 0);
	rk_rga_cmd_write(job, RK_RGA2_MMU_DST_BASE_OFFSET,
			 dst->vaddr ? lower_32_bits(dst->dma) >> 4 : 0);
	rk_rga_cmd_write(job, RK_RGA2_MMU_ELS_BASE_OFFSET,
			 els->vaddr ? lower_32_bits(els->dma) >> 4 : 0);
}

void rk_rga2_emit(struct rk_rga_job *job, const struct rk_rga_plan *plan)
{
	switch (plan->req.render_mode) {
	case RK_RGA_RENDER_BITBLT:
		rk_rga2_emit_simple_bitblt(job, plan);
		break;
	case RK_RGA_RENDER_COLOR_FILL:
		rk_rga2_emit_color_fill(job, plan);
		break;
	case RK_RGA_RENDER_COLOR_PALETTE:
		rk_rga2_emit_color_palette(job, plan);
		break;
	default:
		rk_rga2_emit_update_palette(job, plan);
	}
	rk_rga2_emit_mmu(job, plan);
}
