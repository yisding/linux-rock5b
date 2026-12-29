// SPDX-License-Identifier: GPL-2.0-only
/* What RGA3 calls each pixel format, and which ones it reads and writes. */

#include "rga_drv.h"

/* What a row says about a direction besides the code. */
#define F_OK	BIT(0)	/* it exists; 0 is a code like any other */
#define F_PIX	BIT(1)	/* swap red and blue, or Cb and Cr */
#define F_YC	BIT(2)	/* swap luma and chroma of packed 4:2:2 */

struct rk_rga3_format_dir {
	u8 code;
	u8 flags;
};

static const struct {
	struct rk_rga3_format_dir read, write;
} rk_rga3_formats[] = {
	/* Reading has a code for each order, writing one that ends in alpha. */
	[RK_RGA_FORMAT_RGBA_8888] = { { 0x8, F_OK }, { 0x6, F_OK | F_PIX } },
	[RK_RGA_FORMAT_RGBX_8888] = { { 0x8, F_OK }, { 0x6, F_OK | F_PIX } },
	[RK_RGA_FORMAT_BGRA_8888] = { { 0x6, F_OK }, { 0x6, F_OK } },
	[RK_RGA_FORMAT_BGRX_8888] = { { 0x6, F_OK }, { 0x6, F_OK } },
	[RK_RGA_FORMAT_ARGB_8888] = { { 0x9, F_OK } },
	[RK_RGA_FORMAT_XRGB_8888] = { { 0x9, F_OK } },
	[RK_RGA_FORMAT_ABGR_8888] = { { 0x7, F_OK } },
	[RK_RGA_FORMAT_XBGR_8888] = { { 0x7, F_OK } },
	[RK_RGA_FORMAT_RGB_888] = { { 0x5, F_OK | F_PIX }, { 0x5, F_OK | F_PIX } },
	[RK_RGA_FORMAT_BGR_888] = { { 0x5, F_OK }, { 0x5, F_OK } },
	[RK_RGA_FORMAT_RGB_565] = { { 0x4, F_OK | F_PIX }, { 0x4, F_OK | F_PIX } },
	[RK_RGA_FORMAT_BGR_565] = { { 0x4, F_OK }, { 0x4, F_OK } },

	[RK_RGA_FORMAT_YCBCR_420_SP] = { { 0x0, F_OK }, { 0x0, F_OK } },
	[RK_RGA_FORMAT_YCRCB_420_SP] = { { 0x0, F_OK | F_PIX }, { 0x0, F_OK | F_PIX } },
	[RK_RGA_FORMAT_YCBCR_422_SP] = { { 0x1, F_OK }, { 0x1, F_OK } },
	[RK_RGA_FORMAT_YCRCB_422_SP] = { { 0x1, F_OK | F_PIX }, { 0x1, F_OK | F_PIX } },
	[RK_RGA_FORMAT_YCBCR_420_SP_10B] = { { 0x2, F_OK }, { 0x2, F_OK } },
	[RK_RGA_FORMAT_YCRCB_420_SP_10B] = { { 0x2, F_OK | F_PIX }, { 0x2, F_OK | F_PIX } },
	[RK_RGA_FORMAT_YCBCR_422_SP_10B] = { { 0x3, F_OK }, { 0x3, F_OK } },
	[RK_RGA_FORMAT_YCRCB_422_SP_10B] = { { 0x3, F_OK | F_PIX }, { 0x3, F_OK | F_PIX } },

	[RK_RGA_FORMAT_YVYU_422] = { { 0x1, F_OK | F_PIX | F_YC }, { 0x1, F_OK | F_PIX | F_YC } },
	[RK_RGA_FORMAT_VYUY_422] = { { 0x1, F_OK | F_PIX }, { 0x1, F_OK | F_PIX } },
	[RK_RGA_FORMAT_YUYV_422] = { { 0x1, F_OK | F_YC }, { 0x1, F_OK | F_YC } },
	[RK_RGA_FORMAT_UYVY_422] = { { 0x1, F_OK }, { 0x1, F_OK } },
};

/* How RGA3 reads or writes a wire format, or -EOPNOTSUPP if it cannot. */
int rk_rga3_find_format(u32 format, bool write, struct rk_rga3_format *fmt)
{
	const struct rk_rga3_format_dir *dir;

	if (format >= ARRAY_SIZE(rk_rga3_formats))
		return -EOPNOTSUPP;
	dir = write ? &rk_rga3_formats[format].write :
		      &rk_rga3_formats[format].read;
	if (!(dir->flags & F_OK))
		return -EOPNOTSUPP;

	*fmt = (struct rk_rga3_format) {
		.info = rk_rga_format_info(format),
		.code = dir->code,
		.pix_swap = dir->flags & F_PIX,
		.yc_swap = dir->flags & F_YC,
	};

	return 0;
}
