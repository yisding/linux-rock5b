// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

/*
 * Where the engine begins to write a window of 64x32 at 16,0.  It mirrors
 * before it turns, so a quarter turn begins at the other end of a row.
 */
static void rk_rga2_dst_corner_kunit(struct kunit *test)
{
	enum {
		Y = 0x20000000,
		U = 0x21000000,
		V = 0x22000000,
	};
	static const struct {
		u32 format;
		u16 rotate_mode;
		s32 sina;
		s32 cosa;
		u32 base[3];
	} cases[] = {
		{ RK_RGA_FORMAT_RGBA_8888, 0, 0, 0, { Y + 64 } },
		{ RK_RGA_FORMAT_RGBA_8888, 2, 0, 0, { Y + 64 + 63 * 4 } },
		{ RK_RGA_FORMAT_RGBA_8888, 3, 0, 0, { Y + 64 + 31 * 512 } },
		{ RK_RGA_FORMAT_RGBA_8888, 1, 0, -65536,
		  { Y + 64 + 31 * 512 + 63 * 4 } },
		{ RK_RGA_FORMAT_RGBA_8888, 1, 65536, 0, { Y + 64 + 63 * 4 } },
		{ RK_RGA_FORMAT_RGBA_8888, 1, -65536, 0, { Y + 64 + 31 * 512 } },
		{ RK_RGA_FORMAT_YCBCR_420_SP, 1, 0, -65536,
		  { Y + 16 + 31 * 128 + 63, U + 16 + 15 * 128 + 63,
		    V + 16 + 15 * 128 + 63 } },
		{ RK_RGA_FORMAT_YCBCR_422_SP, 3, 0, 0,
		  { Y + 16 + 31 * 128, U + 16 + 31 * 128, V + 16 + 31 * 128 } },
		/* One changes its planes in the registers, one by a swap bit. */
		{ RK_RGA_FORMAT_YCBCR_420_P, 3, 0, 0,
		  { Y + 16 + 31 * 128, U + 8 + 15 * 64, V + 8 + 15 * 64 } },
		{ RK_RGA_FORMAT_YCRCB_420_P, 3, 0, 0,
		  { Y + 16 + 31 * 128, V + 8 + 15 * 64, U + 8 + 15 * 64 } },
		{ RK_RGA_FORMAT_YUYV_422, 1, 0, -65536,
		  { Y + 32 + 31 * 256 + 127 } },
		/* The vendor driver counts pixels as bytes in the last row. */
		{ RK_RGA_FORMAT_YUYV_420, 1, 0, -65536,
		  { Y + 16 + 31 * 256 + 63 } },
		{ RK_RGA_FORMAT_YUYV_420, 2, 0, 0, { Y + 32 + 127 } },
	};
	struct rga_req task = { };
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		bool quarter_turn = cases[i].sina;

		task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
						 cases[i].format);
		task.dst.uv_addr = U;
		task.dst.v_addr = V;
		task.dst.x_offset = 16;
		task.dst.vir_w = 128;
		task.dst.vir_h = 64;
		/* The wire has the window as it is before the turn. */
		task.dst.act_w = quarter_turn ? 32 : 64;
		task.dst.act_h = quarter_turn ? 64 : 32;
		task.src.act_w = 64;
		task.src.act_h = 64;
		task.rotate_mode = cases[i].rotate_mode;
		task.sina = cases[i].sina;
		task.cosa = cases[i].cosa;

		KUNIT_EXPECT_EQ_MSG(test,
				    rk_rga_kunit_emit_on(job, &rk_rga2_engine),
				    0, "case %u", i);
		KUNIT_EXPECT_MEMEQ_MSG(test, &cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
				       cases[i].base, sizeof(cases[i].base),
				       "case %u", i);
	}
}

static void rk_rga2_fill_yuv_emit_kunit(struct kunit *test)
{
	struct rga_req task = rk_rga_fill_task(BIT(2));
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 1);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 y_stride_bytes;
	u32 uv_stride_bytes;
	u32 expected_base;
	u32 expected_dst_info;

	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    128, 64);
	task.dst.vir_w = 256;
	task.dst.vir_h = 128;
	task.dst.x_offset = 16;
	task.dst.y_offset = 8;
	task.yuv2rgb_mode = 2 << 2;
	task.fg_color = 0xff00ff00;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);

	y_stride_bytes = ALIGN((u32)task.dst.vir_w, 4);
	uv_stride_bytes = ALIGN((u32)task.dst.vir_w, 4);
	expected_base = lower_32_bits(task.dst.yrgb_addr +
				      (u64)task.dst.y_offset *
				      y_stride_bytes +
				      task.dst.x_offset);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			expected_base);
	expected_base = lower_32_bits(task.dst.uv_addr +
				      (u64)(task.dst.y_offset / 2) *
				      uv_stride_bytes +
				      task.dst.x_offset);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE1_OFFSET / 4],
			expected_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			y_stride_bytes >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			((u32)task.dst.act_w - 1) |
			(((u32)task.dst.act_h - 1) << 16));
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0xa) |
			    FIELD_PREP(RK_RGA2_DST_CSC_MODE, 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_FG_COLOR_OFFSET / 4],
			task.fg_color);

	task.yuv2rgb_mode |= BIT(4);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info | RK_RGA2_DST_CSC_CLIP);
	/* The low bits are for reading YUV, which a fill does not. */
	task.yuv2rgb_mode |= BIT(0);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);
	task.yuv2rgb_mode = 2 << 2;
	/* A fill has one mode, and blends with nothing. */
	task.color_fill_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);
	task.color_fill_mode = 0;
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);
	task.PD_mode = 0;

	task.dst.x_offset = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EINVAL);

	task.dst.x_offset = 16;
	task.yuv2rgb_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);

	/* librga asks for BT.709 through full CSC, with or without a mode. */
	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4] &
			  RK_RGA2_DST_FULL_CSC_EN);
	task.yuv2rgb_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	task.full_csc.flag = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);
}

static void rk_rga2_fill_packed_yuv_emit_kunit(struct kunit *test)
{
	static const struct {
		u32 format;
		u32 dst_info;
	} cases[] = {
		{ RK_RGA_FORMAT_YUYV_422, 0xe | RK_RGA2_DST_UV_SWAP },
		{ RK_RGA_FORMAT_UYVY_422, 0xc | RK_RGA2_DST_UV_SWAP },
		{ RK_RGA_FORMAT_YUYV_420, 0xf | RK_RGA2_DST_UV_SWAP },
		{ RK_RGA_FORMAT_YVYU_420, 0xf },
		{ RK_RGA_FORMAT_VYUY_420, 0xd },
		{ RK_RGA_FORMAT_UYVY_420, 0xd | RK_RGA2_DST_UV_SWAP },
	};
	const u32 stride_bytes = 256 * 2;
	struct rga_req task = rk_rga_fill_task(BIT(2));
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 1);
	u32 *cmd = rk_rga_kunit_cmd(job);

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		task.dst = rk_rga_kunit_img(0x20000000, cases[i].format,
					    128, 64);
		task.dst.vir_w = 256;
		task.dst.vir_h = 128;
		task.dst.x_offset = 16;
		task.dst.y_offset = 8;
		task.yuv2rgb_mode = 2 << 2;
		task.fg_color = 0xff00ff00;

		KUNIT_EXPECT_EQ_MSG(test,
				    rk_rga_kunit_emit_on(job, &rk_rga2_engine),
				    0, "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
				    cases[i].dst_info |
				    FIELD_PREP(RK_RGA2_DST_CSC_MODE, 2),
				    "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
				    0x20000000 + 8 * stride_bytes + 16 * 2,
				    "case %u", i);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE1_OFFSET / 4], 0U);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE2_OFFSET / 4], 0U);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
				stride_bytes >> 2);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
				127U | (63U << 16));
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_FG_COLOR_OFFSET / 4],
				task.fg_color);
	}
}

static void rk_rga2_rectangle_task_emit_kunit(struct kunit *test)
{
	static const struct {
		u16 x;
		u16 y;
		u16 w;
		u16 h;
	} rects[] = {
		{ 100, 200, 300, 4 },
		{ 100, 292, 300, 4 },
		{ 100, 204, 4, 88 },
		{ 396, 204, 4, 88 },
	};
	struct rga_req *tasks;
	struct rk_rga_job *job;
	u32 *cmd;
	u32 stride_bytes;

	tasks = kunit_kcalloc(test, ARRAY_SIZE(rects), sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	job = rk_rga_kunit_job(test, tasks, ARRAY_SIZE(rects), 1);
	cmd = rk_rga_kunit_cmd(job);

	for (u32 i = 0; i < job->task_count; i++) {
		tasks[i] = rk_rga_fill_task(BIT(2));
		tasks[i].dst = rk_rga_kunit_img(0x20000000,
						 RK_RGA_FORMAT_RGBA_8888,
						 rects[i].w, rects[i].h);
		tasks[i].dst.vir_w = 640;
		tasks[i].dst.vir_h = 480;
		tasks[i].dst.x_offset = rects[i].x;
		tasks[i].dst.y_offset = rects[i].y;
		tasks[i].fg_color = 0xff00ff00;
	}

	stride_bytes = ALIGN((u32)tasks[0].dst.vir_w * 4, 4);
	for (u32 i = 0; i < job->task_count; i++) {
		u32 expected_base;

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

		expected_base = lower_32_bits(tasks[i].dst.yrgb_addr +
					      (u64)rects[i].y *
					      stride_bytes +
					      (u64)rects[i].x * 4);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
				expected_base);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
				stride_bytes >> 2);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
				((u32)rects[i].w - 1) |
				(((u32)rects[i].h - 1) << 16));
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_FG_COLOR_OFFSET / 4],
				tasks[i].fg_color);

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_advance_task(job, 0) > 0,
				i + 1 < job->task_count);
	}
}

static void rk_rga2_mosaic_emit_kunit(struct kunit *test)
{
	struct rga_img_info_t img =
		rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				 1280, 720);
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);

	img.act_w = 300;
	img.act_h = 200;
	task.src = img;
	task.dst = img;
	task.yuv2rgb_mode = 0;
	task.mosaic_info.enable = 1;
	task.mosaic_info.mode = 2;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_MOSAIC_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MOSAIC_MODE_OFFSET / 4], 2U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(img.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(img.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			299U | (199U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			299U | (199U << 16));

	task.mosaic_info.mode = 5;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);

	task.mosaic_info.mode = 2;
	task.dst.x_offset = 4;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static void rk_rga2_mosaic_task_array_emit_kunit(struct kunit *test)
{
	static const struct {
		u16 x;
		u16 y;
		u16 w;
		u16 h;
		u8 mode;
	} rects[] = {
		{ 32, 16, 96, 48, 1 },
		{ 320, 180, 160, 90, 3 },
	};
	struct rga_req *tasks;
	struct rk_rga_job *job;
	u32 *cmd;
	u32 stride_bytes;

	tasks = kunit_kcalloc(test, ARRAY_SIZE(rects), sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	job = rk_rga_kunit_job(test, tasks, ARRAY_SIZE(rects), 2);
	cmd = rk_rga_kunit_cmd(job);

	for (u32 i = 0; i < job->task_count; i++) {
		struct rga_img_info_t img =
			rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					 rects[i].w, rects[i].h);

		tasks[i] = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
						     RK_RGA_FORMAT_RGBA_8888);
		img.vir_w = 640;
		img.vir_h = 480;
		img.x_offset = rects[i].x;
		img.y_offset = rects[i].y;
		tasks[i].src = img;
		tasks[i].dst = img;
		tasks[i].core = RK_RGA_CORE_RGA2_MASK;
		tasks[i].yuv2rgb_mode = 0;
		tasks[i].mosaic_info.enable = 1;
		tasks[i].mosaic_info.mode = rects[i].mode;
	}

	stride_bytes = ALIGN((u32)tasks[0].src.vir_w * 4, 4);
	for (u32 i = 0; i < job->task_count; i++) {
		u32 expected_base;

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

		expected_base = lower_32_bits(tasks[i].src.yrgb_addr +
					      (u64)rects[i].y *
					      stride_bytes +
					      (u64)rects[i].x * 4);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
				expected_base);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
				expected_base);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
				((u32)rects[i].w - 1) |
				(((u32)rects[i].h - 1) << 16));
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
				((u32)rects[i].w - 1) |
				(((u32)rects[i].h - 1) << 16));
		KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
				  RK_RGA2_MODE_MOSAIC_EN);
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MOSAIC_MODE_OFFSET / 4],
				(u32)rects[i].mode);

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_advance_task(job, 0) > 0,
				i + 1 < job->task_count);
	}
}

static void rk_rga2_rop_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 0;
	task.alpha_rop_flag = BIT(0) | BIT(1);
	task.alpha_rop_mode = 0x1;
	task.rop_code = RK_RGA_ROP_AND;
	/* Exact librga imrop identity tuple: rotate_mode=0, sina=0, cosa=1.0. */
	task.cosa = 65536;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			RK_RGA2_ALPHA_ROP_0 | RK_RGA2_ALPHA_ROP_SEL |
			FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ROP_CTRL0_OFFSET / 4],
			0x00000070U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ROP_CTRL1_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test,
			cmd[RK_RGA2_SRC_INFO_OFFSET / 4] &
			RK_RGA2_SRC_ROT_MODE,
			0U);
	KUNIT_EXPECT_EQ(test,
			cmd[RK_RGA2_SRC_INFO_OFFSET / 4] &
			RK_RGA2_SRC_MIR_MODE,
			0U);

	task.endian_mode = BIT(1);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4] &
			  RK_RGA2_ALPHA_ROP_ENDIAN);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4] &
			   RK_RGA2_DST_DITHER_DOWN_EN);
	task.endian_mode = 0;

	/* librga dithers every 565 destination, a ROP's too. */
	task.src.format = RK_RGA_FORMAT_RGB_565;
	task.dst.format = RK_RGA_FORMAT_RGB_565;
	task.alpha_rop_flag |= RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4] &
			  RK_RGA2_DST_DITHER_DOWN_EN);
	task.src.format = RK_RGA_FORMAT_RGBA_8888;
	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	task.alpha_rop_flag &= ~RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;

	task.rop_code = 0x12;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);

	task.rop_code = RK_RGA_ROP_AND;
	task.dst.act_w = 640;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    64, 32);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    32, 64);
	/* librga submits a 90-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_EQ(test,
			cmd[RK_RGA2_SRC_INFO_OFFSET / 4] &
			RK_RGA2_SRC_ROT_MODE,
			FIELD_PREP(RK_RGA2_SRC_ROT_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			31U | (63U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			RK_RGA2_ALPHA_ROP_0 | RK_RGA2_ALPHA_ROP_SEL |
			FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ROP_CTRL0_OFFSET / 4],
			0x00000070U);

	/*
	 * In place, the engine writes the canvas window, not the pre-swapped
	 * one on the wire: here only the canvas window touches the source...
	 */
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    256, 256);
	task.src.x_offset = 64;
	task.src.y_offset = 64;
	task.src.act_w = 64;
	task.src.act_h = 32;
	task.dst = task.src;
	task.dst.y_offset = 32;
	KUNIT_EXPECT_FALSE(test, rk_rga2_rop_bitblt_allowed(&task));

	/* ... and here only the wire window does. */
	task.dst = task.src;
	task.dst.x_offset = 32;
	KUNIT_EXPECT_TRUE(test, rk_rga2_rop_bitblt_allowed(&task));
}

static void rk_rga2_colorkey_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 src_info;
	u32 expected_trans;
	u32 expected_ctrl1;

	task.core = BIT(2);
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    320, 240);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    320, 240);
	task.yuv2rgb_mode = 0;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_REAL_COLOR;
	task.alpha_rop_mode = 0x11;
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.src_trans_mode = 0x1e;
	task.color_key_min = 0x00112233;
	task.color_key_max = 0x00445566;
	expected_ctrl1 =
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_COLOR_M0,
			   RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_COLOR_M0,
			   RK_RGA2_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M0,
			   RK_RGA2_ALPHA_ONE) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M0,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M0,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_FACTOR_M1,
			   RK_RGA2_ALPHA_ONE) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_DST_BLEND_M1,
			   RK_RGA2_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA2_ALPHA_CTRL1_SRC_BLEND_M1,
			   RK_RGA2_ALPHA_PER_PIXEL);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_ALPHA_ZERO_KEY);
	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	expected_trans =
		FIELD_PREP(RK_RGA2_SRC_TRANS_MODE, task.src_trans_mode) |
		FIELD_PREP(RK_RGA2_SRC_TRANS_ENABLE,
			   task.src_trans_mode >> 1);
	KUNIT_EXPECT_EQ(test, src_info & (RK_RGA2_SRC_TRANS_MODE |
					 RK_RGA2_SRC_TRANS_ENABLE),
			expected_trans);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_TR_COLOR0_OFFSET / 4],
			task.color_key_min);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_TR_COLOR1_OFFSET / 4],
			task.color_key_max);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			RK_RGA2_ALPHA_ROP_0 |
			FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4],
			expected_ctrl1);

	task.src_trans_mode = 0x1f;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	expected_trans =
		FIELD_PREP(RK_RGA2_SRC_TRANS_MODE, task.src_trans_mode) |
		FIELD_PREP(RK_RGA2_SRC_TRANS_ENABLE,
			   task.src_trans_mode >> 1);
	KUNIT_EXPECT_EQ(test, src_info & (RK_RGA2_SRC_TRANS_MODE |
					 RK_RGA2_SRC_TRANS_ENABLE),
			expected_trans);

	task.src_trans_mode = 0x1d;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);

	task.src_trans_mode = 0x1e;
	task.src.format = RK_RGA_FORMAT_RGB_888;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static void rk_rga2_gauss_emit_kunit(struct kunit *test)
{
	u32 weights = FIELD_PREP(RK_RGA2_GAUSS_COE0, 1) |
		      FIELD_PREP(RK_RGA2_GAUSS_COE1, 2) |
		      FIELD_PREP(RK_RGA2_GAUSS_COE2, 3);
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 0;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xfe;
	task.gauss_config.size = 3;
	task.gauss_config.coe_ptr = 0x1000;
	job->tasks[0].gauss = weights;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_SRC_GAUSS_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_GAUSS_COE_OFFSET / 4], weights);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			FIELD_PREP(RK_RGA2_ALPHA_SRC_GLOBAL, 0xfe));

	/* Without a global alpha the picture stays opaque. */
	task.feature.global_alpha_en = false;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			FIELD_PREP(RK_RGA2_ALPHA_SRC_GLOBAL, 0xff));

	task.dst.act_w = 640;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);

	task.dst.act_w = task.src.act_w;
	task.gauss_config.size = 5;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EINVAL);
}

static void rk_rga2_quantize_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 expected_scale;
	u32 expected_offset;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 0;
	task.alpha_rop_flag = BIT(8);
	task.cosa = 65536; /* librga's value for no rotation */
	task.gr_color.gr_x_r = 0x100;
	task.gr_color.gr_x_g = 0x080;
	task.gr_color.gr_x_b = 0x3ff;
	task.gr_color.gr_y_r = -1;
	task.gr_color.gr_y_g = 0x020;
	task.gr_color.gr_y_b = 0x100;
	expected_scale = 0x100 | (0x080 << 10) | (0x3ff << 20);
	expected_offset = 0x3ff | (0x020 << 10) | (0x100 << 20);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4] &
			  RK_RGA2_DST_NN_QUANTIZE_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_QUANTIZE_SCALE_OFFSET / 4],
			expected_scale);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_QUANTIZE_OFFSET_OFFSET / 4],
			expected_offset);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4], 0U);

	task.gr_color.gr_x_g = 0x400;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EINVAL);

	task.gr_color.gr_x_g = 0x080;
	task.alpha_rop_flag = BIT(8) | BIT(0);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);
}

static void rk_rga2_alpha_bitmap_emit_kunit(struct kunit *test)
{
	struct rga_img_info_t src =
		rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				 1920, 1080);
	struct rga_img_info_t dst =
		rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				 1920, 1080);
	struct rga_img_info_t pat =
		rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_ARGB_5551,
				 1280, 720);
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 3);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 expected_ctrl0;
	u32 expected_dst_info;
	u32 expected_dst_vir_info;

	src.x_offset = 100;
	src.y_offset = 200;
	src.act_w = 1280;
	src.act_h = 720;
	dst.x_offset = 100;
	dst.y_offset = 200;
	dst.act_w = 1280;
	dst.act_h = 720;
	task.src = src;
	task.dst = dst;
	task.pat = pat;
	task.yuv2rgb_mode = 0;
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE |
			      RK_RGA2_ALPHA_FLAG_REAL_COLOR;
	task.alpha_rop_mode = 0x1;
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.rgba5551_alpha.flags = 1;
	task.rgba5551_alpha.alpha0 = 0x20;
	task.rgba5551_alpha.alpha1 = 0xe0;
	expected_ctrl0 = FIELD_PREP(RK_RGA2_ALPHA_ROP_0,
				    task.alpha_rop_flag & 0x1) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_SEL,
				    (task.alpha_rop_flag >> 1) & 0x1) |
			 FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE,
				    task.alpha_rop_mode);
	expected_dst_info = FIELD_PREP(RK_RGA2_DST_FORMAT, 0x0) |
			    FIELD_PREP(RK_RGA2_DST_SRC1_FORMAT, 0x5) |
			    RK_RGA2_DST_SRC1_A1555_ALPHA_EN;
	expected_dst_vir_info = (1920U * 4 / 4) |
				((1280U * 2 / 4) << 16);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_BITBLT_MODE);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			expected_dst_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			expected_dst_vir_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE3_OFFSET / 4],
			lower_32_bits(pat.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BG_COLOR_OFFSET / 4],
			0x20000000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_FG_COLOR_OFFSET / 4],
			0xe0000000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			expected_ctrl0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4],
			0x05191467U);

	task.pat.format = RK_RGA_FORMAT_RGB_565;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);

	task.pat.format = RK_RGA_FORMAT_ARGB_5551;
	task.alpha_rop_flag &= ~RK_RGA2_ALPHA_FLAG_REAL_COLOR;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);
}

static void rk_rga2_osd_emit_kunit(struct kunit *test)
{
	struct rga_img_info_t bg =
		rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				 1280, 720);
	struct rga_img_info_t osd =
		rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				 64, 576);
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 3);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 expected_ctrl0 = FIELD_PREP(RK_RGA2_OSD_CTRL0_MODE, 3) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL0_DIRECTION, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL0_BLOCK_COUNT, 5) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL0_FLAGS_INDEX, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL0_FIX_WIDTH, 47);
	u32 expected_ctrl1 = FIELD_PREP(RK_RGA2_OSD_CTRL1_FLAGS_MODE, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_MODE, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_DEFAULT_COLOR, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_THRESH, 40) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_Y, 1) |
			     FIELD_PREP(RK_RGA2_OSD_CTRL1_INVERT_C, 1);
	u32 expected_dst_vir_info = (1280U * 4 / 4) |
				    ((64U * 4 / 4) << 16);
	u32 expected_cal0 = (211U << 24) | (17U << 16) |
			    (201U << 8) | 9U;
	u32 expected_cal1 = (231U << 8) | 23U;

	bg.x_offset = 100;
	bg.y_offset = 100;
	bg.act_w = 64;
	bg.act_h = 576;
	task.src = bg;
	task.dst = bg;
	task.pat = osd;
	task.yuv2rgb_mode = 0;
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_PD_ENABLE |
			      RK_RGA2_ALPHA_FLAG_CAL_MODE;
	task.alpha_rop_mode = 0x1;
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.osd_info.enable = 1;
	task.osd_info.mode_ctrl.mode = 3;
	task.osd_info.mode_ctrl.direction_mode = 1;
	task.osd_info.mode_ctrl.block_fix_width = 96;
	task.osd_info.mode_ctrl.block_num = 6;
	task.osd_info.mode_ctrl.invert_flags_mode = 1;
	task.osd_info.mode_ctrl.flags_index = 1;
	task.osd_info.mode_ctrl.default_color_sel = 1;
	task.osd_info.mode_ctrl.invert_enable = 0x6;
	task.osd_info.mode_ctrl.invert_mode = 1;
	task.osd_info.mode_ctrl.invert_thresh = 40;
	task.osd_info.cal_factor.yg_min = 9;
	task.osd_info.cal_factor.yg_max = 201;
	task.osd_info.cal_factor.crb_min = 17;
	task.osd_info.cal_factor.crb_max = 211;
	task.osd_info.cal_factor.alpha_min = 23;
	task.osd_info.cal_factor.alpha_max = 231;
	task.osd_info.last_flags0 = 0x2a;
	task.osd_info.last_flags1 = 0x01020304;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_BITBLT_MODE);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4] &
			  RK_RGA2_MODE_OSD_EN);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4] &
			   RK_RGA2_DST_SRC1_A1555_ALPHA_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			expected_dst_vir_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE3_OFFSET / 4],
			lower_32_bits(osd.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL0_OFFSET / 4],
			RK_RGA2_ALPHA_ROP_0 |
			FIELD_PREP(RK_RGA2_ALPHA_ROP_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_ALPHA_CTRL1_OFFSET / 4],
			0x05191465U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_CTRL0_OFFSET / 4],
			expected_ctrl0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_CTRL1_OFFSET / 4],
			expected_ctrl1);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_INVERSION_CAL0_OFFSET / 4],
			expected_cal0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_INVERSION_CAL1_OFFSET / 4],
			expected_cal1);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_LAST_FLAGS0_OFFSET / 4],
			0x2aU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_LAST_FLAGS1_OFFSET / 4],
			0x01020304U);

	task.pat.vir_w = task.pat.act_w - 1;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EINVAL);

	task.pat.vir_w = osd.vir_w;
	task.pat.vir_h = task.pat.act_h - 1;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EINVAL);

	task.pat.vir_h = osd.vir_h;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA2_MASK);

	task.osd_info.mode_ctrl.color_mode = 1;
	task.osd_info.bpp2_info.color0.value = 0xff336699;
	task.osd_info.bpp2_info.color1.value = 0x80123456;
	expected_ctrl1 |= FIELD_PREP(RK_RGA2_OSD_CTRL1_COLOR_MODE, 1);
	/* Invert only luma now. */
	task.osd_info.mode_ctrl.invert_enable = 0x2;
	expected_ctrl1 &= ~RK_RGA2_OSD_CTRL1_INVERT_C;
	task.pat.format = RK_RGA_FORMAT_ABGR_8888;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_CTRL1_OFFSET / 4],
			expected_ctrl1);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4],
			RK_RGA2_DST_SRC1_RB_SWAP | RK_RGA2_DST_SRC1_ALPHA_SWAP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_COLOR0_OFFSET / 4],
			0x336699U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_OSD_COLOR1_OFFSET / 4],
			0x123456U);

	task.osd_info.mode_ctrl.color_mode = 0;
	task.pat.format = RK_RGA_FORMAT_RGB_565;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);

	task.pat.format = RK_RGA_FORMAT_RGBA_8888;
	task.osd_info.mode_ctrl.block_fix_width = 95;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EINVAL);
}

static void rk_rga2_palette_emit_kunit(struct kunit *test)
{
	struct rga_img_info_t lut =
		rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				 16, 16);
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_COLOR_PALETTE,
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_400,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.pat = lut,
		.palette_mode = 3,
		.endian_mode = 1,
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 3);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 stride = ALIGN((u32)task.src.vir_w, 4);
	u32 expected_src_info = FIELD_PREP(RK_RGA2_SRC_FORMAT, 0xf) |
				RK_RGA2_SRC_CP_ENDIAN;

	task.src.x_offset = 3;
	task.src.y_offset = 5;
	task.src.act_w = 1270;
	task.src.act_h = 710;
	task.dst.act_w = task.src.act_w;
	task.dst.act_h = task.src.act_h;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				   RK_RGA_RENDER_COLOR_PALETTE) |
			RK_RGA2_MODE_INTR_CF_E);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr +
				      (u64)task.src.y_offset * stride +
				      task.src.x_offset));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_INFO_OFFSET / 4],
			expected_src_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			stride >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			((u32)task.src.act_w - 1) |
			(((u32)task.src.act_h - 1) << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_INFO_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));

	task.src.format = RK_RGA_FORMAT_BPP4;
	task.palette_mode = 2;
	task.endian_mode = 0;
	task.src.x_offset = 6;
	task.src.y_offset = 7;
	stride = ALIGN((u32)task.src.vir_w >> 1, 4);
	expected_src_info = FIELD_PREP(RK_RGA2_SRC_FORMAT, 0xe);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr +
				      (u64)task.src.y_offset * stride +
				      (task.src.x_offset >> 1)));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_INFO_OFFSET / 4],
			expected_src_info);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			stride >> 2);

	task.palette_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);
}

static void rk_rga2_update_palette_emit_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_UPDATE_PALETTE,
		.pat = rk_rga_kunit_img(0x30000000,
					RK_RGA_FORMAT_RGBA_8888, 16, 16),
		.palette_mode = 3,
		.fading = {
			.g = 0xff,
		},
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 1);
	u32 *cmd = rk_rga_kunit_cmd(job);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MODE_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				   RK_RGA2_HW_RENDER_UPDATE_PALETTE) |
			RK_RGA2_MODE_INTR_CF_E);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_PAT_CON_OFFSET / 4], 0x0f0fU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_FADING_CTRL_OFFSET / 4],
			0xff00U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MASK_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));

	task.palette_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MASK_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));

	task.palette_mode = 4;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);

	task.palette_mode = 3;
	task.pat.act_w = 8;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);
	task.pat.act_w = 16;
	task.pat.act_h = 8;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), -EOPNOTSUPP);
}

static void rk_rga2_mmu_emit_kunit(struct kunit *test)
{
	struct rga_req task = {
		.alpha_rop_flag = BIT(0),
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 0);
	struct rk_rga_plan *plan = &rk_rga_job_run(job)->plan;
	u32 *cmd = rk_rga_kunit_cmd(job);

	plan->req = task;
	plan->mmu_base[RK_RGA2_MMU_SRC0] = 0x10000;
	plan->mmu_base[RK_RGA2_MMU_DST] = 0x20000;

	rk_rga2_emit_mmu(plan, cmd);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_CTRL1_OFFSET / 4],
			BIT(0) | BIT(4) | BIT(8));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_SRC_BASE_OFFSET / 4],
			0x1000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_SRC1_BASE_OFFSET / 4],
			0x2000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_DST_BASE_OFFSET / 4],
			0x2000U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_ELS_BASE_OFFSET / 4], 0U);

	/* Without blending nothing reads the destination. */
	plan->req.alpha_rop_flag = 0;
	plan->mmu_base[RK_RGA2_MMU_ELS] = 0x30000;
	rk_rga2_emit_mmu(plan, cmd);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_CTRL1_OFFSET / 4],
			BIT(0) | BIT(8) | BIT(12));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_SRC1_BASE_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_ELS_BASE_OFFSET / 4],
			0x3000U);

	/* A blend with a pattern reads that through src1. */
	plan->req.alpha_rop_flag = BIT(0);
	plan->req.bsfilter_flag = 1;
	plan->mmu_base[RK_RGA2_MMU_SRC1] = 0x40000;
	rk_rga2_emit_mmu(plan, cmd);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_MMU_SRC1_BASE_OFFSET / 4],
			0x4000U);
}

static void rk_rga2_librga_interp_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 src_info;

	task.core = BIT(2);
	task.yuv2rgb_mode = 0;
	task.interp.horiz = RK_RGA2_INTERP_LINEAR;
	task.interp.verti = RK_RGA2_INTERP_LINEAR;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_HSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_HSCL_MODE,
				   RK_RGA2_SCALE_DOWN));
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_VSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_VSCL_MODE,
				   RK_RGA2_SCALE_DOWN));
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_HSD_MODE_SEL);
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_VSD_MODE_SEL);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_X_FACTOR_OFFSET / 4],
			0x080017ffU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_Y_FACTOR_OFFSET / 4],
			0x080017ffU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			1919U | (1079U << 16));

	task.interp.horiz = RK_RGA2_INTERP_BICUBIC;
	task.interp.verti = RK_RGA2_INTERP_BICUBIC;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_HSD_MODE_SEL);
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_VSD_MODE_SEL);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_X_FACTOR_OFFSET / 4],
			0xaaabU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_Y_FACTOR_OFFSET / 4],
			0xaaabU);
}

static void rk_rga2_librga_y400_uv_downsample_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = BIT(2),
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_400,
					1920, 2160),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_400,
					1280, 1080),
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 expected_src_base;
	u32 expected_dst_base;
	u32 src_info;
	u32 dst_info;

	task.src.act_h = 1080;
	task.src.y_offset = 1080;
	task.dst.act_h = 360;
	task.dst.y_offset = 720;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

	expected_src_base = lower_32_bits(task.src.yrgb_addr +
					  (u64)task.src.y_offset *
					  task.src.vir_w);
	expected_dst_base = lower_32_bits(task.dst.yrgb_addr +
					  (u64)task.dst.y_offset *
					  task.dst.vir_w);
	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];

	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_FORMAT,
			FIELD_PREP(RK_RGA2_SRC_FORMAT, 0x8));
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0x8));
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_YUV400_EN);
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_HSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_HSCL_MODE,
				   RK_RGA2_SCALE_DOWN));
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_VSCL_MODE,
			FIELD_PREP(RK_RGA2_SRC_VSCL_MODE,
				   RK_RGA2_SCALE_DOWN));
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_HSD_MODE_SEL);
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_VSD_MODE_SEL);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			expected_src_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE1_OFFSET / 4],
			expected_src_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE2_OFFSET / 4],
			expected_src_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			expected_dst_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			task.src.vir_w >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			task.dst.vir_w >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_X_FACTOR_OFFSET / 4],
			0xaaabU);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_Y_FACTOR_OFFSET / 4],
			0x5556U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			1919U | (1079U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			1279U | (359U << 16));
}

static void rk_rga2_librga_gray256_cvtcolor_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = BIT(2),
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_400,
					1280, 720),
		.yuv2rgb_mode = 1 << 2,
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 src_info;
	u32 dst_info;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];

	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_FORMAT,
			FIELD_PREP(RK_RGA2_SRC_FORMAT, 0x0));
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_CSC_MODE, 0U);
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0x8));
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_CSC_MODE,
			FIELD_PREP(RK_RGA2_DST_CSC_MODE, 1));
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_CSC_CLIP);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_YUV400_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			(u32)task.src.vir_w);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			(u32)task.dst.vir_w >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			1279U | (719U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			1279U | (719U << 16));
}

static void rk_rga2_librga_y4_dither_emit_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = BIT(2),
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_Y4,
					1280, 720),
		.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
				  RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN,
		.dither_mode = 1,
		.yuv2rgb_mode = 1 << 2,
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 dst_info;

	task.gr_color.gr_x_r = 0x3210;
	task.gr_color.gr_x_g = 0x7654;
	task.gr_color.gr_y_r = (__s16)0xba98;
	task.gr_color.gr_y_g = (__s16)0xfedc;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0x8));
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_YUV400_EN);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_Y4_EN);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_DITHER_MODE,
			FIELD_PREP(RK_RGA2_DST_DITHER_MODE, 1));
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_CSC_MODE,
			FIELD_PREP(RK_RGA2_DST_CSC_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			((u32)task.dst.vir_w / 2) >> 2);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_Y4MAP_LUT0_OFFSET / 4],
			0x76543210U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_Y4MAP_LUT1_OFFSET / 4],
			0xfedcba98U);

	task.dst.format = RK_RGA_FORMAT_Y8;
	task.alpha_rop_flag = 0;
	task.dither_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_YUV400_EN);
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_Y4_EN);
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);

	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE;
	task.yuv2rgb_mode = 3 << 2;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_ENABLE |
			      RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_FULL_CSC_EN);
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_CSC_MODE,
			FIELD_PREP(RK_RGA2_DST_CSC_MODE, 3));
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_Y4_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_Y4MAP_LUT0_OFFSET / 4],
			0x76543210U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_Y4MAP_LUT1_OFFSET / 4],
			0xfedcba98U);

	task.dst.format = RK_RGA_FORMAT_Y4;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_FULL_CSC_EN);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_Y4_EN);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);
}

static void rk_rga2_librga_565_dither_emit_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = BIT(2),
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					80, 64),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_565,
					80, 64),
		.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN,
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 dst_info;

	/* librga's RGBA -> RGB565 copy: dither-down accepted and emitted. */
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_Y4_EN);

	/* BGR565 takes the same path. */
	task.dst.format = RK_RGA_FORMAT_BGR_565;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);

	/* Without the flag nothing is dithered. */
	task.alpha_rop_flag = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_DITHER_DOWN_EN);

	/* Other flags on a 565 destination are still refused. */
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN | BIT(7);
	KUNIT_EXPECT_FALSE(test, rk_rga2_dither_flags_allowed(&task));

	/* The flag stays refused for a 32-bit destination. */
	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	task.alpha_rop_flag = RK_RGA2_ALPHA_FLAG_DST_DITHER_DOWN;
	KUNIT_EXPECT_FALSE(test, rk_rga2_dither_flags_allowed(&task));
}

static void rk_rga2_librga_full_csc_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 dst_info;
	u32 rd_ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.yuv2rgb_mode = 3 << 2;
	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE;
	task.full_csc.coe_y.r_v = 187;
	task.full_csc.coe_y.g_y = 628;
	task.full_csc.coe_y.b_u = 63;
	task.full_csc.coe_y.off = 16368;
	task.full_csc.coe_u.r_v = -102;
	task.full_csc.coe_u.g_y = -346;
	task.full_csc.coe_u.b_u = 449;
	task.full_csc.coe_u.off = 130944;
	task.full_csc.coe_v.r_v = 449;
	task.full_csc.coe_v.g_y = -407;
	task.full_csc.coe_v.b_u = -40;
	task.full_csc.coe_v.off = 130944;
	task.feature.full_csc_clip_en = true;
	task.full_csc_clip.y.max = 0xeb;
	task.full_csc_clip.y.min = 0x10;
	task.full_csc_clip.uv.max = 0xf0;
	task.full_csc_clip.uv.min = 0x10;
	task.core = RK_RGA_CORE_RGA2_MASK;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_FULL_CSC_EN);
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_CSC_MODE,
			FIELD_PREP(RK_RGA2_DST_CSC_MODE, 3));
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0xa));

	task.core = RK_RGA_CORE_RGA3_MASK;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);
	rd_ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_EQ(test, rd_ctrl & RK_RGA3_WIN0_CSC_MODE,
			FIELD_PREP(RK_RGA3_WIN0_CSC_MODE, 1));

	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE | BIT(1);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
	task.full_csc.flag = RK_RGA_FULL_CSC_ENABLE;
	task.yuv2rgb_mode = 1 << 2;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static void rk_rga2_src_crop_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGB_888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 expected_uv_base;
	u32 expected_y_base;
	u32 stride_bytes;
	u32 uv_stride_bytes;

	task.core = BIT(2);
	task.src.act_w = 640;
	task.src.act_h = 360;
	task.src.x_offset = 16;
	task.src.y_offset = 8;
	task.dst.act_w = 320;
	task.dst.act_h = 180;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);

	stride_bytes = ALIGN((u32)task.src.vir_w, 4);
	uv_stride_bytes = ALIGN((u32)task.src.vir_w, 4);
	expected_y_base = lower_32_bits(task.src.yrgb_addr +
				       (u64)task.src.y_offset * stride_bytes +
				       task.src.x_offset);
	expected_uv_base = lower_32_bits(task.src.uv_addr +
					(u64)(task.src.y_offset / 2) *
					uv_stride_bytes + task.src.x_offset);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			expected_y_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE1_OFFSET / 4],
			expected_uv_base);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			((u32)task.src.act_w - 1) |
			(((u32)task.src.act_h - 1) << 16));

	/* Four compact 10-bit samples are five bytes, chroma too. */
	task.src.format = RK_RGA_FORMAT_YCBCR_420_SP_10B;
	rk_rga_kunit_img_10b_stride(&task.src); /* 1920 px -> 2400 bytes */
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr + 8 * 2400 + 20));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE1_OFFSET / 4],
			lower_32_bits(task.src.uv_addr + 4 * 2400 + 20));
}

static void rk_rga2_display_xrgb_rotate_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_XRGB_8888,
					64, 32),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_XRGB_8888,
					32, 64),
		.rotate_mode = 1,
		.sina = -65536,
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 mode_ctrl;
	u32 src_info;
	u32 dst_info;

	/* librga submits the 270-degree destination window pre-swapped. */
	swap(task.dst.act_w, task.dst.act_h);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA2_MASK);

	mode_ctrl = cmd[RK_RGA2_MODE_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, mode_ctrl & RK_RGA2_MODE_RENDER_MODE,
			FIELD_PREP(RK_RGA2_MODE_RENDER_MODE,
				   RK_RGA_RENDER_BITBLT));
	KUNIT_EXPECT_TRUE(test, mode_ctrl & RK_RGA2_MODE_INTR_CF_E);

	src_info = cmd[RK_RGA2_SRC_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_FORMAT,
			FIELD_PREP(RK_RGA2_SRC_FORMAT, 0x1));
	KUNIT_EXPECT_FALSE(test, src_info & RK_RGA2_SRC_RB_SWAP);
	KUNIT_EXPECT_TRUE(test, src_info & RK_RGA2_SRC_ALPHA_SWAP);
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_ROT_MODE,
			FIELD_PREP(RK_RGA2_SRC_ROT_MODE, 3));
	KUNIT_EXPECT_EQ(test, src_info & RK_RGA2_SRC_MIR_MODE, 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_BASE0_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_VIR_INFO_OFFSET / 4],
			64U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_SRC_ACT_INFO_OFFSET / 4],
			63U | (31U << 16));

	dst_info = cmd[RK_RGA2_DST_INFO_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, dst_info & RK_RGA2_DST_FORMAT,
			FIELD_PREP(RK_RGA2_DST_FORMAT, 0x1));
	KUNIT_EXPECT_FALSE(test, dst_info & RK_RGA2_DST_RB_SWAP);
	KUNIT_EXPECT_TRUE(test, dst_info & RK_RGA2_DST_ALPHA_SWAP);
	/*
	 * The canvas-oriented 32x64 write window starts from the 270-degree
	 * bottom-left corner: (act_h - 1) rows into the 128-byte stride.
	 */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_BASE0_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr + 63U * 128U));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_VIR_INFO_OFFSET / 4],
			32U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA2_DST_ACT_INFO_OFFSET / 4],
			31U | (63U << 16));
}

static struct kunit_case rk_rga_rga2_emit_test_cases[] = {
	KUNIT_CASE(rk_rga2_dst_corner_kunit),
	KUNIT_CASE(rk_rga2_fill_yuv_emit_kunit),
	KUNIT_CASE(rk_rga2_fill_packed_yuv_emit_kunit),
	KUNIT_CASE(rk_rga2_rectangle_task_emit_kunit),
	KUNIT_CASE(rk_rga2_mosaic_emit_kunit),
	KUNIT_CASE(rk_rga2_mosaic_task_array_emit_kunit),
	KUNIT_CASE(rk_rga2_rop_emit_kunit),
	KUNIT_CASE(rk_rga2_colorkey_emit_kunit),
	KUNIT_CASE(rk_rga2_gauss_emit_kunit),
	KUNIT_CASE(rk_rga2_quantize_emit_kunit),
	KUNIT_CASE(rk_rga2_alpha_bitmap_emit_kunit),
	KUNIT_CASE(rk_rga2_osd_emit_kunit),
	KUNIT_CASE(rk_rga2_palette_emit_kunit),
	KUNIT_CASE(rk_rga2_update_palette_emit_kunit),
	KUNIT_CASE(rk_rga2_mmu_emit_kunit),
	KUNIT_CASE(rk_rga2_librga_interp_emit_kunit),
	KUNIT_CASE(rk_rga2_librga_y400_uv_downsample_kunit),
	KUNIT_CASE(rk_rga2_librga_gray256_cvtcolor_kunit),
	KUNIT_CASE(rk_rga2_librga_y4_dither_emit_kunit),
	KUNIT_CASE(rk_rga2_librga_565_dither_emit_kunit),
	KUNIT_CASE(rk_rga2_librga_full_csc_emit_kunit),
	KUNIT_CASE(rk_rga2_src_crop_emit_kunit),
	KUNIT_CASE(rk_rga2_display_xrgb_rotate_kunit),
	{ }
};

static struct kunit_suite rk_rga_rga2_emit_test_suite = {
	.name = "rk_rga_rewrite_rga2_emit",
	.test_cases = rk_rga_rga2_emit_test_cases,
};

kunit_test_suite(rk_rga_rga2_emit_test_suite);
