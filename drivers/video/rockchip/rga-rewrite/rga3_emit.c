// SPDX-License-Identifier: GPL-2.0-only
/*
 * The command words of RGA3.
 *
 * Pure functions from a plan to words.  Cannot fail: rga3_validate.c has refused
 * what has no encoding here.
 */

#include "rga_drv.h"
#include "rga3_regs.h"

static u32 rk_rga3_pack_pair(u32 low, u32 high)
{
	return low | (high << 16);
}

/* RGA3 has no planar formats. */
static u32 rk_rga3_bus_format(const struct rk_rga3_format *fmt)
{
	return fmt->info->chroma ? RK_RGA3_BUS_SEMIPLANAR : RK_RGA3_BUS_PACKED;
}

/* The control bits for the colour conversion of a layer, if it needs one. */
static u32 rk_rga3_csc(const struct rga_req *task,
		       const struct rk_rga3_image *layer,
		       const struct rk_rga3_image *dst)
{
	u32 mode = RK_RGA3_CSC_BT601_LIMITED;

	if (rk_rga3_is_yuv(layer) == rk_rga3_is_yuv(dst))
		return 0;

	/* librga numbers the matrices of the two directions differently. */
	if (rk_rga3_is_yuv(dst)) {
		if (task->yuv2rgb_mode >> 2 == 1)
			mode = RK_RGA3_CSC_BT601_FULL;
		else if (task->yuv2rgb_mode >> 2 == 3)
			mode = RK_RGA3_CSC_BT709_LIMITED;
		return RK_RGA3_WIN0_R2Y_EN |
		       FIELD_PREP(RK_RGA3_WIN0_CSC_MODE, mode);
	}
	if (task->yuv2rgb_mode == 2)
		mode = RK_RGA3_CSC_BT601_FULL;
	else if (task->yuv2rgb_mode == 3)
		mode = RK_RGA3_CSC_BT709_LIMITED;

	return RK_RGA3_WIN0_Y2R_EN | FIELD_PREP(RK_RGA3_WIN0_CSC_MODE, mode);
}

/*
 * What a read window fetches.  @scaler has the control bits for what happens to
 * it next, turn and scale.
 */
static void rk_rga3_emit_layer(u32 *cmd, u32 win, const struct rga_req *task,
			       const struct rga_img_info_t *img,
			       const struct rk_rga3_image *layer,
			       const struct rk_rga3_image *dst, u32 scaler)
{
	const struct rk_rga3_format *fmt = &layer->fmt;
	u32 width = img->x_offset + img->act_w;
	u32 height = img->y_offset + img->act_h;
	u32 ctrl;

	if (win == RK_RGA3_WIN0_RD_CTRL_OFFSET ||
	    layer->mode == RK_RGA3_MODE_FBC) {
		width = ALIGN(width, 16);
		height = ALIGN(height, 16);
	}

	ctrl = RK_RGA3_WIN0_ENABLE | scaler | rk_rga3_csc(task, layer, dst) |
	       FIELD_PREP(RK_RGA3_WIN0_RD_MODE, layer->mode) |
	       FIELD_PREP(RK_RGA3_WIN0_PIC_FORMAT, fmt->code) |
	       FIELD_PREP(RK_RGA3_WIN0_RD_FORMAT, rk_rga3_bus_format(fmt)) |
	       FIELD_PREP(RK_RGA3_WIN0_YUV10_COMPACT, layer->yuv10_compact) |
	       FIELD_PREP(RK_RGA3_WIN0_ENDIAN_MODE, layer->yuv10_endian) |
	       FIELD_PREP(RK_RGA3_WIN0_PIX_SWAP, fmt->pix_swap) |
	       FIELD_PREP(RK_RGA3_WIN0_YC_SWAP, fmt->yc_swap);

	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_RD_CTRL_OFFSET, ctrl);
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_Y_BASE_OFFSET,
			 lower_32_bits(img->yrgb_addr));
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_U_BASE_OFFSET,
			 lower_32_bits(img->uv_addr));
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_V_BASE_OFFSET,
			 lower_32_bits(img->v_addr));
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_VIR_STRIDE_OFFSET,
			 layer->stride);
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET,
			 layer->uv_stride);
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_SRC_SIZE_OFFSET,
			 rk_rga3_pack_pair(width, height));
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_ACT_OFF_OFFSET,
			 rk_rga3_pack_pair(img->x_offset, img->y_offset));
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_ACT_SIZE_OFFSET,
			 rk_rga3_pack_pair(img->act_w, img->act_h));
}

/* The source, which is the only layer that is turned or scaled. */
static void rk_rga3_emit_src(u32 *cmd, u32 win, const struct rga_req *task,
			     const struct rk_rga3_bitblt_profile *profile)
{
	const struct rk_rga_transform *transform = &profile->transform;
	const struct rk_rga3_axis *x = &profile->x;
	const struct rk_rga3_axis *y = &profile->y;

	rk_rga3_emit_layer(cmd, win, task, &task->src, &profile->src,
			   &profile->dst,
			   FIELD_PREP(RK_RGA3_WIN0_ROT, transform->rot_90) |
			   FIELD_PREP(RK_RGA3_WIN0_XMIRROR, transform->x_mirror) |
			   FIELD_PREP(RK_RGA3_WIN0_YMIRROR, transform->y_mirror) |
			   FIELD_PREP(RK_RGA3_WIN0_HOR_BY, x->bypass) |
			   FIELD_PREP(RK_RGA3_WIN0_HOR_UP, x->up) |
			   FIELD_PREP(RK_RGA3_WIN0_VER_BY, y->bypass) |
			   FIELD_PREP(RK_RGA3_WIN0_VER_UP, y->up));
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_DST_SIZE_OFFSET,
			 rk_rga3_pack_pair(task->dst.act_w, task->dst.act_h));
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_SCL_FAC_OFFSET,
			 rk_rga3_pack_pair(x->factor, y->factor));
}

/* The bottom layer: the pattern, or the destination as it is now. */
static void rk_rga3_emit_bottom(u32 *cmd, const struct rga_req *task,
				const struct rk_rga3_bitblt_profile *profile)
{
	const u32 win = RK_RGA3_WIN0_RD_CTRL_OFFSET;
	struct rga_img_info_t img = task->dst;

	if (profile->pattern_blend) {
		/* See rk_rga3_choose_blend_layers(). */
		img = task->pat;
		img.x_offset -= task->dst.x_offset;
		img.y_offset -= task->dst.y_offset;
		img.act_w += task->dst.x_offset;
		img.act_h += task->dst.y_offset;
	}

	rk_rga3_emit_layer(cmd, win, task, &img, &profile->bg, &profile->dst,
			   RK_RGA3_WIN0_HOR_BY | RK_RGA3_WIN0_VER_BY);
	rk_rga_cmd_write(cmd, win + RK_RGA3_WIN0_DST_SIZE_OFFSET,
			 rk_rga3_pack_pair(img.act_w, img.act_h));
}

/*
 * The write base is the surface's: the engine has no usable write offset, so a
 * destination window that does not start at the origin is placed by the overlay
 * unit instead (see overlap_copy).
 */
static void rk_rga3_emit_wr(u32 *cmd, const struct rga_img_info_t *img,
			    const struct rk_rga3_image *dst)
{
	const struct rk_rga3_format *fmt = &dst->fmt;
	u32 uv_offset = 0;

	/* FBC has pixels where others have chroma.  They follow the headers. */
	if (dst->mode == RK_RGA3_MODE_FBC)
		uv_offset = dst->stride * ALIGN((u32)img->vir_h, 16) >> 2;

	rk_rga_cmd_write(cmd, RK_RGA3_WR_CTRL_OFFSET,
			 RK_RGA3_WR_FBCE_SPARSE_EN |
			 FIELD_PREP(RK_RGA3_WR_OUTSTANDING_MAX, 0xf) |
			 FIELD_PREP(RK_RGA3_WR_MODE, dst->mode) |
			 FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, fmt->code) |
			 FIELD_PREP(RK_RGA3_WR_FORMAT, rk_rga3_bus_format(fmt)) |
			 FIELD_PREP(RK_RGA3_WR_YUV10_COMPACT, dst->yuv10_compact) |
			 FIELD_PREP(RK_RGA3_WR_ENDIAN_MODE, dst->yuv10_endian) |
			 FIELD_PREP(RK_RGA3_WR_PIX_SWAP, fmt->pix_swap) |
			 FIELD_PREP(RK_RGA3_WR_YC_SWAP, fmt->yc_swap));
	rk_rga_cmd_write(cmd, RK_RGA3_WR_VIR_STRIDE_OFFSET, dst->stride);
	rk_rga_cmd_write(cmd, RK_RGA3_WR_PL_VIR_STRIDE_OFFSET, dst->uv_stride);
	rk_rga_cmd_write(cmd, RK_RGA3_WR_Y_BASE_OFFSET,
			 lower_32_bits(img->yrgb_addr));
	rk_rga_cmd_write(cmd, RK_RGA3_WR_U_BASE_OFFSET,
			 lower_32_bits(img->uv_addr + uv_offset));
	rk_rga_cmd_write(cmd, RK_RGA3_WR_V_BASE_OFFSET,
			 lower_32_bits(img->v_addr));
}

/* How a layer is blended: its colour (@ctrl_reg) and its alpha (@alpha_reg). */
static void rk_rga3_emit_layer_blend(u32 *cmd, u32 ctrl_reg, u32 alpha_reg,
				     const struct rga_req *task,
				     const struct rk_rga3_image *layer,
				     u8 global_alpha, u32 factor)
{
	u32 color_mode = task->alpha_rop_flag & RK_RGA_FLAG_REAL_COLOR ?
			 RK_RGA3_ALPHA_NO_PRE_MULTIPLIED :
			 RK_RGA3_ALPHA_PRE_MULTIPLIED;
	u32 blend_mode = RK_RGA3_ALPHA_PER_PIXEL;
	u32 alpha;

	if (!task->feature.global_alpha_en)
		global_alpha = 0xff;
	if (!rk_rga3_has_alpha(layer))
		blend_mode = RK_RGA3_ALPHA_GLOBAL_BLEND;
	else if (global_alpha < 0xff)
		blend_mode = RK_RGA3_ALPHA_PER_PIXEL_GLOBAL;

	alpha = FIELD_PREP(RK_RGA3_ALPHA_MODE, RK_RGA3_ALPHA_STRAIGHT) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE, blend_mode) |
		FIELD_PREP(RK_RGA3_ALPHA_CAL_MODE, RK_RGA3_ALPHA_SATURATION) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, factor);
	rk_rga_cmd_write(cmd, ctrl_reg,
			 alpha |
			 FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE, color_mode) |
			 FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, global_alpha));
	rk_rga_cmd_write(cmd, alpha_reg, alpha);
}

static u32 rk_rga3_color_key_8_to_10(u32 color)
{
	return ((color & 0xff) << 22) |
	       (((color >> 8) & 0xff) << 2) |
	       (((color >> 16) & 0xff) << 12);
}

static void rk_rga3_emit_blend(u32 *cmd, const struct rga_req *task,
			       const struct rk_rga3_bitblt_profile *profile)
{
	u32 ctrl = FIELD_PREP(RK_RGA3_OVLP_MODE, !profile->pattern_blend) |
		   RK_RGA3_OVLP_TOP_ALPHA_EN;

	if (rk_rga3_is_yuv(&profile->dst))
		ctrl |= RK_RGA3_OVLP_FIELD;
	if (profile->color_key) {
		ctrl |= FIELD_PREP(RK_RGA3_OVLP_TOP_KEY_EN, 1);
		rk_rga_cmd_write(cmd, RK_RGA3_OVLP_TOP_KEY_MIN_OFFSET,
				 rk_rga3_color_key_8_to_10(task->color_key_min));
		rk_rga_cmd_write(cmd, RK_RGA3_OVLP_TOP_KEY_MAX_OFFSET,
				 rk_rga3_color_key_8_to_10(task->color_key_max));
	}

	rk_rga_cmd_write(cmd, RK_RGA3_OVLP_CTRL_OFFSET, ctrl);
	rk_rga3_emit_layer_blend(cmd, RK_RGA3_OVLP_TOP_CTRL_OFFSET,
				 RK_RGA3_OVLP_TOP_ALPHA_OFFSET, task,
				 &profile->src, task->fg_global_alpha,
				 profile->top_factor);
	rk_rga3_emit_layer_blend(cmd, RK_RGA3_OVLP_BOT_CTRL_OFFSET,
				 RK_RGA3_OVLP_BOT_ALPHA_OFFSET, task,
				 &profile->bg, task->bg_global_alpha,
				 profile->bottom_factor);
}

/*
 * A copy keeps the source's alpha when both sides have one and writes opaque
 * otherwise.  The source is the bottom layer, or the top one when the overlay
 * unit places it (see overlap_copy).
 */
static void rk_rga3_emit_copy(u32 *cmd, const struct rga_req *task,
			      const struct rk_rga3_bitblt_profile *profile)
{
	const u32 pass = FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
				    RK_RGA3_ALPHA_PER_PIXEL) |
			 FIELD_PREP(RK_RGA3_ALPHA_CAL_MODE,
				    RK_RGA3_ALPHA_NO_SATURATION);
	bool keep_alpha = rk_rga3_has_alpha(&profile->src) &&
			  rk_rga3_has_alpha(&profile->dst);
	u32 ctrl = keep_alpha ? 0 : FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
	u32 alpha = keep_alpha ? pass : 0;
	bool on_top = profile->overlap_copy;

	rk_rga_cmd_write(cmd, RK_RGA3_OVLP_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA3_OVLP_MODE, on_top) |
			 FIELD_PREP(RK_RGA3_OVLP_FIELD,
				    rk_rga3_is_yuv(&profile->dst)));
	rk_rga_cmd_write(cmd, RK_RGA3_OVLP_TOP_CTRL_OFFSET, on_top ? ctrl : 0);
	rk_rga_cmd_write(cmd, RK_RGA3_OVLP_BOT_CTRL_OFFSET, on_top ? 0 : ctrl);
	rk_rga_cmd_write(cmd, RK_RGA3_OVLP_TOP_ALPHA_OFFSET, on_top ? alpha : 0);
	rk_rga_cmd_write(cmd, RK_RGA3_OVLP_BOT_ALPHA_OFFSET, on_top ? pass : alpha);
}

void rk_rga3_emit(const struct rk_rga_plan *plan, u32 *cmd)
{
	const struct rk_rga3_bitblt_profile *profile =
		&plan->profile.rga3_bitblt;
	const struct rga_req *task = &plan->req;

	/* The first window reads the only or the bottom layer. */
	if (profile->alpha_blend || profile->overlap_copy) {
		rk_rga3_emit_bottom(cmd, task, profile);
		rk_rga3_emit_src(cmd, RK_RGA3_WIN1_RD_CTRL_OFFSET, task, profile);
	} else {
		rk_rga3_emit_src(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET, task, profile);
	}

	rk_rga_cmd_write(cmd, RK_RGA3_OVLP_OFF_OFFSET,
			 rk_rga3_pack_pair(task->dst.x_offset,
					   task->dst.y_offset));
	if (profile->alpha_blend)
		rk_rga3_emit_blend(cmd, task, profile);
	else
		rk_rga3_emit_copy(cmd, task, profile);

	rk_rga3_emit_wr(cmd, &task->dst, &profile->dst);
}
