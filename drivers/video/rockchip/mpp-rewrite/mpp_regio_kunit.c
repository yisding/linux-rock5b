// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_regio.c. */

#include "mpp.h"
#include "mpp_av1_regs.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_image.h"
#include "mpp_job.h"
#include "mpp_regio.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2_regs.h"

static u32 rk_mpp_kunit_hw_word(const struct rk_mpp_hw *hw, u32 region,
				u32 word)
{
	return readl(hw->regs[region] + word * sizeof(u32));
}

/* Let message @i of @job write the word at @offset, and make it the last. */
static void rk_mpp_kunit_set_write(struct kunit *test, struct rk_mpp_job *job,
				   u32 i, u32 offset)
{
	struct rk_mpp_span *span = &job->reg_image.writes[i];
	struct rk_mpp_request *req = &job->reqs[i].req;

	req->cmd = MPP_CMD_SET_REG_WRITE;
	req->offset = offset;
	req->size = sizeof(u32);
	span->req = req;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_find_regs(job, offset, sizeof(u32),
					     &span->region, &span->offset), 0);
	job->reg_image.write_count = i + 1;
	job->req_cnt = i + 1;
}

/*
 * A register file that still holds another job's values must not leak them
 * into the words the kernel validated: whatever the write spans leave out is
 * programmed from the image instead.
 */
static void rk_mpp_job_write_regs_owned_words_kunit(struct kunit *test)
{
	const u32 mmio_words = RK_MPP_RKVENC2_MIN_REG_SIZE / sizeof(u32);
	const u32 cache_words = RK_MPP_AV1_CACHE_MIN_REG_SIZE / sizeof(u32);
	const u32 image_words = 512;
	const u32 stale = 0xdeadbeef;
	const struct rk_mpp_trans_table *table;
	struct rk_mpp_reg_image *image;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	u32 *cache_image;
	u32 *cache_mmio;
	u32 *regs;
	u32 *mmio;
	u32 start_value = 0;
	u32 i;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	mmio = kunit_kcalloc(test, mmio_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mmio);
	cache_mmio = kunit_kcalloc(test, cache_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cache_mmio);
	regs = kunit_kcalloc(test, image_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	cache_image = kunit_kcalloc(test, cache_words, sizeof(u32),
				    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cache_image);

	image = &job->reg_image;
	image->regs = regs;
	hw->regs[0] = (void __iomem *)mmio;
	hw->io.count = 1;

	/* RKVDEC2: only the start word is sent, and the image ends there. */
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	hw->reg_size[0] = RK_MPP_RKVDEC2_MIN_REG_SIZE;
	memset32(mmio, stale, mmio_words);
	image->reg_words = RK_MPP_RKVDEC_START_BASE / sizeof(u32) + 1;
	image->reg_bytes = image->reg_words * sizeof(u32);
	regs[RK_MPP_RKVDEC_START_BASE / sizeof(u32)] = RK_MPP_RKVDEC_START_EN;
	rk_mpp_kunit_set_write(test, job, 0, RK_MPP_RKVDEC_START_BASE);

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image,
					      RK_MPP_RKVDEC_START_BASE,
					      &start_value), 0);
	KUNIT_EXPECT_EQ(test, start_value, (u32)RK_MPP_RKVDEC_START_EN);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVDEC_START_BASE /
					     sizeof(u32)), stale);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVDEC_REG_FMT), 0U);
	table = &rk_mpp_rkvdec2_codec.tables[RK_MPP_RKVDEC_FMT_H265D];
	for (i = 0; i < table->count; i++)
		KUNIT_EXPECT_EQ(test,
				rk_mpp_kunit_hw_word(hw, 0, table->regs[i]),
				0U);
	/* Neither a VP9-only address word nor a plain parameter is scrubbed. */
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 160), stale);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 64), stale);

	/*
	 * RKVDEC2: the selector, a validated address and a custom-table word
	 * sit in the image but outside every span; one address is sent.
	 */
	memset32(mmio, stale, mmio_words);
	image->reg_words = 200;
	image->reg_bytes = image->reg_words * sizeof(u32);
	regs[RK_MPP_RKVDEC_REG_FMT] = RK_MPP_RKVDEC_FMT_VP9D;
	regs[64] = 0x80002000;
	regs[160] = 0x80000004;
	regs[164] = 0x80001000;
	job->trans_table[0] = 64;
	job->trans_count = 1;
	rk_mpp_kunit_set_write(test, job, 1, 164 * sizeof(u32));

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image,
					      RK_MPP_RKVDEC_START_BASE,
					      &start_value), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVDEC_REG_FMT),
			(u32)RK_MPP_RKVDEC_FMT_VP9D);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 64), 0x80002000U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 160), 0x80000004U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 162), 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 164), 0x80001000U);
	/* 161 and 173 are address words of the other codecs only. */
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 161), stale);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 173), stale);

	/* RKVENC2: the handshake word takes the kernel's patched value. */
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->trans_count = 0;
	rk_mpp_kunit_set_write(test, job, 0, RK_MPP_RKVENC_START_BASE);
	hw->reg_size[0] = RK_MPP_RKVENC2_MIN_REG_SIZE;
	memset32(mmio, stale, mmio_words);
	memset(regs, 0, image_words * sizeof(u32));
	image->reg_words = RK_MPP_RKVENC_DCHS_WORD + 1;
	image->reg_bytes = image->reg_words * sizeof(u32);
	regs[RK_MPP_RKVENC_START_BASE / sizeof(u32)] = 0x101;
	regs[RK_MPP_RKVENC_PIC_BASE_WORDS + 3] = 0x80003000;
	regs[RK_MPP_RKVENC_FMT_WORD] = RK_MPP_RKVENC_ENC_PIC_STND;
	regs[RK_MPP_RKVENC_DCHS_WORD] = RK_MPP_RKVENC_DCHS_RXE;
	job->rkvenc2.dchs_value = RK_MPP_RKVENC_DCHS_TXE;
	job->rkvenc2.dchs_override_valid = true;

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image,
					      RK_MPP_RKVENC_START_BASE,
					      &start_value), 0);
	KUNIT_EXPECT_EQ(test, start_value, 0x101U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVENC_FMT_WORD),
			(u32)RK_MPP_RKVENC_ENC_PIC_STND);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVENC_DCHS_WORD),
			(u32)RK_MPP_RKVENC_DCHS_TXE);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_PIC_BASE_WORDS + 3),
			0x80003000U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_PIC_BASE_WORDS + 23),
			0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_PIC_BASE_WORDS + 24),
			stale);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_OSD_BASE_WORDS + 20),
			0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_OSD_BASE_WORDS + 19),
			stale);
	job->rkvenc2.dchs_override_valid = false;

	/* AV1: a block no span programs is left alone altogether. */
	job->client_type = RK_MPP_DEVICE_AV1DEC;
	rk_mpp_kunit_set_write(test, job, 0, RK_MPP_AV1_IRQ_BASE);
	hw->reg_size[0] = RK_MPP_AV1_VCD_MIN_REG_SIZE;
	hw->regs[1] = (void __iomem *)cache_mmio;
	hw->reg_size[1] = RK_MPP_AV1_CACHE_MIN_REG_SIZE;
	memset32(mmio, stale, mmio_words);
	memset32(cache_mmio, stale, cache_words);
	memset(regs, 0, image_words * sizeof(u32));
	image->reg_words = image_words;
	image->reg_bytes = image->reg_words * sizeof(u32);
	regs[RK_MPP_AV1_IRQ_BASE / sizeof(u32)] = 0x1;
	regs[505] = 0x80004000;
	image->regions[1].regs = cache_image;
	image->regions[1].reg_words = cache_words;
	image->regions[1].reg_bytes = cache_words * sizeof(u32);
	cache_image[8] = 0x1;

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image, RK_MPP_AV1_IRQ_BASE,
					      &start_value), 0);
	KUNIT_EXPECT_EQ(test, start_value, 0x1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 505), 0x80004000U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 507), 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 506), stale);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 13), stale);
	/* A stale tile mode must not outlive the image's "no AFBC". */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_PP_CONFIG_WORD),
			0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_DIMENSIONS_WORD),
			stale);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_PADDING_WORD),
			stale);

	/*
	 * Once the job programs the cache block, its addresses follow.  The
	 * image now selects AFBC too, so the words that size it follow.
	 */
	rk_mpp_kunit_set_write(test, job, 1, RK_MPP_AV1_CACHE_ABI_OFFSET +
			       RK_MPP_AV1_CACHE_STATUS0);
	regs[RK_MPP_AV1_PP_CONFIG_WORD] = RK_MPP_AV1_PP_TILE_16X16;
	regs[RK_MPP_AV1_DIMENSIONS_WORD] = (240U << 19) | (135U << 6);
	regs[RK_MPP_AV1_PADDING_WORD] = 8U << 20;

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image, RK_MPP_AV1_IRQ_BASE,
					      &start_value), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 8), 0x1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 13), 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 147), 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 14), stale);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_PP_CONFIG_WORD),
			(u32)RK_MPP_AV1_PP_TILE_16X16);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_DIMENSIONS_WORD),
			(240U << 19) | (135U << 6));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_BIT_DEPTH_WORD),
			0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_PADDING_WORD),
			8U << 20);
}

/* Readback goes to a copy: a retry programs the core from the image again. */
static void rk_mpp_job_alloc_result_kunit(struct kunit *test)
{
	static const u32 values[] = { 0, 0x5a5aa5a5 };
	static const struct rk_mpp_request req = {
		.cmd = MPP_CMD_SET_REG_WRITE,
		.size = sizeof(values),
	};
	struct rk_mpp_job *job;

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	job->client_type = RK_MPP_DEVICE_RKVENC;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_materialize_request(job, &req, values), 0);

	KUNIT_ASSERT_EQ(test, rk_mpp_job_alloc_result(job), 0);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_result.regions[0].regs);
	KUNIT_EXPECT_EQ(test, job->reg_result.regions[0].regs[1], 0x5a5aa5a5U);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_store_result_word(job, 4, 0x1234), 0);
	KUNIT_EXPECT_EQ(test, job->reg_result.regions[0].regs[1], 0x1234U);
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[1], 0x5a5aa5a5U);

	rk_mpp_reg_result_release(&job->reg_result);
	kfree(job->reg_image.regs);
}

static struct kunit_case rk_mpp_regio_test_cases[] = {
	KUNIT_CASE(rk_mpp_job_alloc_result_kunit),
	KUNIT_CASE(rk_mpp_job_write_regs_owned_words_kunit),
	{}
};

static struct kunit_suite rk_mpp_regio_test_suite = {
	.name = "rk_mpp_rewrite_regio",
	.test_cases = rk_mpp_regio_test_cases,
};

kunit_test_suite(rk_mpp_regio_test_suite);
