/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA_IMAGE_H__
#define __RGA_IMAGE_H__

#include <linux/types.h>

#include "rga_uapi.h"

struct rk_rga_import;
struct rk_rga_session;
struct rk_rga_task;

#define RK_RGA_MAX_BYTE_STRIDE			32768
/* No window ends beyond this, on either axis. */
#define RK_RGA_CANVAS_MAX_SIZE			8192

/* struct rk_rga_format_info.flags */
#define RK_RGA_FMT_YUV			BIT(0)
#define RK_RGA_FMT_YUV10		BIT(1)
#define RK_RGA_FMT_ALPHA		BIT(2)
#define RK_RGA_FMT_GREY			BIT(3)	/* one plane, no colour */
#define RK_RGA_FMT_PACKED_422		BIT(4)	/* luma and chroma in one plane */
#define RK_RGA_FMT_PACKED_420		BIT(5)
#define RK_RGA_FMT_PALETTE		BIT(6)	/* indices; rows of whole words */

/**
 * struct rk_rga_format_info - what does not depend on the engine about a format
 * @bits: per unit of vir_w in the first plane.  8 for the 10-bit formats, whose
 *	vir_w counts bytes (see rk_rga_img_layout()).
 * @chroma: bytes per sample of a chroma plane: 2 where Cb and Cr share one
 *	plane, 1 where each has its own, 0 without a chroma plane
 * @hsub: pixels in a row per chroma sample, 1 without a chroma plane
 * @vsub: rows per row of chroma, 1 without a chroma plane
 * @fbc_bits: per pixel of a compressed image; 0: has no compressed form
 * @flags: RK_RGA_FMT_*
 */
struct rk_rga_format_info {
	u8 bits;
	u8 chroma;
	u8 hsub;
	u8 vsub;
	u8 fbc_bits;
	u16 flags;
};

struct rk_rga_img_layout {
	size_t yrgb_stride;
	size_t uv_stride;
	size_t v_stride;
	size_t yrgb_size;
	size_t uv_size;
	size_t v_size;
	size_t total_size;
};

/* The images of a task, in the order in which they are resolved and mapped. */
enum rk_rga_image {
	RK_RGA_IMAGE_SRC,
	RK_RGA_IMAGE_DST,
	RK_RGA_IMAGE_PAT,
	RK_RGA_IMAGES
};

/* The planes of an image: Y or packed pixels, chroma, and Cr on its own. */
#define RK_RGA_PLANES		3

enum rk_rga_alpha_blend_mode {
	RK_RGA_ALPHA_NONE = 0,
	RK_RGA_ALPHA_BLEND_SRC,
	RK_RGA_ALPHA_BLEND_DST,
	RK_RGA_ALPHA_BLEND_SRC_OVER,
	RK_RGA_ALPHA_BLEND_DST_OVER,
	RK_RGA_ALPHA_BLEND_SRC_IN,
	RK_RGA_ALPHA_BLEND_DST_IN,
	RK_RGA_ALPHA_BLEND_SRC_OUT,
	RK_RGA_ALPHA_BLEND_DST_OUT,
	RK_RGA_ALPHA_BLEND_SRC_ATOP,
	RK_RGA_ALPHA_BLEND_DST_ATOP,
	RK_RGA_ALPHA_BLEND_XOR,
	RK_RGA_ALPHA_BLEND_CLEAR,
};

/*
 * What two mirrors of the same axis make in the vendor driver, which has it
 * different per engine.  im2d never sends two.
 */
enum rk_rga_mirror_rule {
	RK_RGA_MIRROR_ONCE,	/* RGA2: one mirror */
	RK_RGA_MIRROR_CANCEL,	/* RGA3: none */
};

struct rk_rga_transform {
	u8 turns;	/* clockwise quarter turns */
	u8 mirror;	/* before the turn: BIT(0) x, BIT(1) y */
	/* the same as one optional 90-degree turn and mirrors */
	bool rot_90;
	bool x_mirror;
	bool y_mirror;
};

/* rga_resolve.c */
void rk_rga_task_use_import_identities(struct rga_req *req,
				       const struct rk_rga_task *task);
int rk_rga_preflight_direct_task(const struct rga_req *task);
int rk_rga_validate_task_import_aliases(const struct rk_rga_task *task);
int rk_rga_resolve_task_locked(struct rk_rga_session *session,
			       struct rk_rga_task *task,
			       struct rk_rga_import **imports,
			       u32 *import_count);
bool rk_rga2_task_bases_aligned(const struct rk_rga_task *task);
bool rk_rga_task_rga3_misaligned(const struct rk_rga_task *task);

/* rga_task.c */
struct rga_img_info_t *rk_rga_req_image(struct rga_req *req,
					enum rk_rga_image which);
struct rga_img_info_t rk_rga_canvas_dst(const struct rga_req *task);
int rk_rga_raster_layout(const struct rga_img_info_t *img, u32 align,
			 struct rk_rga_img_layout *layout);
bool rk_rga_img_has_addr(const struct rga_img_info_t *img);
bool rk_rga_img_is_raster(const struct rga_img_info_t *img);
u16 rk_rga_feature_flags(const struct rga_req *task);
int rk_rga_decode_transform(const struct rga_req *task,
			    enum rk_rga_mirror_rule rule,
			    struct rk_rga_transform *transform);
bool rk_rga_img_rects_disjoint(const struct rga_img_info_t *a,
			       const struct rga_img_info_t *b);
bool rk_rga_same_surface_and_size(const struct rga_img_info_t *src,
				  const struct rga_img_info_t *dst);
bool rk_rga_same_window(const struct rga_img_info_t *src,
			const struct rga_img_info_t *dst);
bool rk_rga_in_place_bitblt_allowed(const struct rga_req *task);
int rk_rga_task_validate_ignored_semantics(const struct rga_req *task);

/* rga_format.c */
const struct rk_rga_format_info *rk_rga_format_info(u32 format);
bool rk_rga_format_has(u32 format, u16 flags);
int rk_rga_fbc_strides(const struct rga_img_info_t *img,
		       u32 *header_stride, u32 *payload_stride);
bool rk_rga_img_single_buffer_compressed(const struct rga_img_info_t *img);
int rk_rga_img_layout(const struct rga_img_info_t *img,
		      struct rk_rga_img_layout *layout);
int rk_rga_img_place(struct rga_img_info_t *img,
		     const struct rk_rga_img_layout *layout,
		     struct rk_rga_import *const planes[RK_RGA_PLANES],
		     const u64 base[RK_RGA_PLANES]);
int
rk_rga_validate_virtual_row_strides(const struct rga_img_info_t *img);
bool rk_rga_img_yuv10_compact(const struct rga_img_info_t *img);
bool rk_rga_format_is_565(u32 format);

#if IS_ENABLED(CONFIG_KUNIT)
/* rga_resolve.c */
int rk_rga_resolve_handle_locked(struct rk_rga_session *session,
				 __u64 handle, size_t required_size,
				 struct rk_rga_import **imports,
				 u32 *import_count,
				 struct rk_rga_import **out);
int rk_rga_resolve_img_handles_locked(struct rk_rga_session *session,
				      const struct rga_img_info_t *img,
				      struct rk_rga_import **imports,
				      u32 *import_count,
				      struct rk_rga_import *planes[RK_RGA_PLANES]);
#endif

#endif /* __RGA_IMAGE_H__ */
