// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_rkvdec2.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_link.h"
#include "mpp_rkvdec2_regs.h"

static void rk_mpp_rkvdec2_ccu_timeout_threshold_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(0, 0, 0),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_20MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(1919, 1080, 8),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_20MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(1920, 1080, 8),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_50MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(4095, 2304, 8),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_50MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(4096, 2304, 8),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_100MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(1280, 720, 10),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_20MS);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_ccu_timeout_threshold(U32_MAX, U32_MAX,
							     U32_MAX),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_100MS);
}

static void rk_mpp_rkvdec2_ccu_mode_kunit(struct kunit *test)
{
	static const struct {
		u32 property;
		u32 mode;
	} cases[] = {
		{ 0, RK_MPP_RKVDEC_CCU_MODE_SOFT },
		{ 1, RK_MPP_RKVDEC_CCU_MODE_SOFT },
		{ 2, RK_MPP_RKVDEC_CCU_MODE_HARD },
		{ 3, RK_MPP_RKVDEC_CCU_MODE_SOFT },
	};
	struct device_node *ccu_node;
	struct property *property;
	struct rk_mpp_hw *hw;
	__be32 value;
	u32 i;

	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	property = kunit_kzalloc(test, sizeof(*property), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, property);
	property->name = "rockchip,ccu-mode";
	property->length = sizeof(value);
	property->value = &value;
	hw = rk_mpp_kunit_alloc_hw(test, false);
	hw->dev = rk_mpp_kunit_device(test, "rk-mpp-ccu-mode");

	/* Without a coordinator there is no mode. */
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_init(hw), 0);
	KUNIT_EXPECT_NULL(test, hw->ccu_mode);
	KUNIT_EXPECT_NULL(test, hw->group_ops);

	/* A device tree that does not say means soft. */
	hw->ccu_node = ccu_node;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_read_ccu_mode(hw),
			(u32)RK_MPP_RKVDEC_CCU_MODE_SOFT);
	ccu_node->properties = property;
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		value = cpu_to_be32(cases[i].property);
		KUNIT_EXPECT_EQ_MSG(test, rk_mpp_rkvdec2_read_ccu_mode(hw),
				    cases[i].mode, "property %u",
				    cases[i].property);
	}

	value = cpu_to_be32(RK_MPP_RKVDEC_CCU_MODE_SOFT);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_init(hw), 0);
	KUNIT_EXPECT_STREQ(test, hw->ccu_mode, "soft");
	KUNIT_EXPECT_NULL(test, hw->group_ops);

	/* Hard CCU is not possible without the core's link registers. */
	value = cpu_to_be32(RK_MPP_RKVDEC_CCU_MODE_HARD);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_init(hw), -EOPNOTSUPP);
	KUNIT_EXPECT_NULL(test, hw->group_ops);
}

static void rk_mpp_rkvdec2_soft_ccu_program_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;
	struct rk_mpp_cluster_recovery_result recovery;
	u32 *ccu_regs;
	u32 *core_regs;
	u32 *link;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	hw->core_mask = 0x00030000;
	rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
	cluster->coordinator = ccu;
	hw->admit.cluster = cluster;
	ccu->admit.cluster = cluster;

	link = kunit_kcalloc(test, 0x60 / sizeof(*link), sizeof(*link),
			     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);
	ccu_regs = kunit_kcalloc(test,
				 (RK_MPP_RKVDEC_CCU_CORE_ERR_BASE +
				  sizeof(*ccu_regs)) / sizeof(*ccu_regs),
				 sizeof(*ccu_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_regs);

	hw->regs[RK_MPP_RKVDEC_LINK_REGION] = (void __iomem *)link;
	hw->reg_size[RK_MPP_RKVDEC_LINK_REGION] = 0x60;
	ccu->regs[0] = (void __iomem *)ccu_regs;
	ccu->reg_size[0] = RK_MPP_RKVDEC_CCU_CORE_ERR_BASE + sizeof(*ccu_regs);
	hw->power.terminally_stopped = true;
	/* Simulate a powered core+coordinator so the MMIO power assertions
	 * (rk_mpp_hw_assert_powered) are satisfied on the arm/start/reset path.
	 */
	atomic_set(&hw->power.count, 1);
	atomic_set(&ccu->power.count, 1);

	/* The submit path holds both run locks across arm -> start. */
	mutex_lock(&hw->run_lock);
	mutex_lock(&ccu->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_arm_soft_ccu(job), 0);
	KUNIT_EXPECT_EQ(test,
			link[info->irq_base / sizeof(*link)] &
			(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE |
			 RK_MPP_RKVDEC_LINK_CCU_WORK_MODE),
			(u32)(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE |
			      RK_MPP_RKVDEC_LINK_CCU_WORK_MODE));
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_WORK_BASE / sizeof(*ccu_regs)],
			(u32)RK_MPP_RKVDEC_CCU_WORK_EN);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_WORK_MODE_BASE / sizeof(*ccu_regs)],
			(u32)RK_MPP_RKVDEC_CCU_WORK_MODE);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_WORK_BASE / sizeof(*ccu_regs)],
			hw->core_mask);
	/* Arming must not mark the core started: CORE_STA stays clear. */
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_STA_BASE / sizeof(*ccu_regs)],
			0U);

	core_regs = kunit_kcalloc(test, 0x60 / sizeof(*core_regs),
				  sizeof(*core_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core_regs);
	hw->regs[0] = (void __iomem *)core_regs;
	hw->reg_size[0] = 0x60;
	hw->admit.online = true;
	ccu->admit.online = true;
	hw->io.count = 1;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_publish_and_start_core(job, 1, 0x100), 0);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_STA_BASE / sizeof(*ccu_regs)],
			hw->core_mask);
	KUNIT_EXPECT_EQ(test,
			core_regs[RK_MPP_RKVDEC_START_BASE / sizeof(*core_regs)],
			0x100U | RK_MPP_RKVDEC_START_EN);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&hw->run_lock);

	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_stop(hw, job, &recovery), 0);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, recovery.reset_effect,
			(enum rk_mpp_reset_effect)
			RK_MPP_RESET_TERMINALLY_ISOLATED);
	KUNIT_EXPECT_TRUE(test, recovery.quiesced);
	KUNIT_EXPECT_FALSE(test, recovery.reusable);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_ERR_BASE / sizeof(*ccu_regs)],
			0U);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE / sizeof(*ccu_regs)],
			hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK);

	hw->core_mask = 0;
	mutex_lock(&ccu->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_arm_soft_ccu(job), -EINVAL);
	mutex_unlock(&ccu->run_lock);
}

static void rk_mpp_rkvdec2_cache_config_kunit(struct kunit *test)
{
	struct rk_mpp_hw *hw;
	u32 *regs;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	regs = kunit_kcalloc(test,
			     RK_MPP_RKVDEC2_MIN_REG_SIZE / sizeof(*regs),
			     sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = RK_MPP_RKVDEC2_MIN_REG_SIZE;
	/* The success path issues MMIO; simulate powered clocks for the assert. */
	atomic_set(&hw->power.count, 1);
	rk_mpp_rkvdec2_configure_cache(hw);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CACHE0_SIZE_BASE / sizeof(*regs)],
			(u32)RK_MPP_RKVDEC_CACHE_CFG);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CACHE1_SIZE_BASE / sizeof(*regs)],
			(u32)RK_MPP_RKVDEC_CACHE_CFG);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CACHE2_SIZE_BASE / sizeof(*regs)],
			(u32)RK_MPP_RKVDEC_CACHE_CFG);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CLR_CACHE0_BASE / sizeof(*regs)], 1U);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CLR_CACHE1_BASE / sizeof(*regs)], 1U);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CLR_CACHE2_BASE / sizeof(*regs)], 1U);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_MAX_READS_BASE / sizeof(*regs)],
			(u32)RK_MPP_RKVDEC_MAX_READS);
}

static void rk_mpp_rkvdec2_wait_bus_idle_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *hw;
	bool checked = true;
	u32 *regs;

	srv = rk_mpp_kunit_alloc_service(test);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	regs = kunit_kzalloc(test,
			     RK_MPP_RKVDEC_DEBUG_INT_BASE + sizeof(u32),
			     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	hw->srv = srv;
	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = RK_MPP_RKVDEC_DEBUG_INT_BASE + sizeof(u32);

	/* Unpowered cores must not be touched or counted. */
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_wait_bus_idle(hw, &checked),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, checked);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.rkvdec_bus_not_idle_count), 0);

	atomic_set(&hw->power.count, 1);
	regs[RK_MPP_RKVDEC_DEBUG_INT_BASE / sizeof(u32)] =
		RK_MPP_RKVDEC_DEBUG_BUS_IDLE;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_wait_bus_idle(hw, &checked), 0);
	KUNIT_EXPECT_TRUE(test, checked);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.rkvdec_bus_not_idle_count), 0);

	regs[RK_MPP_RKVDEC_DEBUG_INT_BASE / sizeof(u32)] = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_wait_bus_idle(hw, &checked),
			-ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, checked);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.rkvdec_bus_not_idle_count), 1);
}

static struct kunit_case rk_mpp_rkvdec2_test_cases[] = {
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_timeout_threshold_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_mode_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_soft_ccu_program_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_cache_config_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_wait_bus_idle_kunit),
	{}
};

static struct kunit_suite rk_mpp_rkvdec2_test_suite = {
	.name = "rk_mpp_rewrite_rkvdec2",
	.test_cases = rk_mpp_rkvdec2_test_cases,
};

kunit_test_suite(rk_mpp_rkvdec2_test_suite);
