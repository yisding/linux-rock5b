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

/* A plane follows the one before it, or starts an import of its own. */
static void rk_rga_img_place_kunit(struct kunit *test)
{
	struct rk_rga_import *a = kunit_kcalloc(test, 3, sizeof(*a), GFP_KERNEL);
	struct rk_rga_import *one[RK_RGA_PLANES] = { a, a, a };
	struct rk_rga_import *own[RK_RGA_PLANES] = { a, a + 1, a + 2 };
	static const u64 base[RK_RGA_PLANES] = { 0x1003, 0x20000, 0x30001 };
	static const u64 high[RK_RGA_PLANES] = { U64_MAX - 33 * 9 + 1 };
	struct rga_img_info_t img = {
		.format = RK_RGA_FORMAT_YCBCR_420_P,
		.vir_w = 33,
		.vir_h = 9,
	};
	struct rk_rga_img_layout layout;

	KUNIT_ASSERT_NOT_NULL(test, a);
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_ASSERT_EQ(test, rk_rga_img_place(&img, &layout, one, base), 0);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, 0x1003ULL);
	KUNIT_EXPECT_EQ(test, img.uv_addr, 0x1003ULL + 33 * 9);
	KUNIT_EXPECT_EQ(test, img.v_addr, 0x1003ULL + 33 * 9 + 17 * 5);

	KUNIT_ASSERT_EQ(test, rk_rga_img_place(&img, &layout, own, base), 0);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, base[0]);
	KUNIT_EXPECT_EQ(test, img.uv_addr, base[1]);
	KUNIT_EXPECT_EQ(test, img.v_addr, base[2]);

	/* A failure leaves the image alone. */
	KUNIT_EXPECT_EQ(test, rk_rga_img_place(&img, &layout, one, high),
			-EOVERFLOW);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, base[0]);

	/* What the image has no plane for is zero. */
	img.format = RK_RGA_FORMAT_YCBCR_420_SP;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_ASSERT_EQ(test, rk_rga_img_place(&img, &layout, own, base), 0);
	KUNIT_EXPECT_EQ(test, img.uv_addr, base[1]);
	KUNIT_EXPECT_EQ(test, img.v_addr, 0ULL);

	/* The engine finds both parts of a compressed image by its start. */
	img.rd_mode = RK_RGA_FBC_MODE;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&img, &layout), 0);
	KUNIT_ASSERT_EQ(test, rk_rga_img_place(&img, &layout, one, base), 0);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, base[0]);
	KUNIT_EXPECT_EQ(test, img.uv_addr, base[0]);
	KUNIT_EXPECT_EQ(test, img.v_addr, 0ULL);
}

static struct kunit_case rk_rga_format_test_cases[] = {
	KUNIT_CASE(rk_rga_format_table_kunit),
	KUNIT_CASE(rk_rga_img_place_kunit),
	KUNIT_CASE(rk_rga_layout_yuv10_kunit),
	KUNIT_CASE(rk_rga_raster_row_layout_kunit),
	{ }
};

static struct kunit_suite rk_rga_format_test_suite = {
	.name = "rk_rga_rewrite_format",
	.test_cases = rk_rga_format_test_cases,
};

kunit_test_suite(rk_rga_format_test_suite);
