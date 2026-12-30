// SPDX-License-Identifier: GPL-2.0-only
/* Can RGA3 run a task?  See rga2_validate.c, which does the same for RGA2. */

#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga3_regs.h"

VISIBLE_IF_KUNIT int rk_rga3_hw_rd_mode(u32 user_mode, u32 *hw_mode)
{
	switch (user_mode) {
	case 0:
	case RK_RGA_RASTER_MODE:
		*hw_mode = RK_RGA3_MODE_RASTER;
		return 0;
	case RK_RGA_FBC_MODE:
		*hw_mode = RK_RGA3_MODE_FBC;
		return 0;
	case RK_RGA_TILE_MODE:
		*hw_mode = RK_RGA3_MODE_TILE;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/*
 * One axis of the scaler.  A ratio that the engine cannot run has no value.
 *
 * RGA3 covers 1/8x..8x.  As for RGA2 the limits are the vendor driver's, which
 * let an exact 8x pass; what is beyond them is left to RGA2, which goes to 16x.
 */
VISIBLE_IF_KUNIT int rk_rga3_plan_axis(u32 src, u32 dst,
				       struct rk_rga3_axis *axis)
{
	*axis = (struct rk_rga3_axis) { };
	if (src == dst) {
		axis->bypass = true;
		return 0;
	}

	if (src < dst) {
		/* The last step must end short of the last source pixel. */
		axis->up = true;
		axis->factor = DIV_ROUND_UP(RK_RGA3_FACTOR_MAX * (src - 1),
					    dst - 1) - 1;
		return (src << 3) < dst ? -EOPNOTSUPP : 0;
	}

	axis->factor = RK_RGA3_FACTOR_MAX * (dst - 1) / (src - 1) + 1;

	return (src >> 3) > dst ? -EOPNOTSUPP : 0;
}

/* The scaler runs after the turn, so @dst is the window on the canvas. */
static int rk_rga3_plan_scaler(const struct rga_img_info_t *src,
			       const struct rga_img_info_t *dst,
			       struct rk_rga3_bitblt_profile *profile)
{
	bool rot_90 = profile->transform.rot_90;
	int ret;

	ret = rk_rga3_plan_axis(rot_90 ? src->act_h : src->act_w, dst->act_w,
				&profile->x);
	if (ret)
		return ret;

	return rk_rga3_plan_axis(rot_90 ? src->act_w : src->act_h, dst->act_h,
				 &profile->y);
}

VISIBLE_IF_KUNIT int rk_rga3_validate_tile_image(const struct rga_img_info_t *img,
						 bool input)
{
	if (img->rd_mode != RK_RGA_TILE_MODE)
		return 0;

	/*
	 * TILE8x8 stores complete 8-line blocks. The librga contract requires
	 * active width/height and both virtual strides to be 8-aligned.
	 */
	if ((img->act_w | img->act_h | img->vir_w | img->vir_h) & 0x7)
		return -EINVAL;

	/*
	 * The librga TILE8x8 contract additionally requires input-channel
	 * width/height strides to be 16-aligned. This also contains RGA3's
	 * 16-aligned SRC_SIZE within the tightly sized import.
	 */
	if (input && ((img->vir_w | img->vir_h) & 0xf))
		return -EINVAL;

	/* RGA3's non-raster encoding has no incompact TILE representation. */
	if (rk_rga_format_has(img->format, RK_RGA_FMT_YUV10) &&
	    !rk_rga_img_yuv10_compact(img))
		return -EOPNOTSUPP;

	/*
	 * The semiplanar tile contract requires a 16-byte width stride,
	 * matching RGA3's byte_stride_align. 10-bit vir_w is already a byte
	 * stride (see rk_rga_img_layout()), so one rule covers both
	 * depths. librga's own rga_check_align() only ever emits 10-bit
	 * strides whose byte form is a multiple of 80, so this accepts
	 * everything current userspace can produce.
	 */
	if (img->vir_w & 0xf)
		return -EINVAL;

	return 0;
}

VISIBLE_IF_KUNIT int rk_rga3_validate_image(const struct rga_img_info_t *img, bool write)
{
	u32 max_size = write ? RK_RGA3_OUTPUT_MAX_SIZE : RK_RGA3_INPUT_MAX_SIZE;
	u32 width = img->x_offset + img->act_w;
	u32 height = img->y_offset + img->act_h;
	struct rk_rga_img_layout layout;
	int ret;

	if (!img->act_w || !img->act_h || !img->vir_w || !img->vir_h)
		return -EINVAL;
	/* The errno leaves smaller windows to RGA2, which goes down to 2x2. */
	if (img->act_w < RK_RGA3_MIN_WIDTH || img->act_h < RK_RGA3_MIN_HEIGHT)
		return -EOPNOTSUPP;
	if (width > img->vir_w || height > img->vir_h)
		return -EINVAL;
	if (width > max_size || height > max_size)
		return -EINVAL;

	ret = rk_rga_validate_virtual_row_strides(img);
	if (ret)
		return ret;
	if (img->rd_mode && img->rd_mode != RK_RGA_RASTER_MODE)
		return rk_rga3_validate_tile_image(img, !write);

	return rk_rga_raster_layout(img, 16, &layout);
}

static int rk_rga3_validate_yuv_geometry(const struct rga_img_info_t *img,
					 const struct rk_rga_format_info *info)
{
	u32 height_alignment;
	u32 width_alignment;

	if (!(info->flags & RK_RGA_FMT_YUV))
		return 0;

	/*
	 * Horizontal crop and width alignment follows the packed pixel depth.
	 * Vertical alignment follows chroma subsampling: 4:2:0 keeps the
	 * librga crop rule and even heights, while 4:2:2 permits any scanline.
	 * This matters for P210 fields and slices whose y offset is odd.
	 */
	width_alignment = info->flags & RK_RGA_FMT_YUV10 ? 4 : 2;
	height_alignment = info->vsub == 2 ? width_alignment : 1;
	if ((img->x_offset % width_alignment) ||
	    (img->y_offset % height_alignment) ||
	    (img->act_w % width_alignment) ||
	    (img->vir_w % width_alignment) ||
	    (info->vsub == 2 && ((img->act_h & 1) || (img->vir_h & 1))))
		return -EINVAL;

	return 0;
}

/* Fill in @image.  Its mode is known already. */
static int rk_rga3_decode_image(const struct rga_img_info_t *img, bool write,
				struct rk_rga3_image *image)
{
	const struct rk_rga_format_info *info;
	int ret;

	ret = rk_rga3_find_format(img->format, write, &image->fmt);
	if (ret)
		return ret;
	info = image->fmt.info;
	ret = rk_rga3_validate_yuv_geometry(img, info);
	if (ret)
		return ret;

	if (info->flags & RK_RGA_FMT_YUV10) {
		image->yuv10_compact = image->mode == RK_RGA3_MODE_FBC ||
				       rk_rga_img_yuv10_compact(img);
		image->yuv10_endian = image->mode == RK_RGA3_MODE_RASTER &&
				      img->is_10b_endian;
	}

	if (image->mode == RK_RGA3_MODE_FBC) {
		/* This refuses packed YUV, which FBC does not have. */
		ret = rk_rga_fbc_strides(img, &image->stride,
					 &image->uv_stride);
		if (ret)
			return ret;
		if (!write)
			image->uv_stride = image->stride;
		else if (info->bits == 32)
			/* The encoder has these pixels the other way round. */
			image->fmt.pix_swap = !image->fmt.pix_swap;
		return 0;
	}

	image->stride = img->vir_w * info->bits / 32;
	image->uv_stride = image->stride;
	if (image->mode == RK_RGA3_MODE_TILE) {
		/* TILE8x8 has only the semiplanar formats. */
		if (!info->chroma)
			return -EOPNOTSUPP;
		image->stride = img->vir_w * 8 / 4;
		image->uv_stride = image->stride / info->vsub;
	}

	return 0;
}

static bool rk_rga3_task_uses_alpha_blend(const struct rga_req *task)
{
	return task->alpha_rop_flag & RK_RGA_FLAG_ALPHA_ROP;
}

static bool rk_rga3_task_uses_color_key(const struct rga_req *task)
{
	return task->color_key_min || task->color_key_max;
}

/* What each PD mode multiplies the top and the bottom layer by. */
static const struct {
	u8 top;
	u8 bottom;
} rk_rga3_alpha_factors[] = {
	[RK_RGA_ALPHA_BLEND_SRC] = { RK_RGA3_ALPHA_ONE, RK_RGA3_ALPHA_ZERO },
	[RK_RGA_ALPHA_BLEND_DST] = { RK_RGA3_ALPHA_ZERO, RK_RGA3_ALPHA_ONE },
	[RK_RGA_ALPHA_BLEND_SRC_OVER] = {
		RK_RGA3_ALPHA_ONE, RK_RGA3_ALPHA_OPPOSITE_INVERSE
	},
	[RK_RGA_ALPHA_BLEND_DST_OVER] = {
		RK_RGA3_ALPHA_OPPOSITE_INVERSE, RK_RGA3_ALPHA_ONE
	},
	[RK_RGA_ALPHA_BLEND_SRC_IN] = {
		RK_RGA3_ALPHA_OPPOSITE, RK_RGA3_ALPHA_ZERO
	},
	[RK_RGA_ALPHA_BLEND_DST_IN] = {
		RK_RGA3_ALPHA_ZERO, RK_RGA3_ALPHA_OPPOSITE
	},
	[RK_RGA_ALPHA_BLEND_SRC_OUT] = {
		RK_RGA3_ALPHA_OPPOSITE_INVERSE, RK_RGA3_ALPHA_ZERO
	},
	[RK_RGA_ALPHA_BLEND_DST_OUT] = {
		RK_RGA3_ALPHA_ZERO, RK_RGA3_ALPHA_OPPOSITE_INVERSE
	},
	[RK_RGA_ALPHA_BLEND_SRC_ATOP] = {
		RK_RGA3_ALPHA_OPPOSITE, RK_RGA3_ALPHA_OPPOSITE_INVERSE
	},
	[RK_RGA_ALPHA_BLEND_DST_ATOP] = {
		RK_RGA3_ALPHA_OPPOSITE_INVERSE, RK_RGA3_ALPHA_OPPOSITE
	},
	[RK_RGA_ALPHA_BLEND_XOR] = {
		RK_RGA3_ALPHA_OPPOSITE_INVERSE, RK_RGA3_ALPHA_OPPOSITE_INVERSE
	},
	[RK_RGA_ALPHA_BLEND_CLEAR] = { RK_RGA3_ALPHA_ZERO, RK_RGA3_ALPHA_ZERO },
};

VISIBLE_IF_KUNIT int rk_rga3_validate_alpha_blend(const struct rga_req *task)
{
	if (!rk_rga3_task_uses_alpha_blend(task))
		return 0;
	if (!(task->alpha_rop_flag & RK_RGA_FLAG_PD))
		return -EOPNOTSUPP;
	if (rk_rga_feature_flags(task) &
	    ~(RK_RGA_FLAGS_BLEND | RK_RGA_FLAG_REAL_COLOR))
		return -EOPNOTSUPP;

	return task->PD_mode >= RK_RGA_ALPHA_BLEND_SRC &&
	       task->PD_mode < ARRAY_SIZE(rk_rga3_alpha_factors) ?
	       0 : -EOPNOTSUPP;
}

static int rk_rga3_validate_color_key(const struct rga_req *task, bool has_pat)
{
	if (!rk_rga3_task_uses_color_key(task))
		return 0;
	if (has_pat)
		return -EOPNOTSUPP;
	if (!rk_rga3_task_uses_alpha_blend(task))
		return -EOPNOTSUPP;
	if (task->src_trans_mode != RK_RGA_COLOR_KEY_NORMAL &&
	    task->src_trans_mode != RK_RGA_COLOR_KEY_INVERTED)
		return -EOPNOTSUPP;
	if (task->alpha_rop_mode != RK_RGA_COLOR_KEY_ALPHA_MODE)
		return -EOPNOTSUPP;
	if (task->PD_mode != RK_RGA_ALPHA_BLEND_SRC)
		return -EOPNOTSUPP;

	return 0;
}

/*
 * Whether @img, read from further up and left, can cover @dst's surface from
 * the origin to the end of its window without being scaled.  Four pixels is a
 * step every YUV layout can start at.
 */
static bool rk_rga3_img_can_be_bottom(const struct rga_img_info_t *img,
				      const struct rga_img_info_t *dst)
{
	return img->act_w == dst->act_w && img->act_h == dst->act_h &&
	       img->x_offset >= dst->x_offset &&
	       img->y_offset >= dst->y_offset &&
	       !((img->x_offset - dst->x_offset) & 3) &&
	       !((img->y_offset - dst->y_offset) & 3);
}

/*
 * A three-image blend writes the bottom layer's whole window from the surface
 * origin; OVLP_OFF only places the top layer on it.  To reach a destination
 * window that starts elsewhere, the bottom layer is read from as far above and
 * left of its own window.  Take the image the blend mode puts underneath, as
 * its surroundings are the ones worth keeping, and the other if it cannot.
 */
static int rk_rga3_choose_blend_layers(const struct rga_req *task,
				       struct rk_rga3_bitblt_profile *profile)
{
	/* The DST modes, which put the source underneath, are the even ones. */
	bool src_below = !(task->PD_mode & 1);
	bool src_fits = rk_rga3_img_can_be_bottom(&task->src, &task->dst);
	bool pat_fits = rk_rga3_img_can_be_bottom(&task->pat, &task->dst);

	if (!task->dst.x_offset && !task->dst.y_offset)
		return 0;
	if (!src_fits && !pat_fits)
		return -EOPNOTSUPP;

	profile->swap_layers = src_fits && (src_below || !pat_fits);
	return 0;
}

/* A pattern makes a blend of three images. */
static int rk_rga3_validate_pattern(const struct rga_req *task,
				    struct rk_rga3_bitblt_profile *profile)
{
	if (!profile->alpha_blend || task->pat.rotate_mode)
		return -EOPNOTSUPP;
	/* The BSP wire/canvas transform for pattern blend is not established. */
	if (task->rotate_mode &&
	    (task->rotate_mode != 1 || task->sina || task->cosa != 65536))
		return -EOPNOTSUPP;

	return rk_rga3_choose_blend_layers(task, profile);
}

/* What the task asks for, before its images are looked at. */
static int rk_rga3_validate_request(const struct rga_req *task,
				    struct rk_rga3_bitblt_profile *profile)
{
	bool has_pat = rk_rga_img_has_addr(&task->pat);
	int ret;

	if (task->render_mode != RK_RGA_RENDER_BITBLT ||
	    task->rop_mask_addr || task->LUT_addr)
		return -EOPNOTSUPP;
	if (task->bsfilter_flag != has_pat)
		return -EOPNOTSUPP;
	if (!rk_rga_in_place_bitblt_allowed(task))
		return -EOPNOTSUPP;
	/* RGA2 may have these. */
	if (task->mosaic_info.enable || task->osd_info.enable ||
	    task->pre_intr_info.enable || task->gauss_config.size ||
	    (task->alpha_rop_flag & RK_RGA_FLAG_QUANTIZE) ||
	    task->rgba5551_alpha.flags)
		return -EOPNOTSUPP;

	ret = rk_rga3_validate_alpha_blend(task);
	if (ret)
		return ret;
	ret = rk_rga3_validate_color_key(task, has_pat);
	if (ret)
		return ret;
	ret = rk_rga_decode_transform(task, RK_RGA_MIRROR_CANCEL,
				      &profile->transform);
	if (ret)
		return ret;

	profile->pattern_blend = has_pat;
	profile->color_key = rk_rga3_task_uses_color_key(task);
	profile->alpha_blend = rk_rga3_task_uses_alpha_blend(task);
	if (profile->alpha_blend) {
		profile->top_factor = rk_rga3_alpha_factors[task->PD_mode].top;
		profile->bottom_factor =
			rk_rga3_alpha_factors[task->PD_mode].bottom;
	} else {
		profile->overlap_copy =
			task->src.yrgb_addr == task->dst.yrgb_addr ||
			task->dst.x_offset || task->dst.y_offset;
	}

	return has_pat ? rk_rga3_validate_pattern(task, profile) : 0;
}

/* The second layer of a task that has two. */
static const struct rga_img_info_t *
rk_rga3_background(const struct rga_req *task, const struct rga_img_info_t *dst)
{
	return rk_rga_img_has_addr(&task->pat) ? &task->pat : dst;
}

/* Which image is raster, tiled or compressed, and what does not go with it. */
static int rk_rga3_choose_modes(const struct rga_req *task,
				const struct rga_img_info_t *dst,
				struct rk_rga3_bitblt_profile *profile)
{
	int ret;

	ret = rk_rga3_hw_rd_mode(task->src.rd_mode, &profile->src.mode);
	if (ret)
		return ret;
	ret = rk_rga3_hw_rd_mode(dst->rd_mode, &profile->dst.mode);
	if (ret)
		return ret;
	ret = rk_rga3_hw_rd_mode(rk_rga3_background(task, dst)->rd_mode,
				 &profile->bg.mode);
	if (ret)
		return ret;

	if (profile->alpha_blend &&
	    (profile->src.mode == RK_RGA3_MODE_TILE ||
	     profile->dst.mode == RK_RGA3_MODE_TILE ||
	     profile->bg.mode == RK_RGA3_MODE_TILE))
		return -EOPNOTSUPP;
	if (profile->dst.mode == RK_RGA3_MODE_TILE &&
	    (dst->x_offset || dst->y_offset))
		return -EOPNOTSUPP;
	/* An FBC image cannot be blended onto itself. */
	if (profile->dst.mode == RK_RGA3_MODE_FBC && profile->alpha_blend &&
	    !profile->pattern_blend)
		return -EOPNOTSUPP;

	return 0;
}

static int rk_rga3_validate_windows(const struct rga_req *task,
				    const struct rga_img_info_t *dst,
				    struct rk_rga3_bitblt_profile *profile)
{
	int ret;

	ret = rk_rga3_validate_image(&task->src, false);
	if (ret)
		return ret;
	ret = rk_rga3_validate_image(dst, true);
	if (ret)
		return ret;
	if (profile->pattern_blend) {
		ret = rk_rga3_validate_image(&task->pat, false);
		if (ret)
			return ret;
		if (task->pat.act_w != task->dst.act_w ||
		    task->pat.act_h != task->dst.act_h)
			return -EOPNOTSUPP;
	}

	return rk_rga3_plan_scaler(&task->src, dst, profile);
}

static int rk_rga3_decode_images(const struct rga_req *task,
				 const struct rga_img_info_t *dst,
				 struct rk_rga3_bitblt_profile *profile)
{
	int ret;

	ret = rk_rga3_decode_image(&task->src, false, &profile->src);
	if (ret)
		return ret;
	/* The engine cannot turn a 4:2:2 source by 90 or 270 degrees. */
	if (profile->transform.rot_90 && rk_rga3_is_yuv(&profile->src) &&
	    profile->src.fmt.info->vsub != 2)
		return -EOPNOTSUPP;
	ret = rk_rga3_decode_image(dst, true, &profile->dst);
	if (ret)
		return ret;
	/* The one full-CSC request RGA3's own R2Y conversion covers. */
	if (task->full_csc.flag &&
	    (task->full_csc.flag != RK_RGA_FULL_CSC_ENABLE ||
	     task->yuv2rgb_mode != (3 << 2) ||
	     rk_rga3_is_yuv(&profile->src) || !rk_rga3_is_yuv(&profile->dst)))
		return -EOPNOTSUPP;
	if (profile->color_key &&
	    (profile->src.mode != RK_RGA3_MODE_RASTER ||
	     profile->dst.mode != RK_RGA3_MODE_RASTER ||
	     rk_rga3_is_yuv(&profile->src) || rk_rga3_is_yuv(&profile->dst)))
		return -EOPNOTSUPP;
	if (!profile->alpha_blend && !profile->overlap_copy)
		return 0;

	return rk_rga3_decode_image(rk_rga3_background(task, dst), false,
				    &profile->bg);
}

VISIBLE_IF_KUNIT int
rk_rga3_validate_bitblt(const struct rga_req *task,
			struct rk_rga3_bitblt_profile *profile)
{
	struct rga_img_info_t dst = rk_rga_canvas_dst(task);
	int ret;

	memset(profile, 0, sizeof(*profile));
	ret = rk_rga3_validate_request(task, profile);
	if (ret)
		return ret;
	ret = rk_rga3_choose_modes(task, &dst, profile);
	if (ret)
		return ret;
	ret = rk_rga3_validate_windows(task, &dst, profile);
	if (ret)
		return ret;
	ret = rk_rga3_decode_images(task, &dst, profile);
	if (ret)
		return ret;

	/*
	 * What librga and ffmpeg blend: a pattern that is RGB with anything;
	 * without one, semiplanar YUV onto the same, or anything onto RGB.
	 */
	if (profile->pattern_blend)
		return rk_rga3_is_yuv(&profile->bg) ? -EOPNOTSUPP : 0;
	if (profile->alpha_blend && rk_rga3_is_yuv(&profile->dst) &&
	    (!profile->src.fmt.info->chroma || !profile->dst.fmt.info->chroma))
		return -EOPNOTSUPP;

	return 0;
}

/* Can RGA3 run @task, and with which profile?  It only knows bitblt. */
int rk_rga3_validate(const struct rga_req *task, union rk_rga_profile *profile)
{
	return rk_rga3_validate_bitblt(task, &profile->rga3_bitblt);
}

/*
 * Make the source the bottom layer.  The global alphas stay where they are:
 * they belong to the layers, not the images, in the vendor driver, and ffmpeg's
 * overlay relies on the source's value fading the image that ends up on top.
 */
static void rk_rga3_swap_blend_layers(struct rk_rga_plan *plan)
{
	struct rk_rga3_bitblt_profile *profile = &plan->profile.rga3_bitblt;

	swap(plan->req.src, plan->req.pat);
	swap(profile->src, profile->bg);
	swap(profile->top_factor, profile->bottom_factor);
}

void rk_rga3_finish_plan(struct rk_rga_plan *plan)
{
	if (plan->profile.rga3_bitblt.swap_layers)
		rk_rga3_swap_blend_layers(plan);
}
