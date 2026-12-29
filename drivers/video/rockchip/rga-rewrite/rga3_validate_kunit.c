// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga3_yuv422_rotate_policy_kunit(struct kunit *test)
{
	struct rk_rga3_bitblt_profile profile;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YUYV_422,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);

	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	task.dst.act_w = 1080;
	task.dst.act_h = 1920;
	task.dst.vir_w = 1920;
	task.dst.vir_h = 1920;

	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA2_MASK);

	task.core = RK_RGA_CORE_RGA3_MASK;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static void rk_rga3_tile8x8_profile_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 dst_tile_stride = ALIGN((u32)task.dst.vir_w * 8, 16) >> 2;
	u32 dst_tile_uv_stride = ALIGN((u32)task.dst.vir_w * 8, 16) >> 3;
	u32 src_tile_stride = ALIGN((u32)task.src.vir_w * 8, 16) >> 2;
	u32 src_tile_uv_stride = ALIGN((u32)task.src.vir_w * 8, 16) >> 3;
	u32 ctrl;

	/* RGA3 tile input channels require a 16-aligned height stride. */
	task.src.vir_h = ALIGN(task.src.vir_h, 16);
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 2));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			dst_tile_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			dst_tile_uv_stride);

	task.src.rd_mode = RK_RGA_TILE_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 2));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			src_tile_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			src_tile_uv_stride);

	task.dst.rd_mode = RK_RGA_TILE_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 2));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			src_tile_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			src_tile_uv_stride);
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 2));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			dst_tile_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			dst_tile_uv_stride);

	/* 4:2:2 has as many rows of chroma as of luma. */
	task.dst.format = RK_RGA_FORMAT_YCBCR_422_SP;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			dst_tile_stride);

	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static void rk_rga3_tile8x8_alignment_kunit(struct kunit *test)
{
	struct rk_rga3_bitblt_profile profile;
	struct rk_rga_img_layout layout;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_YCBCR_420_SP);

	/*
	 * An 80x2 tight NV12 import is only 240 bytes, while tile writeback
	 * operates on a complete 8-line block (640 bytes Y + 320 bytes UV).
	 * 80 is 16-aligned and at/above RGA3's 68-pixel minimum window.
	 */
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 80, 2);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 80, 2);
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	KUNIT_ASSERT_EQ(test, rk_rga_img_layout(&task.dst, &layout), 0);
	KUNIT_EXPECT_EQ(test, layout.total_size, (size_t)240);
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);

	/* Native tile writeback geometry remains accepted with tight planes. */
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 80, 8);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 80, 8);
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* Read windows need the documented 16-line input height stride. */
	task.src.rd_mode = RK_RGA_TILE_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.vir_h = 16;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* Dispatch selects RGA3 for the aligned tile input shape. */
	{
		struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);
	}
}

static void rk_rga3_size_and_tile_mode_limits_kunit(struct kunit *test)
{
	struct rga_img_info_t img =
		rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				  RK_RGA3_OUTPUT_MAX_SIZE, 16);

	KUNIT_EXPECT_EQ(test, rk_rga3_validate_image(&img, true), 0);
	img.act_w = RK_RGA3_OUTPUT_MAX_SIZE + 16;
	img.vir_w = img.act_w;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_image(&img, true), -EINVAL);

	img = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
			       RK_RGA3_INPUT_MAX_SIZE, 16);
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_image(&img, false), 0);
	img.act_w = RK_RGA3_INPUT_MAX_SIZE + 16;
	img.vir_w = img.act_w;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_image(&img, false), -EINVAL);

	img = rk_rga_kunit_img(0x10000000,
			       RK_RGA_FORMAT_YCBCR_420_SP_10B, 64, 16);
	img.rd_mode = RK_RGA_TILE_MODE;
	img.compact_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_tile_image(&img, true), 0);
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_tile_image(&img, false), 0);

	img.compact_mode = RK_RGA_10BIT_INCOMPACT;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_tile_image(&img, true),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_tile_image(&img, false),
			-EOPNOTSUPP);
}

static void rk_rga3_chroma_offset_alignment_kunit(struct kunit *test)
{
	struct rk_rga3_bitblt_profile profile;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGBA_8888);

	/* Source read windows must not accept odd semiplanar crop offsets. */
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 640, 360);
	task.src.x_offset = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.x_offset = 2;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/*
	 * Alpha writeback passes destination placement through OVLP_OFF and
	 * calls the write emitter without base-offset handling, so validation
	 * must reject the odd destination before either emitter is selected.
	 */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 0;
	task.dst.y_offset = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.dst.y_offset = 2;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* 10-bit semiplanar crops use the documented four-pixel granularity. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					 RK_RGA_FORMAT_RGBA_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 640, 360);
	task.src.x_offset = 2;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.x_offset = 4;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);
}

static void rk_rga3_semiplanar_geometry_alignment_kunit(struct kunit *test)
{
	struct rk_rga2_bitblt_profile rga2_profile = {};
	struct rk_rga3_bitblt_profile profile;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGBA_8888);

	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 640, 360);

	/* The active semiplanar rectangle must have even dimensions. */
	task.src.act_w = 639;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.act_w = 640;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.src.act_h = 359;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.act_h = 360;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/*
	 * FBC pads its allocation internally, so these negatives prove that
	 * format geometry is enforced independently of raster/tile layout.
	 */
	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.src.vir_h = 721;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.vir_h = 720;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.src.vir_w = 1279;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.vir_w = 1280;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/*
	 * The no-pattern alpha path reads the semiplanar destination back as
	 * its background, so destination geometry must be checked before both
	 * the writeback and background emit paths.
	 */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst.act_w = 640;
	task.dst.act_h = 359;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.dst.act_h = 360;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.dst.vir_h = 721;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.dst.vir_h = 720;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* 10-bit active and virtual widths require four-pixel granularity. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					 RK_RGA_FORMAT_RGBA_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.src.act_w = 638;
	task.src.act_h = 360;
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 640, 360);
	task.dst.act_w = 638;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.act_w = 636;
	task.dst.act_w = 636;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.src.vir_w = 1278;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	task.src.vir_w = 1280;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	/* A packed 4:2:2 window cannot start inside a macropixel either. */
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YUYV_422,
				    1280, 720);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.dst.act_w = 640;
	task.src.x_offset = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_bitblt(&task, &rga2_profile),
			-EINVAL);
	task.src.x_offset = 2;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);
	KUNIT_EXPECT_EQ(test, rk_rga2_validate_bitblt(&task, &rga2_profile), 0);
}

static void rk_rga3_pattern_rotate_reject_kunit(struct kunit *test)
{
	struct rk_rga3_bitblt_profile profile;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.pat.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EOPNOTSUPP);

	task.pat.rotate_mode = 0;
	task.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile),
			-EOPNOTSUPP);

	task.rotate_mode = 0;
	task.cosa = 65536;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);

	task.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);
}

struct rk_rga3_format_case {
	u32 format;
	int read;	/* the code, or -1 if RGA3 cannot */
	int write;
	bool read_swap;
	bool write_swap;
	bool yc_swap;
};

/* The rows of the format table that are easy to get wrong. */
static void rk_rga3_format_table_kunit(struct kunit *test)
{
	static const struct rk_rga3_format_case cases[] = {
		{ RK_RGA_FORMAT_RGBA_8888, 0x8, 0x6, false, true },
		{ RK_RGA_FORMAT_RGBX_8888, 0x8, 0x6, false, true },
		{ RK_RGA_FORMAT_BGRA_8888, 0x6, 0x6 },
		{ RK_RGA_FORMAT_ARGB_8888, 0x9, -1 },
		{ RK_RGA_FORMAT_XBGR_8888, 0x7, -1 },
		{ RK_RGA_FORMAT_RGB_888, 0x5, 0x5, true, true },
		{ RK_RGA_FORMAT_YCRCB_422_SP_10B, 0x3, 0x3, true, true },
		{ RK_RGA_FORMAT_YVYU_422, 0x1, 0x1, true, true, true },
		{ RK_RGA_FORMAT_VYUY_422, 0x1, 0x1, true, true },
		{ RK_RGA_FORMAT_YUYV_422, 0x1, 0x1, false, false, true },
		{ RK_RGA_FORMAT_UYVY_422, 0x1, 0x1 },
		{ RK_RGA_FORMAT_YCBCR_444_SP, -1, -1 },
		{ RK_RGA_FORMAT_YCBCR_420_P, -1, -1 },
		{ U32_MAX, -1, -1 },
	};

	for (u32 i = 0; i < ARRAY_SIZE(cases) * 2; i++) {
		const struct rk_rga3_format_case *c = &cases[i / 2];
		bool write = i & 1;
		int code = write ? c->write : c->read;
		struct rk_rga3_format fmt;

		KUNIT_ASSERT_EQ_MSG(test,
				    rk_rga3_find_format(c->format, write, &fmt),
				    code < 0 ? -EOPNOTSUPP : 0,
				    "format %#x write %d", c->format, write);
		if (code < 0)
			continue;
		KUNIT_EXPECT_EQ_MSG(test, fmt.code, code,
				    "format %#x write %d", c->format, write);
		KUNIT_EXPECT_EQ_MSG(test, fmt.pix_swap,
				    write ? c->write_swap : c->read_swap,
				    "format %#x write %d", c->format, write);
		KUNIT_EXPECT_EQ_MSG(test, fmt.yc_swap, c->yc_swap,
				    "format %#x write %d", c->format, write);
	}

	/* A format that RGA3 knows has a layout. */
	for (u32 i = 0; i < 512; i++) {
		struct rk_rga3_format fmt = { .info = NULL };

		if (!rk_rga3_find_format(i / 2, i & 1, &fmt))
			KUNIT_EXPECT_NOT_NULL_MSG(test, fmt.info,
						  "format %#x", i / 2);
	}
}

static noinline_for_stack int
rk_rga3_kunit_verdict(const struct rga_req *task)
{
	struct rk_rga3_bitblt_profile profile;

	return rk_rga3_validate_bitblt(task, &profile);
}

/* What RGA3 says to @task with one field changed. */
#define RK_RGA3_KUNIT_WITH(test, task, change, verdict) do {		\
	struct rga_req changed = (task);				\
									\
	changed.change;							\
	KUNIT_EXPECT_EQ_MSG(test, rk_rga3_kunit_verdict(&changed),	\
			    verdict, "%s", #change);			\
} while (0)

static void rk_rga3_bitblt_limits_kunit(struct kunit *test)
{
	const struct rga_req copy = {
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
					128, 256),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
					128, 256),
	};
	struct rga_req task = copy;

	/* A tiled destination begins at the origin; rows are 16 bytes. */
	task.src.act_h = 128;
	task.dst.act_h = 128;
	task.dst.rd_mode = RK_RGA_TILE_MODE;
	RK_RGA3_KUNIT_WITH(test, task, dst.vir_w = 144, 0);
	RK_RGA3_KUNIT_WITH(test, task, dst.vir_w = 136, -EINVAL);
	RK_RGA3_KUNIT_WITH(test, task, dst.y_offset = 8, -EOPNOTSUPP);

	/* 10-bit 4:2:0 begins at every fourth row. */
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	task.src.format = RK_RGA_FORMAT_YCBCR_420_SP_10B;
	task.src.vir_w = 160;
	RK_RGA3_KUNIT_WITH(test, task, src.y_offset = 4, 0);
	RK_RGA3_KUNIT_WITH(test, task, src.y_offset = 2, -EINVAL);

	/* Semiplanar blends onto semiplanar, not onto packed YUV. */
	task = copy;
	task.alpha_rop_flag = BIT(0) | BIT(3);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC;
	RK_RGA3_KUNIT_WITH(test, task, dst.format = RK_RGA_FORMAT_YCRCB_422_SP,
			   0);
	RK_RGA3_KUNIT_WITH(test, task, dst.format = RK_RGA_FORMAT_YUYV_422,
			   -EOPNOTSUPP);

	/* Compressed, the destination can be written but not read as well. */
	task.src.format = RK_RGA_FORMAT_RGBA_8888;
	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	RK_RGA3_KUNIT_WITH(test, task, dst.rd_mode = RK_RGA_FBC_MODE,
			   -EOPNOTSUPP);

	/* The colour key needs its own mode and pixels that lie in rows. */
	task.color_key_max = 1;
	task.src_trans_mode = 0x1e;
	RK_RGA3_KUNIT_WITH(test, task, alpha_rop_mode = 0x11, 0);
	RK_RGA3_KUNIT_WITH(test, task, alpha_rop_mode = 0x1, -EOPNOTSUPP);
	task.alpha_rop_mode = 0x11;
	RK_RGA3_KUNIT_WITH(test, task, src.rd_mode = RK_RGA_FBC_MODE,
			   -EOPNOTSUPP);

	/* The colour matrix is fixed: from RGB to YUV. */
	task = copy;
	task.src.format = RK_RGA_FORMAT_RGBA_8888;
	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE;
	task.yuv2rgb_mode = 3 << 2;
	RK_RGA3_KUNIT_WITH(test, task, dst.format = RK_RGA_FORMAT_YCBCR_422_SP,
			   0);
	RK_RGA3_KUNIT_WITH(test, task, dst.format = RK_RGA_FORMAT_RGBA_8888,
			   -EOPNOTSUPP);
}

static void rk_rga3_pattern_limits_kunit(struct kunit *test)
{
	struct rk_rga3_bitblt_profile profile;
	struct rga_req task = {
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					128, 256),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					128, 256),
		.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
					128, 256),
		.bsfilter_flag = 1,
		.alpha_rop_flag = BIT(0) | BIT(3),
		.PD_mode = RK_RGA_ALPHA_BLEND_SRC,
	};

	/* A pattern has the size of the destination, wherever that lies... */
	RK_RGA3_KUNIT_WITH(test, task, pat.rd_mode = RK_RGA_FBC_MODE, 0);
	RK_RGA3_KUNIT_WITH(test, task, dst.rd_mode = RK_RGA_FBC_MODE, 0);
	RK_RGA3_KUNIT_WITH(test, task, bsfilter_flag = 0, -EOPNOTSUPP);
	RK_RGA3_KUNIT_WITH(test, task, pat.act_h = 128, -EOPNOTSUPP);
	/* ... and what goes below can be read from four rows further up. */
	task.src.act_h = 128;
	task.dst.act_h = 128;
	task.pat.act_h = 128;
	task.dst.y_offset = 4;
	RK_RGA3_KUNIT_WITH(test, task, pat.y_offset = 8, 0);
	RK_RGA3_KUNIT_WITH(test, task, pat.y_offset = 6, -EOPNOTSUPP);
	/* The source goes there if the mode says so and if it can. */
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.pat.y_offset = 8;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);
	KUNIT_EXPECT_FALSE(test, profile.swap_layers);
	task.src.y_offset = 4;
	KUNIT_EXPECT_EQ(test, rk_rga3_validate_bitblt(&task, &profile), 0);
	KUNIT_EXPECT_TRUE(test, profile.swap_layers);
}

static void rk_rga3_plan_axis_kunit(struct kunit *test)
{
	struct rk_rga3_axis axis;

	KUNIT_EXPECT_EQ(test, rk_rga3_plan_axis(640, 640, &axis), 0);
	KUNIT_EXPECT_TRUE(test, axis.bypass);
	KUNIT_EXPECT_EQ(test, axis.factor, 0U);

	/* An exact 8x is still allowed, one pixel more upwards is not. */
	KUNIT_EXPECT_EQ(test, rk_rga3_plan_axis(80, 640, &axis), 0);
	KUNIT_EXPECT_TRUE(test, axis.up);
	KUNIT_EXPECT_EQ(test, axis.factor, 79U * 65536 / 639);
	KUNIT_EXPECT_EQ(test, rk_rga3_plan_axis(80, 641, &axis), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rk_rga3_plan_axis(640, 80, &axis), 0);
	KUNIT_EXPECT_FALSE(test, axis.up);
	KUNIT_EXPECT_EQ(test, axis.factor, 79U * 65536 / 639 + 1);
	KUNIT_EXPECT_EQ(test, rk_rga3_plan_axis(648, 80, &axis), -EOPNOTSUPP);

	/* Without a remainder the step upwards is one smaller. */
	KUNIT_EXPECT_EQ(test, rk_rga3_plan_axis(101, 201, &axis), 0);
	KUNIT_EXPECT_EQ(test, axis.factor, 32767U);
}

static struct kunit_case rk_rga_rga3_validate_test_cases[] = {
	KUNIT_CASE(rk_rga3_plan_axis_kunit),
	KUNIT_CASE(rk_rga3_format_table_kunit),
	KUNIT_CASE(rk_rga3_bitblt_limits_kunit),
	KUNIT_CASE(rk_rga3_pattern_limits_kunit),
	KUNIT_CASE(rk_rga3_yuv422_rotate_policy_kunit),
	KUNIT_CASE(rk_rga3_tile8x8_profile_kunit),
	KUNIT_CASE(rk_rga3_tile8x8_alignment_kunit),
	KUNIT_CASE(rk_rga3_size_and_tile_mode_limits_kunit),
	KUNIT_CASE(rk_rga3_chroma_offset_alignment_kunit),
	KUNIT_CASE(rk_rga3_semiplanar_geometry_alignment_kunit),
	KUNIT_CASE(rk_rga3_pattern_rotate_reject_kunit),
	{ }
};

static struct kunit_suite rk_rga_rga3_validate_test_suite = {
	.name = "rk_rga_rewrite_rga3_validate",
	.test_cases = rk_rga_rga3_validate_test_cases,
};

kunit_test_suite(rk_rga_rga3_validate_test_suite);
