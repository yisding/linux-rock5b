// SPDX-License-Identifier: GPL-2.0-only
/*
 * Can RGA2 run a task?
 *
 * Everything that rga2_emit.c could not express in command words is refused
 * here, before anything is mapped.  The answer comes with a profile, what the
 * checks found out, which the emitter reads instead of finding it out again.
 *
 * Pure functions of a request.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga2_regs.h"

/*
 * RGA2 cannot start a plane at an address that is not a multiple of the
 * plane's sample size. Measured on RK3588 RGA2 on 2026-12-18 with scattered
 * USERPTR copies: an RGBA 8888 source 1-3 bytes off a 4-byte boundary reads
 * wrong pixels and reports success; such a destination fails with an error
 * interrupt; with both misaligned the engine can write outside the
 * destination. An NV12 destination at an odd base writes one wrong byte
 * through its interleaved chroma plane. RGB 888 and 8-bit luma tolerate any
 * base. The 2-byte formats follow the same rule by inference; they were not
 * measured.
 */
int rk_rga2_check_img_base_align(const struct rga_img_info_t *img,
				 bool write)
{
	struct rk_rga2_format fmt;
	u32 align;

	/* Unknown or refused formats are rejected by the format gates. */
	if (rk_rga2_find_format(img->format, write, &fmt))
		return 0;

	align = fmt.info->bits / 8;
	if (is_power_of_2(align) && !IS_ALIGNED(img->yrgb_addr, align))
		return -EINVAL;
	if (fmt.info->chroma && !IS_ALIGNED(img->uv_addr, fmt.info->chroma))
		return -EINVAL;

	return 0;
}

static int rk_rga2_validate_full_csc(const struct rga_req *task)
{
	if (!task->full_csc.flag)
		return 0;
	if (task->full_csc.flag & ~RK_RGA_FULL_CSC_ENABLE)
		return -EOPNOTSUPP;
	if (!task->feature.full_csc_clip_en)
		return 0;
	if (task->full_csc_clip.y.max > 0xff ||
	    task->full_csc_clip.y.min > 0xff ||
	    task->full_csc_clip.uv.max > 0xff ||
	    task->full_csc_clip.uv.min > 0xff)
		return -EINVAL;

	return 0;
}

/*
 * Raw rotation fields cannot answer this: librga leaves cosa at 1.0 (65536) in
 * a request that does not rotate.
 */
static bool rk_rga2_transform_is_identity(const struct rga_req *task)
{
	struct rk_rga_transform transform;

	return !rk_rga_decode_transform(task, RK_RGA_MIRROR_ONCE, &transform) &&
	       !transform.turns && !transform.mirror;
}

VISIBLE_IF_KUNIT bool rk_rga2_dither_flags_allowed(const struct rga_req *task)
{
	u16 flags = task->alpha_rop_flag;

	if (rk_rga_format_is_565(task->dst.format))
		return !(flags & ~RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN);
	if (!rk_rga2_format_uses_lut(task->dst.format))
		return !flags;
	if (flags & ~(RK_RGA2_ALPHA_FLAG_ENABLE |
		      RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN))
		return false;

	return !(flags & RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN) ||
	       (flags & RK_RGA2_ALPHA_FLAG_ENABLE);
}

/* The dither bits of DST_INFO.  565 has one method, a map of grey levels two. */
static u32 rk_rga2_dither(const struct rga_req *task)
{
	u32 down = FIELD_PREP(RK_RGA2_DST_DITHER_DOWN_EN,
			      task->alpha_rop_flag >> 5);

	if (rk_rga2_format_uses_lut(task->dst.format))
		return down | FIELD_PREP(RK_RGA2_DST_DITHER_MODE,
					 task->dither_mode);

	return rk_rga_format_is_565(task->dst.format) ? down : 0;
}

VISIBLE_IF_KUNIT bool rk_rga2_task_uses_rop(const struct rga_req *task)
{
	return task->rop_code ||
	       (!rk_rga2_dither_flags_allowed(task) &&
		(rk_rga_feature_flags(task) & ~BIT(8))) ||
	       task->alpha_rop_mode;
}

VISIBLE_IF_KUNIT bool rk_rga2_rop_bitblt_allowed(const struct rga_req *task)
{
	struct rga_img_info_t dst = rk_rga_canvas_dst(task);

	if (!task->src.yrgb_addr)
		return false;
	if (task->src.yrgb_addr != task->dst.yrgb_addr)
		return true;
	if (!rk_rga_same_surface_and_size(&task->src, &task->dst))
		return false;

	return rk_rga_img_rects_disjoint(&task->src, &dst);
}

/* Zero for a code the engine does not have. */
static u32 rk_rga2_rop_ctrl(u16 rop_code)
{
	switch (rop_code) {
	case RK_RGA_ROP_AND:
		return 0x00000070;
	case RK_RGA_ROP_OR:
		return 0x00000050;
	case RK_RGA_ROP_NOT_DST:
		return 0x00800004;
	case RK_RGA_ROP_NOT_SRC:
		return 0x00800006;
	case RK_RGA_ROP_XOR:
		return 0x008004b0;
	case RK_RGA_ROP_NOT_XOR:
		return 0x00004830;
	default:
		return 0;
	}
}

/* Two features at once are refused here, so no validator lists the others. */
static int rk_rga2_decode_feature(const struct rga_req *task,
				  enum rk_rga2_feature *feature)
{
	const bool requested[] = {
		[RK_RGA2_FEATURE_MOSAIC] = task->mosaic_info.enable,
		[RK_RGA2_FEATURE_ALPHA_BITMAP] =
			task->rgba5551_alpha.flags & BIT(0),
		[RK_RGA2_FEATURE_QUANTIZE] = task->alpha_rop_flag & BIT(8),
		[RK_RGA2_FEATURE_COLOR_KEY] =
			task->color_key_min || task->color_key_max,
		[RK_RGA2_FEATURE_GAUSS] = task->gauss_config.size,
		[RK_RGA2_FEATURE_OSD] = task->osd_info.enable,
	};

	*feature = RK_RGA2_FEATURE_NONE;
	for (u32 i = 0; i < ARRAY_SIZE(requested); i++) {
		if (!requested[i])
			continue;
		if (*feature != RK_RGA2_FEATURE_NONE)
			return -EOPNOTSUPP;
		*feature = i;
	}
	/* The other features use the same flag words, so ROP is what is left. */
	if (*feature == RK_RGA2_FEATURE_NONE && rk_rga2_task_uses_rop(task))
		*feature = RK_RGA2_FEATURE_ROP;

	return 0;
}

static bool rk_rga2_same_format_and_size(const struct rga_req *task)
{
	return task->src.format == task->dst.format &&
	       task->src.act_w == task->dst.act_w &&
	       task->src.act_h == task->dst.act_h &&
	       !task->yuv2rgb_mode && !task->full_csc.flag;
}

/* Quantize, Gauss, OSD and alpha-bitmap run only on a one-to-one copy. */
static bool rk_rga2_is_plain_copy(const struct rga_req *task)
{
	return rk_rga2_same_format_and_size(task) &&
	       rk_rga2_transform_is_identity(task) &&
	       !task->interp.horiz && !task->interp.verti;
}

static int rk_rga2_validate_mosaic(const struct rga_req *task)
{
	if (task->mosaic_info.mode > 4 || task->PD_mode ||
	    task->feature.global_alpha_en ||
	    !rk_rga2_dither_flags_allowed(task) || rk_rga2_task_uses_rop(task))
		return -EOPNOTSUPP;
	if (!rk_rga_same_window(&task->src, &task->dst) ||
	    !rk_rga2_transform_is_identity(task) ||
	    task->yuv2rgb_mode || task->full_csc.flag)
		return -EOPNOTSUPP;

	return 0;
}

VISIBLE_IF_KUNIT int rk_rga2_validate_rop(const struct rga_req *task,
					  u32 *rop_ctrl)
{
	if (rk_rga_feature_flags(task) != (BIT(0) | BIT(1)) ||
	    task->alpha_rop_mode != 0x1 || task->PD_mode ||
	    task->feature.global_alpha_en)
		return -EOPNOTSUPP;
	/*
	 * The common bitblt path decodes the global rotate_mode/sina/cosa
	 * transform and emits it independently of the ROP controls.
	 */
	if (!rk_rga2_same_format_and_size(task))
		return -EOPNOTSUPP;

	*rop_ctrl = rk_rga2_rop_ctrl(task->rop_code);

	return *rop_ctrl ? 0 : -EOPNOTSUPP;
}

static int rk_rga2_validate_color_key(const struct rga_req *task)
{
	u16 supported_flags = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_REAL_COLOR;

	if (task->alpha_rop_flag != supported_flags)
		return -EOPNOTSUPP;
	if (task->alpha_rop_mode != 0x11)
		return -EOPNOTSUPP;
	if (task->PD_mode != RK_RGA_ALPHA_BLEND_SRC)
		return -EOPNOTSUPP;
	if (task->src_trans_mode != 0x1e && task->src_trans_mode != 0x1f)
		return -EOPNOTSUPP;
	if (task->feature.global_alpha_en &&
	    (task->fg_global_alpha != 0xff || task->bg_global_alpha != 0xff))
		return -EOPNOTSUPP;
	if (task->rop_code || task->rgba5551_alpha.flags)
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga2_validate_quantize_value(__s16 value, bool scale)
{
	if (scale && value < 0)
		return -EINVAL;
	if (value < -255 || value > 0x3ff)
		return -EINVAL;

	return 0;
}

VISIBLE_IF_KUNIT int rk_rga2_validate_quantize(const struct rga_req *task)
{
	if (rk_rga_feature_flags(task) != BIT(8))
		return -EOPNOTSUPP;
	if (task->PD_mode || task->feature.global_alpha_en ||
	    task->rop_code || task->alpha_rop_mode)
		return -EOPNOTSUPP;
	if (!rk_rga2_is_plain_copy(task))
		return -EOPNOTSUPP;
	if (rk_rga2_validate_quantize_value(task->gr_color.gr_x_r, true) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_x_g, true) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_x_b, true) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_y_r, false) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_y_g, false) ||
	    rk_rga2_validate_quantize_value(task->gr_color.gr_y_b, false))
		return -EINVAL;

	return 0;
}

static int rk_rga2_validate_alpha_bitmap(const struct rga_req *task)
{
	u16 supported_flags = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_REAL_COLOR;

	if (task->rgba5551_alpha.flags != 1)
		return -EOPNOTSUPP;
	if (!rk_rga_img_has_addr(&task->pat))
		return -EINVAL;
	if (task->bsfilter_flag != 1)
		return -EOPNOTSUPP;
	if (rk_rga_feature_flags(task) != supported_flags)
		return -EOPNOTSUPP;
	if (task->alpha_rop_mode != 0x1 || task->rop_code)
		return -EOPNOTSUPP;
	if (task->PD_mode != RK_RGA_ALPHA_BLEND_DST_OVER)
		return -EOPNOTSUPP;
	if (task->feature.global_alpha_en &&
	    (task->fg_global_alpha != 0xff || task->bg_global_alpha != 0xff))
		return -EOPNOTSUPP;
	if (task->src.yrgb_addr == task->dst.yrgb_addr)
		return -EOPNOTSUPP;
	if (!rk_rga2_is_plain_copy(task))
		return -EOPNOTSUPP;
	if (task->pat.rotate_mode ||
	    (task->pat.rd_mode && task->pat.rd_mode != RK_RGA_RASTER_MODE) ||
	    task->pat.act_w != task->dst.act_w ||
	    task->pat.act_h != task->dst.act_h)
		return -EOPNOTSUPP;
	/* The read side has only the alpha-first 5551 layouts. */
	if (task->pat.format != RK_RGA_FORMAT_ARGB_5551 &&
	    task->pat.format != RK_RGA_FORMAT_ABGR_5551)
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga2_validate_osd_info(const struct rga_osd_info *osd)
{
	const struct rga_osd_mode_ctrl *mode = &osd->mode_ctrl;
	u16 fix_width;

	if (mode->mode > 3 || mode->direction_mode > 1 ||
	    mode->width_mode != 0 || mode->color_mode > 1 ||
	    mode->invert_flags_mode > 1 || mode->default_color_sel > 1 ||
	    mode->invert_enable > 7 || mode->invert_mode > 1)
		return -EOPNOTSUPP;
	if (!mode->block_num || mode->block_num > 32)
		return -EINVAL;
	if (mode->block_fix_width < 2 || mode->block_fix_width % 2)
		return -EINVAL;

	fix_width = mode->block_fix_width / 2 - 1;
	if (fix_width > 0x3ff || mode->flags_index > 0x3ff ||
	    mode->unfix_index > 0xf)
		return -EINVAL;

	return 0;
}

static int rk_rga2_validate_osd(const struct rga_req *task)
{
	if (!rk_rga_img_has_addr(&task->pat))
		return -EINVAL;
	if (task->bsfilter_flag != 1)
		return -EOPNOTSUPP;
	if (rk_rga_feature_flags(task) != (RK_RGA2_ALPHA_FLAG_ENABLE |
					    RK_RGA2_ALPHA_FLAG_PD_ENABLE |
					    RK_RGA2_ALPHA_FLAG_CAL_MODE))
		return -EOPNOTSUPP;
	if (task->alpha_rop_mode != 0x1 || task->rop_code ||
	    task->rgba5551_alpha.flags)
		return -EOPNOTSUPP;
	if (task->PD_mode != RK_RGA_ALPHA_BLEND_DST_OVER)
		return -EOPNOTSUPP;
	if (!task->feature.global_alpha_en ||
	    task->fg_global_alpha != 0xff || task->bg_global_alpha != 0xff)
		return -EOPNOTSUPP;
	if (!rk_rga_same_window(&task->src, &task->dst) ||
	    !rk_rga2_is_plain_copy(task))
		return -EOPNOTSUPP;
	if (task->pat.rotate_mode ||
	    (task->pat.rd_mode && task->pat.rd_mode != RK_RGA_RASTER_MODE) ||
	    task->pat.x_offset || task->pat.y_offset ||
	    task->pat.act_w != task->src.act_w ||
	    task->pat.act_h != task->src.act_h)
		return -EOPNOTSUPP;

	return rk_rga2_validate_osd_info(&task->osd_info);
}

static int rk_rga2_validate_gauss(const struct rga_req *task)
{
	if (task->gauss_config.size != 3 || !task->gauss_config.coe_ptr)
		return -EINVAL;
	if (task->alpha_rop_flag || task->PD_mode ||
	    task->rop_code || task->alpha_rop_mode)
		return -EOPNOTSUPP;

	return rk_rga2_is_plain_copy(task) ? 0 : -EOPNOTSUPP;
}

static int rk_rga2_validate_feature(const struct rga_req *task,
				    struct rk_rga2_bitblt_profile *profile)
{
	enum rk_rga2_feature feature = profile->feature;

	switch (feature) {
	case RK_RGA2_FEATURE_MOSAIC:
		return rk_rga2_validate_mosaic(task);
	case RK_RGA2_FEATURE_ALPHA_BITMAP:
		return rk_rga2_validate_alpha_bitmap(task);
	case RK_RGA2_FEATURE_OSD:
		return rk_rga2_validate_osd(task);
	case RK_RGA2_FEATURE_ROP:
		if (!rk_rga2_rop_bitblt_allowed(task))
			return -EOPNOTSUPP;
		return rk_rga2_validate_rop(task, &profile->rop_ctrl);
	default:
		break;
	}

	if (!rk_rga_in_place_bitblt_allowed(task))
		return -EOPNOTSUPP;
	if (feature == RK_RGA2_FEATURE_QUANTIZE)
		return rk_rga2_validate_quantize(task);
	if (feature == RK_RGA2_FEATURE_COLOR_KEY)
		return rk_rga2_validate_color_key(task);
	if (feature == RK_RGA2_FEATURE_GAUSS)
		return rk_rga2_validate_gauss(task);

	return rk_rga2_dither_flags_allowed(task) && !task->PD_mode &&
	       !task->feature.global_alpha_en ? 0 : -EOPNOTSUPP;
}

static int rk_rga2_validate_image(const struct rga_img_info_t *img,
				  const struct rk_rga_format_info *info,
				  bool write, struct rk_rga_img_layout *layout);

static int
rk_rga2_validate_fill_csc(const struct rga_req *task,
			  const struct rk_rga2_format *dst_fmt)
{
	u8 mode = task->yuv2rgb_mode;

	if (!(dst_fmt->info->flags & RK_RGA_FMT_YUV))
		return mode || task->full_csc.flag ? -EOPNOTSUPP : 0;
	if (!mode)
		return task->full_csc.flag ? 0 : -EOPNOTSUPP;
	if (mode & ~GENMASK(4, 2))
		return -EOPNOTSUPP;
	if (!((mode >> 2) & 0x3))
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga2_validate_color_fill(const struct rga_req *task,
				       struct rk_rga2_fill_profile *profile)
{
	int ret;

	if (task->render_mode != RK_RGA_RENDER_COLOR_FILL)
		return -EOPNOTSUPP;
	if (task->color_fill_mode)
		return -EOPNOTSUPP;
	if (task->src.yrgb_addr || task->src.uv_addr || task->src.v_addr)
		return -EOPNOTSUPP;
	if (task->pat.yrgb_addr || task->pat.uv_addr || task->pat.v_addr)
		return -EOPNOTSUPP;
	if (task->rop_mask_addr || task->LUT_addr || task->bsfilter_flag ||
	    task->color_key_min || task->color_key_max)
		return -EOPNOTSUPP;
	if (task->alpha_rop_flag || task->PD_mode ||
	    task->feature.global_alpha_en)
		return -EOPNOTSUPP;
	if (!rk_rga2_transform_is_identity(task))
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable || task->osd_info.enable ||
	    task->gauss_config.size)
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_full_csc(task);
	if (ret)
		return ret;
	if (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;

	ret = rk_rga2_find_format(task->dst.format, true, &profile->dst_fmt);
	if (ret)
		return ret;
	if (rk_rga2_format_uses_lut(task->dst.format))
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_fill_csc(task, &profile->dst_fmt);
	if (ret)
		return ret;

	return rk_rga2_validate_image(&task->dst, profile->dst_fmt.info, true,
				      &profile->dst_layout);
}

static int rk_rga2_palette_source_mode(const struct rga_req *task)
{
	u8 expected;

	switch (task->src.format) {
	case RK_RGA_FORMAT_BPP1:
		expected = 0;
		break;
	case RK_RGA_FORMAT_BPP2:
		expected = 1;
		break;
	case RK_RGA_FORMAT_BPP4:
		expected = 2;
		break;
	case RK_RGA_FORMAT_BPP8:
	case RK_RGA_FORMAT_YCBCR_400:
		expected = 3;
		break;
	default:
		return -EOPNOTSUPP;
	}

	if (task->palette_mode != expected)
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga2_validate_color_palette(const struct rga_req *task,
					  struct rk_rga2_palette_profile *profile)
{
	int ret;

	if (task->render_mode != RK_RGA_RENDER_COLOR_PALETTE)
		return -EOPNOTSUPP;
	if (task->rop_mask_addr || task->LUT_addr || task->bsfilter_flag ||
	    task->color_key_min || task->color_key_max)
		return -EOPNOTSUPP;
	if (task->alpha_rop_flag || task->PD_mode ||
	    task->feature.global_alpha_en || task->rop_code ||
	    task->alpha_rop_mode)
		return -EOPNOTSUPP;
	if (task->src.rd_mode && task->src.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;
	if (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;
	if (!rk_rga2_transform_is_identity(task))
		return -EOPNOTSUPP;
	if (task->interp.horiz || task->interp.verti)
		return -EOPNOTSUPP;
	if (task->yuv2rgb_mode || task->full_csc.flag)
		return -EOPNOTSUPP;
	if (task->mosaic_info.enable || task->osd_info.enable ||
	    task->gauss_config.size)
		return -EOPNOTSUPP;
	if (task->src.act_w != task->dst.act_w ||
	    task->src.act_h != task->dst.act_h)
		return -EOPNOTSUPP;
	if (rk_rga2_palette_source_mode(task))
		return -EOPNOTSUPP;
	if (rk_rga_img_has_addr(&task->pat) &&
	    (task->pat.format != RK_RGA_FORMAT_RGBA_8888 ||
	     (task->pat.rd_mode && task->pat.rd_mode != RK_RGA_RASTER_MODE) ||
	     task->pat.x_offset || task->pat.y_offset ||
	     task->pat.act_w != 16 || task->pat.act_h != 16 ||
	     task->pat.vir_w < 16 || task->pat.vir_h < 16))
		return -EOPNOTSUPP;

	ret = rk_rga2_find_format(task->dst.format, true, &profile->dst_fmt);
	if (ret)
		return ret;
	if (profile->dst_fmt.info->flags & (RK_RGA_FMT_YUV | RK_RGA_FMT_GREY))
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_image(&task->src,
				     rk_rga_format_info(task->src.format),
				     false, &profile->src_layout);
	if (ret)
		return ret;

	return rk_rga2_validate_image(&task->dst, profile->dst_fmt.info, true,
				      &profile->dst_layout);
}

static int rk_rga2_validate_update_palette(const struct rga_req *task)
{
	if (task->render_mode != RK_RGA_RENDER_UPDATE_PALETTE)
		return -EOPNOTSUPP;
	if (task->palette_mode > 3)
		return -EOPNOTSUPP;
	if (task->fading.g != 0xff)
		return -EOPNOTSUPP;
	if (!rk_rga_img_has_addr(&task->pat))
		return -EINVAL;
	if (task->src.yrgb_addr || task->src.uv_addr || task->src.v_addr ||
	    task->dst.yrgb_addr || task->dst.uv_addr || task->dst.v_addr)
		return -EOPNOTSUPP;
	if (task->rop_mask_addr || task->LUT_addr || task->bsfilter_flag ||
	    task->color_key_min || task->color_key_max)
		return -EOPNOTSUPP;
	if (task->alpha_rop_flag || task->PD_mode ||
	    task->feature.global_alpha_en || task->rop_code ||
	    task->alpha_rop_mode)
		return -EOPNOTSUPP;
	if (task->pat.format != RK_RGA_FORMAT_RGBA_8888 ||
	    (task->pat.rd_mode && task->pat.rd_mode != RK_RGA_RASTER_MODE))
		return -EOPNOTSUPP;
	if (task->pat.x_offset || task->pat.y_offset ||
	    task->pat.act_w != 16 || task->pat.act_h != 16 ||
	    task->pat.vir_w < 16 || task->pat.vir_h < 16)
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga2_validate_image(const struct rga_img_info_t *img,
				  const struct rk_rga_format_info *info,
				  bool write, struct rk_rga_img_layout *layout)
{
	u32 width;
	u32 height;
	int ret;

	if (!img->act_w || !img->act_h || !img->vir_w || !img->vir_h)
		return -EINVAL;

	if (check_add_overflow((u32)img->x_offset, (u32)img->act_w, &width) ||
	    check_add_overflow((u32)img->y_offset, (u32)img->act_h, &height))
		return -EOVERFLOW;

	if (width > img->vir_w || height > img->vir_h)
		return -EINVAL;
	if (width > 8192 || height > 8192)
		return -EINVAL;

	/*
	 * Mirror the BSP rga_check_channel() gate for rga2e_data: every active
	 * window is at least 2x2 and the written window at most 4096x4096.
	 * Like the BSP, only the active size is bounded; the offset is folded
	 * into the base address and stays under the 8192 canvas bound above.
	 * These are capability verdicts, so report them as unsupported rather
	 * than invalid: a wide destination then stays eligible for RGA3, and
	 * RGA3's own verdict wins when both backends refuse.
	 */
	if (img->act_w < RK_RGA2_MIN_ACT_SIZE ||
	    img->act_h < RK_RGA2_MIN_ACT_SIZE)
		return -EOPNOTSUPP;
	if (write && (img->act_w > RK_RGA2_OUTPUT_MAX_SIZE ||
		      img->act_h > RK_RGA2_OUTPUT_MAX_SIZE))
		return -EOPNOTSUPP;

	if (rk_rga2_format_uses_lut(img->format) &&
	    ((img->x_offset | img->y_offset | img->act_w | img->act_h |
	      img->vir_w | img->vir_h) & 0x1))
		return -EINVAL;
	if (img->format == RK_RGA_FORMAT_Y4 && (img->vir_w & 0x7))
		return -EINVAL;

	ret = rk_rga_validate_virtual_row_strides(img);
	if (ret)
		return ret;

	/*
	 * Four compact 10-bit pixels share five bytes, so a window can only
	 * start on a multiple of four; rk_rga2_image_offsets() would round any
	 * other start down and fetch shifted samples.
	 */
	if ((info->flags & RK_RGA_FMT_YUV10) && (img->x_offset & 3))
		return -EINVAL;

	if ((img->x_offset % info->hsub) || (img->act_w % info->hsub) ||
	    (img->vir_w % info->hsub))
		return -EINVAL;
	if ((img->y_offset % info->vsub) || (img->act_h % info->vsub) ||
	    (img->vir_h % info->vsub))
		return -EINVAL;
	/* A packed 4:2:2 macropixel holds two pixels and one chroma pair. */
	if ((info->flags & RK_RGA_FMT_PACKED_422) &&
	    ((img->x_offset | img->act_w) & 1))
		return -EINVAL;

	return rk_rga_raster_layout(img, 4, layout);
}

/* A bilinear step has 4.12 bits, so there is none for 16x and beyond. */
static int rk_rga2_plan_bilinear_down(u32 src, u32 dst,
				      struct rk_rga2_axis *axis)
{
	const u32 pixel = 1 << RK_RGA2_BILINEAR_PREC;
	u32 start = pixel / 2;
	u32 step = src * pixel / dst;
	u32 last;

	if (step > U16_MAX)
		return -EOPNOTSUPP;

	/*
	 * The last destination point must fall strictly between two source
	 * pixels, and inside the source; land on one and the step is too big.
	 */
	for (;; step--) {
		last = start + step * (dst - 1);
		if (last < (src - 1) * pixel && last % pixel)
			break;
	}
	axis->factor = step | (start << 16);
	axis->active = DIV_ROUND_UP(last, pixel) + 1;

	return 0;
}

/*
 * One axis of the scaler.  A ratio that the engine cannot run has no value.
 *
 * RGA2E covers 1/16x..16x.  The limits are the vendor driver's, which round: an
 * exact 16x passes, and downwards a little more.  Sizes have 16 bits, so nothing
 * here overflows.
 */
VISIBLE_IF_KUNIT int rk_rga2_plan_axis(u32 src, u32 dst, u8 interp,
				       struct rk_rga2_axis *axis)
{
	*axis = (struct rk_rga2_axis) { .active = src };
	if (src == dst) {
		axis->mode = RK_RGA2_SCALE_BYPASS;
		return 0;
	}

	axis->bilinear = interp == RK_RGA2_INTERP_LINEAR;
	if (src < dst) {
		axis->mode = RK_RGA2_SCALE_UP;
		axis->factor = ((src - 1) << 16) / (dst - 1) << 16;
		return (src << RK_RGA2_SCALE_SHIFT) < dst ? -EOPNOTSUPP : 0;
	}

	axis->mode = RK_RGA2_SCALE_DOWN;
	if ((src >> RK_RGA2_SCALE_SHIFT) > dst)
		return -EOPNOTSUPP;
	if (axis->bilinear)
		return rk_rga2_plan_bilinear_down(src, dst, axis);
	/* Averaging: the last step must not leave the source. */
	axis->factor = min((dst << 16) / src + 1, (dst << 16) / (src - 1));

	return 0;
}

/* 10-bit and 4:4:4 semiplanar images need the scaler in the path. */
static bool rk_rga2_format_needs_tile(const struct rk_rga2_format *fmt)
{
	return (fmt->info->flags & RK_RGA_FMT_YUV10) ||
	       (fmt->info->chroma && fmt->info->hsub == 1);
}

/*
 * The scaler runs before the turn, so it pairs the source window with the raw
 * wire destination window, which librga submits pre-swapped.
 */
VISIBLE_IF_KUNIT int rk_rga2_plan_scaler(const struct rga_req *task,
					 struct rk_rga2_bitblt_profile *profile)
{
	struct rk_rga2_axis *x = &profile->x;
	struct rk_rga2_axis *y = &profile->y;
	int ret;

	ret = rk_rga2_plan_axis(task->src.act_w, task->dst.act_w,
				task->interp.horiz, x);
	if (ret)
		return ret;
	ret = rk_rga2_plan_axis(task->src.act_h, task->dst.act_h,
				task->interp.verti, y);
	if (ret)
		return ret;

	if (x->mode == RK_RGA2_SCALE_BYPASS &&
	    y->mode == RK_RGA2_SCALE_BYPASS &&
	    !profile->transform.turns && !profile->transform.mirror &&
	    (rk_rga2_format_needs_tile(&profile->src_fmt) ||
	     rk_rga2_format_needs_tile(&profile->dst_fmt))) {
		x->mode = RK_RGA2_SCALE_FORCE_TILE;
		y->mode = RK_RGA2_SCALE_FORCE_TILE;
	}

	/*
	 * Upscaling, the bicubic filter keeps rows in a line buffer, and X is
	 * scaled before that if it makes the line shorter.  Where the line is
	 * too long the vendor driver takes the bilinear filter instead.  It has
	 * no such rule for the average filter.
	 */
	if (y->mode == RK_RGA2_SCALE_UP &&
	    task->interp.verti != RK_RGA2_INTERP_AVERAGE &&
	    min(task->src.act_w, task->dst.act_w) >= RK_RGA2_VSP_BICUBIC_LIMIT)
		y->bilinear = true;

	return 0;
}

static bool rk_rga2_is_8888_alpha(const struct rk_rga2_format *fmt)
{
	return fmt->info->bits == 32 && (fmt->info->flags & RK_RGA_FMT_ALPHA);
}

/* What a feature, or a destination of grey levels, asks of the formats. */
static int
rk_rga2_check_feature_formats(const struct rga_req *task,
			      const struct rk_rga2_bitblt_profile *profile)
{
	u16 src = profile->src_fmt.info->flags;
	u16 dst = profile->dst_fmt.info->flags;

	if (profile->feature != RK_RGA2_FEATURE_NONE &&
	    ((src | dst) & RK_RGA_FMT_YUV))
		return -EOPNOTSUPP;
	if (profile->feature == RK_RGA2_FEATURE_COLOR_KEY &&
	    !(src & dst & RK_RGA_FMT_ALPHA))
		return -EOPNOTSUPP;
	if (profile->feature == RK_RGA2_FEATURE_OSD &&
	    (!rk_rga2_is_8888_alpha(&profile->src_fmt) ||
	     !rk_rga2_is_8888_alpha(&profile->pat_fmt)))
		return -EOPNOTSUPP;
	/* No feature reaches a Y4/Y8 destination: none can read one. */
	if (rk_rga2_format_uses_lut(task->dst.format) &&
	    (task->dither_mode > 1 || !rk_rga2_transform_is_identity(task) ||
	     task->src.act_w != task->dst.act_w ||
	     task->src.act_h != task->dst.act_h))
		return -EOPNOTSUPP;

	return 0;
}

VISIBLE_IF_KUNIT int
rk_rga2_validate_bitblt(const struct rga_req *task,
			struct rk_rga2_bitblt_profile *profile)
{
	struct rga_img_info_t dst = rk_rga_canvas_dst(task);
	bool uses_pat;
	int ret;

	memset(profile, 0, sizeof(*profile));

	if (task->render_mode != RK_RGA_RENDER_BITBLT)
		return -EOPNOTSUPP;
	if (task->rop_mask_addr || task->LUT_addr)
		return -EOPNOTSUPP;
	ret = rk_rga2_decode_feature(task, &profile->feature);
	if (ret)
		return ret;
	uses_pat = profile->feature == RK_RGA2_FEATURE_ALPHA_BITMAP ||
		   profile->feature == RK_RGA2_FEATURE_OSD;
	if (!uses_pat &&
	    (task->bsfilter_flag || rk_rga_img_has_addr(&task->pat)))
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_feature(task, profile);
	if (ret)
		return ret;
	profile->dither = rk_rga2_dither(task);
	ret = rk_rga_decode_transform(task, RK_RGA_MIRROR_ONCE, &profile->transform);
	if (ret)
		return ret;
	ret = rk_rga2_validate_full_csc(task);
	if (ret)
		return ret;
	if (task->src.rd_mode && task->src.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;
	if (task->dst.rd_mode && task->dst.rd_mode != RK_RGA_RASTER_MODE)
		return -EOPNOTSUPP;
	if (task->interp.horiz > RK_RGA2_INTERP_AVERAGE ||
	    task->interp.verti > RK_RGA2_INTERP_AVERAGE)
		return -EOPNOTSUPP;

	ret = rk_rga2_find_format(task->src.format, false,
				  &profile->src_fmt);
	if (ret)
		return ret;
	ret = rk_rga2_find_format(task->dst.format, true,
				  &profile->dst_fmt);
	if (ret)
		return ret;
	if (uses_pat) {
		ret = rk_rga2_find_format(task->pat.format, false,
					  &profile->pat_fmt);
		if (ret)
			return ret;
	}
	if ((profile->src_fmt.info->flags & RK_RGA_FMT_YUV10) &&
	    !rk_rga_img_yuv10_compact(&task->src))
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_image(&task->src, profile->src_fmt.info, false,
				     &profile->src_layout);
	if (ret)
		return ret;
	ret = rk_rga2_validate_image(&dst, profile->dst_fmt.info, true,
				     &profile->dst_layout);
	if (ret)
		return ret;
	ret = rk_rga2_plan_scaler(task, profile);
	if (ret)
		return ret;
	if (uses_pat) {
		ret = rk_rga2_validate_image(&task->pat, profile->pat_fmt.info,
					     false, &profile->pat_layout);
		if (ret)
			return ret;
	}

	return rk_rga2_check_feature_formats(task, profile);
}

/* Can RGA2 run @task, and with which profile? */
int rk_rga2_validate(const struct rga_req *task, union rk_rga_profile *profile)
{
	switch (task->render_mode) {
	case RK_RGA_RENDER_BITBLT:
		return rk_rga2_validate_bitblt(task, &profile->rga2_bitblt);
	case RK_RGA_RENDER_COLOR_FILL:
		return rk_rga2_validate_color_fill(task, &profile->rga2_fill);
	case RK_RGA_RENDER_COLOR_PALETTE:
		return rk_rga2_validate_color_palette(task,
						      &profile->rga2_palette);
	case RK_RGA_RENDER_UPDATE_PALETTE:
		return rk_rga2_validate_update_palette(task);
	default:
		return -EOPNOTSUPP;
	}
}
