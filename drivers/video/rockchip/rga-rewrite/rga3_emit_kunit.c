// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static struct rga_req rk_rga_librga_splice_task(u64 src_addr, u32 dst_x)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(src_addr, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000,
					RK_RGA_FORMAT_RGBA_8888, 2560, 720),
	};

	task.dst.x_offset = dst_x;
	task.dst.act_w = 1280;

	return task;
}

static struct rga_req rk_rga_librga_side_border_task(u16 src_x, u16 dst_x,
						    u16 width, bool reflect,
						    u32 core)
{
	struct rga_img_info_t img =
		rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				  width, 48);
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.core = core,
		.rotate_mode = reflect ? 2 : 0,
	};

	img.vir_w = 320;
	task.src = img;
	task.dst = img;
	task.src.x_offset = src_x;
	task.dst.x_offset = dst_x;

	return task;
}

static struct rga_req rk_rga_librga_padding_task(u16 src_y, u16 dst_y,
						 u16 height, bool reflect)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    2048, 912);
	task.src.y_offset = src_y;
	task.src.act_h = height;
	task.dst.x_offset = 256;
	task.dst.y_offset = dst_y;
	task.dst.act_w = 1280;
	task.dst.act_h = height;
	task.rotate_mode = reflect ? 3 : 0;
	task.yuv2rgb_mode = 0;

	return task;
}

static void rk_rga3_librga_resize_interp_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 ctrl;

	task.yuv2rgb_mode = 0;
	task.interp.horiz = RK_RGA2_INTERP_LINEAR;
	task.interp.verti = RK_RGA2_INTERP_LINEAR;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ENABLE);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_HOR_BY);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_HOR_UP);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_VER_BY);
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_VER_UP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SCL_FAC_OFFSET / 4],
			0xaa97aaa0U);

	/* What the client writes to its request after planning has no effect. */
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_plan(job, &rk_rga3_engine), 0);
	task.src.act_w = 640;
	task.interp.horiz = RK_RGA2_INTERP_BICUBIC;
	memset(cmd, 0, rk_rga3_engine.cmd_size);
	rk_rga3_emit(&rk_rga_job_run(job)->plan, cmd);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1920U | (1080U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SCL_FAC_OFFSET / 4],
			0xaa97aaa0U);
}

static void rk_rga3_librga_drm_abgr_copy_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_PIC_FORMAT, 0x8));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_RD_FORMAT, 2));
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_PIX_SWAP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			1280U);

	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, 0x6));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_FORMAT,
			FIELD_PREP(RK_RGA3_WR_FORMAT, 2));
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_PIX_SWAP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			1280U);
}

static void rk_rga3_librga_copy_splice_task_kunit(struct kunit *test)
{
	struct rga_req *tasks;
	struct rk_rga_job *job;
	u32 *cmd;

	tasks = kunit_kcalloc(test, 2, sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	job = rk_rga_kunit_job(test, tasks, 2, 3);
	cmd = rk_rga_kunit_cmd(job);
	tasks[0] = rk_rga_librga_splice_task(0x10000000, 0);
	tasks[1] = rk_rga_librga_splice_task(0x30000000, 1280);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_Y_BASE_OFFSET),
			lower_32_bits(0x10000000));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(0x20000000));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			2560U);

	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(job, 0));
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_Y_BASE_OFFSET),
			lower_32_bits(0x30000000));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			1280U | (720U << 16));
	rk_rga3_kunit_expect_placed(test, cmd, &tasks[1].dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			2560U);
	KUNIT_EXPECT_FALSE(test, rk_rga_kunit_advance_task(job, 0));
}

static void rk_rga3_multitask_emit_clears_stale_regs_kunit(struct kunit *test)
{
	struct rga_req *tasks;
	struct rk_rga_job *job;
	u32 *cmd;

	tasks = kunit_kcalloc(test, 2, sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	job = rk_rga_kunit_job(test, tasks, 2, 3);
	cmd = rk_rga_kunit_cmd(job);
	tasks[0] =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	tasks[1] = rk_rga_librga_splice_task(0x40000000, 0);

	tasks[0].src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720);
	tasks[0].dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720);
	tasks[0].pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720);
	tasks[0].bsfilter_flag = 1;
	tasks[0].alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	tasks[0].PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	tasks[0].feature.global_alpha_en = true;
	tasks[0].fg_global_alpha = 0xff;
	tasks[0].bg_global_alpha = 0xff;
	tasks[0].yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);
	KUNIT_EXPECT_NE(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4], 0U);
	KUNIT_EXPECT_NE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4], 0U);

	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(job, 0));
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(0x40000000));
}

static void rk_rga3_librga_translate_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 stride_bytes;

	task.src.act_w = 1620;
	task.src.act_h = 780;
	task.src.vir_w = 1920;
	task.src.vir_h = 1080;
	task.dst.act_w = 1620;
	task.dst.act_h = 780;
	task.dst.vir_w = 1920;
	task.dst.vir_h = 1080;
	task.dst.x_offset = 300;
	task.dst.y_offset = 300;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, stride_bytes, 1920U * 4U);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_SRC_SIZE_OFFSET),
			1620U | (780U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_SIZE_OFFSET),
			1620U | (780U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			1620U | (780U << 16));
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    640, 360);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1920, 1080);
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.dst.x_offset = 320;
	task.dst.y_offset = 180;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_VIR_STRIDE_OFFSET) << 2,
			640U * 4U);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_SRC_SIZE_OFFSET),
			640U | (360U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_SIZE_OFFSET),
			640U | (360U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			640U | (360U << 16));
	stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, stride_bytes, 1920U * 4U);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);

	/* A window further down needs the second layer as well. */
	task.dst.x_offset = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);

	/* A source without alpha is opaque, and what is around it stays. */
	task.src.format = RK_RGA_FORMAT_RGBX_8888;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4],
			FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
				   RK_RGA3_ALPHA_PER_PIXEL) |
			FIELD_PREP(RK_RGA3_ALPHA_CAL_MODE,
				   RK_RGA3_ALPHA_NO_SATURATION));
}

/* Copies onto a canvas of 1280x720 that turn and mirror the source. */
static void rk_rga3_librga_turn_emit_kunit(struct kunit *test)
{
	static const struct {
		u8 rotate_mode;
		s32 sina;
		u16 src_w;
		u16 src_h;
		u32 ctrl;
	} cases[] = {
		{ 1, 65536, 720, 1280, RK_RGA3_WIN0_ROT },
		{ 1 | (4 << 4), 65536, 720, 1280, RK_RGA3_WIN0_ROT |
		  RK_RGA3_WIN0_XMIRROR | RK_RGA3_WIN0_YMIRROR },
		{ 2, 0, 1280, 720, RK_RGA3_WIN0_XMIRROR },
	};
	const u32 unscaled = RK_RGA3_WIN0_HOR_BY | RK_RGA3_WIN0_VER_BY;
	struct rga_req task = { };
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
						 RK_RGA_FORMAT_RGBA_8888);
		task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					    cases[i].src_w, cases[i].src_h);
		/* librga submits the window as it is before the turn. */
		task.dst.act_w = cases[i].src_w;
		task.dst.act_h = cases[i].src_h;
		task.rotate_mode = cases[i].rotate_mode;
		task.sina = cases[i].sina;
		task.yuv2rgb_mode = 0;

		KUNIT_EXPECT_EQ_MSG(test, rk_rga_kunit_emit(job),
				    RK_RGA_CORE_RGA3_MASK, "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test,
				    cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
				    (RK_RGA3_WIN0_ENABLE | RK_RGA3_WIN0_ROT |
				     RK_RGA3_WIN0_XMIRROR |
				     RK_RGA3_WIN0_YMIRROR | unscaled),
				    RK_RGA3_WIN0_ENABLE | unscaled |
				    cases[i].ctrl, "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test,
				    cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
				    cases[i].src_w | (cases[i].src_h << 16),
				    "case %u", i);
		/* The write window is canvas-oriented: 1280 wide, 720 tall. */
		KUNIT_EXPECT_EQ_MSG(test,
				    cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
				    1280U | (720U << 16), "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
				    lower_32_bits(task.dst.yrgb_addr),
				    "case %u", i);
	}
}

static void rk_rga3_librga_center_rotate_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 stride_bytes;
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst.x_offset = 437;
	task.dst.y_offset = 0;
	task.dst.act_w = 720;
	task.dst.act_h = 406;
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET);
	stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_OFF_OFFSET), 0U);
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_SIZE_OFFSET),
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
			406U | (720U << 16));
	KUNIT_EXPECT_EQ(test, stride_bytes, 1280U * 4U);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
}

/*
 * The overlap_copy path (FBC destination with a non-zero offset) reads the
 * destination through WIN0 at 1:1 with no rotate flags of its own, so it must
 * be handed the canvas-oriented window even though the legacy 90/270 wire form
 * arrives pre-swapped.  Emitting the wire form here walks act_h rows down a
 * vir_h-row surface.  Both orientations carry ROT_BIT_ROT_90; 270 adds the
 * mirror bits, which must not change WIN0's geometry.
 */
static void rk_rga3_overlap_copy_rotate_emit_kunit(struct kunit *test)
{
	static const struct {
		const char *name;
		__s32 sina;
	} orientations[] = {
		{ "rot90", 65536 },
		{ "rot270", -65536 },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(orientations); i++) {
		struct rga_req task =
			rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
						  RK_RGA_FORMAT_RGBA_8888);
		struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
		u32 *cmd = rk_rga_kunit_cmd(job);

		/* Source is the rotated rectangle: 600 wide, 1000 tall. */
		task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
					    600, 1000);
		/* Destination canvas is 1280x720; the visible rectangle is
		 * 1000x600 at x=64, submitted pre-swapped as act_w=600,
		 * act_h=1000.
		 */
		task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					    1280, 720);
		task.dst.rd_mode = RK_RGA_FBC_MODE;
		task.dst.x_offset = 64;
		task.dst.y_offset = 0;
		task.dst.act_w = 600;
		task.dst.act_h = 1000;
		task.rotate_mode = 1;
		task.sina = orientations[i].sina;
		task.cosa = 0;
		task.yuv2rgb_mode = 0;

		KUNIT_EXPECT_EQ_MSG(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK,
				    "%s", orientations[i].name);

		/*
		 * Canvas orientation: 1000 wide by 600 tall.  The pre-fix
		 * emitter produced the transposed 600 | (1000 << 16) here.
		 */
		KUNIT_EXPECT_EQ_MSG(test,
				    cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
				    1000U | (600U << 16), "%s",
				    orientations[i].name);
		KUNIT_EXPECT_EQ_MSG(test,
				    cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
				    1000U | (600U << 16), "%s",
				    orientations[i].name);
		KUNIT_EXPECT_EQ_MSG(test,
				    cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 64U,
				    "%s", orientations[i].name);
	}
}

static void rk_rga3_librga_side_border_kunit(struct kunit *test)
{
	struct rga_req *tasks;
	struct rk_rga_job *job;
	u32 *cmd;
	struct rga_req *task;
	struct rk_rga_job *single_job;

	tasks = kunit_kcalloc(test, 4, sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	job = rk_rga_kunit_job(test, tasks, 4, 2);
	cmd = rk_rga_kunit_cmd(job);
	task = kunit_kzalloc(test, sizeof(*task), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, task);
	/*
	 * Border strips are 80 px wide inside a 320 px row: narrower windows
	 * are below RGA3's declared 68-pixel minimum and belong on RGA2.
	 */
	tasks[0] = rk_rga_librga_side_border_task(80, 0, 80, true, 0);
	tasks[1] = rk_rga_librga_side_border_task(160, 240, 80, true, 0);
	tasks[2] = rk_rga_librga_side_border_task(160, 0, 80, false, 0);
	tasks[3] = rk_rga_librga_side_border_task(80, 240, 80, false, 0);

	for (u32 i = 0; i < job->task_count; i++) {
		u32 win1_ctrl;
		bool reflect = tasks[i].rotate_mode == 2;

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
		KUNIT_EXPECT_TRUE(test,
				  cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
				  RK_RGA3_WIN0_ENABLE);

		win1_ctrl = cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4];
		KUNIT_EXPECT_TRUE(test, win1_ctrl & RK_RGA3_WIN0_ENABLE);
		KUNIT_EXPECT_EQ(test, !!(win1_ctrl & RK_RGA3_WIN0_XMIRROR),
				reflect);
		KUNIT_EXPECT_FALSE(test, win1_ctrl & RK_RGA3_WIN0_YMIRROR);
		KUNIT_EXPECT_FALSE(test, win1_ctrl & RK_RGA3_WIN0_ROT);
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4] &
				RK_RGA3_OVLP_MODE,
				FIELD_PREP(RK_RGA3_OVLP_MODE, 1));
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
				(u32)tasks[i].dst.x_offset |
				((u32)tasks[i].dst.y_offset << 16));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
				(u32)tasks[i].dst.x_offset |
				((u32)tasks[i].dst.y_offset << 16));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4],
				(u32)tasks[i].src.x_offset |
				((u32)tasks[i].src.y_offset << 16));
		KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
				lower_32_bits(tasks[i].dst.yrgb_addr));

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_advance_task(job, 0) > 0,
				i + 1 < job->task_count);
	}

	*task = rk_rga_librga_side_border_task(80, 240, 80, true, BIT(2));
	single_job = rk_rga_kunit_job(test, task, 1, 2);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(single_job), RK_RGA_CORE_RGA2_MASK);

	task->core = BIT(0);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(single_job), RK_RGA_CORE_RGA3_MASK);

	/* Overlapping in-place source and destination windows stay rejected. */
	*task = rk_rga_librga_side_border_task(80, 100, 80, true, 0);
	task->dst.x_offset = 100;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(single_job), -EOPNOTSUPP);

	*task = rk_rga_librga_side_border_task(80, 240, 80, true, 0);
	task->dst.act_w = 40;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(single_job), -EOPNOTSUPP);
}

static void rk_rga3_librga_padding_kunit(struct kunit *test)
{
	struct rga_req *tasks;
	struct rk_rga_job *job;
	u32 *cmd;
	u32 stride_bytes;

	tasks = kunit_kcalloc(test, 4, sizeof(*tasks),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tasks);
	job = rk_rga_kunit_job(test, tasks, 4, 2);
	cmd = rk_rga_kunit_cmd(job);
	tasks[0] = rk_rga_librga_padding_task(0, 0, 64, true);
	tasks[1] = rk_rga_librga_padding_task(592, 784, 128, true);
	tasks[2] = rk_rga_librga_padding_task(656, 0, 64, false);
	tasks[3] = rk_rga_librga_padding_task(0, 784, 128, false);

	for (u32 i = 0; i < job->task_count; i++) {
		u32 ctrl;
		bool reflect = tasks[i].rotate_mode == 3;

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

		ctrl = rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET);
		KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_ENABLE);
		KUNIT_EXPECT_EQ(test, !!(ctrl & RK_RGA3_WIN0_YMIRROR),
				reflect);
		KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_XMIRROR);
		KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ROT);
		KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_OFF_OFFSET),
				(u32)tasks[i].src.x_offset |
				((u32)tasks[i].src.y_offset << 16));
		KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_ACT_SIZE_OFFSET),
				1280U | ((u32)tasks[i].src.act_h << 16));
		KUNIT_EXPECT_EQ(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_DST_SIZE_OFFSET),
				1280U | ((u32)tasks[i].dst.act_h << 16));

		stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
		KUNIT_EXPECT_EQ(test, stride_bytes, 2048U * 4U);
		rk_rga3_kunit_expect_placed(test, cmd, &tasks[i].dst);

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_advance_task(job, 0) > 0,
				i + 1 < job->task_count);
	}
}

static void rk_rga3_librga_afbc_copy_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 aligned_w;
	u32 aligned_h;
	u32 fbc_header_stride;
	u32 fbc_payload_stride;
	u32 fbc_header_size;
	u32 raster_stride;
	u32 ctrl;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.yuv2rgb_mode = 0;
	task.dst.rd_mode = RK_RGA_FBC_MODE;

	aligned_w = ALIGN((u32)task.dst.vir_w, 16);
	aligned_h = ALIGN((u32)task.dst.vir_h, 16);
	fbc_header_stride = aligned_w >> 2;
	fbc_payload_stride = (aligned_w >> 3) * 3;
	fbc_header_size = (fbc_header_stride * aligned_h) >> 2;
	raster_stride = aligned_w >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE, 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_FBCE_SPARSE_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			fbc_payload_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + fbc_header_size));

	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.dst.rd_mode = RK_RGA_FBC_MODE;

	fbc_payload_stride = aligned_w >> 1;
	fbc_header_size = (fbc_header_stride * aligned_h) >> 2;
	/* Raster 10-bit vir_w is the byte stride: programmed literally. */
	raster_stride = ALIGN((u32)task.src.vir_w, 16) >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, 0x2));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_FORMAT,
			FIELD_PREP(RK_RGA3_WR_FORMAT, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			fbc_payload_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + fbc_header_size));

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst.rd_mode = RK_RGA_FBC_MODE;

	fbc_payload_stride = aligned_w;
	fbc_header_size = (fbc_header_stride * aligned_h) >> 2;
	raster_stride = aligned_w;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, 0x6));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_FORMAT,
			FIELD_PREP(RK_RGA3_WR_FORMAT, 2));
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WR_PIX_SWAP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			fbc_payload_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + fbc_header_size));

	/* Only 32-bit pixels change their order when they are compressed. */
	task.src.format = RK_RGA_FORMAT_RGB_888;
	task.dst.format = RK_RGA_FORMAT_RGB_888;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_PIX_SWAP);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;

	fbc_payload_stride = (aligned_w >> 3) * 3;
	raster_stride = aligned_w >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_U_BASE_OFFSET / 4],
			lower_32_bits(task.src.uv_addr));
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE, 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	task.src.x_offset = 0;
	task.src.y_offset = 32;
	task.src.vir_h = 752;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			1280U | (752U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
			32U << 16);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));

	task.dst.rd_mode = RK_RGA_FBC_MODE;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_U_BASE_OFFSET / 4],
			lower_32_bits(task.src.uv_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			1280U | (752U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
			32U << 16);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_FBCE_SPARSE_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			fbc_payload_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + fbc_header_size));

	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.src.is_10b_endian = 1;
	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	rk_rga_kunit_img_10b_stride(&task.dst);

	/* Raster 10-bit vir_w is the byte stride: programmed literally. */
	raster_stride = ALIGN((u32)task.dst.vir_w, 16) >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 1));
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WIN0_YUV10_COMPACT);
	/* The byte order is a matter of rows of samples. */
	KUNIT_EXPECT_FALSE(test, ctrl & RK_RGA3_WIN0_ENDIAN_MODE);
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_PIC_FORMAT, 0x2));
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WIN0_RD_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_RD_FORMAT, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_UV_VIR_STRIDE_OFFSET / 4],
			fbc_header_stride);
	ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, ctrl & RK_RGA3_WR_MODE, 0U);
	KUNIT_EXPECT_TRUE(test, ctrl & RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			raster_stride);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			raster_stride);
}

static void rk_rga3_librga_alpha_yuv_emit_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000,
					RK_RGA_FORMAT_YCBCR_420_SP,
					1920, 1080),
		.dst = rk_rga_kunit_img(0x20000000,
					RK_RGA_FORMAT_YCBCR_420_SP,
					1920, 1080),
		.pat = rk_rga_kunit_img(0x30000000,
					RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.bsfilter_flag = 1,
		.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9),
		.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER,
		.feature.global_alpha_en = true,
		.fg_global_alpha = 0xff,
		.bg_global_alpha = 0xff,
		.yuv2rgb_mode = 1 | (2 << 2),
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 3);
	u32 *cmd = rk_rga_kunit_cmd(job);

	task.src.x_offset = 100;
	task.src.y_offset = 200;
	task.src.act_w = 1280;
	task.src.act_h = 720;
	task.dst.x_offset = 100;
	task.dst.y_offset = 200;
	task.dst.act_w = 1280;
	task.dst.act_h = 720;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	/*
	 * Only the source has the destination's window, so it becomes the
	 * bottom layer, read from the origin; the pattern lands at OVLP_OFF.
	 */
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			   (RK_RGA3_WIN0_R2Y_EN | RK_RGA3_WIN0_Y2R_EN));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1380U | (920U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1380U | (920U << 16));
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_Y_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_DST_SIZE_OFFSET / 4],
			1280U | (720U << 16));
	/* DST_OVER with the layers exchanged is SRC_OVER. */
	KUNIT_EXPECT_EQ(test, FIELD_GET(RK_RGA3_ALPHA_FACTOR,
			cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4]),
			RK_RGA3_ALPHA_ONE);
	KUNIT_EXPECT_EQ(test, FIELD_GET(RK_RGA3_ALPHA_FACTOR,
			cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4]),
			RK_RGA3_ALPHA_OPPOSITE_INVERSE);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			100U | (200U << 16));

	/* Both images fit: the blend mode names the bottom one. */
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    1920, 1080);
	task.pat.x_offset = 100;
	task.pat.y_offset = 200;
	task.pat.act_w = 1280;
	task.pat.act_h = 720;
	/* A decoder's AFBC picture starts a few lines down; keep that offset. */
	task.src.y_offset = 204;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 4U << 16);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1380U | (920U << 16));

	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4],
			100U | (204U << 16));
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;

	/* Neither image reaches far enough up and left to be the bottom one. */
	task.pat.x_offset = 0;
	task.src.x_offset = 98;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);

	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst.rd_mode = RK_RGA_FBC_MODE;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			   (RK_RGA3_WIN0_R2Y_EN | RK_RGA3_WIN0_Y2R_EN));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			RK_RGA3_WR_MODE, FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_FBCE_SPARSE_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr +
				      ((1280U >> 2) * 720U) / 4));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCRCB_420_SP,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_422_SP,
				    1280, 720);
	memset(&task.pat, 0, sizeof(task.pat));
	task.bsfilter_flag = 0;
	task.core = BIT(0);
	job->import_count = 2;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			   (RK_RGA3_WIN0_R2Y_EN | RK_RGA3_WIN0_Y2R_EN));
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_PIX_SWAP);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_PIX_SWAP);

	task.src.format = RK_RGA_FORMAT_YCRCB_420_SP_10B;
	rk_rga_kunit_img_10b_stride(&task.src);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);
}

static void rk_rga3_librga_slt_alpha_emit_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000,
					RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000,
					RK_RGA_FORMAT_YCBCR_420_SP,
					1280, 720),
		.pat = rk_rga_kunit_img(0x30000000,
					RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.bsfilter_flag = 1,
		.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9),
		.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER,
		.feature.global_alpha_en = true,
		.fg_global_alpha = 0xff,
		.bg_global_alpha = 0xff,
		.yuv2rgb_mode = 2 << 2,
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 3);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 win0_ctrl;
	u32 win1_ctrl;

	task.src.x_offset = 100;
	task.src.y_offset = 100;
	task.src.act_w = 480;
	task.src.act_h = 320;
	task.dst.x_offset = 100;
	task.dst.y_offset = 100;
	task.dst.act_w = 720;
	task.dst.act_h = 540;
	task.pat.x_offset = 100;
	task.pat.y_offset = 100;
	task.pat.act_w = 720;
	task.pat.act_h = 540;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	win0_ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	win1_ctrl = cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, win0_ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, win1_ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, win1_ctrl & (RK_RGA3_WIN0_ROT |
					     RK_RGA3_WIN0_XMIRROR |
					     RK_RGA3_WIN0_YMIRROR));
	KUNIT_EXPECT_TRUE(test, win1_ctrl & RK_RGA3_WIN0_HOR_UP);
	KUNIT_EXPECT_TRUE(test, win1_ctrl & RK_RGA3_WIN0_VER_UP);
	KUNIT_EXPECT_FALSE(test, win1_ctrl & RK_RGA3_WIN0_HOR_BY);
	KUNIT_EXPECT_FALSE(test, win1_ctrl & RK_RGA3_WIN0_VER_BY);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));
	/* The pattern has the destination's window and stays at the bottom. */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4], 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			820U | (640U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			820U | (640U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4],
			100U | (100U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_SIZE_OFFSET / 4],
			480U | (320U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_DST_SIZE_OFFSET / 4],
			720U | (540U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			100U | (100U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	/* Pattern-blend rotation has no established BSP wire/canvas contract. */
	task.rotate_mode = 1 | (4 << 4);
	task.cosa = -65536;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static void rk_rga3_librga_global_alpha_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 expected_top_ctrl;
	u32 expected_bottom_ctrl;
	u32 expected_top_alpha;
	u32 expected_bottom_alpha;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0x80;
	task.bg_global_alpha = 0xe0;
	task.yuv2rgb_mode = 0;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_TOP_ALPHA_EN);

	expected_top_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL_GLOBAL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0x80);
	expected_bottom_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL_GLOBAL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xe0);
	expected_top_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL_GLOBAL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE);
	expected_bottom_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL_GLOBAL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4],
			expected_top_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_CTRL_OFFSET / 4],
			expected_bottom_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4],
			expected_top_alpha);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4],
			expected_bottom_alpha);

	/* A layer without alpha has only the global one. */
	task.src.format = RK_RGA_FORMAT_RGBX_8888;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4],
			FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
				   RK_RGA3_ALPHA_GLOBAL_BLEND) |
			FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4],
			expected_bottom_alpha);
}

static void rk_rga3_librga_rgb_composite_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 3);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 expected_top_ctrl;
	u32 expected_bottom_ctrl;
	u32 expected_top_alpha;
	u32 expected_bottom_alpha;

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

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.pat.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			RK_RGA3_OVLP_TOP_ALPHA_EN);

	expected_top_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
	expected_bottom_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
	expected_top_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE);
	expected_bottom_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4],
			expected_top_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_CTRL_OFFSET / 4],
			expected_bottom_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4],
			expected_top_alpha);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4],
			expected_bottom_alpha);
}

static void rk_rga3_display_partial_alpha_blend_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000,
					RK_RGA_FORMAT_BGRA_8888,
					128, 48),
		.dst = rk_rga_kunit_img(0x20000000,
					RK_RGA_FORMAT_BGRA_8888,
					160, 64),
		.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9),
		.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER,
		.feature.global_alpha_en = true,
		.fg_global_alpha = 0xff,
		.bg_global_alpha = 0xff,
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 expected_top_ctrl;
	u32 expected_bottom_ctrl;
	u32 expected_top_alpha;
	u32 expected_bottom_alpha;

	/* act_w stays at/above RGA3's declared 68-pixel minimum window. */
	task.src.x_offset = 8;
	task.src.y_offset = 6;
	task.src.act_w = 108;
	task.src.act_h = 20;
	task.dst.x_offset = 24;
	task.dst.y_offset = 18;
	task.dst.act_w = 108;
	task.dst.act_h = 20;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	/* Background window aligns act+offset to 16: 108+24 -> 144, 20+18 -> 48. */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			144U | (48U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
			24U | (18U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			108U | (20U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			108U | (20U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	/* Foreground window is unaligned: 108+8, 20+6. */
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_SRC_SIZE_OFFSET / 4],
			116U | (26U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_OFF_OFFSET / 4],
			8U | (6U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_ACT_SIZE_OFFSET / 4],
			108U | (20U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_DST_SIZE_OFFSET / 4],
			108U | (20U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_TOP_ALPHA_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			24U | (18U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			160U);

	expected_top_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
	expected_bottom_ctrl =
		FIELD_PREP(RK_RGA3_ALPHA_COLOR_MODE,
			   RK_RGA3_ALPHA_NO_PRE_MULTIPLIED) |
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE) |
		FIELD_PREP(RK_RGA3_ALPHA_GLOBAL, 0xff);
	expected_top_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR, RK_RGA3_ALPHA_ONE);
	expected_bottom_alpha =
		FIELD_PREP(RK_RGA3_ALPHA_BLEND_MODE,
			   RK_RGA3_ALPHA_PER_PIXEL) |
		FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
			   RK_RGA3_ALPHA_OPPOSITE_INVERSE);

	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4],
			expected_top_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_CTRL_OFFSET / 4],
			expected_bottom_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4],
			expected_top_alpha);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4],
			expected_bottom_alpha);
}

static void rk_rga3_display_rgb565_rotate_kunit(struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		/* 128 wide: at/above RGA3's declared 68-pixel minimum window. */
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGB_565,
					128, 32),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_565,
					128, 32),
		.rotate_mode = 1,
		.cosa = -65536,
		.core = BIT(0),
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 rd_ctrl;
	u32 wr_ctrl;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	rd_ctrl = cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4];
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_ENABLE);
	KUNIT_EXPECT_EQ(test, rd_ctrl & RK_RGA3_WIN0_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_PIC_FORMAT, 0x4));
	KUNIT_EXPECT_EQ(test, rd_ctrl & RK_RGA3_WIN0_RD_FORMAT,
			FIELD_PREP(RK_RGA3_WIN0_RD_FORMAT, 2));
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_PIX_SWAP);
	KUNIT_EXPECT_FALSE(test, rd_ctrl & RK_RGA3_WIN0_ROT);
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_XMIRROR);
	KUNIT_EXPECT_TRUE(test, rd_ctrl & RK_RGA3_WIN0_YMIRROR);
	KUNIT_EXPECT_FALSE(test, rd_ctrl & RK_RGA3_WIN0_Y2R_EN);
	KUNIT_EXPECT_FALSE(test, rd_ctrl & RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_VIR_STRIDE_OFFSET / 4],
			64U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			128U | (32U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			128U | (32U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			128U | (32U << 16));

	wr_ctrl = cmd[RK_RGA3_WR_CTRL_OFFSET / 4];
	KUNIT_EXPECT_EQ(test, wr_ctrl & RK_RGA3_WR_PIC_FORMAT,
			FIELD_PREP(RK_RGA3_WR_PIC_FORMAT, 0x4));
	KUNIT_EXPECT_EQ(test, wr_ctrl & RK_RGA3_WR_FORMAT,
			FIELD_PREP(RK_RGA3_WR_FORMAT, 2));
	KUNIT_EXPECT_TRUE(test, wr_ctrl & RK_RGA3_WR_PIX_SWAP);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4],
			64U);
}

static void rk_rga3_librga_blend_modes_kunit(struct kunit *test)
{
	static const struct {
		u8 mode;
		u32 top_factor;
		u32 bottom_factor;
	} modes[] = {
		{
			RK_RGA_ALPHA_BLEND_SRC,
			RK_RGA3_ALPHA_ONE,
			RK_RGA3_ALPHA_ZERO,
		}, {
			RK_RGA_ALPHA_BLEND_DST,
			RK_RGA3_ALPHA_ZERO,
			RK_RGA3_ALPHA_ONE,
		}, {
			RK_RGA_ALPHA_BLEND_SRC_OVER,
			RK_RGA3_ALPHA_ONE,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
		}, {
			RK_RGA_ALPHA_BLEND_DST_OVER,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
			RK_RGA3_ALPHA_ONE,
		}, {
			RK_RGA_ALPHA_BLEND_SRC_IN,
			RK_RGA3_ALPHA_OPPOSITE,
			RK_RGA3_ALPHA_ZERO,
		}, {
			RK_RGA_ALPHA_BLEND_DST_IN,
			RK_RGA3_ALPHA_ZERO,
			RK_RGA3_ALPHA_OPPOSITE,
		}, {
			RK_RGA_ALPHA_BLEND_SRC_OUT,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
			RK_RGA3_ALPHA_ZERO,
		}, {
			RK_RGA_ALPHA_BLEND_DST_OUT,
			RK_RGA3_ALPHA_ZERO,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
		}, {
			RK_RGA_ALPHA_BLEND_SRC_ATOP,
			RK_RGA3_ALPHA_OPPOSITE,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
		}, {
			RK_RGA_ALPHA_BLEND_DST_ATOP,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
			RK_RGA3_ALPHA_OPPOSITE,
		}, {
			RK_RGA_ALPHA_BLEND_XOR,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
			RK_RGA3_ALPHA_OPPOSITE_INVERSE,
		}, {
			RK_RGA_ALPHA_BLEND_CLEAR,
			RK_RGA3_ALPHA_ZERO,
			RK_RGA3_ALPHA_ZERO,
		},
	};
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	unsigned int i;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    1280, 720);
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 0;

	for (i = 0; i < ARRAY_SIZE(modes); i++) {
		task.PD_mode = modes[i].mode;

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

		KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_OVLP_TOP_CTRL_OFFSET / 4] &
				RK_RGA3_ALPHA_FACTOR,
				FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
					   modes[i].top_factor));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_OVLP_BOT_CTRL_OFFSET / 4] &
				RK_RGA3_ALPHA_FACTOR,
				FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
					   modes[i].bottom_factor));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_OVLP_TOP_ALPHA_OFFSET / 4] &
				RK_RGA3_ALPHA_FACTOR,
				FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
					   modes[i].top_factor));
		KUNIT_EXPECT_EQ(test,
				cmd[RK_RGA3_OVLP_BOT_ALPHA_OFFSET / 4] &
				RK_RGA3_ALPHA_FACTOR,
				FIELD_PREP(RK_RGA3_ALPHA_FACTOR,
					   modes[i].bottom_factor));
	}

	task.PD_mode = RK_RGA_ALPHA_BLEND_CLEAR + 1;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static void rk_rga3_alpha_yuv10_overlay_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					  RK_RGA_FORMAT_YCBCR_420_SP_10B);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 3);
	u32 *cmd = rk_rga_kunit_cmd(job);

	rk_rga_kunit_img_10b_stride(&task.src);
	rk_rga_kunit_img_10b_stride(&task.dst);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
				    task.dst.act_w, task.dst.act_h);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_DST_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.yuv2rgb_mode = 1 | (2 << 2);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			   RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	task.dst.rd_mode = RK_RGA_FBC_MODE;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_R2Y_EN);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			RK_RGA3_WR_MODE, FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4],
			1280U >> 1);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr +
				      ((1280U >> 2) * 720U) / 4));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 0) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	task.dst.rd_mode = RK_RGA_RASTER_MODE;
	rk_rga_kunit_img_10b_stride(&task.dst); /* raster again: bytes */
	memset(&task.pat, 0, sizeof(task.pat));
	task.bsfilter_flag = 0;
	job->import_count = 2;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_FIELD | RK_RGA3_OVLP_TOP_ALPHA_EN);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			   RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    1280, 720);
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_YCBCR_420_SP,
				    1280, 720);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			   RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			  RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_YUV10_COMPACT);
}

static void rk_rga3_colorkey_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 expected_ctrl;
	u32 expected_min;
	u32 expected_max;

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    320, 240);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_BGRA_8888,
				    320, 240);
	task.yuv2rgb_mode = 0;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.alpha_rop_mode = 0x11;
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC;
	task.src_trans_mode = 0x1e;
	task.color_key_min = 0x00112233;
	task.color_key_max = 0x00445566;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);

	expected_ctrl = FIELD_PREP(RK_RGA3_OVLP_MODE, 1) |
			RK_RGA3_OVLP_TOP_ALPHA_EN |
			FIELD_PREP(RK_RGA3_OVLP_TOP_KEY_EN, 1);
	expected_min = (0x33 << 22) | (0x22 << 2) | (0x11 << 12);
	expected_max = (0x66 << 22) | (0x55 << 2) | (0x44 << 12);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			expected_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_KEY_MIN_OFFSET / 4],
			expected_min);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_KEY_MAX_OFFSET / 4],
			expected_max);

	task.src_trans_mode = 0x1f;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_CTRL_OFFSET / 4],
			expected_ctrl);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_KEY_MIN_OFFSET / 4],
			expected_min);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_TOP_KEY_MAX_OFFSET / 4],
			expected_max);

	task.src_trans_mode = 0x1d;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

static void rk_rga3_alpha_rotate_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 3);
	u32 *cmd = rk_rga_kunit_cmd(job);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    720, 1280);
	task.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_BGRA_8888,
				    1280, 720);
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	task.rotate_mode = 1;
	task.sina = 65536;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), -EOPNOTSUPP);

	memset(&task.pat, 0, sizeof(task.pat));
	task.bsfilter_flag = 0;
	job->import_count = 2;
	/*
	 * The no-pattern A+B->B path models real librga traffic, which
	 * submits the 90-degree destination window pre-swapped; the
	 * emitted background and write windows are canvas-oriented.
	 */
	swap(task.dst.act_w, task.dst.act_h);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			1280 | (720 << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			1280 | (720 << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_DST_SIZE_OFFSET / 4],
			1280 | (720 << 16));
}

static void rk_rga3_dst_offset_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_YCBCR_420_SP);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 uv_stride_bytes;
	u32 y_stride_bytes;
	u32 afbc_header_size;

	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.dst.x_offset = 2;
	task.dst.y_offset = 4;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);

	y_stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	uv_stride_bytes = cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, y_stride_bytes, 1280);
	KUNIT_EXPECT_EQ(test, uv_stride_bytes, 1280);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	task.dst.x_offset = 1;
	task.dst.y_offset = 4;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), -EINVAL);

	task.dst.x_offset = 2;
	task.dst.y_offset = 3;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), -EINVAL);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_YCBCR_420_SP_10B);
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.dst.x_offset = 64;
	task.dst.y_offset = 8;
	task.dst.compact_mode = RK_RGA_10BIT_INCOMPACT;
	task.dst.is_10b_endian = 1;
	rk_rga_kunit_img_10b_stride(&task.dst); /* 1280 px -> 2560 bytes */

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_ENDIAN_MODE);

	/* 10-bit vir_w is the byte stride: programmed literally. */
	y_stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	uv_stride_bytes = cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, y_stride_bytes, 2560);
	KUNIT_EXPECT_EQ(test, uv_stride_bytes, 2560);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	task.dst.compact_mode = 0;
	task.dst.is_10b_endian = 0;
	task.dst.vir_w = 1600; /* 1280 compact pixels, byte stride */

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_ENDIAN_MODE);

	y_stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	uv_stride_bytes = cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, y_stride_bytes, 1600U);
	KUNIT_EXPECT_EQ(test, uv_stride_bytes, 1600U);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr));

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_RGBA_8888);
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	task.dst.x_offset = 32;
	task.dst.y_offset = 16;
	task.dst.act_w -= task.dst.x_offset;
	task.dst.act_h -= task.dst.y_offset;

	afbc_header_size = ((ALIGN((u32)task.dst.vir_w, 16) >> 2) *
			    ALIGN((u32)task.dst.vir_h, 16)) >> 2;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_RD_CTRL_OFFSET / 4] &
			RK_RGA3_WIN0_RD_MODE,
			FIELD_PREP(RK_RGA3_WIN0_RD_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_RD_CTRL_OFFSET / 4] &
			RK_RGA3_WIN0_RD_MODE, 0U);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			RK_RGA3_WR_MODE,
			FIELD_PREP(RK_RGA3_WR_MODE, 1));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			32U | (16U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(task.dst.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr + afbc_header_size));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_SRC_SIZE_OFFSET / 4],
			1920U | (1080U << 16));

	/* FBC consists of whole blocks: read by the top layer, or written. */
	task.src.rd_mode = RK_RGA_FBC_MODE;
	task.dst.vir_h = 728;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN1_SRC_SIZE_OFFSET / 4],
			1920U | (1088U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_U_BASE_OFFSET / 4],
			lower_32_bits(task.dst.uv_addr +
				      (1280U >> 2) * 736U / 4));
}

static void rk_rga3_ffmpeg_p210_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_422_SP_10B,
					  RK_RGA_FORMAT_YCBCR_422_SP_10B);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);
	u32 uv_stride_bytes;
	u32 y_stride_bytes;

	task.src.compact_mode = RK_RGA_10BIT_INCOMPACT;
	task.src.is_10b_endian = 1;
	rk_rga_kunit_img_10b_stride(&task.src); /* 1920 px -> 3840 bytes */
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.dst.x_offset = 32;
	task.dst.y_offset = 7;
	task.dst.compact_mode = RK_RGA_10BIT_INCOMPACT;
	task.dst.is_10b_endian = 1;
	rk_rga_kunit_img_10b_stride(&task.dst); /* 1280 px -> 2560 bytes */

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit(job), RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_FALSE(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET) &
			   RK_RGA3_WIN0_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, rk_rga3_kunit_src_win(cmd, RK_RGA3_WIN0_RD_CTRL_OFFSET) &
			  RK_RGA3_WIN0_ENDIAN_MODE);
	KUNIT_EXPECT_FALSE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			   RK_RGA3_WR_YUV10_COMPACT);
	KUNIT_EXPECT_TRUE(test, cmd[RK_RGA3_WR_CTRL_OFFSET / 4] &
			  RK_RGA3_WR_ENDIAN_MODE);

	/* 10-bit vir_w is the byte stride: programmed literally. */
	y_stride_bytes = cmd[RK_RGA3_WR_VIR_STRIDE_OFFSET / 4] << 2;
	uv_stride_bytes = cmd[RK_RGA3_WR_PL_VIR_STRIDE_OFFSET / 4] << 2;
	KUNIT_EXPECT_EQ(test, y_stride_bytes, 2560U);
	KUNIT_EXPECT_EQ(test, uv_stride_bytes, 2560U);
	rk_rga3_kunit_expect_placed(test, cmd, &task.dst);
}

static void rk_rga3_src_crop_emit_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGB_888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 *cmd = rk_rga_kunit_cmd(job);

	task.src.act_w = 640;
	task.src.act_h = 360;
	task.src.x_offset = 128;
	task.src.y_offset = 64;
	task.dst.act_w = 320;
	task.dst.act_h = 180;

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga3_engine), 0);
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_Y_BASE_OFFSET / 4],
			lower_32_bits(task.src.yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_U_BASE_OFFSET / 4],
			lower_32_bits(task.src.uv_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_SRC_SIZE_OFFSET / 4],
			768U | (432U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_OFF_OFFSET / 4],
			128U | (64U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_ACT_SIZE_OFFSET / 4],
			640U | (360U << 16));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WIN0_DST_SIZE_OFFSET / 4],
			320U | (180U << 16));
}

static struct kunit_case rk_rga_rga3_emit_test_cases[] = {
	KUNIT_CASE(rk_rga3_librga_resize_interp_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_drm_abgr_copy_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_copy_splice_task_kunit),
	KUNIT_CASE(rk_rga3_multitask_emit_clears_stale_regs_kunit),
	KUNIT_CASE(rk_rga3_librga_translate_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_turn_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_center_rotate_emit_kunit),
	KUNIT_CASE(rk_rga3_overlap_copy_rotate_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_side_border_kunit),
	KUNIT_CASE(rk_rga3_librga_padding_kunit),
	KUNIT_CASE(rk_rga3_librga_afbc_copy_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_alpha_yuv_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_slt_alpha_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_global_alpha_emit_kunit),
	KUNIT_CASE(rk_rga3_librga_rgb_composite_emit_kunit),
	KUNIT_CASE(rk_rga3_display_partial_alpha_blend_kunit),
	KUNIT_CASE(rk_rga3_display_rgb565_rotate_kunit),
	KUNIT_CASE(rk_rga3_librga_blend_modes_kunit),
	KUNIT_CASE(rk_rga3_alpha_yuv10_overlay_emit_kunit),
	KUNIT_CASE(rk_rga3_colorkey_emit_kunit),
	KUNIT_CASE(rk_rga3_alpha_rotate_emit_kunit),
	KUNIT_CASE(rk_rga3_dst_offset_emit_kunit),
	KUNIT_CASE(rk_rga3_ffmpeg_p210_emit_kunit),
	KUNIT_CASE(rk_rga3_src_crop_emit_kunit),
	{ }
};

static struct kunit_suite rk_rga_rga3_emit_test_suite = {
	.name = "rk_rga_rewrite_rga3_emit",
	.test_cases = rk_rga_rga3_emit_test_cases,
};

kunit_test_suite(rk_rga_rga3_emit_test_suite);
