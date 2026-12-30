// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_rkvenc2.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_poll.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_regs.h"

static void rk_mpp_rkvenc_slice_mode_kunit(struct kunit *test)
{
	u32 regs[RK_MPP_RKVENC_SLI_SPLIT_WORD + 1] = {};
	struct rk_mpp_session *session;
	struct rk_mpp_job *job;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	session->client_type = RK_MPP_DEVICE_RKVENC;
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	job->session = session;
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->reg_image.regs = regs;
	job->reg_image.reg_words = ARRAY_SIZE(regs);

	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_mode(job));

	regs[RK_MPP_RKVENC_ENC_PIC_WORD] = RK_MPP_RKVENC_ENC_PIC_SLEN_FIFO;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_mode(job));

	regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] = RK_MPP_RKVENC_SLI_SPLIT_EN;
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_mode(job));

	job->client_type = RK_MPP_DEVICE_RKVDEC;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_mode(job));

	/*
	 * VEPU580 H.264 slice-flush erratum: the flush bit is cleared only
	 * when an external line buffer is programmed and the stream is H.264.
	 */
	job->client_type = RK_MPP_DEVICE_RKVENC;
	regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] = RK_MPP_RKVENC_SLI_SPLIT_EN |
					     RK_MPP_RKVENC_SLI_SPLIT_FLUSH;

	/* No external line buffer: the register image is left untouched. */
	regs[RK_MPP_RKVENC_EXT_LINE_BUF_WORD] = 0;
	rk_mpp_job_rkvenc_fixup_slice_flush(job);
	KUNIT_EXPECT_TRUE(test, regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &
			  RK_MPP_RKVENC_SLI_SPLIT_FLUSH);

	/* H.265 with an external line buffer is also untouched. */
	regs[RK_MPP_RKVENC_EXT_LINE_BUF_WORD] = 0x12340000;
	regs[RK_MPP_RKVENC_ENC_PIC_WORD] |= RK_MPP_RKVENC_ENC_PIC_STND;
	rk_mpp_job_rkvenc_fixup_slice_flush(job);
	KUNIT_EXPECT_TRUE(test, regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &
			  RK_MPP_RKVENC_SLI_SPLIT_FLUSH);

	/* H.264 with an external line buffer loses the flush bit. */
	regs[RK_MPP_RKVENC_ENC_PIC_WORD] &= ~RK_MPP_RKVENC_ENC_PIC_STND;
	rk_mpp_job_rkvenc_fixup_slice_flush(job);
	KUNIT_EXPECT_FALSE(test, regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &
			   RK_MPP_RKVENC_SLI_SPLIT_FLUSH);
	KUNIT_EXPECT_TRUE(test, regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &
			  RK_MPP_RKVENC_SLI_SPLIT_EN);
}

static void rk_mpp_rkvenc_slice_fifo_kunit(struct kunit *test)
{
	struct rk_mpp_job *full_job;
	struct rk_mpp_job *last_job;
	struct rk_mpp_hw *hw;
	u32 *regs;
	u32 value = 0;
	int i;

	full_job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	last_job = rk_mpp_kunit_alloc_job(test, NULL, NULL);

	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_ready(last_job));
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_done(last_job));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_take_rkvenc_slice(last_job, &value, false),
			-EAGAIN);

	rk_mpp_job_push_rkvenc_slice(last_job,
				     RK_MPP_RKVENC_SLICE_LAST | 0x1234);

	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_ready(last_job));
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_done(last_job));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_take_rkvenc_slice(last_job, &value, false), 0);
	KUNIT_EXPECT_EQ(test, value, RK_MPP_RKVENC_SLICE_LAST | 0x1234);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_ready(last_job));
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_done(last_job));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_take_rkvenc_slice(last_job, &value, false),
			-ENODATA);

	/* Three records too many: the last slot stays free for the final one. */
	for (i = 0; i < RK_MPP_RKVENC_MAX_SLICE_FIFO + 2; i++)
		rk_mpp_job_push_rkvenc_slice(full_job, 0x100 + i);

	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_ready(full_job));
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_done(full_job));

	rk_mpp_job_push_rkvenc_slice(full_job, RK_MPP_RKVENC_SLICE_LAST | 5);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_done(full_job));
	/* A frame has one final record. */
	rk_mpp_job_push_rkvenc_slice(full_job, RK_MPP_RKVENC_SLICE_LAST);

	for (i = 0; i < RK_MPP_RKVENC_MAX_SLICE_FIFO - 1; i++) {
		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_take_rkvenc_slice(full_job, &value, false),
				0);
		KUNIT_EXPECT_EQ(test, value, 0x100U + i);
	}
	/* The final record carries the bytes of the three that did not fit. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_take_rkvenc_slice(full_job, &value, false), 0);
	KUNIT_EXPECT_EQ(test, value,
			RK_MPP_RKVENC_SLICE_LAST |
			(3 * (0x100U + RK_MPP_RKVENC_MAX_SLICE_FIFO) + 5));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_take_rkvenc_slice(full_job, &value, false),
			-ENODATA);

	/* A frame that ends in an error still ends its slice stream. */
	hw = rk_mpp_kunit_alloc_hw(test, false);
	regs = kunit_kzalloc(test, RK_MPP_RKVENC_SLICE_LEN_BASE + sizeof(u32),
			     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = RK_MPP_RKVENC_SLICE_LEN_BASE + sizeof(u32);
	last_job->rkvenc2.slice_mode = true;
	last_job->rkvenc2.slice_done = false;
	value = RK_MPP_RKVENC_INT_SLICE_DONE;
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvenc2_read_slice_len(hw, last_job,
							       &value));
	value = RK_MPP_RKVENC_INT_WATCHDOG;
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvenc2_read_slice_len(hw, last_job,
							      &value));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_take_rkvenc_slice(last_job, &value, false), 0);
	KUNIT_EXPECT_EQ(test, value, RK_MPP_RKVENC_SLICE_LAST);
}

static void rk_mpp_rkvenc_bs_overflow_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_advance_bs_write(0x1100, 0x2000,
							0x1000),
			0x1180U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_advance_bs_write(0x1f80, 0x2000,
							0x1000),
			0x1000U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_advance_bs_write(U32_MAX - 63,
						   U32_MAX, 0x1000),
			0x1000U);
}

/* An error needs a reset.  Without one, a status that came late is dropped. */
static void rk_mpp_rkvenc2_collect_kunit(struct kunit *test)
{
	static const struct {
		u32 status;
		bool stop;
	} cases[] = {
		{ RK_MPP_RKVENC_INT_DONE, false },
		{ RK_MPP_RKVENC_INT_DONE | RK_MPP_RKVENC_INT_SLICE_DONE, false },
		{ RK_MPP_RKVENC_INT_DONE | RK_MPP_RKVENC_INT_BS_OVERFLOW, true },
		{ RK_MPP_RKVENC_INT_WATCHDOG, true },
		{ BIT(9), true },
	};
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	u32 results[RK_MPP_RKVENC_INT_STA_BASE / sizeof(u32) + 1] = {};
	u32 regs[ARRAY_SIZE(results)] = {};
	u32 *clear = &regs[RK_MPP_RKVENC_INT_CLR_BASE / sizeof(u32)];
	u32 i;

	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = sizeof(regs);
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->reg_result.regions[0].regs = results;
	job->reg_result.regions[0].reg_words = ARRAY_SIZE(results);
	job->reg_result.regions[0].reg_bytes = sizeof(results);
	regs[RK_MPP_RKVENC_INT_STA_BASE / sizeof(u32)] = BIT(3);

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		bool stop = !cases[i].stop;

		*clear = 0;
		KUNIT_EXPECT_EQ(test,
				rk_mpp_rkvenc2_core.ops->collect(hw, job,
								 cases[i].status,
								 &stop), 0);
		KUNIT_EXPECT_EQ(test, stop, cases[i].stop);
		KUNIT_EXPECT_EQ(test, *clear, stop ? 0U : (u32)BIT(3));
		KUNIT_EXPECT_EQ(test,
				results[RK_MPP_RKVENC_INT_STA_BASE / sizeof(u32)],
				cases[i].status);
	}
}

/* A register set that the encoder fetches by itself has not been checked. */
static void rk_mpp_rkvenc2_link_table_kunit(struct kunit *test)
{
	static const struct {
		u32 start;
		int ret;
	} cases[] = {
		{ 0x100, 0 },		/* one frame, from the registers */
		{ 0x201, -EINVAL },	/* start with a table of one frame */
		{ 0x301, -EINVAL },	/* add a frame to the table */
	};
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	struct clk_bulk_data clk = { .id = "clk_core", .clk = (struct clk *)hw };
	struct rk_mpp_request *req = &job->reqs[0];
	u32 regs[RK_MPP_RKVENC_START_BASE / sizeof(u32) + 1] = {};
	u32 i;

	hw->power.clks = &clk;
	hw->power.num_clks = 1;
	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = sizeof(regs);
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->reg_image.regs = regs;
	job->reg_image.reg_words = ARRAY_SIZE(regs);
	job->reg_image.reg_bytes = sizeof(regs);
	req->offset = RK_MPP_RKVENC_START_BASE;
	req->size = sizeof(u32);
	job->reg_image.writes[0].req = req;
	job->reg_image.writes[0].offset = req->offset;
	job->reg_image.write_count = 1;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		regs[RK_MPP_RKVENC_START_BASE / sizeof(u32)] = cases[i].start;
		KUNIT_EXPECT_EQ(test, rk_mpp_rkvenc2_core.ops->validate(job),
				cases[i].ret);
	}
}

static void rk_mpp_rkvenc2_watchdog_threshold_kunit(struct kunit *test)
{
	u32 rsl_1920x1088 = (1920 / 8 - 1) |
			      ((1088 / 8 - 1) << 16);
	u32 rsl_1928x1088 = (1928 / 8 - 1) |
			      ((1088 / 8 - 1) << 16);
	u32 ticks_50ms = 50 * (800000000 / RK_MPP_RKVENC_WATCHDOG_SCALE_HZ);
	u32 ticks_100ms = 100 * (800000000 / RK_MPP_RKVENC_WATCHDOG_SCALE_HZ);
	u32 threshold;

	threshold = rk_mpp_rkvenc2_watchdog_threshold(0xab123456, rsl_1920x1088, 800000000);
	KUNIT_EXPECT_EQ(test, threshold, 0xab000000U | ticks_50ms);
	threshold = rk_mpp_rkvenc2_watchdog_threshold(0x00123456, rsl_1928x1088, 800000000);
	KUNIT_EXPECT_EQ(test, threshold, ticks_100ms);
	threshold = rk_mpp_rkvenc2_watchdog_threshold(0xcd000000, U32_MAX, U64_MAX);
	KUNIT_EXPECT_EQ(test, threshold, 0xcdffffffU);
}

static struct kunit_case rk_mpp_rkvenc2_test_cases[] = {
	KUNIT_CASE(rk_mpp_rkvenc_slice_mode_kunit),
	KUNIT_CASE(rk_mpp_rkvenc_slice_fifo_kunit),
	KUNIT_CASE(rk_mpp_rkvenc_bs_overflow_kunit),
	KUNIT_CASE(rk_mpp_rkvenc2_collect_kunit),
	KUNIT_CASE(rk_mpp_rkvenc2_link_table_kunit),
	KUNIT_CASE(rk_mpp_rkvenc2_watchdog_threshold_kunit),
	{}
};

static struct kunit_suite rk_mpp_rkvenc2_test_suite = {
	.name = "rk_mpp_rewrite_rkvenc2",
	.test_cases = rk_mpp_rkvenc2_test_cases,
};

kunit_test_suite(rk_mpp_rkvenc2_test_suite);
