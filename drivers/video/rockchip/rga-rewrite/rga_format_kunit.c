// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

/*
 * 10-bit semi-planar Y/UV plane sizes are byte-literal: incompact rows carry
 * 16-bit containers (2 bytes/pixel), compact rows pack 10 bits/pixel. A
 * 1 byte/pixel Y size would drop the UV plane inside the Y plane.
 */
static void rk_rga_layout_yuv10_kunit(struct kunit *test)
{
	struct rga_img_info_t img = {};
	struct rk_rga_img_layout layout;
	size_t pixels = (size_t)64 * 64;

	/*
	 * RASTER 10-bit vir_w is the byte stride (legacy BSP ABI): the
	 * layout reports it literally regardless of compact_mode.
	 */
	img.vir_w = 128; /* 64 incompact pixels = 128 bytes */
	img.vir_h = 64;

	img.format = RK_RGA_FORMAT_YCBCR_420_SP_10B;
	img.compact_mode = RK_RGA_10BIT_INCOMPACT;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)128);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)128);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, pixels * 2);
	KUNIT_EXPECT_EQ(test, layout.uv_size, pixels);
	KUNIT_EXPECT_EQ(test, layout.total_size, pixels * 3);

	img.vir_w = 80; /* 64 compact pixels = 80 bytes */
	img.compact_mode = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)80);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)80);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, pixels * 10 / 8);
	KUNIT_EXPECT_EQ(test, layout.uv_size, pixels * 10 / 8 / 2);

	img.vir_w = 128;
	img.format = RK_RGA_FORMAT_YCBCR_422_SP_10B;
	img.compact_mode = RK_RGA_10BIT_INCOMPACT;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, pixels * 2);
	/* 422 chroma plane is byte-for-byte the size of the Y plane. */
	KUNIT_EXPECT_EQ(test, layout.uv_size, pixels * 2);
	KUNIT_EXPECT_EQ(test, layout.v_size, (size_t)0);

	/*
	 * TILE 10-bit vir_w is a byte stride too: the BSP derives the TILE
	 * register stride from vir_w * pixel_width * 8 with pixel_width 1
	 * (the * 8 is the lines-per-tile-block factor), and offsets the UV
	 * plane by a flat vir_w * vir_h. 80 bytes = 64 compact pixels.
	 */
	img.vir_w = 80;
	img.vir_h = 64;
	img.rd_mode = RK_RGA_TILE_MODE;
	img.format = RK_RGA_FORMAT_YCBCR_420_SP_10B;
	img.compact_mode = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)80);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, (size_t)80 * 64);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)80);
	KUNIT_EXPECT_EQ(test, layout.uv_size, (size_t)80 * 32);
	/*
	 * Regression guard against the pixel convention leaking back in,
	 * which offset the UV plane 25% past the row the register writer
	 * programs.
	 */
	KUNIT_EXPECT_NE(test, layout.yrgb_size, (size_t)80 * 64 * 10 / 8);
}

static void rk_rga_raster_row_layout_kunit(struct kunit *test)
{
	struct rga_img_info_t img = {
		.vir_w = 18,
		.vir_h = 4,
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
	};
	struct rk_rga_img_layout layout;

	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)18);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, (size_t)72);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)18);
	KUNIT_EXPECT_EQ(test, layout.uv_size, (size_t)36);
	KUNIT_EXPECT_EQ(test, layout.total_size, (size_t)108);

	/* Raster 10-bit vir_w is already the byte stride: reported as-is. */
	img.vir_w = 22;
	img.format = RK_RGA_FORMAT_YCBCR_420_SP_10B;
	img.compact_mode = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)22);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, (size_t)88);
	KUNIT_EXPECT_EQ(test, layout.uv_stride, (size_t)22);
	KUNIT_EXPECT_EQ(test, layout.uv_size, (size_t)44);
	KUNIT_EXPECT_EQ(test, layout.total_size, (size_t)132);

	img.vir_w = 9;
	img.vir_h = 2;
	img.format = RK_RGA_FORMAT_BPP1;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.yrgb_stride, (size_t)4);
	KUNIT_EXPECT_EQ(test, layout.yrgb_size, (size_t)8);
}

struct rk_rga_format_row_case {
	u32 format;
	size_t stride;		/* of 33 pixels, plane 0 */
	size_t uv_stride;
	size_t v_stride;
	size_t uv_rows;		/* of 9 rows */
	u32 fbc_stride;		/* of 33 pixels, in words; 0: not compressible */
	u16 flags;
};

/* The rows of the format table that are easy to get wrong. */
static void rk_rga_format_table_kunit(struct kunit *test)
{
	static const struct rk_rga_format_row_case cases[] = {
		/* Grey: only YCBCR_400 takes part in the YUV rules. */
		{ RK_RGA_FORMAT_YCBCR_400, 33, 0, 0, 9, 0,
		  RK_RGA_FMT_YUV | RK_RGA_FMT_GREY },
		{ RK_RGA_FORMAT_Y8, 33, 0, 0, 9, 0, RK_RGA_FMT_GREY },
		{ RK_RGA_FORMAT_Y4, 17, 0, 0, 9, 0, RK_RGA_FMT_GREY },
		/* Neither engine takes A8, but it has a layout. */
		{ RK_RGA_FORMAT_A8, 33, 0, 0, 9, 0, 0 },
		/* Rows of indices end on a word, those of Y4 do not. */
		{ RK_RGA_FORMAT_BPP1, 8, 0, 0, 9, 0, RK_RGA_FMT_PALETTE },
		{ RK_RGA_FORMAT_BPP2, 12, 0, 0, 9, 0, RK_RGA_FMT_PALETTE },
		{ RK_RGA_FORMAT_BPP4, 20, 0, 0, 9, 0, RK_RGA_FMT_PALETTE },
		{ RK_RGA_FORMAT_BPP8, 36, 0, 0, 9, 0, RK_RGA_FMT_PALETTE },
		/* vir_w counts bytes; compressed 4:2:0 costs 16 bits a pixel. */
		{ RK_RGA_FORMAT_YCBCR_420_SP_10B, 33, 33, 0, 5, 24,
		  RK_RGA_FMT_YUV | RK_RGA_FMT_YUV10 },
		{ RK_RGA_FORMAT_YCRCB_422_SP_10B, 33, 33, 0, 9, 30,
		  RK_RGA_FMT_YUV | RK_RGA_FMT_YUV10 },
		{ RK_RGA_FORMAT_YCRCB_420_SP, 33, 33, 0, 5, 18,
		  RK_RGA_FMT_YUV },
		{ RK_RGA_FORMAT_YCBCR_422_SP, 33, 33, 0, 9, 24,
		  RK_RGA_FMT_YUV },
		{ RK_RGA_FORMAT_YCBCR_444_SP, 33, 66, 0, 9, 0,
		  RK_RGA_FMT_YUV },
		{ RK_RGA_FORMAT_YCRCB_420_P, 33, 17, 17, 5, 0,
		  RK_RGA_FMT_YUV },
		{ RK_RGA_FORMAT_YCBCR_422_P, 33, 17, 17, 9, 0,
		  RK_RGA_FMT_YUV },
		{ RK_RGA_FORMAT_YUYV_422, 66, 0, 0, 9, 0,
		  RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_422 },
		{ RK_RGA_FORMAT_UYVY_420, 66, 0, 0, 9, 0,
		  RK_RGA_FMT_YUV | RK_RGA_FMT_PACKED_420 },
		{ RK_RGA_FORMAT_ABGR_4444, 66, 0, 0, 9, 0, RK_RGA_FMT_ALPHA },
		{ RK_RGA_FORMAT_XRGB_8888, 132, 0, 0, 9, 48, 0 },
		{ RK_RGA_FORMAT_BGR_888, 99, 0, 0, 9, 36, 0 },
		{ RK_RGA_FORMAT_BGR_565, 66, 0, 0, 9, 24, 0 },
	};
	/* RGBA_2BPP has a name, but nothing knows its layout. */
	static const u32 unknown[] = {
		0x17, 0x27, RK_RGA_FORMAT_RGBA_2BPP, 0x35, 0xff, U32_MAX
	};
	struct rga_img_info_t img = { .vir_w = 33, .vir_h = 9 };
	struct rk_rga_img_layout layout;
	u32 header, payload;

	for (int i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct rk_rga_format_row_case *c = &cases[i];

		img.format = c->format;
		KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
		KUNIT_EXPECT_EQ_MSG(test, layout.yrgb_stride, c->stride,
				    "format %#x", c->format);
		KUNIT_EXPECT_EQ(test, layout.yrgb_size, c->stride * 9);
		KUNIT_EXPECT_EQ_MSG(test, layout.uv_stride, c->uv_stride,
				    "format %#x", c->format);
		KUNIT_EXPECT_EQ(test, layout.uv_size,
				c->uv_stride * c->uv_rows);
		KUNIT_EXPECT_EQ(test, layout.v_stride, c->v_stride);
		KUNIT_EXPECT_EQ(test, layout.v_size, c->v_stride * c->uv_rows);
		KUNIT_EXPECT_EQ(test, layout.total_size,
				layout.yrgb_size + layout.uv_size +
				layout.v_size);
		KUNIT_EXPECT_EQ_MSG(test, rk_rga_format_info(c->format)->flags,
				    c->flags, "format %#x", c->format);

		if (!c->fbc_stride) {
			KUNIT_EXPECT_EQ(test, rk_rga_fbc_strides(&img, &header,
								 &payload),
					-EOPNOTSUPP);
			continue;
		}
		KUNIT_ASSERT_EQ(test,
				rk_rga_fbc_strides(&img, &header, &payload), 0);
		KUNIT_EXPECT_EQ(test, header, 12U);
		KUNIT_EXPECT_EQ_MSG(test, payload, c->fbc_stride,
				    "format %#x", c->format);
	}

	for (int i = 0; i < ARRAY_SIZE(unknown); i++) {
		img.format = unknown[i];
		KUNIT_EXPECT_NULL(test, rk_rga_format_info(unknown[i]));
		KUNIT_EXPECT_FALSE(test, rk_rga_format_has(unknown[i],
							   U16_MAX));
		img.rd_mode = 0;
		KUNIT_EXPECT_EQ(test, rk_rga_img_layout(&img, &layout),
				-EINVAL);
		img.rd_mode = RK_RGA_FBC_MODE;
		KUNIT_EXPECT_EQ(test, rk_rga_img_layout(&img, &layout),
				-EOPNOTSUPP);
	}
}

/* TEMPORARY: the switches that rk_rga_formats[] replaces, to compare with it. */
static int old_fbc_strides(const struct rga_img_info_t *img,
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

static int old_fbc_layout(const struct rga_img_info_t *img,
			  struct rk_rga_img_layout *layout)
{
	size_t aligned_h = ALIGN((u32)img->vir_h, 16);
	u32 header_stride;
	u32 payload_stride;
	int ret;

	ret = old_fbc_strides(img, &header_stride, &payload_stride);
	if (ret)
		return ret;

	layout->yrgb_size = (header_stride * aligned_h >> 2) +
			    payload_stride * aligned_h * 4;
	layout->total_size = layout->yrgb_size;

	return 0;
}

static int old_img_layout(const struct rga_img_info_t *img,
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
		return old_fbc_layout(img, layout);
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

static bool old_format_is_yuv(u32 format)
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

static bool old_format_is_yuv10(u32 format)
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

static bool old_format_is_alpha(u32 format)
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

static void rk_rga_format_table_matches_old_kunit(struct kunit *test)
{
	static const u16 sizes[] = {
		0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 33, 64, 1919, 1920, 4095,
		8176, 65520, 65534, 65535
	};
	static const u8 rd_modes[] = {
		0, RK_RGA_RASTER_MODE, RK_RGA_FBC_MODE, RK_RGA_TILE_MODE,
		RK_RGA_RKFBC_MODE, RK_RGA_AFBC32X8_MODE
	};
	u32 compared = 0;

	for (u32 format = 0; format <= 0x1ff; format++) {
		KUNIT_ASSERT_EQ_MSG(test, old_format_is_yuv(format),
				    rk_rga_format_has(format, RK_RGA_FMT_YUV),
				    "format %#x", format);
		KUNIT_ASSERT_EQ_MSG(test, old_format_is_yuv10(format),
				    rk_rga_format_has(format,
						      RK_RGA_FMT_YUV10),
				    "format %#x", format);
		KUNIT_ASSERT_EQ_MSG(test, old_format_is_alpha(format),
				    rk_rga_format_has(format,
						      RK_RGA_FMT_ALPHA),
				    "format %#x", format);

		for (u32 i = 0; i < ARRAY_SIZE(rd_modes) *
				    ARRAY_SIZE(sizes) * ARRAY_SIZE(sizes); i++) {
			struct rga_img_info_t img = {
				.format = format,
				.rd_mode = rd_modes[i % ARRAY_SIZE(rd_modes)],
				.vir_w = sizes[i / ARRAY_SIZE(rd_modes) %
					       ARRAY_SIZE(sizes)],
				.vir_h = sizes[i / ARRAY_SIZE(rd_modes) /
					       ARRAY_SIZE(sizes)],
			};
			struct rk_rga_img_layout old = {}, new = {};
			u32 old_stride[2] = {}, new_stride[2] = {};
			int ret;

			ret = old_img_layout(&img, &old);
			KUNIT_ASSERT_EQ_MSG(test, ret,
					    rk_rga_img_layout(&img, &new),
					    "format %#x mode %u %ux%u", format,
					    img.rd_mode, img.vir_w, img.vir_h);
			if (!ret)
				KUNIT_ASSERT_MEMEQ(test, &old, &new,
						   sizeof(old));

			ret = old_fbc_strides(&img, &old_stride[0],
					      &old_stride[1]);
			KUNIT_ASSERT_EQ(test, ret,
					rk_rga_fbc_strides(&img, &new_stride[0],
							   &new_stride[1]));
			if (!ret)
				KUNIT_ASSERT_MEMEQ(test, old_stride, new_stride,
						   sizeof(old_stride));
			compared++;
		}
		cond_resched();
	}
	kunit_info(test, "compared %u images\n", compared);
}

static struct kunit_case rk_rga_format_test_cases[] = {
	KUNIT_CASE(rk_rga_format_table_kunit),
	KUNIT_CASE(rk_rga_format_table_matches_old_kunit),
	KUNIT_CASE(rk_rga_layout_yuv10_kunit),
	KUNIT_CASE(rk_rga_raster_row_layout_kunit),
	{ }
};

static struct kunit_suite rk_rga_format_test_suite = {
	.name = "rk_rga_rewrite_format",
	.test_cases = rk_rga_format_test_cases,
};

kunit_test_suite(rk_rga_format_test_suite);
