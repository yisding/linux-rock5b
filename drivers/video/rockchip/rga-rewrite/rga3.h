/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA3_H__
#define __RGA3_H__

#include <linux/types.h>

#include "rga_uapi.h"
#include "rga_image.h"

struct rk_rga_engine;
struct rk_rga_plan;
struct rk_rga_transform;
union rk_rga_profile;

extern const struct rk_rga_engine rk_rga3_engine;

/*
 * RGA3 fetches a window base on a 16-byte granularity: the low four bits of
 * its *_BASE registers are ignored. A buffer mapped at a base that is not
 * 16-byte aligned (a USERPTR import keeps its sub-page offset in the IOVA)
 * makes the engine read or write the wrong bytes; measured as all-zero output
 * on 2026-12-17. The forward port refuses the same case (its patch 0071).
 */
#define RK_RGA3_BASE_ALIGN	16

/**
 * struct rk_rga3_format - a pixel format as RGA3 reads or writes it
 * @info: what does not depend on the engine
 * @code: in the format field of a control word
 * @pix_swap: the swap bits of the same word
 * @yc_swap: see @pix_swap
 */
struct rk_rga3_format {
	const struct rk_rga_format_info *info;
	u8 code;
	bool pix_swap;
	bool yc_swap;
};

/**
 * struct rk_rga3_image - an image of a task as RGA3 sees it
 * @fmt: its format in the direction of the access
 * @mode: RK_RGA3_MODE_*
 * @stride: in words, of a row of pixels, of blocks (tiled) or of headers (FBC)
 * @uv_stride: the same for chroma, or for the pixels of a written FBC image
 * @yuv10_compact: 10-bit samples are packed without gaps
 * @yuv10_endian: see is_10b_endian of struct rga_img_info_t
 */
struct rk_rga3_image {
	struct rk_rga3_format fmt;
	u32 mode;
	u32 stride;
	u32 uv_stride;
	bool yuv10_compact;
	bool yuv10_endian;
};

/**
 * struct rk_rga3_axis - what one axis of the scaler has to do
 * @factor: for the factor register
 * @up: enlarge
 * @bypass: leave the size alone
 */
struct rk_rga3_axis {
	u32 factor;
	bool up;
	bool bypass;
};

struct rk_rga3_bitblt_profile {
	struct rk_rga3_image src;
	struct rk_rga3_image bg;
	struct rk_rga3_image dst;
	struct rk_rga_transform transform;
	struct rk_rga3_axis x;	/* of the source; nothing else is scaled */
	struct rk_rga3_axis y;
	bool alpha_blend;
	bool pattern_blend;
	bool swap_layers;
	bool color_key;
	bool overlap_copy;
	/* What a blend multiplies the source and the background by. */
	u8 top_factor;
	u8 bottom_factor;
};

static inline bool rk_rga3_is_yuv(const struct rk_rga3_image *image)
{
	return image->fmt.info->flags & RK_RGA_FMT_YUV;
}

static inline bool rk_rga3_has_alpha(const struct rk_rga3_image *image)
{
	return image->fmt.info->flags & RK_RGA_FMT_ALPHA;
}

int rk_rga3_find_format(u32 format, bool write, struct rk_rga3_format *fmt);

int rk_rga3_validate(const struct rga_req *task, union rk_rga_profile *profile);
void rk_rga3_finish_plan(struct rk_rga_plan *plan);
void rk_rga3_emit(const struct rk_rga_plan *plan, u32 *cmd);

#if IS_ENABLED(CONFIG_KUNIT)
int rk_rga3_hw_rd_mode(u32 user_mode, u32 *hw_mode);
int rk_rga3_plan_axis(u32 src, u32 dst, struct rk_rga3_axis *axis);
int rk_rga3_validate_image(const struct rga_img_info_t *img, bool write);
int rk_rga3_validate_tile_image(const struct rga_img_info_t *img,
				bool input);
int rk_rga3_validate_alpha_blend(const struct rga_req *task);
int rk_rga3_validate_bitblt(const struct rga_req *task,
			    struct rk_rga3_bitblt_profile *profile);
#endif

#endif /* __RGA3_H__ */
