// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"
#include <linux/prandom.h>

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

/* The rows of the format table whose two directions differ. */
static void rk_rga3_format_table_kunit(struct kunit *test)
{
	static const struct {
		u32 format;
		int read;	/* the code, or -1 if RGA3 cannot */
		int write;
		bool write_swap;
	} cases[] = {
		{ RK_RGA_FORMAT_RGBA_8888, 0x8, 0x6, true },
		{ RK_RGA_FORMAT_RGBX_8888, 0x8, 0x6, true },
		{ RK_RGA_FORMAT_BGRA_8888, 0x6, 0x6, false },
		{ RK_RGA_FORMAT_ARGB_8888, 0x9, -1, false },
		{ RK_RGA_FORMAT_XBGR_8888, 0x7, -1, false },
		{ RK_RGA_FORMAT_YCBCR_444_SP, -1, -1, false },
		{ RK_RGA_FORMAT_YCBCR_420_P, -1, -1, false },
		{ U32_MAX, -1, -1, false },
	};

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		struct rk_rga3_format fmt;
		int ret;

		ret = rk_rga3_find_format(cases[i].format, false, &fmt);
		KUNIT_EXPECT_EQ_MSG(test, ret ? -1 : fmt.code, cases[i].read,
				    "read %u", i);
		if (!ret)
			KUNIT_EXPECT_FALSE_MSG(test, fmt.pix_swap, "read %u", i);
		ret = rk_rga3_find_format(cases[i].format, true, &fmt);
		KUNIT_EXPECT_EQ_MSG(test, ret ? -1 : fmt.code, cases[i].write,
				    "write %u", i);
		if (!ret)
			KUNIT_EXPECT_EQ_MSG(test, fmt.pix_swap,
					    cases[i].write_swap, "write %u", i);
	}
}

struct rk_rga3_old_format_info {
	u8 pic_format;
	u8 bus_format;
	u8 pixel_width;
	u8 pix_swap;
	u8 yc_swap;
	bool rgb;
	bool yuv;
	bool alpha;
	bool yuv_sp;
	bool yuv420_sp;
	bool yuv10;
};

static int rk_rga3_old_format_info(u32 format, bool write,
				   struct rk_rga3_old_format_info *info)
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

/* Temporary: the switch that the table of formats replaces. */
static void rk_rga3_old_format_kunit(struct kunit *test)
{
	u32 supported = 0;

	for (u32 i = 0; i < 1024; i++) {
		struct rk_rga3_old_format_info old;
		struct rk_rga3_format new;
		u32 format = i / 2;
		bool write = i & 1;
		int ret = rk_rga3_old_format_info(format, write, &old);
		u16 flags;

		KUNIT_ASSERT_EQ_MSG(test,
				    rk_rga3_find_format(format, write, &new),
				    ret, "format %#x write %d", format, write);
		if (ret)
			continue;
		supported++;
		flags = new.info->flags;
		KUNIT_EXPECT_TRUE_MSG(test,
				      new.code == old.pic_format &&
				      new.pix_swap == old.pix_swap &&
				      new.yc_swap == old.yc_swap &&
				      (new.info->chroma ? 1 : 2) == old.bus_format &&
				      new.info->bits / 8 == old.pixel_width &&
				      !!(flags & RK_RGA_FMT_YUV) == old.yuv &&
				      old.rgb == !old.yuv &&
				      !!(flags & RK_RGA_FMT_ALPHA) == old.alpha &&
				      !!(flags & RK_RGA_FMT_YUV10) == old.yuv10 &&
				      !!new.info->chroma == old.yuv_sp &&
				      (new.info->vsub == 2) == old.yuv420_sp &&
				      !new.info->fbc_bits ==
				      (old.yuv && !old.yuv_sp),
				      "format %#x write %d", format, write);
	}
	kunit_info(test, "%u of 1024 formats and directions supported\n",
		   supported);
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

static int rk_rga3_old_check_scale_axis(u32 src, u32 dst)
{
	if (src > dst && (src >> 3) > dst)
		return -EOPNOTSUPP;
	if (dst > src && (src << 3) < dst)
		return -EOPNOTSUPP;

	return 0;
}

static void rk_rga3_old_scale_axis(u32 src, u32 dst, u32 *factor, bool *up,
				   bool *bypass)
{
	u64 scaled;

	if (src == dst) {
		*factor = 0;
		*up = false;
		*bypass = true;
		return;
	}

	*bypass = false;
	if (src < dst) {
		u64 rem;

		scaled = (u64)RK_RGA3_FACTOR_MAX * (src - 1);
		*factor = div64_u64_rem(scaled, dst - 1, &rem);
		if (!rem)
			(*factor)--;
		*up = true;
	} else {
		scaled = (u64)RK_RGA3_FACTOR_MAX * (dst - 1);
		*factor = div_u64(scaled, src - 1) + 1;
		*up = false;
	}
}

/* Temporary: the gate and the computation that rk_rga3_plan_axis() replaces. */
static void rk_rga3_old_axis_expect(struct kunit *test, u32 src, u32 dst,
				    u32 *accepted)
{
	int ret = rk_rga3_old_check_scale_axis(src, dst);
	struct rk_rga3_axis new;
	bool bypass;
	u32 factor;
	bool up;

	KUNIT_ASSERT_EQ_MSG(test, rk_rga3_plan_axis(src, dst, &new), ret,
			    "%u to %u", src, dst);
	if (ret)
		return;
	(*accepted)++;
	rk_rga3_old_scale_axis(src, dst, &factor, &up, &bypass);
	KUNIT_ASSERT_TRUE_MSG(test, new.factor == factor && new.up == up &&
			      new.bypass == bypass, "%u to %u", src, dst);
}

static void rk_rga3_old_axis_kunit(struct kunit *test)
{
	struct rnd_state rnd;
	u32 accepted = 0;
	u32 pairs = 0;

	for (u32 src = 1; src <= 1024; src++) {
		for (u32 dst = 1; dst <= 1024; dst++, pairs++)
			rk_rga3_old_axis_expect(test, src, dst, &accepted);
		cond_resched();
	}
	prandom_seed_state(&rnd, 72739);
	for (u32 n = 0; n < 200000; n++, pairs++)
		rk_rga3_old_axis_expect(test,
					1 + prandom_u32_state(&rnd) % 8192,
					1 + prandom_u32_state(&rnd) % 8192,
					&accepted);
	kunit_info(test, "%u of %u axes accepted\n", accepted, pairs);
}

static struct kunit_case rk_rga_rga3_validate_test_cases[] = {
	KUNIT_CASE(rk_rga3_old_axis_kunit),
	KUNIT_CASE(rk_rga3_plan_axis_kunit),
	KUNIT_CASE(rk_rga3_old_format_kunit),
	KUNIT_CASE(rk_rga3_format_table_kunit),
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
