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

static bool rk_rga2_global_alpha_is_opaque(const struct rga_req *req)
{
	return !req->feature.global_alpha_en ||
	       (req->fg_global_alpha == 0xff && req->bg_global_alpha == 0xff);
}

static int rk_rga2_validate_full_csc(const struct rga_req *req)
{
	if (!req->full_csc.flag)
		return 0;
	if (req->full_csc.flag & ~RK_RGA_FULL_CSC_ENABLE)
		return -EOPNOTSUPP;
	if (!req->feature.full_csc_clip_en)
		return 0;
	if (req->full_csc_clip.y.max > 0xff ||
	    req->full_csc_clip.y.min > 0xff ||
	    req->full_csc_clip.uv.max > 0xff ||
	    req->full_csc_clip.uv.min > 0xff)
		return -EINVAL;

	return 0;
}

/*
 * Raw rotation fields cannot answer this: librga leaves cosa at 1.0 (65536) in
 * a request that does not rotate.
 */
static bool rk_rga2_transform_is_identity(const struct rga_req *req)
{
	struct rk_rga_transform transform;

	return !rk_rga_decode_transform(req, RK_RGA_MIRROR_ONCE, &transform) &&
	       !transform.turns && !transform.mirror;
}

VISIBLE_IF_KUNIT bool rk_rga2_dither_flags_allowed(const struct rga_req *req)
{
	u16 flags = req->alpha_rop_flag;

	if (rk_rga_format_is_565(req->dst.format))
		return !(flags & ~RK_RGA_FLAG_DITHER_DOWN);
	if (!rk_rga2_format_uses_lut(req->dst.format))
		return !flags;
	if (flags & ~(RK_RGA_FLAG_ALPHA_ROP | RK_RGA_FLAG_DITHER_DOWN))
		return false;

	return !(flags & RK_RGA_FLAG_DITHER_DOWN) ||
	       (flags & RK_RGA_FLAG_ALPHA_ROP);
}

/* The dither bits of DST_INFO.  565 has one method, a map of grey levels two. */
static u32 rk_rga2_dither(const struct rga_req *req)
{
	u32 down = FIELD_PREP(RK_RGA2_DST_DITHER_DOWN_EN,
			      req->alpha_rop_flag >> 5);

	if (rk_rga2_format_uses_lut(req->dst.format))
		return down | FIELD_PREP(RK_RGA2_DST_DITHER_MODE,
					 req->dither_mode);

	return rk_rga_format_is_565(req->dst.format) ? down : 0;
}

VISIBLE_IF_KUNIT bool rk_rga2_req_uses_rop(const struct rga_req *req)
{
	return req->rop_code ||
	       (!rk_rga2_dither_flags_allowed(req) &&
		(rk_rga_feature_flags(req) & ~RK_RGA_FLAG_QUANTIZE)) ||
	       req->alpha_rop_mode;
}

VISIBLE_IF_KUNIT bool rk_rga2_rop_bitblt_allowed(const struct rga_req *req)
{
	struct rga_img_info_t dst = rk_rga_canvas_dst(req);

	if (!req->src.yrgb_addr)
		return false;
	if (req->src.yrgb_addr != req->dst.yrgb_addr)
		return true;
	if (!rk_rga_same_surface_and_size(&req->src, &req->dst))
		return false;

	return rk_rga_img_rects_disjoint(&req->src, &dst);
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
static int rk_rga2_decode_feature(const struct rga_req *req,
				  enum rk_rga2_feature *feature)
{
	const bool requested[] = {
		[RK_RGA2_FEATURE_MOSAIC] = req->mosaic_info.enable,
		[RK_RGA2_FEATURE_ALPHA_BITMAP] =
			req->rgba5551_alpha.flags & BIT(0),
		[RK_RGA2_FEATURE_QUANTIZE] =
			req->alpha_rop_flag & RK_RGA_FLAG_QUANTIZE,
		[RK_RGA2_FEATURE_COLOR_KEY] =
			req->color_key_min || req->color_key_max,
		[RK_RGA2_FEATURE_GAUSS] = req->gauss_config.size,
		[RK_RGA2_FEATURE_OSD] = req->osd_info.enable,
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
	if (*feature == RK_RGA2_FEATURE_NONE && rk_rga2_req_uses_rop(req))
		*feature = RK_RGA2_FEATURE_ROP;

	return 0;
}

static bool rk_rga2_feature_uses_pattern(enum rk_rga2_feature feature)
{
	return feature == RK_RGA2_FEATURE_ALPHA_BITMAP ||
	       feature == RK_RGA2_FEATURE_OSD;
}

static bool rk_rga2_same_format_and_size(const struct rga_req *req)
{
	return req->src.format == req->dst.format &&
	       req->src.act_w == req->dst.act_w &&
	       req->src.act_h == req->dst.act_h &&
	       !req->yuv2rgb_mode && !req->full_csc.flag;
}

/* Quantize, Gauss, OSD and alpha-bitmap run only on a one-to-one copy. */
static bool rk_rga2_is_plain_copy(const struct rga_req *req)
{
	return rk_rga2_same_format_and_size(req) &&
	       rk_rga2_transform_is_identity(req) &&
	       !req->interp.horiz && !req->interp.verti;
}

static int rk_rga2_validate_mosaic(const struct rga_req *req)
{
	if (req->mosaic_info.mode > 4 || req->PD_mode ||
	    req->feature.global_alpha_en ||
	    !rk_rga2_dither_flags_allowed(req) || rk_rga2_req_uses_rop(req))
		return -EOPNOTSUPP;
	if (!rk_rga_same_window(&req->src, &req->dst) ||
	    !rk_rga2_transform_is_identity(req) ||
	    req->yuv2rgb_mode || req->full_csc.flag)
		return -EOPNOTSUPP;

	return 0;
}

VISIBLE_IF_KUNIT int rk_rga2_validate_rop(const struct rga_req *req,
					  u32 *rop_ctrl)
{
	if (rk_rga_feature_flags(req) !=
		    (RK_RGA_FLAG_ALPHA_ROP | RK_RGA_FLAG_ROP) ||
	    req->alpha_rop_mode != 0x1 || req->PD_mode ||
	    req->feature.global_alpha_en)
		return -EOPNOTSUPP;
	/*
	 * The common bitblt path decodes the global rotate_mode/sina/cosa
	 * transform and emits it independently of the ROP controls.
	 */
	if (!rk_rga2_same_format_and_size(req))
		return -EOPNOTSUPP;

	*rop_ctrl = rk_rga2_rop_ctrl(req->rop_code);

	return *rop_ctrl ? 0 : -EOPNOTSUPP;
}

static int rk_rga2_validate_color_key(const struct rga_req *req)
{
	if (req->alpha_rop_flag !=
	    (RK_RGA_FLAGS_BLEND | RK_RGA_FLAG_REAL_COLOR))
		return -EOPNOTSUPP;
	if (req->alpha_rop_mode != RK_RGA_COLOR_KEY_ALPHA_MODE)
		return -EOPNOTSUPP;
	if (req->PD_mode != RK_RGA_ALPHA_BLEND_SRC)
		return -EOPNOTSUPP;
	if (req->src_trans_mode != RK_RGA_COLOR_KEY_NORMAL &&
	    req->src_trans_mode != RK_RGA_COLOR_KEY_INVERTED)
		return -EOPNOTSUPP;
	if (!rk_rga2_global_alpha_is_opaque(req))
		return -EOPNOTSUPP;
	if (req->rop_code || req->rgba5551_alpha.flags)
		return -EOPNOTSUPP;

	return 0;
}

static bool rk_rga2_in_range(s16 r, s16 g, s16 b, s16 low, s16 high)
{
	return min3(r, g, b) >= low && max3(r, g, b) <= high;
}

VISIBLE_IF_KUNIT int rk_rga2_validate_quantize(const struct rga_req *req)
{
	const struct rga_color_fill_t *color = &req->gr_color;

	if (rk_rga_feature_flags(req) != RK_RGA_FLAG_QUANTIZE)
		return -EOPNOTSUPP;
	if (req->PD_mode || req->feature.global_alpha_en ||
	    req->rop_code || req->alpha_rop_mode)
		return -EOPNOTSUPP;
	if (!rk_rga2_is_plain_copy(req))
		return -EOPNOTSUPP;
	if (!rk_rga2_in_range(color->gr_x_r, color->gr_x_g, color->gr_x_b,
			      0, 0x3ff) ||
	    !rk_rga2_in_range(color->gr_y_r, color->gr_y_g, color->gr_y_b,
			      -255, 0x3ff))
		return -EINVAL;

	return 0;
}

/* The pattern lies on the whole destination window. */
static bool rk_rga2_pattern_covers_dst(const struct rga_req *req)
{
	return !req->pat.rotate_mode && rk_rga_img_is_raster(&req->pat) &&
	       req->pat.act_w == req->dst.act_w &&
	       req->pat.act_h == req->dst.act_h;
}

static int rk_rga2_validate_alpha_bitmap(const struct rga_req *req)
{
	if (req->rgba5551_alpha.flags != 1)
		return -EOPNOTSUPP;
	if (!rk_rga_img_has_addr(&req->pat))
		return -EINVAL;
	if (req->bsfilter_flag != 1)
		return -EOPNOTSUPP;
	if (rk_rga_feature_flags(req) !=
	    (RK_RGA_FLAGS_BLEND | RK_RGA_FLAG_REAL_COLOR))
		return -EOPNOTSUPP;
	if (req->alpha_rop_mode != 0x1 || req->rop_code)
		return -EOPNOTSUPP;
	if (req->PD_mode != RK_RGA_ALPHA_BLEND_DST_OVER)
		return -EOPNOTSUPP;
	if (!rk_rga2_global_alpha_is_opaque(req))
		return -EOPNOTSUPP;
	if (req->src.yrgb_addr == req->dst.yrgb_addr)
		return -EOPNOTSUPP;
	if (!rk_rga2_is_plain_copy(req) || !rk_rga2_pattern_covers_dst(req))
		return -EOPNOTSUPP;
	/* The read side has only the alpha-first 5551 layouts. */
	if (req->pat.format != RK_RGA_FORMAT_ARGB_5551 &&
	    req->pat.format != RK_RGA_FORMAT_ABGR_5551)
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

static int rk_rga2_validate_osd(const struct rga_req *req)
{
	if (!rk_rga_img_has_addr(&req->pat))
		return -EINVAL;
	if (req->bsfilter_flag != 1)
		return -EOPNOTSUPP;
	if (rk_rga_feature_flags(req) != RK_RGA_FLAGS_BLEND)
		return -EOPNOTSUPP;
	if (req->alpha_rop_mode != 0x1 || req->rop_code ||
	    req->rgba5551_alpha.flags)
		return -EOPNOTSUPP;
	if (req->PD_mode != RK_RGA_ALPHA_BLEND_DST_OVER)
		return -EOPNOTSUPP;
	if (!req->feature.global_alpha_en ||
	    !rk_rga2_global_alpha_is_opaque(req))
		return -EOPNOTSUPP;
	if (!rk_rga_same_window(&req->src, &req->dst) ||
	    !rk_rga2_is_plain_copy(req))
		return -EOPNOTSUPP;
	if (!rk_rga2_pattern_covers_dst(req) ||
	    req->pat.x_offset || req->pat.y_offset)
		return -EOPNOTSUPP;

	return rk_rga2_validate_osd_info(&req->osd_info);
}

static int rk_rga2_validate_gauss(const struct rga_req *req)
{
	/* The job has the weights, so they are three. */
	if (req->alpha_rop_flag || req->PD_mode ||
	    req->rop_code || req->alpha_rop_mode)
		return -EOPNOTSUPP;

	return rk_rga2_is_plain_copy(req) ? 0 : -EOPNOTSUPP;
}

static int rk_rga2_validate_feature(const struct rga_req *req,
				    struct rk_rga2_bitblt_profile *profile)
{
	enum rk_rga2_feature feature = profile->feature;

	switch (feature) {
	case RK_RGA2_FEATURE_MOSAIC:
		return rk_rga2_validate_mosaic(req);
	case RK_RGA2_FEATURE_ALPHA_BITMAP:
		return rk_rga2_validate_alpha_bitmap(req);
	case RK_RGA2_FEATURE_OSD:
		return rk_rga2_validate_osd(req);
	case RK_RGA2_FEATURE_ROP:
		if (!rk_rga2_rop_bitblt_allowed(req))
			return -EOPNOTSUPP;
		return rk_rga2_validate_rop(req, &profile->rop_ctrl);
	default:
		break;
	}

	if (!rk_rga_in_place_bitblt_allowed(req))
		return -EOPNOTSUPP;
	if (feature == RK_RGA2_FEATURE_QUANTIZE)
		return rk_rga2_validate_quantize(req);
	if (feature == RK_RGA2_FEATURE_COLOR_KEY)
		return rk_rga2_validate_color_key(req);
	if (feature == RK_RGA2_FEATURE_GAUSS)
		return rk_rga2_validate_gauss(req);

	return rk_rga2_dither_flags_allowed(req) && !req->PD_mode &&
	       !req->feature.global_alpha_en ? 0 : -EOPNOTSUPP;
}

/* Fills in the layout.  The format has been found before. */
static int rk_rga2_validate_image(const struct rga_img_info_t *img, bool write,
				  struct rk_rga2_image *image)
{
	const struct rk_rga_format_info *info = image->fmt.info;
	u32 width = img->x_offset + img->act_w;
	u32 height = img->y_offset + img->act_h;
	int ret;

	if (!img->act_w || !img->act_h || !img->vir_w || !img->vir_h)
		return -EINVAL;
	if (width > img->vir_w || height > img->vir_h)
		return -EINVAL;
	if (width > RK_RGA_CANVAS_MAX_SIZE || height > RK_RGA_CANVAS_MAX_SIZE)
		return -EINVAL;

	/*
	 * The vendor driver's limits for the window.  They are about what the
	 * engine can do, so the errno leaves a wide destination to RGA3, and
	 * lets RGA3's verdict win if both refuse.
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

	return rk_rga_raster_layout(img, 4, &image->layout);
}

static int
rk_rga2_validate_fill_csc(const struct rga_req *req,
			  const struct rk_rga2_format *fmt)
{
	u8 mode = req->yuv2rgb_mode;

	if (!(fmt->info->flags & RK_RGA_FMT_YUV))
		return mode || req->full_csc.flag ? -EOPNOTSUPP : 0;
	if (!mode)
		return req->full_csc.flag ? 0 : -EOPNOTSUPP;
	if (mode & ~GENMASK(4, 2))
		return -EOPNOTSUPP;
	if (!((mode >> 2) & 0x3))
		return -EOPNOTSUPP;

	return 0;
}

/* Nothing that only a bitblt has. */
static bool rk_rga2_is_plain_render(const struct rga_req *req)
{
	return !req->rop_mask_addr && !req->LUT_addr &&
	       !req->bsfilter_flag &&
	       !req->color_key_min && !req->color_key_max &&
	       !req->alpha_rop_flag && !req->PD_mode &&
	       !req->feature.global_alpha_en;
}

/* A palette comes as an image, 16 pixels wide and high. */
static bool rk_rga2_is_palette_table(const struct rga_img_info_t *img)
{
	return img->format == RK_RGA_FORMAT_RGBA_8888 &&
	       rk_rga_img_is_raster(img) && !img->x_offset && !img->y_offset &&
	       img->act_w == 16 && img->act_h == 16 &&
	       img->vir_w >= 16 && img->vir_h >= 16;
}

static int rk_rga2_validate_color_fill(const struct rga_req *req,
				       struct rk_rga2_fill_profile *profile)
{
	int ret;

	if (req->color_fill_mode || !rk_rga2_is_plain_render(req))
		return -EOPNOTSUPP;
	if (rk_rga_img_has_addr(&req->src) || rk_rga_img_has_addr(&req->pat))
		return -EOPNOTSUPP;
	if (!rk_rga2_transform_is_identity(req))
		return -EOPNOTSUPP;
	if (req->mosaic_info.enable || req->osd_info.enable ||
	    req->gauss_config.size)
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_full_csc(req);
	if (ret)
		return ret;
	if (!rk_rga_img_is_raster(&req->dst))
		return -EOPNOTSUPP;

	ret = rk_rga2_find_format(req->dst.format, true, &profile->dst.fmt);
	if (ret)
		return ret;
	if (rk_rga2_format_uses_lut(req->dst.format))
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_fill_csc(req, &profile->dst.fmt);
	if (ret)
		return ret;

	return rk_rga2_validate_image(&req->dst, true, &profile->dst);
}

/* librga gives the depth twice: by the format, and by its log2 here. */
static bool rk_rga2_palette_mode_fits(const struct rga_req *req)
{
	const struct rk_rga_format_info *info =
		rk_rga_format_info(req->src.format);

	if (!rk_rga_format_has(req->src.format, RK_RGA_FMT_PALETTE) &&
	    req->src.format != RK_RGA_FORMAT_YCBCR_400)
		return false;

	return req->palette_mode == ilog2(info->bits);
}

static int rk_rga2_validate_color_palette(const struct rga_req *req,
					  struct rk_rga2_palette_profile *profile)
{
	int ret;

	if (!rk_rga2_is_plain_render(req) || req->rop_code ||
	    req->alpha_rop_mode)
		return -EOPNOTSUPP;
	if (!rk_rga_img_is_raster(&req->src) || !rk_rga_img_is_raster(&req->dst))
		return -EOPNOTSUPP;
	if (!rk_rga2_transform_is_identity(req))
		return -EOPNOTSUPP;
	if (req->interp.horiz || req->interp.verti)
		return -EOPNOTSUPP;
	if (req->yuv2rgb_mode || req->full_csc.flag)
		return -EOPNOTSUPP;
	if (req->mosaic_info.enable || req->osd_info.enable ||
	    req->gauss_config.size)
		return -EOPNOTSUPP;
	if (req->src.act_w != req->dst.act_w ||
	    req->src.act_h != req->dst.act_h)
		return -EOPNOTSUPP;
	if (!rk_rga2_palette_mode_fits(req))
		return -EOPNOTSUPP;
	if (rk_rga_img_has_addr(&req->pat) &&
	    !rk_rga2_is_palette_table(&req->pat))
		return -EOPNOTSUPP;

	ret = rk_rga2_find_format(req->dst.format, true, &profile->dst.fmt);
	if (ret)
		return ret;
	if (profile->dst.fmt.info->flags & (RK_RGA_FMT_YUV | RK_RGA_FMT_GREY))
		return -EOPNOTSUPP;
	profile->src.fmt.info = rk_rga_format_info(req->src.format);
	ret = rk_rga2_validate_image(&req->src, false, &profile->src);
	if (ret)
		return ret;

	return rk_rga2_validate_image(&req->dst, true, &profile->dst);
}

static int rk_rga2_validate_update_palette(const struct rga_req *req)
{
	if (req->palette_mode > 3 || req->fading.g != 0xff)
		return -EOPNOTSUPP;
	if (!rk_rga_img_has_addr(&req->pat))
		return -EINVAL;
	if (rk_rga_img_has_addr(&req->src) || rk_rga_img_has_addr(&req->dst))
		return -EOPNOTSUPP;
	if (!rk_rga2_is_plain_render(req) || req->rop_code ||
	    req->alpha_rop_mode)
		return -EOPNOTSUPP;
	if (!rk_rga2_is_palette_table(&req->pat))
		return -EOPNOTSUPP;

	return 0;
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
static int rk_rga2_plan_scaler(const struct rga_req *req,
			       struct rk_rga2_bitblt_profile *profile)
{
	struct rk_rga2_axis *x = &profile->x;
	struct rk_rga2_axis *y = &profile->y;
	int ret;

	ret = rk_rga2_plan_axis(req->src.act_w, req->dst.act_w,
				req->interp.horiz, x);
	if (ret)
		return ret;
	ret = rk_rga2_plan_axis(req->src.act_h, req->dst.act_h,
				req->interp.verti, y);
	if (ret)
		return ret;

	if (x->mode == RK_RGA2_SCALE_BYPASS &&
	    y->mode == RK_RGA2_SCALE_BYPASS &&
	    !profile->transform.turns && !profile->transform.mirror &&
	    (rk_rga2_format_needs_tile(&profile->src.fmt) ||
	     rk_rga2_format_needs_tile(&profile->dst.fmt))) {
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
	    req->interp.verti != RK_RGA2_INTERP_AVERAGE &&
	    min(req->src.act_w, req->dst.act_w) >= RK_RGA2_VSP_BICUBIC_LIMIT)
		y->bilinear = true;

	return 0;
}

static bool rk_rga2_is_8888_alpha(const struct rk_rga2_format *fmt)
{
	return fmt->info->bits == 32 && (fmt->info->flags & RK_RGA_FMT_ALPHA);
}

/* What a feature, or a destination of grey levels, asks of the formats. */
static int
rk_rga2_check_feature_formats(const struct rga_req *req,
			      const struct rk_rga2_bitblt_profile *profile)
{
	u16 src = profile->src.fmt.info->flags;
	u16 dst = profile->dst.fmt.info->flags;

	if (profile->feature != RK_RGA2_FEATURE_NONE &&
	    ((src | dst) & RK_RGA_FMT_YUV))
		return -EOPNOTSUPP;
	if (profile->feature == RK_RGA2_FEATURE_COLOR_KEY &&
	    !(src & dst & RK_RGA_FMT_ALPHA))
		return -EOPNOTSUPP;
	if (profile->feature == RK_RGA2_FEATURE_OSD &&
	    (!rk_rga2_is_8888_alpha(&profile->src.fmt) ||
	     !rk_rga2_is_8888_alpha(&profile->pat.fmt)))
		return -EOPNOTSUPP;
	/* No feature reaches a Y4/Y8 destination: none can read one. */
	if (rk_rga2_format_uses_lut(req->dst.format) &&
	    (req->dither_mode > 1 || !rk_rga2_transform_is_identity(req) ||
	     req->src.act_w != req->dst.act_w ||
	     req->src.act_h != req->dst.act_h))
		return -EOPNOTSUPP;

	return 0;
}

/* What the task asks for, before its images are looked at. */
static int rk_rga2_validate_request(const struct rga_req *req,
				    struct rk_rga2_bitblt_profile *profile)
{
	int ret;

	if (req->rop_mask_addr || req->LUT_addr)
		return -EOPNOTSUPP;
	ret = rk_rga2_decode_feature(req, &profile->feature);
	if (ret)
		return ret;
	if (!rk_rga2_feature_uses_pattern(profile->feature) &&
	    (req->bsfilter_flag || rk_rga_img_has_addr(&req->pat)))
		return -EOPNOTSUPP;
	ret = rk_rga2_validate_feature(req, profile);
	if (ret)
		return ret;
	ret = rk_rga_decode_transform(req, RK_RGA_MIRROR_ONCE,
				      &profile->transform);
	if (ret)
		return ret;
	ret = rk_rga2_validate_full_csc(req);
	if (ret)
		return ret;
	if (!rk_rga_img_is_raster(&req->src) || !rk_rga_img_is_raster(&req->dst))
		return -EOPNOTSUPP;
	if (req->interp.horiz > RK_RGA2_INTERP_AVERAGE ||
	    req->interp.verti > RK_RGA2_INTERP_AVERAGE)
		return -EOPNOTSUPP;
	profile->dither = rk_rga2_dither(req);

	return 0;
}

static int rk_rga2_find_formats(const struct rga_req *req,
				struct rk_rga2_bitblt_profile *profile)
{
	int ret;

	ret = rk_rga2_find_format(req->src.format, false, &profile->src.fmt);
	if (ret)
		return ret;
	ret = rk_rga2_find_format(req->dst.format, true, &profile->dst.fmt);
	if (ret)
		return ret;
	if (rk_rga2_feature_uses_pattern(profile->feature)) {
		ret = rk_rga2_find_format(req->pat.format, false,
					  &profile->pat.fmt);
		if (ret)
			return ret;
	}
	if ((profile->src.fmt.info->flags & RK_RGA_FMT_YUV10) &&
	    !rk_rga_img_yuv10_compact(&req->src))
		return -EOPNOTSUPP;

	return 0;
}

VISIBLE_IF_KUNIT int
rk_rga2_validate_bitblt(const struct rga_req *req,
			struct rk_rga2_bitblt_profile *profile)
{
	struct rga_img_info_t dst = rk_rga_canvas_dst(req);
	int ret;

	memset(profile, 0, sizeof(*profile));
	ret = rk_rga2_validate_request(req, profile);
	if (ret)
		return ret;
	ret = rk_rga2_find_formats(req, profile);
	if (ret)
		return ret;
	ret = rk_rga2_validate_image(&req->src, false, &profile->src);
	if (ret)
		return ret;
	ret = rk_rga2_validate_image(&dst, true, &profile->dst);
	if (ret)
		return ret;
	ret = rk_rga2_plan_scaler(req, profile);
	if (ret)
		return ret;
	if (profile->pat.fmt.info) {
		ret = rk_rga2_validate_image(&req->pat, false, &profile->pat);
		if (ret)
			return ret;
	}

	return rk_rga2_check_feature_formats(req, profile);
}

/* Can RGA2 run @req, and with which profile? */
int rk_rga2_validate(const struct rga_req *req, union rk_rga_profile *profile)
{
	switch (req->render_mode) {
	case RK_RGA_RENDER_BITBLT:
		return rk_rga2_validate_bitblt(req, &profile->rga2_bitblt);
	case RK_RGA_RENDER_COLOR_FILL:
		return rk_rga2_validate_color_fill(req, &profile->rga2_fill);
	case RK_RGA_RENDER_COLOR_PALETTE:
		return rk_rga2_validate_color_palette(req,
						      &profile->rga2_palette);
	case RK_RGA_RENDER_UPDATE_PALETTE:
		return rk_rga2_validate_update_palette(req);
	default:
		return -EOPNOTSUPP;
	}
}
