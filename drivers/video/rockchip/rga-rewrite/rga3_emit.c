// SPDX-License-Identifier: GPL-2.0-only
/*
 * The command words of RGA3.
 *
 * Writes only to the run's command buffer.  Cannot fail: rga3_validate.c has
 * refused what has no encoding here.
 */

#include "rga_drv.h"
#include "rga3_regs.h"

static u32 rk_rga3_pack_pair(u32 low, u32 high)
{
	return low | (high << 16);
}

/*
 * Stride registers, in words.  Validation has pinned raster and tile rows to 16
 * bytes; only the FBC header row is rounded here.
 */
static void rk_rga3_strides(const struct rga_img_info_t *img,
			    const struct rk_rga3_format_info *fmt, u32 mode,
			    u32 *stride, u32 *uv_stride)
{
	u32 row = (u32)img->vir_w * fmt->pixel_width;

	if (mode == 1)
		row = ALIGN((u32)img->vir_w, 16);
	else if (mode == 2)
		row *= 8;	/* one row of 8x8 blocks */

	*stride = row >> 2;
	/* A 4:2:0 chroma block row covers half the lines. */
	*uv_stride = mode == 2 && fmt->yuv420_sp ? *stride / 2 : *stride;
}

static void rk_rga3_scale_axis(u32 src, u32 dst, u32 *factor, bool *up,
			       bool *bypass)
{
	u64 scaled;

	if (src == dst) {
		*factor = 0;
		*up = false;
		*bypass = true;
		return;
	}

	*bypass = false;
	if (src < dst) {
		u64 rem;

		scaled = (u64)RK_RGA3_FACTOR_MAX * (src - 1);
		*factor = div64_u64_rem(scaled, dst - 1, &rem);
		if (!rem)
			(*factor)--;
		*up = true;
	} else {
		scaled = (u64)RK_RGA3_FACTOR_MAX * (dst - 1);
		*factor = div_u64(scaled, src - 1) + 1;
		*up = false;
	}
}

static u32 rk_rga3_y2r_mode(u8 yuv2rgb_mode)
{
	switch (yuv2rgb_mode) {
	case 1:
		return 0;
	case 2:
		return 2;
	case 3:
		return 1;
	default:
		return 0;
	}
}

static u32 rk_rga3_r2y_mode(u8 yuv2rgb_mode)
{
	switch (yuv2rgb_mode >> 2) {
	case 2:
		return 0;
	case 1:
		return 2;
	case 3:
		return 1;
	default:
		return 0;
	}
}

/*
 * WIN0 reads the only or the bottom layer, WIN1 the top one.  A window without
 * a @transform is a bottom layer and is never scaled.
 */
static void rk_rga3_emit_read_window(struct rk_rga_job *job,
				     const struct rga_req *task, u32 base,
				     const struct rga_img_info_t *img,
				     const struct rk_rga3_format_info *rd_fmt,
				     const struct rk_rga3_format_info *dst_fmt,
				     u32 rd_mode,
				     const struct rk_rga_transform *transform)
{
	static const struct rk_rga_transform no_transform;
	u32 dst_w = transform ? task->dst.act_w : img->act_w;
	u32 dst_h = transform ? task->dst.act_h : img->act_h;
	u32 hw_src_w = img->act_w;
	u32 hw_src_h = img->act_h;
	u32 x_factor;
	u32 y_factor;
	u32 stride;
	u32 uv_stride;
	u32 src_size;
	u32 act_off;
	u32 act_size;
	u32 dst_size;
	u32 width;
	u32 height;
	u32 reg = 0;
	bool x_up;
	bool y_up;
	bool x_bypass;
	bool y_bypass;

	if (!transform)
		transform = &no_transform;
	if (transform->rot_90)
		swap(hw_src_w, hw_src_h);

	rk_rga3_scale_axis(hw_src_w, dst_w, &x_factor, &x_up, &x_bypass);
	rk_rga3_scale_axis(hw_src_h, dst_h, &y_factor, &y_up, &y_bypass);
	rk_rga3_strides(img, rd_fmt, rd_mode, &stride, &uv_stride);

	width = img->act_w + img->x_offset;
	height = img->act_h + img->y_offset;
	if (base == RK_RGA3_WIN0_RD_CTRL_OFFSET || rd_mode == 1) {
		width = ALIGN(width, 16);
		height = ALIGN(height, 16);
	}

	src_size = rk_rga3_pack_pair(width, height);
	act_off = rk_rga3_pack_pair(img->x_offset, img->y_offset);
	act_size = rk_rga3_pack_pair(img->act_w, img->act_h);
	dst_size = rk_rga3_pack_pair(dst_w, dst_h);

	reg = RK_RGA3_WIN0_ENABLE |
	      FIELD_PREP(RK_RGA3_WIN0_RD_MODE, rd_mode) |
	      FIELD_PREP(RK_RGA3_WIN0_PIC_FORMAT, rd_fmt->pic_format) |
	      FIELD_PREP(RK_RGA3_WIN0_RD_FORMAT, rd_fmt->bus_format) |
	      FIELD_PREP(RK_RGA3_WIN0_PIX_SWAP, rd_fmt->pix_swap) |
	      FIELD_PREP(RK_RGA3_WIN0_YC_SWAP, rd_fmt->yc_swap) |
	      FIELD_PREP(RK_RGA3_WIN0_ROT, transform->rot_90) |
	      FIELD_PREP(RK_RGA3_WIN0_XMIRROR, transform->x_mirror) |
	      FIELD_PREP(RK_RGA3_WIN0_YMIRROR, transform->y_mirror) |
	      FIELD_PREP(RK_RGA3_WIN0_HOR_BY, x_bypass) |
	      FIELD_PREP(RK_RGA3_WIN0_HOR_UP, x_up) |
	      FIELD_PREP(RK_RGA3_WIN0_VER_BY, y_bypass) |
	      FIELD_PREP(RK_RGA3_WIN0_VER_UP, y_up);

	if (rd_fmt->yuv10) {
		if (rd_mode == 1 || rk_rga_img_yuv10_compact(img))
			reg |= RK_RGA3_WIN0_YUV10_COMPACT;
		if (rd_mode == 0 && img->is_10b_endian)
			reg |= RK_RGA3_WIN0_ENDIAN_MODE;
	}

	if (rd_fmt->rgb && dst_fmt->yuv)
		reg |= RK_RGA3_WIN0_R2Y_EN |
		       FIELD_PREP(RK_RGA3_WIN0_CSC_MODE,
				  rk_rga3_r2y_mode(task->yuv2rgb_mode));
	else if (rd_fmt->yuv && dst_fmt->rgb)
		reg |= RK_RGA3_WIN0_Y2R_EN |
		       FIELD_PREP(RK_RGA3_WIN0_CSC_MODE,
				  rk_rga3_y2r_mode(task->yuv2rgb_mode));

	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_RD_CTRL_OFFSET, reg);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_Y_BASE_OFFSET,
			 lower_32_bits(img->yrgb_addr));
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_U_BASE_OFFSET,
			 lower_32_bits(img->uv_addr));
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_V_BASE_OFFSET,
			 lower_32_bits(img->v_addr));
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_VIR_STRIDE_OFFSET,
			 stride);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_SRC_SIZE_OFFSET,
			 src_size);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_ACT_OFF_OFFSET,
			 act_off);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_ACT_SIZE_OFFSET,
			 act_size);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_DST_SIZE_OFFSET,
			 dst_size);
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_SCL_FAC_OFFSET,
			 x_factor | (y_factor << 16));
	rk_rga_cmd_write(job, base + RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET,
			 uv_stride);
}

/*
 * The write base is the surface's: the engine has no usable write offset, so a
 * destination window that does not start at the origin is placed by the overlay
 * unit instead (see overlap_copy).
 */
static void rk_rga3_emit_wr(struct rk_rga_job *job,
			    const struct rga_req *task,
			    const struct rk_rga3_format_info *dst_fmt,
			    u32 wr_mode)
{
	__u64 y_addr = task->dst.yrgb_addr;
	__u64 u_addr = task->dst.uv_addr;
	__u64 v_addr = task->dst.v_addr;
	u32 stride = 0;
	u32 uv_stride = 0;
	u32 reg;
	u8 pix_swap = dst_fmt->pix_swap;

	if (wr_mode == 1) {
		/* Validation has refused every format this could fail for. */
		rk_rga_fbc_strides(&task->dst, &stride, &uv_stride);
		u_addr += stride * ALIGN((u32)task->dst.vir_h, 16) >> 2;

		switch (task->dst.format) {
		case RK_RGA_FORMAT_RGBA_8888:
		case RK_RGA_FORMAT_RGBX_8888:
			pix_swap = 0;
			break;
		case RK_RGA_FORMAT_BGRA_8888:
		case RK_RGA_FORMAT_BGRX_8888:
			pix_swap = 1;
			break;
		default:
			break;
		}
	} else {
		rk_rga3_strides(&task->dst, dst_fmt, wr_mode, &stride,
				&uv_stride);
	}

	reg = FIELD_PREP(RK_RGA3_WR_MODE, wr_mode) |
	      RK_RGA3_WR_FBCE_SPARSE_EN |
	      FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, dst_fmt->pic_format) |
	      FIELD_PREP(RK_RGA3_WR_FORMAT, dst_fmt->bus_format) |
	      FIELD_PREP(RK_RGA3_WR_PIX_SWAP, pix_swap) |
	      FIELD_PREP(RK_RGA3_WR_OUTSTANDING_MAX, 0xf) |
	      FIELD_PREP(RK_RGA3_WR_YC_SWAP, dst_fmt->yc_swap);

	if (dst_fmt->yuv10) {
		if (wr_mode == 1 || rk_rga_img_yuv10_compact(&task->dst))
			reg |= RK_RGA3_WR_YUV10_COMPACT;
		if (wr_mode == 0 && task->dst.is_10b_endian)
			reg |= RK_RGA3_WR_ENDIAN_MODE;
	}

	rk_rga_cmd_write(job, RK_RGA3_WR_CTRL_OFFSET, reg);
	rk_rga_cmd_write(job, RK_RGA3_WR_FBCE_CTRL_OFFSET, 0);
	rk_rga_cmd_write(job, RK_RGA3_WR_VIR_STRIDE_OFFSET, stride);
	rk_rga_cmd_write(job, RK_RGA3_WR_PL_VIR_STRIDE_OFFSET, uv_stride);
	rk_rga_cmd_write(job, RK_RGA3_WR_Y_BASE_OFFSET,
			 lower_32_bits(y_addr));
	rk_rga_cmd_write(job, RK_RGA3_WR_U_BASE_OFFSET,
			 lower_32_bits(u_addr));
	rk_rga_cmd_write(job, RK_RGA3_WR_V_BASE_OFFSET,
			 lower_32_bits(v_addr));
}

static u32 rk_rga3_alpha_global_ctrl(void)
{
	return FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
}

static u32 rk_rga3_alpha_pass_ctrl(void)
{
	return FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			  RK_RGA3_ALPHA_PER_PIXEL) |
	       FIELD_PREP(RK_RGA3_ALPHA_CAL_MODE,
			  RK_RGA3_ALPHA_NO_SATURATION);
}

static u32 rk_rga3_alpha_blend_mode(bool pixel_alpha, bool global_alpha)
{
	if (!pixel_alpha)
		return RK_RGA3_ALPHA_GLOBAL_BLEND;
	return global_alpha ? RK_RGA3_ALPHA_PER_PIXEL_GLOBAL :
			      RK_RGA3_ALPHA_PER_PIXEL;
}

static u32 rk_rga3_alpha_color_ctrl(bool pixel_alpha, bool global_alpha_en,
				    u8 global_alpha, bool pre_multiplied,
				    u32 factor)
{
	return FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			  pre_multiplied ? RK_RGA3_ALPHA_PRE_MULTIPLIED :
					   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
	       FIELD_PREP(RK_RGA3_ALPHA_MODE, RK_RGA3_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			  rk_rga3_alpha_blend_mode(pixel_alpha,
						   global_alpha_en)) |
	       FIELD_PREP(RK_RGA3_ALPHA_CAL_MODE,
			  RK_RGA3_ALPHA_SATURATION) |
	       FIELD_PREP(RK_RGA3_ALPHA_FACTOR, factor) |
	       FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, global_alpha);
}

static u32 rk_rga3_alpha_factor_ctrl(bool pixel_alpha, bool global_alpha_en,
				     u32 factor)
{
	return FIELD_PREP(RK_RGA3_ALPHA_MODE, RK_RGA3_ALPHA_STRAIGHT) |
	       FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			  rk_rga3_alpha_blend_mode(pixel_alpha,
						   global_alpha_en)) |
	       FIELD_PREP(RK_RGA3_ALPHA_CAL_MODE,
			  RK_RGA3_ALPHA_SATURATION) |
	       FIELD_PREP(RK_RGA3_ALPHA_FACTOR, factor);
}

static u32 rk_rga3_color_key_8_to_10(u32 color)
{
	return ((color & 0xff) << 22) |
	       (((color >> 8) & 0xff) << 2) |
	       (((color >> 16) & 0xff) << 12);
}

static void rk_rga3_emit_alpha_overlap(struct rk_rga_job *job,
				       const struct rga_req *task,
				       const struct rk_rga3_bitblt_profile *profile)
{
	bool fg_global_en = false;
	bool bg_global_en = false;
	bool pre_multiplied = !(task->alpha_rop_flag & BIT(9));
	u8 fg_global = 0xff;
	u8 bg_global = 0xff;
	u32 top_factor = rk_rga3_alpha_factors[task->PD_mode].top;
	u32 bottom_factor = rk_rga3_alpha_factors[task->PD_mode].bottom;
	u32 top_ctrl;
	u32 bottom_ctrl;
	u32 top_alpha;
	u32 bottom_alpha;
	u32 ovlp_off;
	u32 reg;

	if (task->feature.global_alpha_en) {
		if (task->fg_global_alpha < 0xff) {
			fg_global_en = true;
			fg_global = task->fg_global_alpha;
		} else if (!profile->src_fmt.alpha) {
			fg_global_en = true;
		}

		if (task->bg_global_alpha < 0xff) {
			bg_global_en = true;
			bg_global = task->bg_global_alpha;
		} else if (!profile->bg_fmt.alpha) {
			bg_global_en = true;
		}
	}

	top_ctrl = rk_rga3_alpha_color_ctrl(profile->src_fmt.alpha,
					    fg_global_en, fg_global,
					    pre_multiplied, top_factor);
	bottom_ctrl = rk_rga3_alpha_color_ctrl(profile->bg_fmt.alpha,
					       bg_global_en, bg_global,
					       pre_multiplied,
					       bottom_factor);
	top_alpha = rk_rga3_alpha_factor_ctrl(profile->src_fmt.alpha,
					      fg_global_en, top_factor);
	bottom_alpha = rk_rga3_alpha_factor_ctrl(profile->bg_fmt.alpha,
						 bg_global_en,
						 bottom_factor);

	ovlp_off = rk_rga3_pack_pair(task->dst.x_offset, task->dst.y_offset);

	reg = FIELD_PREP(RK_RGA3_OVLP_MODE, !profile->pattern_blend) |
	      RK_RGA3_OVLP_TOP_ALPHA_EN;
	if (profile->dst_fmt.yuv)
		reg |= RK_RGA3_OVLP_FIELD;
	if (profile->color_key)
		reg |= FIELD_PREP(RK_RGA3_OVLP_TOP_KEY_EN, 1);

	rk_rga_cmd_write(job, RK_RGA3_OVLP_CTRL_OFFSET, reg);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_OFF_OFFSET, ovlp_off);
	if (profile->color_key) {
		rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_KEY_MIN_OFFSET,
				 rk_rga3_color_key_8_to_10(task->color_key_min));
		rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_KEY_MAX_OFFSET,
				 rk_rga3_color_key_8_to_10(task->color_key_max));
	}
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_CTRL_OFFSET, top_ctrl);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_CTRL_OFFSET, bottom_ctrl);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_ALPHA_OFFSET, top_alpha);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_ALPHA_OFFSET, bottom_alpha);
}

/*
 * A copy keeps the source's alpha when both sides have one and writes opaque
 * otherwise.  The source is the bottom layer, or the top one when the overlay
 * unit places it (see overlap_copy).
 */
static void rk_rga3_emit_copy_overlap(struct rk_rga_job *job,
				      const struct rga_req *task,
				      const struct rk_rga3_bitblt_profile *profile)
{
	bool keep_alpha = profile->src_fmt.alpha && profile->dst_fmt.alpha;
	u32 ctrl = keep_alpha ? 0 : rk_rga3_alpha_global_ctrl();
	u32 alpha = keep_alpha ? rk_rga3_alpha_pass_ctrl() : 0;
	bool on_top = profile->overlap_copy;

	rk_rga_cmd_write(job, RK_RGA3_OVLP_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA3_OVLP_MODE, on_top) |
			 (profile->dst_fmt.yuv ? RK_RGA3_OVLP_FIELD : 0));
	rk_rga_cmd_write(job, RK_RGA3_OVLP_OFF_OFFSET,
			 task->dst.x_offset | ((u32)task->dst.y_offset << 16));
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_CTRL_OFFSET, on_top ? ctrl : 0);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_CTRL_OFFSET, on_top ? 0 : ctrl);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_TOP_ALPHA_OFFSET, on_top ? alpha : 0);
	rk_rga_cmd_write(job, RK_RGA3_OVLP_BOT_ALPHA_OFFSET,
			 on_top ? rk_rga3_alpha_pass_ctrl() : alpha);
}

static void rk_rga3_emit_two_layers(struct rk_rga_job *job,
				    const struct rga_req *task,
				    const struct rk_rga3_bitblt_profile *profile)
{
	struct rga_img_info_t bg = profile->pattern_blend ? task->pat :
							    task->dst;

	if (profile->pattern_blend) {
		/* See rk_rga3_choose_blend_layers(). */
		bg.x_offset -= task->dst.x_offset;
		bg.y_offset -= task->dst.y_offset;
		bg.act_w += task->dst.x_offset;
		bg.act_h += task->dst.y_offset;
	}

	rk_rga3_emit_read_window(job, task, RK_RGA3_WIN0_RD_CTRL_OFFSET, &bg,
				 &profile->bg_fmt, &profile->dst_fmt,
				 profile->bg_mode, NULL);

	rk_rga3_emit_read_window(job, task, RK_RGA3_WIN1_RD_CTRL_OFFSET,
				 &task->src, &profile->src_fmt,
				 &profile->dst_fmt, profile->src_mode,
				 &profile->transform);
}

void rk_rga3_emit(struct rk_rga_job *job, const struct rk_rga_plan *plan)
{
	const struct rga_req *task = &plan->req;
	const struct rk_rga3_bitblt_profile *profile =
		&plan->profile.rga3_bitblt;

	if (profile->alpha_blend || profile->overlap_copy)
		rk_rga3_emit_two_layers(job, task, profile);
	else
		rk_rga3_emit_read_window(job, task, RK_RGA3_WIN0_RD_CTRL_OFFSET,
					 &task->src, &profile->src_fmt,
					 &profile->dst_fmt, profile->src_mode,
					 &profile->transform);

	if (profile->alpha_blend)
		rk_rga3_emit_alpha_overlap(job, task, profile);
	else
		rk_rga3_emit_copy_overlap(job, task, profile);

	rk_rga3_emit_wr(job, task, &profile->dst_fmt, profile->dst_mode);
}
