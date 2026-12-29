// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_ffmpeg_rga3_profiles_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGB_888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YUYV_422,
					 RK_RGA_FORMAT_BGRA_8888);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.src.compact_mode = RK_RGA_10BIT_INCOMPACT;
	rk_rga_kunit_img_10b_stride(&task.src);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_BGRA_8888);
	/*
	 * A faithful librga 90-degree transpose writes a portrait canvas
	 * and submits the destination window pre-swapped.
	 */
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    720, 1280);
	task.rotate_mode = 1;
	task.sina = 65536;
	swap(task.dst.act_w, task.dst.act_h);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);
}

static void rk_rga_gstreamer_legacy_convert_profiles_kunit(struct kunit *test)
{
	struct rga_req task;
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = job->exec_storage.cmd_vaddr;
	u32 ctrl;

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_BGRX_8888,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_BGRX_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    640, 360);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_Y2R_EN);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ROT);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_BGRX_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRX_8888,
				    360, 640);
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	/* librga submits the 90-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_Y2R_EN);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ROT);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_P,
					 RK_RGA_FORMAT_BGRA_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_P, 640, 360);
	task.src.v_addr = 0x10180000;
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    640, 360);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
}

struct rk_rga_gstreamer_format_case {
	u32 src_format;
	u32 dst_format;
	int expected_engine;
	bool rotate_90;
	bool expect_y2r;
	bool expect_r2y;
	bool expect_src_yuv10_compact;
};

static bool rk_rga_kunit_format_is_planar_yuv(u32 format)
{
	switch (format) {
	case RK_RGA_FORMAT_YCBCR_422_P:
	case RK_RGA_FORMAT_YCRCB_422_P:
	case RK_RGA_FORMAT_YCBCR_420_P:
	case RK_RGA_FORMAT_YCRCB_420_P:
		return true;
	default:
		return false;
	}
}

static void
rk_rga_gstreamer_legacy_convert_matrix_case(struct kunit *test,
			const struct rk_rga_gstreamer_format_case *profile)
{
	struct rga_req task;
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = job->exec_storage.cmd_vaddr;
	u32 ctrl;

	task = rk_rga_ffmpeg_bitblt_task(profile->src_format,
					 profile->dst_format);
	task.src = rk_rga_kunit_img(0x10000000, profile->src_format,
				    640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, profile->dst_format,
				    profile->rotate_90 ? 360 : 640,
				    profile->rotate_90 ? 640 : 360);
	if (profile->rotate_90 &&
	    (profile->dst_format == RK_RGA_FORMAT_RGB_888 ||
	     profile->dst_format == RK_RGA_FORMAT_BGR_888))
		task.dst.vir_w = 368;
	if (rk_rga_format_is_yuv10(profile->src_format))
		rk_rga_kunit_img_10b_stride(&task.src);
	if (rk_rga_format_is_yuv10(profile->dst_format))
		rk_rga_kunit_img_10b_stride(&task.dst);
	if (rk_rga_kunit_format_is_planar_yuv(profile->src_format))
		task.src.v_addr = 0x10180000;
	if (rk_rga_kunit_format_is_planar_yuv(profile->dst_format))
		task.dst.v_addr = 0x20180000;
	if (profile->rotate_90) {
		task.rotate_mode = 1;
		task.sina = 65536;
		task.cosa = 0;
		/*
		 * librga's HAL_TRANSFORM_ROT_90 conversion submits the
		 * destination window pre-swapped (act_w carries the canvas
		 * height) while the vir strides stay in canvas orientation.
		 */
		swap(task.dst.act_w, task.dst.act_h);
	}

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), profile->expected_engine);
	if (profile->expected_engine != RK_RGA_CORE_RGA3_MASK)
		return;

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_Y2R_EN),
			!!profile->expect_y2r);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_R2Y_EN),
			!!profile->expect_r2y);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_ROT),
			!!profile->rotate_90);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_YUV10_COMPACT),
			!!profile->expect_src_yuv10_compact);
}

static void rk_rga_gstreamer_legacy_format_matrix_kunit(struct kunit *test)
{
	static const struct rk_rga_gstreamer_format_case profiles[] = {
		{
			.src_format = RK_RGA_FORMAT_BGR_565,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_RGB_888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_BGR_888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_RGBA_8888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_BGRA_8888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_RGBX_8888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_BGRX_8888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_r2y = true,
		}, {
			.src_format = RK_RGA_FORMAT_BGRX_8888,
			.dst_format = RK_RGA_FORMAT_BGRX_8888,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.rotate_90 = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_422_SP,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_422_SP,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP_10B,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_src_yuv10_compact = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_422_SP_10B,
			.dst_format = RK_RGA_FORMAT_YCBCR_422_SP,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_src_yuv10_compact = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_BGR_565,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.rotate_90 = true,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_420_SP,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.rotate_90 = true,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_422_SP,
			.dst_format = RK_RGA_FORMAT_BGR_888,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_422_SP,
			.dst_format = RK_RGA_FORMAT_RGBA_8888,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_BGRA_8888,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_RGBX_8888,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_BGRX_8888,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_y2r = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP_10B,
			.dst_format = RK_RGA_FORMAT_BGRX_8888,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_y2r = true,
			.expect_src_yuv10_compact = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_422_SP_10B,
			.dst_format = RK_RGA_FORMAT_BGRA_8888,
			.expected_engine = RK_RGA_CORE_RGA3_MASK,
			.expect_y2r = true,
			.expect_src_yuv10_compact = true,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_P,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA2_MASK,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_420_P,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expected_engine = RK_RGA_CORE_RGA2_MASK,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_P,
			.expected_engine = RK_RGA_CORE_RGA2_MASK,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_420_SP,
			.dst_format = RK_RGA_FORMAT_YCRCB_420_P,
			.expected_engine = RK_RGA_CORE_RGA2_MASK,
		},
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(profiles); i++)
		rk_rga_gstreamer_legacy_convert_matrix_case(test,
							    &profiles[i]);
}

struct rk_rga_rknn_case {
	u32 src_format;
	u32 dst_format;
	u16 src_w;
	u16 src_h;
	u16 src_x;
	u16 src_y;
	u16 src_vir_w;
	u16 src_vir_h;
	u16 dst_w;
	u16 dst_h;
	u16 dst_x;
	u16 dst_y;
	u16 dst_vir_w;
	u16 dst_vir_h;
	bool expect_y2r;
	bool expect_r2y;
	u32 expected_wr_stride_bytes;
	u32 expected_wr_uv_stride_bytes;
};

static void
rk_rga_rknn_preprocess_profile_case(struct kunit *test,
				    const struct rk_rga_rknn_case *profile)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(profile->src_format,
					  profile->dst_format);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = job->exec_storage.cmd_vaddr;
	u16 src_w = profile->src_w ?: 80;
	u16 src_h = profile->src_h ?: 80;
	u16 src_vir_w = profile->src_vir_w ?: src_w;
	u16 src_vir_h = profile->src_vir_h ?: src_h;
	u16 dst_w = profile->dst_w ?: 80;
	u16 dst_h = profile->dst_h ?: 80;
	u16 dst_vir_w = profile->dst_vir_w ?: dst_w;
	u16 dst_vir_h = profile->dst_vir_h ?: dst_h;
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, profile->src_format,
				    src_w, src_h);
	task.src.vir_w = src_vir_w;
	task.src.vir_h = src_vir_h;
	task.dst = rk_rga_kunit_img(0x20000000, profile->dst_format,
				    dst_w, dst_h);
	task.src.x_offset = profile->src_x;
	task.src.y_offset = profile->src_y;
	task.dst.x_offset = profile->dst_x;
	task.dst.y_offset = profile->dst_y;
	task.dst.vir_w = dst_vir_w;
	task.dst.vir_h = dst_vir_h;
	task.yuv2rgb_mode = profile->expect_y2r || profile->expect_r2y;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_Y2R_EN),
			!!profile->expect_y2r);
	KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_R2Y_EN),
			!!profile->expect_r2y);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_OFF_OFFSET),
			(u32)profile->src_x | ((u32)profile->src_y << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			(u32)dst_w | ((u32)dst_h << 16));
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2,
			profile->expected_wr_stride_bytes);
	if (profile->expected_wr_uv_stride_bytes) {
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
				lower_32_bits(task.dst.uv_addr));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2,
				profile->expected_wr_uv_stride_bytes);
	}
}

static void rk_rga_rknn_preprocess_profiles_kunit(struct kunit *test)
{
	static const struct rk_rga_rknn_case profiles[] = {
		{
			.src_format = RK_RGA_FORMAT_RGB_888,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.expected_wr_stride_bytes = 80U * 3U,
		}, {
			.src_format = RK_RGA_FORMAT_RGB_888,
			.dst_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.expect_r2y = true,
			.expected_wr_stride_bytes = 80U,
			.expected_wr_uv_stride_bytes = 80U,
		}, {
			.src_format = RK_RGA_FORMAT_YCBCR_420_SP,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.expect_y2r = true,
			.expected_wr_stride_bytes = 80U * 3U,
		}, {
			.src_format = RK_RGA_FORMAT_YCRCB_420_SP,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.expect_y2r = true,
			.expected_wr_stride_bytes = 80U * 3U,
		}, {
			.src_format = RK_RGA_FORMAT_RGBA_8888,
			.dst_format = RK_RGA_FORMAT_RGB_888,
			.src_w = 80,
			.src_h = 80,
			.src_x = 8,
			.src_y = 6,
			.src_vir_w = 96,
			.src_vir_h = 96,
			.dst_w = 80,
			.dst_h = 72,
			.dst_x = 12,
			.dst_y = 8,
			.dst_vir_w = 96,
			.dst_vir_h = 96,
			.expected_wr_stride_bytes = 96U * 3U,
		},
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(profiles); i++)
		rk_rga_rknn_preprocess_profile_case(test, &profiles[i]);
}

static void rk_rga_gstreamer_legacy_rotation_extrema_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_BGRX_8888,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = job->exec_storage.cmd_vaddr;
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_BGRX_8888,
				    640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    320, 180);
	task.rotate_mode = 1;
	task.sina = 0;
	task.cosa = -65536;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_XMIRROR);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_YMIRROR);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_BGRX_8888);
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRX_8888,
				    360, 640);
	task.rotate_mode = 1;
	task.sina = -65536;
	task.cosa = 0;
	/* librga submits the 270-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_Y2R_EN);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_XMIRROR);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_YMIRROR);
}

static void rk_rga_ffmpeg_fbc_profiles_kunit(struct kunit *test)
{
	u32 hw_mode;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);

	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.src.vir_h = 1088;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	task.src.rd_mode = RK_RGA_RASTER_MODE;
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	task.dst.vir_h = 720;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	/* RGA2-Pro compressed source modes are recognized but unsupported.
	 * Both reject in rk_rga3_hw_rd_mode() before any format or
	 * superblock-offset field is read, so one case per mode is the
	 * entire dispatch contract; the direct calls pin the gate itself.
	 */
	task.src.rd_mode = RK_RGA_RKFBC_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	task.src.x_offset = 64;
	task.src.y_offset = 4;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_BGRA_8888);
	task.src.rd_mode = RK_RGA_AFBC32X8_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);

	KUNIT_EXPECT_EQ(test, rk_rga3_hw_rd_mode(RK_RGA_RKFBC_MODE, &hw_mode),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			rk_rga3_hw_rd_mode(RK_RGA_AFBC32X8_MODE, &hw_mode),
			-EOPNOTSUPP);
}

static void rk_rga_ffmpeg_alpha_overlay_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 3);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_BGRA_8888,
				    1280, 720);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    1280, 720);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.yuv2rgb_mode = 1 | (2 << 2);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	task.rotate_mode = 1;
	task.sina = 65536;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static struct kunit_case rk_rga_workloads_test_cases[] = {
	KUNIT_CASE(rk_rga_ffmpeg_rga3_profiles_kunit),
	KUNIT_CASE(rk_rga_gstreamer_legacy_convert_profiles_kunit),
	KUNIT_CASE(rk_rga_gstreamer_legacy_format_matrix_kunit),
	KUNIT_CASE(rk_rga_rknn_preprocess_profiles_kunit),
	KUNIT_CASE(rk_rga_gstreamer_legacy_rotation_extrema_kunit),
	KUNIT_CASE(rk_rga_ffmpeg_fbc_profiles_kunit),
	KUNIT_CASE(rk_rga_ffmpeg_alpha_overlay_kunit),
	{ }
};

static struct kunit_suite rk_rga_workloads_test_suite = {
	.name = "rk_rga_rewrite_workloads",
	.test_cases = rk_rga_workloads_test_cases,
};

kunit_test_suite(rk_rga_workloads_test_suite);
