// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_av1.c. */

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_av1_afbc.h"
#include "mpp_av1_regs.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_power.h"
#include "mpp_run.h"

static void rk_mpp_av1_afbc_config_kunit(struct kunit *test)
{
	struct rk_mpp_reg_binding binding = {
		.index = RK_MPP_AV1_AFBC_OUTPUT_WORD,
	};
	struct dma_buf dmabuf = {
		.size = SZ_8M,
	};
	struct rk_mpp_import import = {
		.dmabuf = &dmabuf,
		.iova = 0x80000000,
	};
	struct rk_mpp_av1_afbc_config *config;
	struct rk_mpp_job *job;
	u64 required_span;
	u32 *regs;
	int ret;

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	config = &job->av1.afbc;
	regs = kunit_kcalloc(test, 512, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	job->client_type = RK_MPP_DEVICE_AV1DEC;
	job->reg_image.regs = regs;
	job->reg_image.reg_words = 512;
	job->reg_image.reg_bytes = 512 * sizeof(*regs);
	job->reg_image.bindings = &binding;
	job->reg_image.binding_count = 1;
	binding.import = &import;

	regs[RK_MPP_AV1_PP_CONFIG_WORD] = RK_MPP_AV1_PP_TILE_16X16;
	regs[RK_MPP_AV1_DIMENSIONS_WORD] = (240U << 19) | (135U << 6);
	regs[RK_MPP_AV1_BIT_DEPTH_WORD] = 0;
	regs[RK_MPP_AV1_PADDING_WORD] =
		(1U << 16) | (2U << 20) | (3U << 24) | (4U << 28);
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD] = lower_32_bits(import.iova);

	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);
	KUNIT_EXPECT_TRUE(test, config->enabled);
	KUNIT_EXPECT_EQ(test, config->format, 9U);
	KUNIT_EXPECT_EQ(test, config->header_base, 0x80000000U);
	KUNIT_EXPECT_EQ(test, config->payload_base, 0x80020900U);
	KUNIT_EXPECT_EQ(test, config->input_base, 0x80000000U);
	KUNIT_EXPECT_EQ(test, config->input_stride, 1926U);
	KUNIT_EXPECT_EQ(test, config->input_size, (1084U << 15) | 1926U);

	ret = rk_mpp_av1_afbc_required_span(1926, 1084,
					    RK_MPP_AV1_AFBC_8BIT_BPP,
					    0x20900, &required_span);
	KUNIT_ASSERT_EQ(test, ret, 0);
	dmabuf.size = required_span - 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job), -ERANGE);
	dmabuf.size = required_span;
	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);

	binding.offset = 0x100;
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD] =
		lower_32_bits(import.iova + binding.offset);
	dmabuf.size = binding.offset + required_span;
	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);
	KUNIT_EXPECT_EQ(test, config->header_base, 0x80000100U);
	KUNIT_EXPECT_EQ(test, config->payload_base, 0x80020a00U);
	binding.offset = 0;
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD] = lower_32_bits(import.iova);

	regs[RK_MPP_AV1_BIT_DEPTH_WORD] = BIT(4);
	dmabuf.size = SZ_8M;
	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);
	KUNIT_EXPECT_EQ(test, config->format, 3U);
	KUNIT_EXPECT_EQ(test, config->input_stride, 3852U);
	ret = rk_mpp_av1_afbc_required_span(1926, 1084,
					    RK_MPP_AV1_AFBC_10BIT_BPP,
					    0x20900, &required_span);
	KUNIT_ASSERT_EQ(test, ret, 0);
	dmabuf.size = required_span - 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job), -ERANGE);
	dmabuf.size = required_span;
	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);

	job->reg_image.binding_count = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job), -ERANGE);
	job->reg_image.binding_count = 1;

	dmabuf.size = 0x20900;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job), -ERANGE);
	dmabuf.size = SZ_8M;

	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD]++;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job), -EINVAL);
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD]--;

	/* The register for the size has 15 bits for the width. */
	regs[RK_MPP_AV1_DIMENSIONS_WORD] = (4096U << 19) | (1U << 6);
	regs[RK_MPP_AV1_BIT_DEPTH_WORD] = 0;
	regs[RK_MPP_AV1_PADDING_WORD] = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job), -ERANGE);
	regs[RK_MPP_AV1_DIMENSIONS_WORD] = (4095U << 19) | (1U << 6);
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);

	/* Floor-before-align must remain distinguishable from DIV_ROUND_UP. */
	regs[RK_MPP_AV1_DIMENSIONS_WORD] = (4U << 19) | (1U << 6);
	regs[RK_MPP_AV1_BIT_DEPTH_WORD] = 0;
	regs[RK_MPP_AV1_PADDING_WORD] = (12U << 20) | (13U << 28);
	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);
	KUNIT_EXPECT_EQ(test, config->payload_base, 0x80000080U);

	regs[RK_MPP_AV1_PP_CONFIG_WORD] = 0;
	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);
	KUNIT_EXPECT_FALSE(test, config->enabled);

	/* Re-arm the tile bit so the truncated image below is disabled by
	 * the reg-word bounds gate alone, not by the zeroed PP config left
	 * over from the previous case.
	 */
	regs[RK_MPP_AV1_PP_CONFIG_WORD] = RK_MPP_AV1_PP_TILE_16X16;
	job->reg_image.reg_words = 320;
	job->reg_image.reg_bytes = 320 * sizeof(*regs);
	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);
	KUNIT_EXPECT_FALSE(test, config->enabled);
}

static void rk_mpp_av1_afbc_status_observation_kunit(struct kunit *test)
{
	static const struct rk_mpp_aux_irq_desc desc = {
		.handler = rk_mpp_av1_afbc_irq,
	};
	const struct rk_mpp_end end = { .reason = RK_MPP_END_IRQ };
	struct rk_mpp_aux_irq aux = { .desc = &desc };
	struct rk_mpp_service *srv;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *hw;
	void __iomem *afbc;
	void __iomem *vcd;
	void *regs;
	void *vcd_regs;
	unsigned long flags;
	u64 generation;
	bool observed;
	int ret;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	hw->av1 = kunit_kzalloc(test, sizeof(*hw->av1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw->av1);
	srv = rk_mpp_kunit_alloc_service(test);
	hw->srv = srv;

	regs = kunit_kzalloc(test, RK_MPP_AV1_AFBC_MIN_REG_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	vcd_regs = kunit_kzalloc(test, RK_MPP_AV1_IRQ_BASE + sizeof(u32),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, vcd_regs);
	afbc = (void __iomem *)regs;
	vcd = (void __iomem *)vcd_regs;
	hw->regs[0] = vcd;
	hw->reg_size[0] = RK_MPP_AV1_IRQ_BASE + sizeof(u32);
	hw->regs[RK_MPP_AV1_AFBC_REGION] = afbc;
	hw->reg_size[RK_MPP_AV1_AFBC_REGION] =
		RK_MPP_AV1_AFBC_MIN_REG_SIZE;
	hw->io.count = 1;

	writel(RK_MPP_AV1_AFBC_CONTROL_STREAMS,
	       afbc + RK_MPP_AV1_AFBC_CONTROL);
	writel(BIT(0), afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	raw_spin_lock_irqsave(&hw->irq.aux_lock, flags);
	observed = rk_mpp_av1_afbc_ack_locked(hw);
	raw_spin_unlock_irqrestore(&hw->irq.aux_lock, flags);
	KUNIT_EXPECT_TRUE(test, observed);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&srv->counters.av1_afbc_prestart_status_count), 1);
	KUNIT_EXPECT_EQ(test, hw->av1->status_generation, 0ULL);

	writel(0, afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	hw->av1->armed_generation = 5;
	hw->av1->start_ns = 1;
	writel(BIT(0), afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	raw_spin_lock_irqsave(&hw->irq.aux_lock, flags);
	observed = rk_mpp_av1_afbc_ack_locked(hw);
	raw_spin_unlock_irqrestore(&hw->irq.aux_lock, flags);
	KUNIT_EXPECT_TRUE(test, observed);
	KUNIT_EXPECT_EQ(test, hw->av1->status_generation, 5ULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.av1_afbc_before_vcd_count), 1);

	writel(0, afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	raw_spin_lock_irqsave(&hw->irq.aux_lock, flags);
	observed = rk_mpp_av1_afbc_ack_locked(hw);
	raw_spin_unlock_irqrestore(&hw->irq.aux_lock, flags);
	KUNIT_EXPECT_FALSE(test, observed);
	KUNIT_EXPECT_EQ(test, hw->av1->status_generation, 5ULL);

	hw->av1->armed_generation = 0;
	hw->av1->status_generation = 0;
	hw->av1->start_ns = 0;
	writel(0, afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	job = rk_mpp_kunit_alloc_job(test, rk_mpp_kunit_alloc_session(test, srv),
				     hw);
	generation = rk_mpp_kunit_run_job(test, hw, job);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_av1_start_afbc(hw, 0x1234);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, hw->av1->armed_generation, generation);
	KUNIT_EXPECT_EQ(test, readl(vcd + RK_MPP_AV1_IRQ_BASE), 0x1234U);

	/* Its interrupt, with the locks that the dispatcher holds. */
	aux.hw = hw;
	writel(BIT(0), afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_aux_irq(0, &aux), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.av1_afbc_irq_count), 1);
	KUNIT_EXPECT_EQ(test, hw->av1->status_generation, generation);

	/* The line is level triggered, so this goes on while the job is ended. */
	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_slot_claim(hw, &end), job);
	writel(RK_MPP_AV1_AFBC_CONTROL_STREAMS, afbc + RK_MPP_AV1_AFBC_CONTROL);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_aux_irq(0, &aux), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, readl(afbc + RK_MPP_AV1_AFBC_CONTROL),
			RK_MPP_AV1_AFBC_CONTROL_STREAMS | BIT(0));
	rk_mpp_slot_unclaim(hw, &end);
	mutex_unlock(&hw->run_lock);
	rk_mpp_kunit_drop_job(test, hw, job);

	hw->av1->armed_generation = 0;
	hw->av1->status_generation = 0;
	hw->av1->start_ns = 0;
	writel(0, vcd + RK_MPP_AV1_IRQ_BASE);
	writel(BIT(0), afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_av1_start_afbc(hw, 0x5678);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, readl(vcd + RK_MPP_AV1_IRQ_BASE), 0U);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&srv->counters.av1_afbc_stale_status_timeout_count),
			1);
}

/* An AV1 core that can start jobs. */
static struct rk_mpp_hw *rk_mpp_kunit_alloc_av1(struct kunit *test,
						struct rk_mpp_service *srv)
{
	static const u32 sizes[] = {
		RK_MPP_AV1_VCD_MIN_REG_SIZE, RK_MPP_AV1_CACHE_MIN_REG_SIZE,
		RK_MPP_AV1_AFBC_MIN_REG_SIZE,
	};
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	void *regs;
	u32 i;

	hw->srv = srv;
	hw->admit.online = true;
	rk_mpp_kunit_set_match(hw, &rk_mpp_av1_core);
	rk_mpp_kunit_add_power(test, hw, "mpp-av1");
	KUNIT_ASSERT_EQ(test, hw->ops->init(hw), 0);
	for (i = 0; i < ARRAY_SIZE(sizes); i++) {
		regs = kunit_kzalloc(test, sizes[i], GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, regs);
		hw->regs[i] = (void __iomem *)regs;
		hw->reg_size[i] = sizes[i];
	}

	return hw;
}

/* Only the interrupt for a whole frame ends a job well. */
static void rk_mpp_av1_frame_ready_kunit(struct kunit *test)
{
	static const struct {
		u32 status;
		int result;
	} cases[] = {
		{ BIT(8) | RK_MPP_AV1_INT_READY, 0 },
		{ BIT(8) | BIT(23), -EIO },	/* a tile */
		{ BIT(8) | BIT(16), -EIO },	/* an error */
		{ BIT(8) | BIT(16) | RK_MPP_AV1_INT_READY, -EIO },
	};
	const u32 start = RK_MPP_AV1_IRQ_BASE / sizeof(u32);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_av1(test, srv);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test,
				rk_mpp_kunit_alloc_session(test, srv), hw);
	struct rk_mpp_request *req = &job->reqs[0];
	u32 results[2] = {};
	u32 words[2] = {};
	u32 i;

	job->client_type = RK_MPP_DEVICE_AV1DEC;
	job->reg_image.regs = words;
	job->reg_image.reg_words = ARRAY_SIZE(words);
	job->reg_image.reg_bytes = sizeof(words);
	job->reg_result.regions[0].regs = results;
	job->reg_result.regions[0].reg_words = ARRAY_SIZE(results);
	job->reg_result.regions[0].reg_bytes = sizeof(results);
	req->offset = RK_MPP_AV1_IRQ_BASE;
	req->size = sizeof(u32);
	job->reg_image.writes[0].req = req;
	job->reg_image.writes[0].offset = req->offset;
	job->reg_image.write_count = 1;

	/* Userspace cannot ask for an interrupt in the middle of the frame. */
	words[start] = BIT(0) | RK_MPP_AV1_TILE_INT_EN;
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_start_job(hw, job), 0);
	KUNIT_EXPECT_EQ(test, readl(hw->regs[0] + RK_MPP_AV1_IRQ_BASE),
			(u32)BIT(0));
	/* Without a reason in the register it is not the frame that is over. */
	KUNIT_EXPECT_EQ(test, hw->ops->irq(hw), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, readl(hw->regs[0] + RK_MPP_AV1_IRQ_BASE),
			(u32)BIT(0));
	scoped_guard(mutex, &hw->run_lock) {
		rk_mpp_kunit_drop_job_locked(hw);
		rk_mpp_hw_power_off(hw);
	}

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		bool stop = !cases[i].result;

		KUNIT_EXPECT_EQ(test,
				hw->ops->collect(hw, job, cases[i].status, &stop),
				cases[i].result);
		KUNIT_EXPECT_EQ(test, stop, cases[i].result != 0);
		KUNIT_EXPECT_EQ(test, results[start], cases[i].status);
	}
}

/* The compressor refuses a frame, and then nobody knows what the core does. */
static void rk_mpp_av1_failed_start_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_reset_trace *trace = rk_mpp_kunit_trace_resets(test);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_av1(test, srv);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test,
				rk_mpp_kunit_alloc_session(test, srv), hw);
	struct rk_mpp_job *next = rk_mpp_kunit_alloc_job(test, job->session, hw);
	/* As if switching the group to its empty domain had just worked. */
	struct rk_mpp_dma_group group = { .isolated = true };
	const struct rk_mpp_end remove = {
		.reason = RK_MPP_END_REMOVE, .result = -ENODEV,
	};
	struct dma_buf dmabuf = { .size = SZ_8M };
	struct rk_mpp_import import = { .dmabuf = &dmabuf, .iova = 0x80000000 };
	struct rk_mpp_reg_binding binding = {
		.index = RK_MPP_AV1_AFBC_OUTPUT_WORD,
		.import = &import,
	};
	u32 *words;

	rk_mpp_kunit_add_reset(trace, hw);
	/* A status that does not go away. */
	writel(BIT(0), hw->regs[RK_MPP_AV1_AFBC_REGION] +
	       RK_MPP_AV1_AFBC_ACKNOWLEDGE);

	words = kunit_kcalloc(test, 512, sizeof(*words), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, words);
	words[RK_MPP_AV1_PP_CONFIG_WORD] = RK_MPP_AV1_PP_TILE_16X16;
	words[RK_MPP_AV1_DIMENSIONS_WORD] = (240U << 19) | (135U << 6);
	words[RK_MPP_AV1_AFBC_OUTPUT_WORD] = lower_32_bits(import.iova);
	job->client_type = RK_MPP_DEVICE_AV1DEC;
	job->reg_image.regs = words;
	job->reg_image.reg_words = 512;
	job->reg_image.reg_bytes = 512 * sizeof(*words);
	job->reg_image.bindings = &binding;
	job->reg_image.binding_count = 1;
	next->client_type = job->client_type;
	next->reg_image = job->reg_image;
	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(job), 0);
	KUNIT_ASSERT_EQ(test, rk_mpp_av1_build_afbc_config(next), 0);

	/* The IOMMU does not want new DMA, so the job never gets to the core. */
	hw->iommu.provider = RK_MPP_IOMMU_VSI;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_start_job(hw, job), -ENODEV);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_EQ(test, hw->io.count, 0U);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	hw->iommu.provider = RK_MPP_IOMMU_NONE;

	/*
	 * The core cannot be cut off from memory.  So the job is as good as
	 * started: it stays, and nobody may complete it.
	 */
	rk_mpp_hw_get(hw);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_start_job(hw, job), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));

	/* Remove tries again, and now it works. */
	hw->iommu.group = &group;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &remove), 0);
	KUNIT_EXPECT_EQ(test, job->result, -ENODEV);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	/* If it works at once, the job has just failed to start. */
	hw->admit.failed = false;
	hw->power.terminally_stopped = false;
	hw->power.terminally_drained = false;
	rk_mpp_kunit_restart_trace(trace, U32_MAX);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_start_job(hw, next), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_TRUE(test, hw->power.terminally_stopped);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, hw->io.count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&next->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 1);
	hw->iommu.group = NULL;
}

static struct kunit_case rk_mpp_av1_test_cases[] = {
	KUNIT_CASE(rk_mpp_av1_afbc_config_kunit),
	KUNIT_CASE(rk_mpp_av1_afbc_status_observation_kunit),
	KUNIT_CASE(rk_mpp_av1_frame_ready_kunit),
	KUNIT_CASE(rk_mpp_av1_failed_start_kunit),
	{}
};

static struct kunit_suite rk_mpp_av1_test_suite = {
	.name = "rk_mpp_rewrite_av1",
	.test_cases = rk_mpp_av1_test_cases,
};

kunit_test_suite(rk_mpp_av1_test_suite);
