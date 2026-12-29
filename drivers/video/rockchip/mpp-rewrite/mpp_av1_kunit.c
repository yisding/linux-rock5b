// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_av1.c. */

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_av1_afbc.h"
#include "mpp_av1_regs.h"
#include "mpp_fixtures_kunit.h"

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
	struct rk_mpp_av1_afbc_config config;
	struct rk_mpp_job *job;
	u64 required_span;
	u32 *regs;
	int ret;

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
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

	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_image, &config), 0);
	KUNIT_EXPECT_TRUE(test, config.enabled);
	KUNIT_EXPECT_EQ(test, config.format, 9U);
	KUNIT_EXPECT_EQ(test, config.header_base, 0x80000000U);
	KUNIT_EXPECT_EQ(test, config.payload_base, 0x80020900U);
	KUNIT_EXPECT_EQ(test, config.input_base, 0x80000000U);
	KUNIT_EXPECT_EQ(test, config.input_stride, 1926U);
	KUNIT_EXPECT_EQ(test, config.input_size, (1084U << 15) | 1926U);

	ret = rk_mpp_av1_afbc_required_span(1926, 1084,
					    RK_MPP_AV1_AFBC_8BIT_BPP,
					    0x20900, &required_span);
	KUNIT_ASSERT_EQ(test, ret, 0);
	dmabuf.size = required_span - 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_image, &config),
			-ERANGE);
	dmabuf.size = required_span;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_image, &config), 0);

	binding.offset = 0x100;
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD] =
		lower_32_bits(import.iova + binding.offset);
	dmabuf.size = binding.offset + required_span;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_image, &config), 0);
	KUNIT_EXPECT_EQ(test, config.header_base, 0x80000100U);
	KUNIT_EXPECT_EQ(test, config.payload_base, 0x80020a00U);
	binding.offset = 0;
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD] = lower_32_bits(import.iova);

	regs[RK_MPP_AV1_BIT_DEPTH_WORD] = BIT(4);
	dmabuf.size = SZ_8M;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_image, &config), 0);
	KUNIT_EXPECT_EQ(test, config.format, 3U);
	KUNIT_EXPECT_EQ(test, config.input_stride, 3852U);
	ret = rk_mpp_av1_afbc_required_span(1926, 1084,
					    RK_MPP_AV1_AFBC_10BIT_BPP,
					    0x20900, &required_span);
	KUNIT_ASSERT_EQ(test, ret, 0);
	dmabuf.size = required_span - 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_image, &config),
			-ERANGE);
	dmabuf.size = required_span;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_image, &config), 0);

	job->reg_image.binding_count = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_image, &config),
			-ERANGE);
	job->reg_image.binding_count = 1;

	dmabuf.size = 0x20900;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_image, &config),
			-ERANGE);
	dmabuf.size = SZ_8M;

	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD]++;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_image, &config),
			-EINVAL);
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD]--;

	/* Floor-before-align must remain distinguishable from DIV_ROUND_UP. */
	regs[RK_MPP_AV1_DIMENSIONS_WORD] = (4U << 19) | (1U << 6);
	regs[RK_MPP_AV1_BIT_DEPTH_WORD] = 0;
	regs[RK_MPP_AV1_PADDING_WORD] = (12U << 20) | (13U << 28);
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_image, &config), 0);
	KUNIT_EXPECT_EQ(test, config.payload_base, 0x80000080U);

	regs[RK_MPP_AV1_PP_CONFIG_WORD] = 0;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_image, &config), 0);
	KUNIT_EXPECT_FALSE(test, config.enabled);

	/* Re-arm the tile bit so the truncated image below is disabled by
	 * the reg-word bounds gate alone, not by the zeroed PP config left
	 * over from the previous case.
	 */
	regs[RK_MPP_AV1_PP_CONFIG_WORD] = RK_MPP_AV1_PP_TILE_16X16;
	job->reg_image.reg_words = 320;
	job->reg_image.reg_bytes = 320 * sizeof(*regs);
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_image, &config), 0);
	KUNIT_EXPECT_FALSE(test, config.enabled);
}

static void rk_mpp_av1_afbc_status_observation_kunit(struct kunit *test)
{
	static const struct rk_mpp_aux_irq_desc desc = {
		.handler = rk_mpp_av1_afbc_irq,
	};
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
	ret = rk_mpp_av1_start_afbc(hw, generation, 0x1234);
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
	rk_mpp_kunit_drop_job(test, hw, job);

	hw->av1->armed_generation = 0;
	hw->av1->status_generation = 0;
	hw->av1->start_ns = 0;
	writel(0, vcd + RK_MPP_AV1_IRQ_BASE);
	writel(BIT(0), afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_av1_start_afbc(hw, 7, 0x5678);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, readl(vcd + RK_MPP_AV1_IRQ_BASE), 0U);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&srv->counters.av1_afbc_stale_status_timeout_count),
			1);
}

static struct kunit_case rk_mpp_av1_test_cases[] = {
	KUNIT_CASE(rk_mpp_av1_afbc_config_kunit),
	KUNIT_CASE(rk_mpp_av1_afbc_status_observation_kunit),
	{}
};

static struct kunit_suite rk_mpp_av1_test_suite = {
	.name = "rk_mpp_rewrite_av1",
	.test_cases = rk_mpp_av1_test_cases,
};

kunit_test_suite(rk_mpp_av1_test_suite);
