// SPDX-License-Identifier: GPL-2.0-only
/*
 * Rules about a request that do not depend on the engine: how it turns and
 * mirrors, which part of the destination that covers, when it may work in
 * place, and which fields must be zero because nobody would honour them.
 *
 * Pure functions of a request.
 */

#include "rga_drv.h"

struct rga_img_info_t *rk_rga_req_image(struct rga_req *req,
					enum rk_rga_image which)
{
	switch (which) {
	case RK_RGA_IMAGE_SRC:
		return &req->src;
	case RK_RGA_IMAGE_DST:
		return &req->dst;
	default:
		return &req->pat;
	}
}

/*
 * Clockwise quarter turns.  An angle that is none of the four means no
 * rotation, as in the vendor driver.  Both validators refuse per-image rotate
 * modes, so none is reported for them.
 */
static u8 rk_rga_quarter_turns(const struct rga_req *task)
{
	if ((task->rotate_mode & 0x0f) != 1 || task->src.rotate_mode ||
	    task->dst.rotate_mode)
		return 0;
	if (task->sina == 65536 && !task->cosa)
		return 1;
	if (!task->sina && task->cosa == -65536)
		return 2;
	if (task->sina == -65536 && !task->cosa)
		return 3;

	return 0;
}

/*
 * librga submits a 90/270-degree destination window pre-swapped (act_w carries
 * the canvas height) while its offsets and vir_w/vir_h stay in canvas
 * orientation.  Everything except the scale ratio needs the canvas form.
 */
struct rga_img_info_t rk_rga_canvas_dst(const struct rga_req *task)
{
	struct rga_img_info_t dst = task->dst;

	if (rk_rga_quarter_turns(task) & 1)
		swap(dst.act_w, dst.act_h);

	return dst;
}

/*
 * Both engines round a raster row up to their own alignment.  Accept only rows
 * that already have it: otherwise the implicit padding would cross the next
 * row or plane in a tightly sized import.
 */
int rk_rga_raster_layout(const struct rga_img_info_t *img, u32 align,
			 struct rk_rga_img_layout *layout)
{
	int ret;

	ret = rk_rga_img_layout(img, layout);
	if (ret)
		return ret;

	return IS_ALIGNED(layout->yrgb_stride | layout->uv_stride |
			  layout->v_stride, align) ? 0 : -EINVAL;
}

bool rk_rga_img_has_addr(const struct rga_img_info_t *img)
{
	return img->yrgb_addr || img->uv_addr || img->v_addr;
}

/*
 * librga sets the dither-down bit on every RGB565/BGR565 destination,
 * whatever else the request asks for.  RGA2 programs it for any 565 output and
 * RGA3 has no such control, so it is never a feature request by itself: take
 * it out before a feature check looks at the flag word.
 */
u16 rk_rga_feature_flags(const struct rga_req *task)
{
	u16 flags = task->alpha_rop_flag;

	if (rk_rga_format_is_565(task->dst.format))
		flags &= ~RK_RGA_FLAG_DITHER_DOWN;

	return flags;
}

/* Mirror codes 2, 3 and 4 are x, y and both; any other mirrors nothing. */
static u8 rk_rga_mirror_axes(u8 code)
{
	return code >= 2 && code <= 4 ? code - 1 : 0;
}

/* The low nibble of rotate_mode turns or mirrors, the high one only mirrors. */
int rk_rga_decode_transform(const struct rga_req *task,
			    enum rk_rga_mirror_rule rule,
			    struct rk_rga_transform *transform)
{
	u8 low = rk_rga_mirror_axes(task->rotate_mode & 0x0f);
	u8 high = rk_rga_mirror_axes(task->rotate_mode >> 4);
	bool half_turn;

	if (task->src.rotate_mode || task->dst.rotate_mode)
		return -EOPNOTSUPP;

	transform->turns = rk_rga_quarter_turns(task);
	transform->mirror = rule == RK_RGA_MIRROR_CANCEL ? low ^ high :
							   low | high;
	half_turn = transform->turns >= 2;
	transform->rot_90 = transform->turns & 1;
	transform->x_mirror = half_turn != !!(transform->mirror & BIT(0));
	transform->y_mirror = half_turn != !!(transform->mirror & BIT(1));

	return 0;
}

/* A mode of zero means raster, too. */
bool rk_rga_img_is_raster(const struct rga_img_info_t *img)
{
	return !img->rd_mode || img->rd_mode == RK_RGA_RASTER_MODE;
}

bool rk_rga_img_rects_disjoint(const struct rga_img_info_t *a,
			       const struct rga_img_info_t *b)
{
	u32 a_right;
	u32 a_bottom;
	u32 b_right;
	u32 b_bottom;

	if (check_add_overflow((u32)a->x_offset, (u32)a->act_w, &a_right) ||
	    check_add_overflow((u32)a->y_offset, (u32)a->act_h, &a_bottom) ||
	    check_add_overflow((u32)b->x_offset, (u32)b->act_w, &b_right) ||
	    check_add_overflow((u32)b->y_offset, (u32)b->act_h, &b_bottom))
		return false;

	return a_right <= b->x_offset || b_right <= a->x_offset ||
	       a_bottom <= b->y_offset || b_bottom <= a->y_offset;
}

/*
 * Source and destination windows of equal size on one raster surface: the
 * precondition every in-place operation shares.  Each caller adds only what
 * its own operation needs on top.
 */
bool rk_rga_same_surface_and_size(const struct rga_img_info_t *src,
				  const struct rga_img_info_t *dst)
{
	return src->yrgb_addr && src->yrgb_addr == dst->yrgb_addr &&
	       src->uv_addr == dst->uv_addr && src->v_addr == dst->v_addr &&
	       src->format == dst->format && src->rd_mode == dst->rd_mode &&
	       rk_rga_img_is_raster(src) &&
	       src->vir_w == dst->vir_w && src->vir_h == dst->vir_h &&
	       src->act_w == dst->act_w && src->act_h == dst->act_h;
}

bool rk_rga_same_window(const struct rga_img_info_t *src,
			const struct rga_img_info_t *dst)
{
	return rk_rga_same_surface_and_size(src, dst) &&
	       src->x_offset == dst->x_offset && src->y_offset == dst->y_offset;
}

bool rk_rga_in_place_bitblt_allowed(const struct rga_req *task)
{
	if (!task->src.yrgb_addr)
		return false;
	if (task->src.yrgb_addr != task->dst.yrgb_addr)
		return true;
	if (!rk_rga_same_surface_and_size(&task->src, &task->dst))
		return false;
	if (rk_rga_quarter_turns(task))
		return false;
	if (rk_rga_feature_flags(task) || task->PD_mode ||
	    task->feature.global_alpha_en)
		return false;
	if (task->bsfilter_flag || rk_rga_img_has_addr(&task->pat))
		return false;
	if (task->full_csc.flag || task->yuv2rgb_mode)
		return false;

	return rk_rga_img_rects_disjoint(&task->src, &task->dst);
}

static bool rk_rga_task_clip_is_default(const struct rga_req *task)
{
	struct rga_img_info_t dst = rk_rga_canvas_dst(task);
	u32 right;
	u32 bottom;

	/*
	 * A LUT load writes no destination window for a clip to cut, and
	 * librga's generate_update_lut_req() sends its clip uninitialized.
	 */
	if (task->render_mode == RK_RGA_RENDER_UPDATE_PALETTE)
		return true;

	if (!memchr_inv(&task->clip, 0, sizeof(task->clip)))
		return true;
	if (task->clip.xmin || task->clip.ymin)
		return false;

	/*
	 * The vendor driver never reads clip, and its uapi documents the
	 * default as the destination canvas. librga's RgaBlit sends exactly
	 * that, [0, vir_w - 1] x [0, vir_h - 1], in canvas orientation even
	 * for a 90/270 degree rotate whose dst act_w/act_h it pre-swaps, so
	 * the window check below would refuse every librga rotate. A clip
	 * covering the whole canvas cannot cut an in-bounds window.
	 */
	if (task->dst.vir_w && task->dst.vir_h &&
	    task->clip.xmax >= task->dst.vir_w - 1 &&
	    task->clip.ymax >= task->dst.vir_h - 1)
		return true;

	/*
	 * librga's RgaCollorFill sends [0, act_w - 1] x [0, act_h - 1] with no
	 * offset, so imfill/imrectangle at a non-zero offset never cover the
	 * window. The vendor driver fills the window unclipped; do the same
	 * for this exact librga form only.
	 */
	if (task->render_mode == RK_RGA_RENDER_COLOR_FILL &&
	    task->dst.act_w && task->dst.act_h &&
	    task->clip.xmax == task->dst.act_w - 1 &&
	    task->clip.ymax == task->dst.act_h - 1)
		return true;

	/*
	 * Compare the window in canvas orientation. The canvas test above
	 * cannot accept a 10-bit raster dst: im2d keeps clip in pixels but
	 * converts vir_w to a byte stride, so a 90/270 degree rotate, whose
	 * act_w/act_h arrive pre-swapped, has to pass here.
	 */
	if (check_add_overflow((u32)dst.x_offset, (u32)dst.act_w, &right) ||
	    check_add_overflow((u32)dst.y_offset, (u32)dst.act_h, &bottom) ||
	    !right || !bottom)
		return false;

	/* Ignoring a clip that covers the emitted window is equivalent. */
	return task->clip.xmax >= right - 1 &&
	       task->clip.ymax >= bottom - 1;
}

int rk_rga_task_validate_ignored_semantics(const struct rga_req *task)
{
	if (!rk_rga_task_clip_is_default(task) ||
	    memchr_inv(&task->line_draw_info, 0,
		       sizeof(task->line_draw_info)) ||
	    task->alpha_global_value || task->uvhds_mode || task->uvvds_mode)
		return -EOPNOTSUPP;

	return 0;
}
