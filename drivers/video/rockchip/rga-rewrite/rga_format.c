// SPDX-License-Identifier: GPL-2.0-only
/*
 * What both engines agree on about pixel formats and the layout of an image:
 * strides, plane sizes and what lies where.
 *
 * Pure functions of a request.  What an engine can do with a format is in
 * rga2_format.c and rga3_format.c.
 */

#include "rga_drv.h"

int rk_rga_fbc_strides(const struct rga_img_info_t *img,
		       u32 *header_stride, u32 *payload_stride)
{
	u32 aligned_w = ALIGN((u32)img->vir_w, 16);

	*header_stride = aligned_w >> 2;

	switch (img->format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_RGBX_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_BGRX_8888:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_XRGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_XBGR_8888:
		*payload_stride = aligned_w;
		return 0;
	case RK_RGA_FORMAT_RGB_888:
	case RK_RGA_FORMAT_BGR_888:
		*payload_stride = (aligned_w >> 2) * 3;
		return 0;
	case RK_RGA_FORMAT_RGB_565:
	case RK_RGA_FORMAT_BGR_565:
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCRCB_422_SP:
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
		*payload_stride = aligned_w >> 1;
		return 0;
	case RK_RGA_FORMAT_YCBCR_420_SP:
	case RK_RGA_FORMAT_YCRCB_420_SP:
		*payload_stride = (aligned_w >> 3) * 3;
		return 0;
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		*payload_stride = (aligned_w >> 3) * 5;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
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
	/* Bytes per vir_w unit are mul / div; no uv_mul means no chroma. */
	u32 mul = 1, div = 1, align = 1;
	u32 uv_mul = 0, uv_div = 1;
	u32 chroma_h = img->vir_h;
	bool planar = false;

	if (!img->vir_w || !img->vir_h)
		return -EINVAL;

	memset(layout, 0, sizeof(*layout));

	if (img->rd_mode == RK_RGA_FBC_MODE)
		return rk_rga_fbc_layout(img, layout);
	/* RK3588 has no core that decodes the RGA2-Pro compressed modes. */
	if (img->rd_mode == RK_RGA_RKFBC_MODE ||
	    img->rd_mode == RK_RGA_AFBC32X8_MODE)
		return -EOPNOTSUPP;

	switch (img->format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_RGBX_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_BGRX_8888:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_XRGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_XBGR_8888:
		mul = 4;
		break;
	case RK_RGA_FORMAT_RGB_888:
	case RK_RGA_FORMAT_BGR_888:
		mul = 3;
		break;
	case RK_RGA_FORMAT_RGB_565:
	case RK_RGA_FORMAT_RGBA_5551:
	case RK_RGA_FORMAT_RGBA_4444:
	case RK_RGA_FORMAT_BGR_565:
	case RK_RGA_FORMAT_BGRA_5551:
	case RK_RGA_FORMAT_BGRA_4444:
	case RK_RGA_FORMAT_ARGB_5551:
	case RK_RGA_FORMAT_ARGB_4444:
	case RK_RGA_FORMAT_ABGR_5551:
	case RK_RGA_FORMAT_ABGR_4444:
	case RK_RGA_FORMAT_YVYU_422:
	case RK_RGA_FORMAT_VYUY_422:
	case RK_RGA_FORMAT_YUYV_422:
	case RK_RGA_FORMAT_UYVY_422:
	case RK_RGA_FORMAT_YVYU_420:
	case RK_RGA_FORMAT_VYUY_420:
	case RK_RGA_FORMAT_YUYV_420:
	case RK_RGA_FORMAT_UYVY_420:
		mul = 2;
		break;
	case RK_RGA_FORMAT_YCBCR_444_SP:
	case RK_RGA_FORMAT_YCRCB_444_SP:
		uv_mul = 2;
		break;
	case RK_RGA_FORMAT_YCBCR_420_SP:
	case RK_RGA_FORMAT_YCRCB_420_SP:
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
		chroma_h = DIV_ROUND_UP(chroma_h, 2);
		fallthrough;
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCRCB_422_SP:
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		uv_mul = 1;
		break;
	case RK_RGA_FORMAT_YCBCR_420_P:
	case RK_RGA_FORMAT_YCRCB_420_P:
		chroma_h = DIV_ROUND_UP(chroma_h, 2);
		fallthrough;
	case RK_RGA_FORMAT_YCBCR_422_P:
	case RK_RGA_FORMAT_YCRCB_422_P:
		uv_mul = 1;
		uv_div = 2;
		planar = true;
		break;
	case RK_RGA_FORMAT_YCBCR_400:
	case RK_RGA_FORMAT_A8:
	case RK_RGA_FORMAT_Y8:
		break;
	case RK_RGA_FORMAT_Y4:
		div = 2;
		break;
	case RK_RGA_FORMAT_BPP8:
	case RK_RGA_FORMAT_BPP4:
	case RK_RGA_FORMAT_BPP2:
	case RK_RGA_FORMAT_BPP1:
		div = 1 << (RK_RGA_FORMAT_BPP8 - img->format);
		align = 4;
		break;
	default:
		return -EINVAL;
	}

	layout->yrgb_stride = ALIGN(DIV_ROUND_UP(img->vir_w * mul, div), align);
	layout->yrgb_size = layout->yrgb_stride * img->vir_h;
	layout->uv_stride = DIV_ROUND_UP(img->vir_w * uv_mul, uv_div);
	layout->uv_size = layout->uv_stride * chroma_h;
	if (planar) {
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

	if (rk_rga_format_is_yuv10(img->format)) {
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

int rk_rga_addr_add_size(__u64 base, size_t offset, __u64 *addr)
{
	if (check_add_overflow(base, (__u64)offset, addr))
		return -EOVERFLOW;

	return 0;
}

bool rk_rga_format_is_yuv(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_YCBCR_422_SP:
	case RK_RGA_FORMAT_YCBCR_422_P:
	case RK_RGA_FORMAT_YCBCR_420_SP:
	case RK_RGA_FORMAT_YCBCR_420_P:
	case RK_RGA_FORMAT_YCRCB_422_SP:
	case RK_RGA_FORMAT_YCRCB_422_P:
	case RK_RGA_FORMAT_YCRCB_420_SP:
	case RK_RGA_FORMAT_YCRCB_420_P:
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
	case RK_RGA_FORMAT_YVYU_422:
	case RK_RGA_FORMAT_YVYU_420:
	case RK_RGA_FORMAT_VYUY_422:
	case RK_RGA_FORMAT_VYUY_420:
	case RK_RGA_FORMAT_YUYV_422:
	case RK_RGA_FORMAT_YUYV_420:
	case RK_RGA_FORMAT_UYVY_422:
	case RK_RGA_FORMAT_UYVY_420:
	case RK_RGA_FORMAT_YCBCR_444_SP:
	case RK_RGA_FORMAT_YCRCB_444_SP:
	case RK_RGA_FORMAT_YCBCR_400:
		return true;
	default:
		return false;
	}
}

bool rk_rga_format_is_yuv10(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		return true;
	default:
		return false;
	}
}

bool rk_rga_format_is_alpha(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_RGBA_5551:
	case RK_RGA_FORMAT_BGRA_5551:
	case RK_RGA_FORMAT_ARGB_5551:
	case RK_RGA_FORMAT_ABGR_5551:
	case RK_RGA_FORMAT_RGBA_4444:
	case RK_RGA_FORMAT_BGRA_4444:
	case RK_RGA_FORMAT_ARGB_4444:
	case RK_RGA_FORMAT_ABGR_4444:
		return true;
	default:
		return false;
	}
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
