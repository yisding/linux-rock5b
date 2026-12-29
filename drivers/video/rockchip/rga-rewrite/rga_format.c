// SPDX-License-Identifier: GPL-2.0-only
/*
 * What both engines agree on about pixel formats and the layout of an image:
 * strides, plane sizes and what lies where.
 *
 * Pure functions of a request.  What an engine can do with a format is in
 * rga2_format.c and rga3_format.c.
 */

#include "rga_drv.h"

/* By wire format code.  A row without bits is a code that has no layout. */
static const struct rk_rga_format_info rk_rga_formats[] = {
	/* bits, chroma, hsub, vsub, fbc_bits, flags */
	[RK_RGA_FORMAT_RGBA_8888] = { 32, 0, 1, 1, 32, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_BGRA_8888] = { 32, 0, 1, 1, 32, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_ARGB_8888] = { 32, 0, 1, 1, 32, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_ABGR_8888] = { 32, 0, 1, 1, 32, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_RGBX_8888] = { 32, 0, 1, 1, 32, 0 },
	[RK_RGA_FORMAT_BGRX_8888] = { 32, 0, 1, 1, 32, 0 },
	[RK_RGA_FORMAT_XRGB_8888] = { 32, 0, 1, 1, 32, 0 },
	[RK_RGA_FORMAT_XBGR_8888] = { 32, 0, 1, 1, 32, 0 },
	[RK_RGA_FORMAT_RGB_888] = { 24, 0, 1, 1, 24, 0 },
	[RK_RGA_FORMAT_BGR_888] = { 24, 0, 1, 1, 24, 0 },
	[RK_RGA_FORMAT_RGB_565] = { 16, 0, 1, 1, 16, 0 },
	[RK_RGA_FORMAT_BGR_565] = { 16, 0, 1, 1, 16, 0 },
	[RK_RGA_FORMAT_RGBA_5551] = { 16, 0, 1, 1, 0, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_BGRA_5551] = { 16, 0, 1, 1, 0, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_ARGB_5551] = { 16, 0, 1, 1, 0, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_ABGR_5551] = { 16, 0, 1, 1, 0, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_RGBA_4444] = { 16, 0, 1, 1, 0, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_BGRA_4444] = { 16, 0, 1, 1, 0, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_ARGB_4444] = { 16, 0, 1, 1, 0, RK_RGA_FMT_ALPHA },
	[RK_RGA_FORMAT_ABGR_4444] = { 16, 0, 1, 1, 0, RK_RGA_FMT_ALPHA },

	[RK_RGA_FORMAT_YCBCR_444_SP] = { 8, 2, 1, 1, 0, RK_RGA_FMT_YUV },
	[RK_RGA_FORMAT_YCRCB_444_SP] = { 8, 2, 1, 1, 0, RK_RGA_FMT_YUV },
	[RK_RGA_FORMAT_YCBCR_422_SP] = { 8, 2, 2, 1, 16, RK_RGA_FMT_YUV },
	[RK_RGA_FORMAT_YCRCB_422_SP] = { 8, 2, 2, 1, 16, RK_RGA_FMT_YUV },
	[RK_RGA_FORMAT_YCBCR_420_SP] = { 8, 2, 2, 2, 12, RK_RGA_FMT_YUV },
	[RK_RGA_FORMAT_YCRCB_420_SP] = { 8, 2, 2, 2, 12, RK_RGA_FMT_YUV },
	[RK_RGA_FORMAT_YCBCR_422_P] = { 8, 1, 2, 1, 0, RK_RGA_FMT_YUV },
	[RK_RGA_FORMAT_YCRCB_422_P] = { 8, 1, 2, 1, 0, RK_RGA_FMT_YUV },
	[RK_RGA_FORMAT_YCBCR_420_P] = { 8, 1, 2, 2, 0, RK_RGA_FMT_YUV },
	[RK_RGA_FORMAT_YCRCB_420_P] = { 8, 1, 2, 2, 0, RK_RGA_FMT_YUV },

	/* Compressed 4:2:0 takes 16 bits per pixel, not the 15 it holds. */
	[RK_RGA_FORMAT_YCBCR_420_SP_10B] = { 8, 2, 2, 2, 16, RK_RGA_FMT_YUV | RK_RGA_FMT_YUV10 },
	[RK_RGA_FORMAT_YCRCB_420_SP_10B] = { 8, 2, 2, 2, 16, RK_RGA_FMT_YUV | RK_RGA_FMT_YUV10 },
	[RK_RGA_FORMAT_YCBCR_422_SP_10B] = { 8, 2, 2, 1, 20, RK_RGA_FMT_YUV | RK_RGA_FMT_YUV10 },
	[RK_RGA_FORMAT_YCRCB_422_SP_10B] = { 8, 2, 2, 1, 20, RK_RGA_FMT_YUV | RK_RGA_FMT_YUV10 },

	[RK_RGA_FORMAT_YVYU_422] = { 16, 0, 1, 1, 0, RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_422 },
	[RK_RGA_FORMAT_VYUY_422] = { 16, 0, 1, 1, 0, RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_422 },
	[RK_RGA_FORMAT_YUYV_422] = { 16, 0, 1, 1, 0, RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_422 },
	[RK_RGA_FORMAT_UYVY_422] = { 16, 0, 1, 1, 0, RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_422 },
	[RK_RGA_FORMAT_YVYU_420] = { 16, 0, 1, 1, 0, RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_420 },
	[RK_RGA_FORMAT_VYUY_420] = { 16, 0, 1, 1, 0, RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_420 },
	[RK_RGA_FORMAT_YUYV_420] = { 16, 0, 1, 1, 0, RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_420 },
	[RK_RGA_FORMAT_UYVY_420] = { 16, 0, 1, 1, 0, RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_420 },

	/* Y4 and Y8 take no part in the YUV rules; YCBCR_400 does. */
	[RK_RGA_FORMAT_YCBCR_400] = { 8, 0, 1, 1, 0, RK_RGA_FMT_YUV | RK_RGA_FMT_GREY },
	[RK_RGA_FORMAT_Y8] = { 8, 0, 1, 1, 0, RK_RGA_FMT_GREY },
	[RK_RGA_FORMAT_Y4] = { 4, 0, 1, 1, 0, RK_RGA_FMT_GREY },
	[RK_RGA_FORMAT_A8] = { 8, 0, 1, 1, 0, 0 },

	[RK_RGA_FORMAT_BPP8] = { 8, 0, 1, 1, 0, RK_RGA_FMT_PALETTE },
	[RK_RGA_FORMAT_BPP4] = { 4, 0, 1, 1, 0, RK_RGA_FMT_PALETTE },
	[RK_RGA_FORMAT_BPP2] = { 2, 0, 1, 1, 0, RK_RGA_FMT_PALETTE },
	[RK_RGA_FORMAT_BPP1] = { 1, 0, 1, 1, 0, RK_RGA_FMT_PALETTE },
};

/* NULL for a code that has no layout. */
const struct rk_rga_format_info *rk_rga_format_info(u32 format)
{
	if (format >= ARRAY_SIZE(rk_rga_formats) ||
	    !rk_rga_formats[format].bits)
		return NULL;

	return &rk_rga_formats[format];
}

/* Whether the format is known and has any of @flags, RK_RGA_FMT_*. */
bool rk_rga_format_has(u32 format, u16 flags)
{
	const struct rk_rga_format_info *info = rk_rga_format_info(format);

	return info && (info->flags & flags);
}

/* The strides of a compressed image, in words as the registers want them. */
int rk_rga_fbc_strides(const struct rga_img_info_t *img,
		       u32 *header_stride, u32 *payload_stride)
{
	const struct rk_rga_format_info *info = rk_rga_format_info(img->format);
	u32 aligned_w = ALIGN((u32)img->vir_w, 16);

	if (!info || !info->fbc_bits)
		return -EOPNOTSUPP;

	*header_stride = aligned_w / 4;
	*payload_stride = aligned_w * info->fbc_bits / 32;

	return 0;
}

static int rk_rga_fbc_layout(const struct rga_img_info_t *img,
			     struct rk_rga_img_layout *layout)
{
	size_t aligned_h = ALIGN((u32)img->vir_h, 16);
	u32 header_stride;
	u32 payload_stride;
	int ret;

	ret = rk_rga_fbc_strides(img, &header_stride, &payload_stride);
	if (ret)
		return ret;

	layout->yrgb_size = (header_stride * aligned_h >> 2) +
			    payload_stride * aligned_h * 4;
	layout->total_size = layout->yrgb_size;

	return 0;
}

bool rk_rga_img_single_buffer_compressed(const struct rga_img_info_t *img)
{
	return img->rd_mode == RK_RGA_FBC_MODE;
}

/*
 * vir_w and vir_h are 16 bits wide, so no size below can overflow.
 *
 * 10-bit vir_w is the BYTE stride: the legacy BSP ABI contract
 * ("width_stride equals byte_stride") that librga and the JeffyCN GStreamer
 * plugin rely on, and that both the RGA2 and RGA3 register writers here already
 * program literally (pixel_width 1).
 *
 * This holds for RASTER and TILE alike. The BSP derives both strides from
 * vir_w * pixel_width (rga3_reg_info.c), and pixel_width stays 1 for every
 * 10-bit format -- the extra * 8 in the TILE expression is the
 * eight-lines-per-tile-block factor, not a pixel-depth scale. Its
 * rga_convert_addr() likewise offsets the UV plane by a flat vir_w * vir_h for
 * every mode. Only FBC carries a pixel-count vir_w.
 */
int rk_rga_img_layout(const struct rga_img_info_t *img,
		      struct rk_rga_img_layout *layout)
{
	const struct rk_rga_format_info *info = rk_rga_format_info(img->format);

	if (!img->vir_w || !img->vir_h)
		return -EINVAL;

	memset(layout, 0, sizeof(*layout));

	if (img->rd_mode == RK_RGA_FBC_MODE)
		return rk_rga_fbc_layout(img, layout);
	/* RK3588 has no core that decodes the RGA2-Pro compressed modes. */
	if (img->rd_mode == RK_RGA_RKFBC_MODE ||
	    img->rd_mode == RK_RGA_AFBC32X8_MODE)
		return -EOPNOTSUPP;
	if (!info)
		return -EINVAL;

	layout->yrgb_stride = DIV_ROUND_UP(img->vir_w * info->bits, 8);
	if (info->flags & RK_RGA_FMT_PALETTE)
		layout->yrgb_stride = ALIGN(layout->yrgb_stride, 4);
	layout->yrgb_size = layout->yrgb_stride * img->vir_h;

	layout->uv_stride = DIV_ROUND_UP(img->vir_w * info->chroma, info->hsub);
	layout->uv_size = layout->uv_stride *
			  DIV_ROUND_UP(img->vir_h, info->vsub);
	/* Samples of one byte are Cb alone; Cr has a plane of its own. */
	if (info->chroma == 1) {
		layout->v_stride = layout->uv_stride;
		layout->v_size = layout->uv_size;
	}
	layout->total_size = layout->yrgb_size + layout->uv_size +
			     layout->v_size;

	return 0;
}

int
rk_rga_validate_virtual_row_strides(const struct rga_img_info_t *img)
{
	struct rga_img_info_t raster = *img;
	struct rk_rga_img_layout layout;
	int ret;

	if (rk_rga_format_has(img->format, RK_RGA_FMT_YUV10)) {
		size_t bytes;
		u32 act_end;

		if (rk_rga_img_single_buffer_compressed(img)) {
			/*
			 * Only the compressed modes carry a pixel-count
			 * vir_w: their payload strides apply the format's
			 * bytes-per-pixel to it. Bound the uncompressed byte
			 * rows the capability describes.
			 */
			if (rk_rga_img_yuv10_compact(img))
				bytes = DIV_ROUND_UP((size_t)img->vir_w * 10,
						     8);
			else
				bytes = (size_t)img->vir_w * 2;
			return bytes > RK_RGA_MAX_BYTE_STRIDE ? -EINVAL : 0;
		}

		/*
		 * RASTER and TILE 10-bit vir_w is the BYTE stride (legacy
		 * BSP ABI).
		 * The generic act/vir comparison in the per-core validators
		 * compares pixels against bytes for these images, so
		 * additionally require the active window's rows, in bytes,
		 * to fit inside the byte stride.
		 */
		if (check_add_overflow((u32)img->x_offset, (u32)img->act_w,
				       &act_end))
			return -EOVERFLOW;
		if (rk_rga_img_yuv10_compact(img))
			bytes = DIV_ROUND_UP((size_t)act_end * 10, 8);
		else
			bytes = (size_t)act_end * 2;
		if (bytes > img->vir_w)
			return -EINVAL;

		return img->vir_w > RK_RGA_MAX_BYTE_STRIDE ? -EINVAL : 0;
	}

	/*
	 * The capability is an uncompressed byte-row limit even when the
	 * selected storage mode is FBC or TILE.
	 */
	raster.rd_mode = RK_RGA_RASTER_MODE;
	ret = rk_rga_img_layout(&raster, &layout);
	if (ret)
		return ret;

	if (layout.yrgb_stride > RK_RGA_MAX_BYTE_STRIDE ||
	    layout.uv_stride > RK_RGA_MAX_BYTE_STRIDE ||
	    layout.v_stride > RK_RGA_MAX_BYTE_STRIDE)
		return -EINVAL;

	return 0;
}

/*
 * Plane addresses of @img, given in @base where each import starts.  Planes
 * that share the first import follow each other in it; others start their own.
 */
int rk_rga_img_place(struct rga_img_info_t *img,
		     const struct rk_rga_img_layout *layout,
		     struct rk_rga_import *const planes[RK_RGA_PLANES],
		     const u64 base[RK_RGA_PLANES])
{
	const size_t size[] = {
		layout->yrgb_size, layout->uv_size, layout->v_size
	};
	u64 addr[RK_RGA_PLANES] = { base[0] };

	if (rk_rga_img_single_buffer_compressed(img)) {
		addr[1] = addr[0];
	} else {
		for (u32 p = 1; p < RK_RGA_PLANES && size[p]; p++) {
			if (planes[p] != planes[0])
				addr[p] = base[p];
			else if (check_add_overflow(addr[p - 1],
						    (u64)size[p - 1], &addr[p]))
				return -EOVERFLOW;
		}
	}
	img->yrgb_addr = addr[0];
	img->uv_addr = addr[1];
	img->v_addr = addr[2];

	return 0;
}

bool rk_rga_img_yuv10_compact(const struct rga_img_info_t *img)
{
	return img->compact_mode != RK_RGA_10BIT_INCOMPACT;
}

bool rk_rga_format_is_565(u32 format)
{
	return format == RK_RGA_FORMAT_RGB_565 ||
	       format == RK_RGA_FORMAT_BGR_565;
}
