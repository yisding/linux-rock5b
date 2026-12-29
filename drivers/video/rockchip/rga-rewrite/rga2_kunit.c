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

static struct kunit_case rk_rga_rga2_test_cases[] = {
	KUNIT_CASE(rk_rga2_pre_intr_kunit),
	KUNIT_CASE(rk_rga2_line_irq_ack_kunit),
	{ }
};

static struct kunit_suite rk_rga_rga2_test_suite = {
	.name = "rk_rga_rewrite_rga2",
	.test_cases = rk_rga_rga2_test_cases,
};

kunit_test_suite(rk_rga_rga2_test_suite);
