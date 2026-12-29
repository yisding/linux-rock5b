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

static struct kunit_case rk_rga_format_test_cases[] = {
	KUNIT_CASE(rk_rga_layout_yuv10_kunit),
	KUNIT_CASE(rk_rga_raster_row_layout_kunit),
	{ }
};

static struct kunit_suite rk_rga_format_test_suite = {
	.name = "rk_rga_rewrite_format",
	.test_cases = rk_rga_format_test_cases,
};

kunit_test_suite(rk_rga_format_test_suite);
