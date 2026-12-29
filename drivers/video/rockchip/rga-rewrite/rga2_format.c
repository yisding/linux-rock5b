// SPDX-License-Identifier: GPL-2.0-only
/* How RGA2 names each pixel format, and what it can do with it. */

#include "rga_drv.h"

int rk_rga2_format_info(u32 format, bool write,
			struct rk_rga2_format_info *info)
{
	memset(info, 0, sizeof(*info));
	info->pixel_width = 1;
	info->x_div = 1;
	info->y_div = 1;
	info->yuv = rk_rga_format_has(format, RK_RGA_FMT_YUV);
	info->alpha = rk_rga_format_has(format, RK_RGA_FMT_ALPHA);

	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
		info->hw_format = 0x0;
		info->pixel_width = 4;
		return 0;
	case RK_RGA_FORMAT_BGRA_8888:
		info->hw_format = 0x0;
		info->pixel_width = 4;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGBX_8888:
		info->hw_format = 0x1;
		info->pixel_width = 4;
		return 0;
	case RK_RGA_FORMAT_BGRX_8888:
		info->hw_format = 0x1;
		info->pixel_width = 4;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGB_888:
		info->hw_format = 0x2;
		info->pixel_width = 3;
		return 0;
	case RK_RGA_FORMAT_BGR_888:
		info->hw_format = 0x2;
		info->pixel_width = 3;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGB_565:
		info->hw_format = 0x4;
		info->pixel_width = 2;
		return 0;
	case RK_RGA_FORMAT_BGR_565:
		info->hw_format = 0x4;
		info->pixel_width = 2;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGBA_5551:
		/* The read side only has the alpha-first layouts. */
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x5;
		info->pixel_width = 2;
		return 0;
	case RK_RGA_FORMAT_BGRA_5551:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x5;
		info->pixel_width = 2;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_RGBA_4444:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x6;
		info->pixel_width = 2;
		return 0;
	case RK_RGA_FORMAT_BGRA_4444:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x6;
		info->pixel_width = 2;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_ARGB_8888:
		info->hw_format = 0x0;
		info->pixel_width = 4;
		info->alpha_swap = true;
		return 0;
	case RK_RGA_FORMAT_ABGR_8888:
		info->hw_format = 0x0;
		info->pixel_width = 4;
		info->alpha_swap = true;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_XRGB_8888:
		info->hw_format = 0x1;
		info->pixel_width = 4;
		info->alpha_swap = true;
		return 0;
	case RK_RGA_FORMAT_XBGR_8888:
		info->hw_format = 0x1;
		info->pixel_width = 4;
		info->alpha_swap = true;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_ARGB_5551:
		info->hw_format = 0x5;
		info->pixel_width = 2;
		info->alpha_swap = write;
		return 0;
	case RK_RGA_FORMAT_ABGR_5551:
		info->hw_format = 0x5;
		info->pixel_width = 2;
		info->alpha_swap = write;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_ARGB_4444:
		info->hw_format = 0x6;
		info->pixel_width = 2;
		info->alpha_swap = write;
		return 0;
	case RK_RGA_FORMAT_ABGR_4444:
		info->hw_format = 0x6;
		info->pixel_width = 2;
		info->alpha_swap = write;
		info->rb_swap = true;
		return 0;
	case RK_RGA_FORMAT_YVYU_422:
		info->hw_format = write ? 0xe : 0x7;
		info->pixel_width = 2;
		info->uv_swap = !write;
		info->rb_swap = !write;
		info->packed_yuv422 = true;
		return 0;
	case RK_RGA_FORMAT_VYUY_422:
		info->hw_format = write ? 0xc : 0x7;
		info->pixel_width = 2;
		info->uv_swap = !write;
		info->packed_yuv422 = true;
		return 0;
	case RK_RGA_FORMAT_YUYV_422:
		info->hw_format = write ? 0xe : 0x7;
		info->pixel_width = 2;
		info->uv_swap = write;
		info->rb_swap = !write;
		info->packed_yuv422 = true;
		return 0;
	case RK_RGA_FORMAT_UYVY_422:
		info->hw_format = write ? 0xc : 0x7;
		info->pixel_width = 2;
		info->uv_swap = write;
		info->packed_yuv422 = true;
		return 0;
	case RK_RGA_FORMAT_YVYU_420:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0xf;
		info->pixel_width = 2;
		info->packed_yuv420 = true;
		return 0;
	case RK_RGA_FORMAT_VYUY_420:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0xd;
		info->pixel_width = 2;
		info->packed_yuv420 = true;
		return 0;
	case RK_RGA_FORMAT_YUYV_420:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0xf;
		info->pixel_width = 2;
		info->uv_swap = true;
		info->packed_yuv420 = true;
		return 0;
	case RK_RGA_FORMAT_UYVY_420:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0xd;
		info->pixel_width = 2;
		info->uv_swap = true;
		info->packed_yuv420 = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_422_SP:
		info->hw_format = 0x8;
		info->plane_width = 2;
		info->x_div = 2;
		return 0;
	case RK_RGA_FORMAT_YCRCB_422_SP:
		info->hw_format = 0x8;
		info->plane_width = 2;
		info->x_div = 2;
		info->uv_swap = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_422_P:
		info->hw_format = 0x9;
		info->plane_width = 1;
		info->x_div = 2;
		return 0;
	case RK_RGA_FORMAT_YCRCB_422_P:
		info->hw_format = 0x9;
		info->plane_width = 1;
		info->x_div = 2;
		info->uv_swap = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_420_SP:
		info->hw_format = 0xa;
		info->plane_width = 2;
		info->x_div = 2;
		info->y_div = 2;
		return 0;
	case RK_RGA_FORMAT_YCRCB_420_SP:
		info->hw_format = 0xa;
		info->plane_width = 2;
		info->x_div = 2;
		info->y_div = 2;
		info->uv_swap = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
		if (write)
			return -EOPNOTSUPP;
		info->hw_format = 0xa;
		info->plane_width = 2;
		info->x_div = 2;
		info->y_div = 2;
		info->yuv10 = true;
		return 0;
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
		if (write)
			return -EOPNOTSUPP;
		info->hw_format = 0xa;
		info->plane_width = 2;
		info->x_div = 2;
		info->y_div = 2;
		info->uv_swap = true;
		info->yuv10 = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
		if (write)
			return -EOPNOTSUPP;
		info->hw_format = 0x8;
		info->plane_width = 2;
		info->x_div = 2;
		info->yuv10 = true;
		return 0;
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		if (write)
			return -EOPNOTSUPP;
		info->hw_format = 0x8;
		info->plane_width = 2;
		info->x_div = 2;
		info->uv_swap = true;
		info->yuv10 = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_420_P:
		info->hw_format = 0xb;
		info->plane_width = 1;
		info->x_div = 2;
		info->y_div = 2;
		info->uv_swap = write;
		info->planar_420 = true;
		return 0;
	case RK_RGA_FORMAT_YCRCB_420_P:
		info->hw_format = 0xb;
		info->plane_width = 1;
		info->x_div = 2;
		info->y_div = 2;
		info->uv_swap = !write;
		info->planar_420 = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_444_SP:
		info->hw_format = 0x3;
		info->plane_width = 2;
		return 0;
	case RK_RGA_FORMAT_YCRCB_444_SP:
		info->hw_format = 0x3;
		info->plane_width = 2;
		info->uv_swap = true;
		return 0;
	case RK_RGA_FORMAT_Y4:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x8;
		info->yuv400 = true;
		info->y4 = true;
		info->y4_lut = true;
		return 0;
	case RK_RGA_FORMAT_YCBCR_400:
		info->hw_format = 0x8;
		info->yuv400 = true;
		return 0;
	case RK_RGA_FORMAT_Y8:
		if (!write)
			return -EOPNOTSUPP;
		info->hw_format = 0x8;
		info->yuv400 = true;
		info->y4_lut = true;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}
