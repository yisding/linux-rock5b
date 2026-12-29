// SPDX-License-Identifier: GPL-2.0-only
/* How RGA3 names each pixel format, and what it can do with it. */

#include "rga_drv.h"

int rk_rga3_format_info(u32 format, bool write,
			struct rk_rga3_format_info *info)
{
	memset(info, 0, sizeof(*info));
	info->bus_format = 1;
	info->pixel_width = 1;
	info->yuv = rk_rga_format_has(format, RK_RGA_FMT_YUV);
	info->rgb = !info->yuv;
	info->alpha = rk_rga_format_has(format, RK_RGA_FMT_ALPHA);
	info->yuv10 = rk_rga_format_has(format, RK_RGA_FMT_YUV10);

	switch (format) {
	case RK_RGA_FORMAT_RGBA_8888:
	case RK_RGA_FORMAT_RGBX_8888:
		info->pic_format = write ? 0x6 : 0x8;
		info->pixel_width = 4;
		info->bus_format = 2;
		info->pix_swap = write ? 1 : 0;
		break;
	case RK_RGA_FORMAT_BGRA_8888:
	case RK_RGA_FORMAT_BGRX_8888:
		info->pic_format = 0x6;
		info->pixel_width = 4;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_ARGB_8888:
	case RK_RGA_FORMAT_XRGB_8888:
		if (write)
			return -EOPNOTSUPP;
		info->pic_format = 0x9;
		info->pixel_width = 4;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_ABGR_8888:
	case RK_RGA_FORMAT_XBGR_8888:
		if (write)
			return -EOPNOTSUPP;
		info->pic_format = 0x7;
		info->pixel_width = 4;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_RGB_888:
		info->pic_format = 0x5;
		info->pixel_width = 3;
		info->bus_format = 2;
		info->pix_swap = 1;
		break;
	case RK_RGA_FORMAT_BGR_888:
		info->pic_format = 0x5;
		info->pixel_width = 3;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_RGB_565:
		info->pic_format = 0x4;
		info->pixel_width = 2;
		info->bus_format = 2;
		info->pix_swap = 1;
		break;
	case RK_RGA_FORMAT_BGR_565:
		info->pic_format = 0x4;
		info->pixel_width = 2;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_YVYU_422:
		info->pic_format = 0x1;
		info->pixel_width = 2;
		info->bus_format = 2;
		info->pix_swap = 1;
		info->yc_swap = 1;
		break;
	case RK_RGA_FORMAT_VYUY_422:
		info->pic_format = 0x1;
		info->pixel_width = 2;
		info->bus_format = 2;
		info->pix_swap = 1;
		break;
	case RK_RGA_FORMAT_YUYV_422:
		info->pic_format = 0x1;
		info->pixel_width = 2;
		info->bus_format = 2;
		info->yc_swap = 1;
		break;
	case RK_RGA_FORMAT_UYVY_422:
		info->pic_format = 0x1;
		info->pixel_width = 2;
		info->bus_format = 2;
		break;
	case RK_RGA_FORMAT_YCBCR_422_SP:
		info->pic_format = 0x1;
		info->yuv_sp = true;
		break;
	case RK_RGA_FORMAT_YCBCR_420_SP:
		info->pic_format = 0x0;
		info->yuv_sp = true;
		info->yuv420_sp = true;
		break;
	case RK_RGA_FORMAT_YCRCB_422_SP:
		info->pic_format = 0x1;
		info->pix_swap = 1;
		info->yuv_sp = true;
		break;
	case RK_RGA_FORMAT_YCRCB_420_SP:
		info->pic_format = 0x0;
		info->pix_swap = 1;
		info->yuv_sp = true;
		info->yuv420_sp = true;
		break;
	case RK_RGA_FORMAT_YCBCR_420_SP_10B:
		info->pic_format = 0x2;
		info->yuv_sp = true;
		info->yuv420_sp = true;
		break;
	case RK_RGA_FORMAT_YCRCB_420_SP_10B:
		info->pic_format = 0x2;
		info->pix_swap = 1;
		info->yuv_sp = true;
		info->yuv420_sp = true;
		break;
	case RK_RGA_FORMAT_YCBCR_422_SP_10B:
		info->pic_format = 0x3;
		info->yuv_sp = true;
		break;
	case RK_RGA_FORMAT_YCRCB_422_SP_10B:
		info->pic_format = 0x3;
		info->pix_swap = 1;
		info->yuv_sp = true;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}
