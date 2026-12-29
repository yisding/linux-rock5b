// SPDX-License-Identifier: GPL-2.0-only
/* What RGA2 calls each pixel format, and which ones it reads and writes. */

#include "rga_drv.h"

/* What a row says about a direction besides the code. */
#define F_OK	BIT(0)	/* it exists; 0 is a code like any other */
#define F_RB	BIT(1)	/* swap red and blue; packed 4:2:2 read: luma first */
#define F_AL	BIT(2)	/* swap alpha, or what is in its place, to the front */
#define F_UV	BIT(3)	/* swap Cb and Cr */

struct rk_rga2_format_dir {
	u8 code;
	u8 flags;
};

static const struct {
	struct rk_rga2_format_dir read, write;
} rk_rga2_formats[] = {
	[RK_RGA_FORMAT_RGBA_8888] = { { 0x0, F_OK }, { 0x0, F_OK } },
	[RK_RGA_FORMAT_BGRA_8888] = { { 0x0, F_OK | F_RB }, { 0x0, F_OK | F_RB } },
	[RK_RGA_FORMAT_ARGB_8888] = { { 0x0, F_OK | F_AL }, { 0x0, F_OK | F_AL } },
	[RK_RGA_FORMAT_ABGR_8888] = { { 0x0, F_OK | F_AL | F_RB }, { 0x0, F_OK | F_AL | F_RB } },
	[RK_RGA_FORMAT_RGBX_8888] = { { 0x1, F_OK }, { 0x1, F_OK } },
	[RK_RGA_FORMAT_BGRX_8888] = { { 0x1, F_OK | F_RB }, { 0x1, F_OK | F_RB } },
	[RK_RGA_FORMAT_XRGB_8888] = { { 0x1, F_OK | F_AL }, { 0x1, F_OK | F_AL } },
	[RK_RGA_FORMAT_XBGR_8888] = { { 0x1, F_OK | F_AL | F_RB }, { 0x1, F_OK | F_AL | F_RB } },
	[RK_RGA_FORMAT_RGB_888] = { { 0x2, F_OK }, { 0x2, F_OK } },
	[RK_RGA_FORMAT_BGR_888] = { { 0x2, F_OK | F_RB }, { 0x2, F_OK | F_RB } },
	[RK_RGA_FORMAT_RGB_565] = { { 0x4, F_OK }, { 0x4, F_OK } },
	[RK_RGA_FORMAT_BGR_565] = { { 0x4, F_OK | F_RB }, { 0x4, F_OK | F_RB } },

	/* Read, these always have alpha in front, and need no swap bit for it. */
	[RK_RGA_FORMAT_RGBA_5551] = { { }, { 0x5, F_OK } },
	[RK_RGA_FORMAT_BGRA_5551] = { { }, { 0x5, F_OK | F_RB } },
	[RK_RGA_FORMAT_ARGB_5551] = { { 0x5, F_OK }, { 0x5, F_OK | F_AL } },
	[RK_RGA_FORMAT_ABGR_5551] = { { 0x5, F_OK | F_RB }, { 0x5, F_OK | F_AL | F_RB } },
	[RK_RGA_FORMAT_RGBA_4444] = { { }, { 0x6, F_OK } },
	[RK_RGA_FORMAT_BGRA_4444] = { { }, { 0x6, F_OK | F_RB } },
	[RK_RGA_FORMAT_ARGB_4444] = { { 0x6, F_OK }, { 0x6, F_OK | F_AL } },
	[RK_RGA_FORMAT_ABGR_4444] = { { 0x6, F_OK | F_RB }, { 0x6, F_OK | F_AL | F_RB } },

	[RK_RGA_FORMAT_YCBCR_444_SP] = { { 0x3, F_OK }, { 0x3, F_OK } },
	[RK_RGA_FORMAT_YCRCB_444_SP] = { { 0x3, F_OK | F_UV }, { 0x3, F_OK | F_UV } },
	[RK_RGA_FORMAT_YCBCR_422_SP] = { { 0x8, F_OK }, { 0x8, F_OK } },
	[RK_RGA_FORMAT_YCRCB_422_SP] = { { 0x8, F_OK | F_UV }, { 0x8, F_OK | F_UV } },
	[RK_RGA_FORMAT_YCBCR_422_P] = { { 0x9, F_OK }, { 0x9, F_OK } },
	[RK_RGA_FORMAT_YCRCB_422_P] = { { 0x9, F_OK | F_UV }, { 0x9, F_OK | F_UV } },
	[RK_RGA_FORMAT_YCBCR_420_SP] = { { 0xa, F_OK }, { 0xa, F_OK } },
	[RK_RGA_FORMAT_YCRCB_420_SP] = { { 0xa, F_OK | F_UV }, { 0xa, F_OK | F_UV } },
	/* The one planar layout whose swap depends on the direction. */
	[RK_RGA_FORMAT_YCBCR_420_P] = { { 0xb, F_OK }, { 0xb, F_OK | F_UV } },
	[RK_RGA_FORMAT_YCRCB_420_P] = { { 0xb, F_OK | F_UV }, { 0xb, F_OK } },

	[RK_RGA_FORMAT_YCBCR_422_SP_10B] = { { 0x8, F_OK } },
	[RK_RGA_FORMAT_YCRCB_422_SP_10B] = { { 0x8, F_OK | F_UV } },
	[RK_RGA_FORMAT_YCBCR_420_SP_10B] = { { 0xa, F_OK } },
	[RK_RGA_FORMAT_YCRCB_420_SP_10B] = { { 0xa, F_OK | F_UV } },

	/* Reading has one code for packed 4:2:2, writing two and no luma swap. */
	[RK_RGA_FORMAT_YVYU_422] = { { 0x7, F_OK | F_RB | F_UV }, { 0xe, F_OK } },
	[RK_RGA_FORMAT_YUYV_422] = { { 0x7, F_OK | F_RB }, { 0xe, F_OK | F_UV } },
	[RK_RGA_FORMAT_VYUY_422] = { { 0x7, F_OK | F_UV }, { 0xc, F_OK } },
	[RK_RGA_FORMAT_UYVY_422] = { { 0x7, F_OK }, { 0xc, F_OK | F_UV } },
	[RK_RGA_FORMAT_YVYU_420] = { { }, { 0xf, F_OK } },
	[RK_RGA_FORMAT_YUYV_420] = { { }, { 0xf, F_OK | F_UV } },
	[RK_RGA_FORMAT_VYUY_420] = { { }, { 0xd, F_OK } },
	[RK_RGA_FORMAT_UYVY_420] = { { }, { 0xd, F_OK | F_UV } },

	[RK_RGA_FORMAT_YCBCR_400] = { { 0x8, F_OK }, { 0x8, F_OK } },
	[RK_RGA_FORMAT_Y8] = { { }, { 0x8, F_OK } },
	[RK_RGA_FORMAT_Y4] = { { }, { 0x8, F_OK } },
};

/* How RGA2 reads or writes a wire format, or -EOPNOTSUPP if it cannot. */
int rk_rga2_find_format(u32 format, bool write, struct rk_rga2_format *fmt)
{
	const struct rk_rga2_format_dir *dir;

	if (format >= ARRAY_SIZE(rk_rga2_formats))
		return -EOPNOTSUPP;
	dir = write ? &rk_rga2_formats[format].write :
		      &rk_rga2_formats[format].read;
	if (!(dir->flags & F_OK))
		return -EOPNOTSUPP;

	*fmt = (struct rk_rga2_format) {
		.info = rk_rga_format_info(format),
		.code = dir->code,
		.rb_swap = dir->flags & F_RB,
		.alpha_swap = dir->flags & F_AL,
		.uv_swap = dir->flags & F_UV,
	};

	return 0;
}

/* Whether the format is written through the map of grey levels, 4 bits each. */
bool rk_rga2_format_uses_lut(u32 format)
{
	return format == RK_RGA_FORMAT_Y4 || format == RK_RGA_FORMAT_Y8;
}
