// SPDX-License-Identifier: GPL-2.0-only
/*
 * The command words of RGA2.
 *
 * Pure functions from a plan to words.  Cannot fail: rga2_validate.c has refused
 * what has no encoding here.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga2_regs.h"

static u32 rk_rga2_pack_size(u32 width, u32 height)
{
	return (width - 1) | ((height - 1) << 16);
}

static u32 rk_rga2_pack_pair(__s16 low, __s16 high)
{
	return (u16)low | ((u32)(u16)high << 16);
}

static u32 rk_rga2_pack_nn_quantize(__s16 r, __s16 g, __s16 b)
{
	return ((u32)r & RK_RGA2_NN_QUANTIZE_MASK) |
	       (((u32)g & RK_RGA2_NN_QUANTIZE_MASK) << 10) |
	       (((u32)b & RK_RGA2_NN_QUANTIZE_MASK) << 20);
}

/* Where in its planes the window of an image begins, in bytes. */
static void rk_rga2_image_offsets(const struct rga_img_info_t *img,
				  const struct rk_rga2_image *image,
				  u32 *y_offset, u32 *uv_offset)
{
	const struct rk_rga_format_info *info = image->fmt.info;
	/*
	 * x_offset counts pixels even where vir_w counts bytes, and the only
	 * 10-bit images that get here are compact.
	 */
	u32 depth = info->flags & RK_RGA_FMT_YUV10 ? 10 : 8;

	*y_offset = img->y_offset * image->layout.yrgb_stride +
		    img->x_offset * info->bits * depth / 64;
	*uv_offset = img->y_offset / info->vsub * image->layout.uv_stride +
		     img->x_offset / info->hsub * info->chroma * depth / 8;
}

static u32 rk_rga2_src_info(const struct rga_req *task,
			    const struct rk_rga2_bitblt_profile *profile)
{
	const struct rk_rga2_format *fmt = &profile->src.fmt;
	const struct rk_rga2_axis *x = &profile->x;
	const struct rk_rga2_axis *y = &profile->y;
	u32 info;

	info = FIELD_PREP(RK_RGA2_SRC_FORMAT, fmt->code) |
	       FIELD_PREP(RK_RGA2_SRC_RB_SWAP, fmt->rb_swap) |
	       FIELD_PREP(RK_RGA2_SRC_ALPHA_SWAP, fmt->alpha_swap) |
	       FIELD_PREP(RK_RGA2_SRC_UV_SWAP, fmt->uv_swap) |
	       FIELD_PREP(RK_RGA2_SRC_CSC_MODE, task->yuv2rgb_mode) |
	       FIELD_PREP(RK_RGA2_SRC_ROT_MODE, profile->transform.turns) |
	       FIELD_PREP(RK_RGA2_SRC_MIR_MODE, profile->transform.mirror) |
	       FIELD_PREP(RK_RGA2_SRC_HSCL_MODE, x->mode) |
	       FIELD_PREP(RK_RGA2_SRC_VSCL_MODE, y->mode);
	if (x->bilinear)
		info |= x->mode == RK_RGA2_SCALE_UP ? RK_RGA2_SRC_HSP_MODE_SEL :
						      RK_RGA2_SRC_HSD_MODE_SEL;
	if (y->bilinear)
		info |= y->mode == RK_RGA2_SCALE_UP ? RK_RGA2_SRC_VSP_MODE_SEL :
						      RK_RGA2_SRC_VSD_MODE_SEL;
	if (fmt->info->flags & RK_RGA_FMT_YUV10)
		info |= RK_RGA2_SRC_YUV10_EN | RK_RGA2_SRC_YUV10_ROUND_EN;
	if (profile->feature == RK_RGA2_FEATURE_COLOR_KEY)
		info |= FIELD_PREP(RK_RGA2_SRC_TRANS_MODE,
				   task->src_trans_mode) |
			FIELD_PREP(RK_RGA2_SRC_TRANS_ENABLE,
				   task->src_trans_mode >> 1);

	return info;
}

static void rk_rga2_emit_src(u32 *cmd, const struct rga_req *task,
			     const struct rk_rga2_bitblt_profile *profile)
{
	const struct rk_rga_format_info *info = profile->src.fmt.info;
	bool color_key = profile->feature == RK_RGA2_FEATURE_COLOR_KEY;
	u32 y_offset;
	u32 uv_offset;
	u32 y_addr;
	u32 u_addr = 0;
	u32 v_addr = 0;

	rk_rga2_image_offsets(&task->src, &profile->src, &y_offset, &uv_offset);
	y_addr = lower_32_bits(task->src.yrgb_addr + y_offset);
	if (info->chroma) {
		u_addr = lower_32_bits(task->src.uv_addr + uv_offset);
		v_addr = lower_32_bits(task->src.v_addr + uv_offset);
	} else if (info->flags & RK_RGA_FMT_GREY) {
		u_addr = y_addr;
		v_addr = y_addr;
	}

	rk_rga_cmd_write(cmd, RK_RGA2_SRC_INFO_OFFSET,
			 rk_rga2_src_info(task, profile));
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_BASE0_OFFSET, y_addr);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_BASE1_OFFSET, u_addr);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_BASE2_OFFSET, v_addr);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_VIR_INFO_OFFSET,
			 profile->src.layout.yrgb_stride >> 2);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_ACT_INFO_OFFSET,
			 rk_rga2_pack_size(profile->x.active,
					   profile->y.active));
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_X_FACTOR_OFFSET, profile->x.factor);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_Y_FACTOR_OFFSET, profile->y.factor);
	if (color_key) {
		rk_rga_cmd_write(cmd, RK_RGA2_SRC_TR_COLOR0_OFFSET,
				 task->color_key_min);
		rk_rga_cmd_write(cmd, RK_RGA2_SRC_TR_COLOR1_OFFSET,
				 task->color_key_max);
	}
}

/*
 * The engine writes from the corner that it reaches first.  It mirrors before
 * it turns, so a quarter turn starts at the other end of the row.
 */
static void rk_rga2_dst_offsets(const struct rga_img_info_t *dst,
				const struct rk_rga2_image *image,
				const struct rk_rga_transform *transform,
				u32 *y_offset, u32 *uv_offset)
{
	const struct rk_rga_format_info *info = image->fmt.info;
	bool bottom = transform->y_mirror;
	bool right = transform->x_mirror != transform->rot_90;
	u32 row_end = (dst->act_w - 1) * info->bits / 8;

	rk_rga2_image_offsets(dst, image, y_offset, uv_offset);

	if (info->flags & (RK_RGA_FMT_PACKED_422 | RK_RGA_FMT_PACKED_420))
		row_end = dst->act_w * 2 - 1;
	if (bottom)
		*y_offset += (dst->act_h - 1) * image->layout.yrgb_stride;
	if (bottom && (info->flags & RK_RGA_FMT_PACKED_420)) {
		/* As in the vendor driver, pixels of that row count as bytes. */
		*y_offset -= dst->x_offset;
		row_end = dst->act_w - 1;
	}
	if (right)
		*y_offset += row_end;

	if (!info->chroma)
		return;
	if (bottom)
		*uv_offset += (dst->act_h / info->vsub - 1) *
			      image->layout.uv_stride;
	if (right)
		*uv_offset += dst->act_w / info->hsub * info->chroma - 1;
}

/* @dst is the image as it lies in memory: turned if the task turns it. */
static void rk_rga2_emit_dst_window(u32 *cmd, const struct rga_img_info_t *dst,
				    const struct rk_rga2_image *image,
				    const struct rk_rga_transform *transform)
{
	u32 y_offset;
	u32 uv_offset;
	u32 u_addr = 0;
	u32 v_addr = 0;

	rk_rga2_dst_offsets(dst, image, transform, &y_offset, &uv_offset);
	if (image->fmt.info->chroma) {
		u_addr = lower_32_bits(dst->uv_addr + uv_offset);
		v_addr = lower_32_bits(dst->v_addr + uv_offset);
	}
	/* This format changes its planes here instead of by the swap bit. */
	if (dst->format == RK_RGA_FORMAT_YCRCB_420_P)
		swap(u_addr, v_addr);

	rk_rga_cmd_write(cmd, RK_RGA2_DST_BASE0_OFFSET,
			 lower_32_bits(dst->yrgb_addr + y_offset));
	rk_rga_cmd_write(cmd, RK_RGA2_DST_BASE1_OFFSET, u_addr);
	rk_rga_cmd_write(cmd, RK_RGA2_DST_BASE2_OFFSET, v_addr);
	rk_rga_cmd_write(cmd, RK_RGA2_DST_ACT_INFO_OFFSET,
			 rk_rga2_pack_size(dst->act_w, dst->act_h));
}

/* The bits of DST_INFO that every render mode has. */
static u32 rk_rga2_dst_info(const struct rga_req *task,
			    const struct rk_rga2_format *fmt)
{
	u32 info;

	info = FIELD_PREP(RK_RGA2_DST_FORMAT, fmt->code) |
	       FIELD_PREP(RK_RGA2_DST_RB_SWAP, fmt->rb_swap) |
	       FIELD_PREP(RK_RGA2_DST_ALPHA_SWAP, fmt->alpha_swap) |
	       FIELD_PREP(RK_RGA2_DST_UV_SWAP, fmt->uv_swap) |
	       FIELD_PREP(RK_RGA2_DST_CSC_MODE, task->yuv2rgb_mode >> 2) |
	       FIELD_PREP(RK_RGA2_DST_CSC_CLIP, task->yuv2rgb_mode >> 4);
	if (task->full_csc.flag & RK_RGA_FULL_CSC_ENABLE)
		info |= RK_RGA2_DST_FULL_CSC_EN;
	if (fmt->info->flags & RK_RGA_FMT_GREY)
		info |= RK_RGA2_DST_YUV400_EN;
	if (task->dst.format == RK_RGA_FORMAT_Y4)
		info |= RK_RGA2_DST_Y4_EN;

	return info;
}

/* The destination of a task that has nothing but one: no turn, no pattern. */
static void rk_rga2_emit_plain_dst(u32 *cmd, const struct rga_req *task,
				   const struct rk_rga2_image *image)
{
	static const struct rk_rga_transform no_transform;

	rk_rga_cmd_write(cmd, RK_RGA2_DST_INFO_OFFSET,
			 rk_rga2_dst_info(task, &image->fmt));
	rk_rga_cmd_write(cmd, RK_RGA2_DST_VIR_INFO_OFFSET,
			 image->layout.yrgb_stride >> 2);
	rk_rga2_emit_dst_window(cmd, &task->dst, image, &no_transform);
}

/* A pattern shares two of the words.  It is all zero for most tasks. */
static void rk_rga2_emit_dst(u32 *cmd, const struct rga_req *task,
			     const struct rk_rga2_bitblt_profile *profile)
{
	const struct rk_rga2_image *pat = &profile->pat;
	u32 info;

	info = rk_rga2_dst_info(task, &profile->dst.fmt) | profile->dither |
	       FIELD_PREP(RK_RGA2_DST_SRC1_FORMAT, pat->fmt.code) |
	       FIELD_PREP(RK_RGA2_DST_SRC1_RB_SWAP, pat->fmt.rb_swap) |
	       FIELD_PREP(RK_RGA2_DST_SRC1_ALPHA_SWAP, pat->fmt.alpha_swap);
	if (profile->feature == RK_RGA2_FEATURE_ALPHA_BITMAP)
		info |= RK_RGA2_DST_SRC1_A1555_ALPHA_EN;
	if (profile->feature == RK_RGA2_FEATURE_QUANTIZE)
		info |= RK_RGA2_DST_NN_QUANTIZE_EN;

	rk_rga_cmd_write(cmd, RK_RGA2_DST_INFO_OFFSET, info);
	rk_rga_cmd_write(cmd, RK_RGA2_DST_VIR_INFO_OFFSET,
			 (profile->dst.layout.yrgb_stride >> 2) |
			 ((pat->layout.yrgb_stride >> 2) << 16));
	rk_rga2_emit_dst_window(cmd, &task->dst, &profile->dst,
				&profile->transform);
	if (rk_rga2_format_uses_lut(task->dst.format)) {
		rk_rga_cmd_write(cmd, RK_RGA2_DST_Y4MAP_LUT0_OFFSET,
				 rk_rga2_pack_pair(task->gr_color.gr_x_r,
						   task->gr_color.gr_x_g));
		rk_rga_cmd_write(cmd, RK_RGA2_DST_Y4MAP_LUT1_OFFSET,
				 rk_rga2_pack_pair(task->gr_color.gr_y_r,
						   task->gr_color.gr_y_g));
	}
}

static void rk_rga2_emit_color_palette(const struct rk_rga_plan *plan, u32 *cmd)
{
	const struct rga_req *task = &plan->req;
	const struct rk_rga2_palette_profile *profile =
		&plan->profile.rga2_palette;
	u32 stride = profile->src.layout.yrgb_stride;
	u32 offset = task->src.y_offset * stride +
		     (task->src.x_offset >> (3 - task->palette_mode));

	rk_rga_cmd_write(cmd, RK_RGA2_MODE_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				    RK_RGA_RENDER_COLOR_PALETTE) |
			 RK_RGA2_MODE_INTR_CF_E);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_BASE0_OFFSET,
			 lower_32_bits(task->src.yrgb_addr + offset));
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_INFO_OFFSET,
			 FIELD_PREP(RK_RGA2_SRC_FORMAT,
				    task->palette_mode | 0xc) |
			 FIELD_PREP(RK_RGA2_SRC_CP_ENDIAN, task->endian_mode));
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_VIR_INFO_OFFSET, stride >> 2);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_ACT_INFO_OFFSET,
			 rk_rga2_pack_size(task->src.act_w, task->src.act_h));
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_FG_COLOR_OFFSET, task->fg_color);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_BG_COLOR_OFFSET, task->bg_color);

	rk_rga2_emit_plain_dst(cmd, task, &profile->dst);
}

static void rk_rga2_emit_update_palette(const struct rk_rga_plan *plan, u32 *cmd)
{
	const struct rga_req *task = &plan->req;

	rk_rga_cmd_write(cmd, RK_RGA2_MODE_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				    RK_RGA2_HW_RENDER_UPDATE_PALETTE) |
			 RK_RGA2_MODE_INTR_CF_E);
	/* Validation pins the table to 16x16 at the pattern origin. */
	rk_rga_cmd_write(cmd, RK_RGA2_PAT_CON_OFFSET,
			 ((u32)task->pat.act_w - 1) |
			 (((u32)task->pat.act_h - 1) << 8));
	rk_rga_cmd_write(cmd, RK_RGA2_FADING_CTRL_OFFSET,
			 (u32)task->fading.g << 8);
	rk_rga_cmd_write(cmd, RK_RGA2_MASK_BASE_OFFSET,
			 lower_32_bits(task->pat.yrgb_addr));
}

static u32 rk_rga2_alpha_ctrl0(const struct rga_req *task)
{
	return FIELD_PREP(RK_RGA2_ALPHA_ROP_0, task->alpha_rop_flag) |
	       FIELD_PREP(RK_RGA2_ALPHA_ROP_SEL, task->alpha_rop_flag >> 1) |
	       FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, task->alpha_rop_mode);
}

/* Blend with the alpha of each pixel, colour (M0) and alpha (M1) alike. */
static void rk_rga2_emit_blend(u32 *cmd, const struct rga_req *task,
			       u32 src_color, u32 dst_factor, u32 src_factor)
{
	u32 ctrl1;

	ctrl1 = FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_COLOR_M0,
			   RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_COLOR_M0, src_color) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_FACTOR_M0, dst_factor) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M0, src_factor) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M0,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M0,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_ALPHA_M0,
			   RK_RGA2_ALPHA_STRAIGHT) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_M0,
			   RK_RGA2_ALPHA_STRAIGHT) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_FACTOR_M1, dst_factor) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M1, src_factor) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M1,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M1,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_ALPHA_M1,
			   RK_RGA2_ALPHA_STRAIGHT) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_ALPHA_M1,
			   RK_RGA2_ALPHA_STRAIGHT);
	rk_rga_cmd_write(cmd, RK_RGA2_ALPHA_CTRL0_OFFSET,
			 rk_rga2_alpha_ctrl0(task));
	rk_rga_cmd_write(cmd, RK_RGA2_ALPHA_CTRL1_OFFSET, ctrl1);
}

static void rk_rga2_emit_pat_base(u32 *cmd, const struct rga_req *task,
				  const struct rk_rga2_bitblt_profile *profile)
{
	u32 y_offset;
	u32 uv_offset;

	rk_rga2_image_offsets(&task->pat, &profile->pat, &y_offset, &uv_offset);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_BASE3_OFFSET,
			 lower_32_bits(task->pat.yrgb_addr + y_offset));
}

static void rk_rga2_emit_alpha_bitmap(u32 *cmd, const struct rga_req *task,
				      const struct rk_rga2_bitblt_profile *profile)
{
	rk_rga2_emit_pat_base(cmd, task, profile);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_BG_COLOR_OFFSET,
			 (u32)task->rgba5551_alpha.alpha0 << 24);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_FG_COLOR_OFFSET,
			 (u32)task->rgba5551_alpha.alpha1 << 24);
	rk_rga2_emit_blend(cmd, task, RK_RGA2_ALPHA_NO_PRE_MULTIPLIED,
			   RK_RGA2_ALPHA_ONE, RK_RGA2_ALPHA_OPPOSITE_INVERSE);
}

static u32 rk_rga2_osd_ctrl0(const struct rga_osd_mode_ctrl *mode)
{
	return FIELD_PREP(RK_RGA2_OSD_CTRL0_MODE, mode->mode) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL0_DIRECTION, mode->direction_mode) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL0_WIDTH_MODE, mode->width_mode) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL0_BLOCK_COUNT, mode->block_num - 1) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL0_FLAGS_INDEX, mode->flags_index) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL0_FIX_WIDTH,
			  mode->block_fix_width / 2 - 1);
}

static u32 rk_rga2_osd_ctrl1(const struct rga_osd_mode_ctrl *mode)
{
	return FIELD_PREP(RK_RGA2_OSD_CTRL1_COLOR_MODE, mode->color_mode) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL1_FLAGS_MODE,
			  mode->invert_flags_mode) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL1_DEFAULT_COLOR,
			  mode->default_color_sel) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_MODE, mode->invert_mode) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL1_THRESH, mode->invert_thresh) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_A, mode->invert_enable) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_Y,
			  mode->invert_enable >> 1) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_C,
			  mode->invert_enable >> 2) |
	       FIELD_PREP(RK_RGA2_OSD_CTRL1_UNFIX_INDEX, mode->unfix_index);
}

static void rk_rga2_emit_osd(u32 *cmd, const struct rga_req *task,
			     const struct rk_rga2_bitblt_profile *profile)
{
	const struct rga_osd_info *osd = &task->osd_info;
	const struct rga_osd_invert_factor *cal = &osd->cal_factor;

	rk_rga2_emit_pat_base(cmd, task, profile);
	rk_rga2_emit_blend(cmd, task, RK_RGA2_ALPHA_PRE_MULTIPLIED,
			   RK_RGA2_ALPHA_ONE, RK_RGA2_ALPHA_OPPOSITE_INVERSE);
	rk_rga_cmd_write(cmd, RK_RGA2_OSD_CTRL0_OFFSET,
			 rk_rga2_osd_ctrl0(&osd->mode_ctrl));
	rk_rga_cmd_write(cmd, RK_RGA2_OSD_CTRL1_OFFSET,
			 rk_rga2_osd_ctrl1(&osd->mode_ctrl));
	rk_rga_cmd_write(cmd, RK_RGA2_OSD_INVERSION_CAL0_OFFSET,
			 ((u32)cal->crb_max << 24) |
			 ((u32)cal->crb_min << 16) |
			 ((u32)cal->yg_max << 8) |
			 cal->yg_min);
	rk_rga_cmd_write(cmd, RK_RGA2_OSD_INVERSION_CAL1_OFFSET,
			 ((u32)cal->alpha_max << 8) | cal->alpha_min);
	rk_rga_cmd_write(cmd, RK_RGA2_OSD_LAST_FLAGS0_OFFSET, osd->last_flags0);
	rk_rga_cmd_write(cmd, RK_RGA2_OSD_LAST_FLAGS1_OFFSET, osd->last_flags1);
	if (osd->mode_ctrl.color_mode) {
		rk_rga_cmd_write(cmd, RK_RGA2_OSD_COLOR0_OFFSET,
				 osd->bpp2_info.color0.value & 0xffffff);
		rk_rga_cmd_write(cmd, RK_RGA2_OSD_COLOR1_OFFSET,
				 osd->bpp2_info.color1.value & 0xffffff);
	}
}

static u32 rk_rga2_bitblt_mode(const struct rga_req *task,
			       enum rk_rga2_feature feature)
{
	return FIELD_PREP(RK_RGA2_MODE_RENDER_MODE, RK_RGA_RENDER_BITBLT) |
	       FIELD_PREP(RK_RGA2_MODE_BITBLT_MODE, !!task->bsfilter_flag) |
	       /* As in the vendor driver.  Only a colour key can set this bit. */
	       FIELD_PREP(RK_RGA2_MODE_ALPHA_ZERO_KEY,
			  task->alpha_rop_mode >> 4) |
	       RK_RGA2_MODE_INTR_CF_E |
	       FIELD_PREP(RK_RGA2_MODE_OSD_EN,
			  feature == RK_RGA2_FEATURE_OSD) |
	       FIELD_PREP(RK_RGA2_MODE_MOSAIC_EN,
			  feature == RK_RGA2_FEATURE_MOSAIC) |
	       FIELD_PREP(RK_RGA2_MODE_SRC_GAUSS_EN,
			  feature == RK_RGA2_FEATURE_GAUSS);
}

/* These words mean something else for each feature, so they come last. */
static void rk_rga2_emit_feature(u32 *cmd, const struct rk_rga_plan *plan)
{
	const struct rk_rga2_bitblt_profile *profile =
		&plan->profile.rga2_bitblt;
	const struct rga_req *task = &plan->req;

	switch (profile->feature) {
	case RK_RGA2_FEATURE_ALPHA_BITMAP:
		rk_rga2_emit_alpha_bitmap(cmd, task, profile);
		break;
	case RK_RGA2_FEATURE_OSD:
		rk_rga2_emit_osd(cmd, task, profile);
		break;
	case RK_RGA2_FEATURE_COLOR_KEY:
		rk_rga2_emit_blend(cmd, task, RK_RGA2_ALPHA_NO_PRE_MULTIPLIED,
				   RK_RGA2_ALPHA_ZERO, RK_RGA2_ALPHA_ONE);
		break;
	case RK_RGA2_FEATURE_ROP:
		rk_rga_cmd_write(cmd, RK_RGA2_ALPHA_CTRL0_OFFSET,
				 rk_rga2_alpha_ctrl0(task) |
				 FIELD_PREP(RK_RGA2_ALPHA_ROP_ENDIAN,
					    task->endian_mode >> 1));
		rk_rga_cmd_write(cmd, RK_RGA2_ROP_CTRL0_OFFSET,
				 profile->rop_ctrl);
		break;
	case RK_RGA2_FEATURE_GAUSS:
		/*
		 * Opaque unless the caller says otherwise, as in the vendor
		 * driver: a request without a global alpha must not blur the
		 * alpha away.
		 */
		rk_rga_cmd_write(cmd, RK_RGA2_ALPHA_CTRL0_OFFSET,
				 FIELD_PREP(RK_RGA2_ALPHA_SRC_GLOBAL,
					    task->feature.global_alpha_en ?
					    task->fg_global_alpha : 0xff));
		rk_rga_cmd_write(cmd, RK_RGA2_GAUSS_COE_OFFSET,
				 FIELD_PREP(RK_RGA2_GAUSS_COE0, plan->gauss[0]) |
				 FIELD_PREP(RK_RGA2_GAUSS_COE1, plan->gauss[1]) |
				 FIELD_PREP(RK_RGA2_GAUSS_COE2, plan->gauss[2]));
		break;
	case RK_RGA2_FEATURE_QUANTIZE:
		rk_rga_cmd_write(cmd, RK_RGA2_DST_QUANTIZE_SCALE_OFFSET,
				 rk_rga2_pack_nn_quantize(task->gr_color.gr_x_r,
							  task->gr_color.gr_x_g,
							  task->gr_color.gr_x_b));
		rk_rga_cmd_write(cmd, RK_RGA2_DST_QUANTIZE_OFFSET_OFFSET,
				 rk_rga2_pack_nn_quantize(task->gr_color.gr_y_r,
							  task->gr_color.gr_y_g,
							  task->gr_color.gr_y_b));
		break;
	case RK_RGA2_FEATURE_MOSAIC:
		rk_rga_cmd_write(cmd, RK_RGA2_MOSAIC_MODE_OFFSET,
				 task->mosaic_info.mode);
		break;
	case RK_RGA2_FEATURE_NONE:
		break;
	}
}

static void rk_rga2_emit_bitblt(const struct rk_rga_plan *plan, u32 *cmd)
{
	const struct rk_rga2_bitblt_profile *profile =
		&plan->profile.rga2_bitblt;
	const struct rga_req *task = &plan->req;

	rk_rga_cmd_write(cmd, RK_RGA2_MODE_CTRL_OFFSET,
			 rk_rga2_bitblt_mode(task, profile->feature));
	rk_rga2_emit_src(cmd, task, profile);
	rk_rga2_emit_dst(cmd, task, profile);
	rk_rga2_emit_feature(cmd, plan);
}

static void rk_rga2_emit_color_fill(const struct rk_rga_plan *plan, u32 *cmd)
{
	const struct rga_req *task = &plan->req;
	const struct rga_color_fill_t *color = &task->gr_color;

	rk_rga_cmd_write(cmd, RK_RGA2_MODE_CTRL_OFFSET,
			 FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				    RK_RGA_RENDER_COLOR_FILL) |
			 RK_RGA2_MODE_INTR_CF_E);
	rk_rga_cmd_write(cmd, RK_RGA2_SRC_FG_COLOR_OFFSET, task->fg_color);
	rk_rga_cmd_write(cmd, RK_RGA2_CF_GR_A_OFFSET,
			 rk_rga2_pack_pair(color->gr_x_a, color->gr_y_a));
	rk_rga_cmd_write(cmd, RK_RGA2_CF_GR_B_OFFSET,
			 rk_rga2_pack_pair(color->gr_x_b, color->gr_y_b));
	rk_rga_cmd_write(cmd, RK_RGA2_CF_GR_G_OFFSET,
			 rk_rga2_pack_pair(color->gr_x_g, color->gr_y_g));
	rk_rga_cmd_write(cmd, RK_RGA2_CF_GR_R_OFFSET,
			 rk_rga2_pack_pair(color->gr_x_r, color->gr_y_r));

	rk_rga2_emit_plain_dst(cmd, task, &plan->profile.rga2_fill.dst);
}

VISIBLE_IF_KUNIT void rk_rga2_emit_mmu(const struct rk_rga_plan *plan, u32 *cmd)
{
	u32 src0 = plan->mmu_base[RK_RGA2_MMU_SRC0];
	u32 src1 = plan->mmu_base[RK_RGA2_MMU_SRC1];
	u32 dst = plan->mmu_base[RK_RGA2_MMU_DST];
	u32 els = plan->mmu_base[RK_RGA2_MMU_ELS];
	u32 ctrl = 0;

	/* RGA2 alpha mode reads destination through the src1 MMU channel. */
	if (dst && (plan->req.alpha_rop_flag & RK_RGA_FLAG_ALPHA_ROP) &&
	    !plan->req.bsfilter_flag)
		src1 = dst;

	if (src0)
		ctrl |= RK_RGA2_MMU_CTRL1_SRC_EN;
	if (src1)
		ctrl |= RK_RGA2_MMU_CTRL1_SRC1_EN;
	if (dst)
		ctrl |= RK_RGA2_MMU_CTRL1_DST_EN;
	if (els)
		ctrl |= RK_RGA2_MMU_CTRL1_ELS_EN;

	rk_rga_cmd_write(cmd, RK_RGA2_MMU_CTRL1_OFFSET, ctrl);
	rk_rga_cmd_write(cmd, RK_RGA2_MMU_SRC_BASE_OFFSET, src0 >> 4);
	rk_rga_cmd_write(cmd, RK_RGA2_MMU_SRC1_BASE_OFFSET, src1 >> 4);
	rk_rga_cmd_write(cmd, RK_RGA2_MMU_DST_BASE_OFFSET, dst >> 4);
	rk_rga_cmd_write(cmd, RK_RGA2_MMU_ELS_BASE_OFFSET, els >> 4);
}

void rk_rga2_emit(const struct rk_rga_plan *plan, u32 *cmd)
{
	switch (plan->req.render_mode) {
	case RK_RGA_RENDER_BITBLT:
		rk_rga2_emit_bitblt(plan, cmd);
		break;
	case RK_RGA_RENDER_COLOR_FILL:
		rk_rga2_emit_color_fill(plan, cmd);
		break;
	case RK_RGA_RENDER_COLOR_PALETTE:
		rk_rga2_emit_color_palette(plan, cmd);
		break;
	default:
		rk_rga2_emit_update_palette(plan, cmd);
	}
	rk_rga2_emit_mmu(plan, cmd);
}
