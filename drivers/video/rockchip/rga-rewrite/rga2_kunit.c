// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga2_line_irq_ack_kunit(struct kunit *test)
{
	const u32 enables = RK_RGA2_INT_ENABLE_MASK | RK_RGA2_INT_LINE_RD_EN |
			    RK_RGA2_INT_LINE_WR_EN;
	const u32 line_clear = RK_RGA2_INT_LINE_RD_CLEAR |
			       RK_RGA2_INT_LINE_WR_CLEAR;
	const u32 flags = RK_RGA2_INT_DONE_MASK | RK_RGA2_INT_ERROR_MASK |
			  RK_RGA2_INT_LINE_MASK;

	/* A line-only acknowledge keeps the enables and strobes line clears. */
	KUNIT_EXPECT_EQ(test,
			rk_rga2_line_irq_ack(enables | RK_RGA2_INT_LINE_MASK),
			enables | line_clear);
	/*
	 * A completion or error that latched after the handler's snapshot is
	 * neither written back nor acknowledged, whatever the register reads.
	 */
	KUNIT_EXPECT_EQ(test, rk_rga2_line_irq_ack(enables | flags),
			enables | line_clear);
	KUNIT_EXPECT_EQ(test,
			rk_rga2_line_irq_ack(enables | flags |
					     RK_RGA2_INT_CLEAR_MASK),
			enables | line_clear);
	KUNIT_EXPECT_EQ(test,
			rk_rga2_line_irq_ack(U32_MAX) &
			(RK_RGA2_INT_CLEAR_MASK | flags), line_clear);
	KUNIT_EXPECT_EQ(test, rk_rga2_line_irq_ack(0), line_clear);
}

static void rk_rga2_pre_intr_kunit(struct kunit *test)
{
	struct rga_req task = rk_rga_fill_task(BIT(2));
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 1);
	struct rga_pre_intr_info intr = {
		.enable = 1,
		.read_intr_en = 1,
		.write_intr_en = 1,
		.read_hold_en = 1,
		.read_threshold = 0x0345,
		.write_start = 0x1234,
		.write_step = 0x1456,
	};

	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_read_line(&intr),
			FIELD_PREP(RK_RGA2_LINE_RD_THRESHOLD,
				   intr.read_threshold));
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_write_line(&intr),
			FIELD_PREP(RK_RGA2_LINE_WR_START,
				   intr.write_start) |
			FIELD_PREP(RK_RGA2_LINE_WR_STEP, intr.write_step));
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_int_enable(&intr),
			RK_RGA2_INT_LINE_RD_EN | RK_RGA2_INT_LINE_WR_EN);
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_sys_ctrl(&intr),
			RK_RGA2_SYS_CTRL_HOLD_MODE_EN);

	intr.enable = 0;
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_read_line(&intr), 0U);
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_write_line(&intr), 0U);
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_int_enable(&intr), 0U);
	KUNIT_EXPECT_EQ(test, rk_rga2_pre_intr_sys_ctrl(&intr), 0U);

	intr.enable = 1;
	task.pre_intr_info = intr;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_RGBA_8888);
	task.core = BIT(2);
	task.pre_intr_info = intr;
	job->import_count = 2;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_emit_on(job, &rk_rga2_engine), 0);
}

/* The colour matrix is not among the command words: registers hold it. */
static void rk_rga2_full_csc_registers_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_run *run = rk_rga_kunit_run(test, NULL);
	u32 *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	struct rga_req *req = &run->plan.req;
	u32 matrix[] = {
		0x10eb0001, 0x20f0fffe, 0x0003, 16368,
		0xfffc, 0x0005, 0xfffa, 130944,
		0x0007, 0xfff8, 0x0009, -16,
	};

	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs = (void __iomem *)regs;
	req->full_csc = (struct rga_full_csc) {
		.flag = RK_RGA_FULL_CSC_ENABLE,
		.coe_y = { .r_v = 1, .g_y = -2, .b_u = 3, .off = 16368 },
		.coe_u = { .r_v = -4, .g_y = 5, .b_u = -6, .off = 130944 },
		.coe_v = { .r_v = 7, .g_y = -8, .b_u = 9, .off = -16 },
	};
	req->full_csc_clip = (struct rga_csc_clip) {
		.y = { .min = 0x10, .max = 0xeb },
		.uv = { .min = 0x20, .max = 0xf0 },
	};
	req->feature.full_csc_clip_en = 1;
	rk_rga2_engine.start(hw, run);
	KUNIT_EXPECT_MEMEQ(test, &regs[RK_RGA2_DST_CSC_OFFSET / 4], matrix,
			   sizeof(matrix));

	/* Without limits everything from 0 to 255 is let through. */
	req->feature.full_csc_clip_en = 0;
	matrix[0] = 0x00ff0001;
	matrix[1] = 0x00fffffe;
	rk_rga2_engine.start(hw, run);
	KUNIT_EXPECT_MEMEQ(test, &regs[RK_RGA2_DST_CSC_OFFSET / 4], matrix,
			   sizeof(matrix));
}

static struct kunit_case rk_rga_rga2_test_cases[] = {
	KUNIT_CASE(rk_rga2_full_csc_registers_kunit),
	KUNIT_CASE(rk_rga2_pre_intr_kunit),
	KUNIT_CASE(rk_rga2_line_irq_ack_kunit),
	{ }
};

static struct kunit_suite rk_rga_rga2_test_suite = {
	.name = "rk_rga_rewrite_rga2",
	.test_cases = rk_rga_rga2_test_cases,
};

kunit_test_suite(rk_rga_rga2_test_suite);
