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

/* Let @job send @words zeros to, or ask for the @words from, @offset on. */
static void rk_mpp_kunit_add_span(struct kunit *test, struct rk_mpp_job *job,
				  u32 cmd, u32 offset, u32 words)
{
	struct rk_mpp_request *req = &job->reqs[job->req_cnt++].req;
	u32 *payload = kunit_kcalloc(test, words, sizeof(u32), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, payload);
	*req = (struct rk_mpp_request) {
		.cmd = cmd,
		.offset = offset,
		.size = words * sizeof(u32),
		.data = rk_mpp_kunit_user_payload(test, payload,
						  words * sizeof(u32)),
	};
	KUNIT_ASSERT_NOT_NULL(test, req->data);
	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_materialize_request(job, req, payload), 0);
}

static void rk_mpp_kunit_free_regs(void *data)
{
	struct rk_mpp_job *job = data;
	u32 i;

	rk_mpp_reg_result_release(&job->reg_result);
	for (i = 0; i < RK_MPP_MAX_REGIONS; i++)
		kfree(job->reg_image.regions[i].regs);
}

/* A job of @type on a core whose blocks are memory, as long as they must be. */
static struct rk_mpp_job *
rk_mpp_kunit_alloc_mmio_job(struct kunit *test, u32 type)
{
	const struct rk_mpp_codec *codec = rk_mpp_codec_for_type(type);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	u32 i;

	job->client_type = type;
	hw->io.count = 1;
	for (i = 0; i < codec->layout.region_count; i++) {
		void *mmio = kunit_kzalloc(test, codec->layout.regions[i].size,
					   GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, mmio);
		hw->regs[i] = (void __iomem *)mmio;
		hw->reg_size[i] = codec->layout.regions[i].size;
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rk_mpp_kunit_free_regs,
						  job), 0);

	return job;
}

/* The core can be smaller than the offsets that userspace may name. */
static void rk_mpp_job_validate_spans_kunit(struct kunit *test)
{
	struct rk_mpp_job *job;
	struct rk_mpp_hw *hw;

	job = rk_mpp_kunit_alloc_mmio_job(test, RK_MPP_DEVICE_AV1DEC);
	hw = rk_mpp_job_hw(job);
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_READ,
			      RK_MPP_AV1_CACHE_ABI_OFFSET + 0x20, 2);
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_WRITE,
			      RK_MPP_AV1_CACHE_ABI_OFFSET + 0x20, 2);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_validate_readbacks(job, &job->reg_image, hw),
			0);
	/* Nothing would start the core. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_validate_write_regs(job, &job->reg_image,
						       RK_MPP_AV1_IRQ_BASE),
			-EINVAL);
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_WRITE, 0, 2);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_validate_write_regs(job, &job->reg_image,
						       RK_MPP_AV1_IRQ_BASE),
			0);

	hw->reg_size[1] = 0x24;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_validate_readbacks(job, &job->reg_image, hw),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_validate_write_regs(job, &job->reg_image,
						       RK_MPP_AV1_IRQ_BASE),
			-EINVAL);
	hw->reg_size[1] = 0x28;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_validate_readbacks(job, &job->reg_image, hw),
			0);

	/* The counters need their four registers, wherever userspace has them. */
	job = rk_mpp_kunit_alloc_mmio_job(test, RK_MPP_DEVICE_RKVDEC);
	hw = rk_mpp_job_hw(job);
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_READ,
			      RK_MPP_RKVDEC_PERF_SEL_OFFSET, 1);
	KUNIT_EXPECT_EQ(test, job->reg_image.reg_bytes, 0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_validate_readbacks(job, &job->reg_image, hw),
			0);
	hw->reg_size[0] = RK_MPP_RKVDEC_SEL_VAL2_BASE;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_validate_readbacks(job, &job->reg_image, hw),
			-EOPNOTSUPP);
}

/* What the core shows reaches the buffer of the message that asked for it. */
static void rk_mpp_job_read_regs_kunit(struct kunit *test)
{
	struct rk_mpp_job *job;
	const u32 *perf_sel;
	u32 *mmio;
	u32 values[5];
	u32 i;

	job = rk_mpp_kunit_alloc_mmio_job(test, RK_MPP_DEVICE_RKVDEC);
	mmio = (u32 __force *)rk_mpp_job_hw(job)->regs[0];
	perf_sel = job->reg_result.rkvdec_perf_sel;
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_READ, 0x80, 2);
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_READ, 0x40, 1);
	/* Counters 7 to 11 and 20 to 23, which are shown in threes. */
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_READ,
			      RK_MPP_RKVDEC_PERF_SEL_OFFSET + 7 * sizeof(u32),
			      ARRAY_SIZE(values));
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_READ,
			      RK_MPP_RKVDEC_PERF_SEL_OFFSET + 20 * sizeof(u32),
			      4);
	KUNIT_ASSERT_EQ(test, rk_mpp_job_alloc_result(job), 0);

	mmio[0x40 / 4] = 0x11;
	mmio[0x80 / 4] = 0x22;
	mmio[0x84 / 4] = 0x33;
	mmio[RK_MPP_RKVDEC_SEL_VAL0_BASE / 4] = 0xa0;
	mmio[RK_MPP_RKVDEC_SEL_VAL1_BASE / 4] = 0xa1;
	mmio[RK_MPP_RKVDEC_SEL_VAL2_BASE / 4] = 0xa2;

	KUNIT_ASSERT_EQ(test, rk_mpp_job_read_regs(job, 0x84, 0x44), 0);
	KUNIT_ASSERT_EQ(test, rk_mpp_job_copy_readback(job), 0);

	KUNIT_ASSERT_EQ(test,
			copy_from_user(values, job->reqs[0].req.data, 8), 0UL);
	KUNIT_EXPECT_EQ(test, values[0], 0x22U);
	/* What the interrupt handler read, not what is there now. */
	KUNIT_EXPECT_EQ(test, values[1], 0x44U);
	KUNIT_ASSERT_EQ(test,
			copy_from_user(values, job->reqs[1].req.data, 4), 0UL);
	KUNIT_EXPECT_EQ(test, values[0], 0x11U);
	KUNIT_ASSERT_EQ(test,
			copy_from_user(values, job->reqs[2].req.data,
				       sizeof(values)), 0UL);
	for (i = 0; i < ARRAY_SIZE(values); i++)
		KUNIT_EXPECT_EQ(test, values[i], 0xa0 + i % 3);
	/* The last one came alone, and no counter more than asked for. */
	KUNIT_EXPECT_EQ(test, mmio[RK_MPP_RKVDEC_PERF_SEL_BASE / 4],
			(u32)RK_MPP_RKVDEC_SET_PERF_SEL(23, 0, 0));
	KUNIT_EXPECT_EQ(test, perf_sel[23], 0xa0U);
	KUNIT_EXPECT_EQ(test, perf_sel[0], 0U);
	KUNIT_EXPECT_EQ(test, perf_sel[6], 0U);
	KUNIT_EXPECT_EQ(test, perf_sel[12], 0U);
	KUNIT_EXPECT_EQ(test, perf_sel[24], 0U);
	/* The image is as it was sent. */
	KUNIT_EXPECT_EQ(test, job->reg_image.regs[0x80 / 4], 0U);
}

/* Two words are the kernel's, also when userspace sends its own. */
static void rk_mpp_job_write_regs_sent_words_kunit(struct kunit *test)
{
	const u32 dchs = RK_MPP_RKVENC_DCHS_WORD * sizeof(u32);
	struct rk_mpp_job *job;
	struct rk_mpp_hw *hw;
	u32 start_value;

	job = rk_mpp_kunit_alloc_mmio_job(test, RK_MPP_DEVICE_RKVENC);
	hw = rk_mpp_job_hw(job);
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_WRITE,
			      RK_MPP_RKVENC_START_BASE, 1);
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_WRITE, dchs, 2);
	job->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD] = RK_MPP_RKVENC_DCHS_RXE;
	job->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD + 1] = 0x77;

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, &job->reg_image,
					      RK_MPP_RKVENC_START_BASE,
					      &start_value), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVENC_DCHS_WORD),
			(u32)RK_MPP_RKVENC_DCHS_RXE);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVENC_DCHS_WORD + 1),
			0x77U);

	job->rkvenc2.dchs_value = RK_MPP_RKVENC_DCHS_TXE;
	job->rkvenc2.dchs_override_valid = true;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, &job->reg_image,
					      RK_MPP_RKVENC_START_BASE,
					      &start_value), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVENC_DCHS_WORD),
			(u32)RK_MPP_RKVENC_DCHS_TXE);

	/* mpp_av1_afbc.c fills this block, not the job. */
	job = rk_mpp_kunit_alloc_mmio_job(test, RK_MPP_DEVICE_AV1DEC);
	hw = rk_mpp_job_hw(job);
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_WRITE,
			      RK_MPP_AV1_IRQ_BASE, 1);
	rk_mpp_kunit_add_span(test, job, MPP_CMD_SET_REG_WRITE,
			      RK_MPP_AV1_AFBC_ABI_OFFSET, 2);
	job->reg_image.regions[RK_MPP_AV1_AFBC_REGION].regs[1] = 0x80001000;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, &job->reg_image,
					      RK_MPP_AV1_IRQ_BASE,
					      &start_value), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, RK_MPP_AV1_AFBC_REGION, 1), 0U);
}

static struct kunit_case rk_mpp_regio_test_cases[] = {
	KUNIT_CASE(rk_mpp_job_alloc_result_kunit),
	KUNIT_CASE(rk_mpp_job_write_regs_owned_words_kunit),
	KUNIT_CASE(rk_mpp_job_write_regs_sent_words_kunit),
	KUNIT_CASE(rk_mpp_job_validate_spans_kunit),
	KUNIT_CASE(rk_mpp_job_read_regs_kunit),
	{}
};

static struct kunit_suite rk_mpp_regio_test_suite = {
	.name = "rk_mpp_rewrite_regio",
	.test_cases = rk_mpp_regio_test_cases,
};

kunit_test_suite(rk_mpp_regio_test_suite);
