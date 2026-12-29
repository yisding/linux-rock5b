// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_rkvdec2.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_link.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_run.h"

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
	struct rk_mpp_hw *ccu;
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
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvdec2_ccu);
	ccu->dev = rk_mpp_kunit_device(test, "rk-mpp-ccu");
	of_node_init(ccu_node);
	ccu_node->full_name = "ccu";
	ccu->dev->of_node = ccu_node;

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
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_init(ccu), 0);
	KUNIT_EXPECT_NULL(test, ccu->ccu_mode);
	KUNIT_EXPECT_NULL(test, ccu->group_ops);
	KUNIT_EXPECT_NULL(test, ccu->hard);

	/* Hard CCU is not possible without the core's link registers. */
	value = cpu_to_be32(RK_MPP_RKVDEC_CCU_MODE_HARD);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_init(hw), -EOPNOTSUPP);
	KUNIT_EXPECT_NULL(test, hw->group_ops);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_init(ccu), 0);
	KUNIT_EXPECT_NOT_NULL(test, ccu->group_ops);
	KUNIT_EXPECT_NOT_NULL(test, ccu->hard);
}

static void rk_mpp_rkvdec2_soft_ccu_program_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;
	u32 *ccu_regs;
	u32 *core_regs;
	u32 *link;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	hw->core_mask = 0x00030000;
	job->rkvdec2.ccu = ccu;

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
	/* Simulate a powered core+coordinator so the MMIO power assertions
	 * (rk_mpp_hw_assert_powered) are satisfied on the arm/start/reset path.
	 */
	hw->io.count = 1;
	ccu->io.count = 1;

	/* The submit path holds both run locks across arm -> start. */
	mutex_lock(&hw->run_lock);
	mutex_lock(&ccu->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_soft_ccu_arm(hw, job), 0);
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
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_publish_and_start_core(hw, job, 0x100), 0);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_STA_BASE / sizeof(*ccu_regs)],
			hw->core_mask);
	KUNIT_EXPECT_EQ(test,
			core_regs[RK_MPP_RKVDEC_START_BASE / sizeof(*core_regs)],
			0x100U | RK_MPP_RKVDEC_START_EN);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&hw->run_lock);

	/* A core that is cut off from memory stays disconnected. */
	hw->power.terminally_stopped = true;
	hw->admit.failed = true;
	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stop(hw, job), 0);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_ERR_BASE / sizeof(*ccu_regs)],
			0U);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE / sizeof(*ccu_regs)],
			hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK);

	hw->core_mask = 0;
	mutex_lock(&ccu->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_soft_ccu_arm(hw, job), -EINVAL);
	mutex_unlock(&ccu->run_lock);
}

/* Give @hw power and @size bytes of registers. */
static u32 *rk_mpp_kunit_add_regs(struct kunit *test, struct rk_mpp_hw *hw,
				  const char *name, size_t size)
{
	u32 *regs = kunit_kzalloc(test, size, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = size;
	hw->admit.online = true;
	rk_mpp_kunit_add_power(test, hw, name);
	list_add_tail(&hw->admit.link, &hw->srv->hw_list);

	return regs;
}

/*
 * Each step of a soft-CCU start can fail.  What a job of the sibling holds stays,
 * and the core is not left disconnected from the coordinator.
 */
static void rk_mpp_rkvdec2_soft_ccu_start_failure_kunit(struct kunit *test)
{
	static const struct {
		const char *step;
		int ret;
	} cases[] = {
		{ "coordinator", -ENODEV },
		{ "coordinator power", -EIO },
		{ "sibling power", -EIO },
		{ "arm", -EOPNOTSUPP },
		{ "registers", -EINVAL },
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hws[3];
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;
	struct device_node *node;
	u32 *core_idle;
	u32 *link;
	u32 i, j;

	node = kunit_kzalloc(test, sizeof(*node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, node);
	/* Unregistering the device prints its node, so make it a complete one. */
	of_node_init(node);
	node->full_name = "ccu";
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_mpp_kunit_alloc_hw(test, i == 2);
		hws[i]->srv = srv;
	}
	ccu = hws[2];
	core_idle = rk_mpp_kunit_add_regs(test, ccu, "mpp-dec-ccu",
					  RK_MPP_RKVDEC2_CCU_MIN_REG_SIZE);
	core_idle += RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE / sizeof(u32);
	ccu->dev->of_node = node;
	for (i = 0; i < 2; i++) {
		rk_mpp_kunit_set_match(hws[i], &rk_mpp_rkvdec2_core);
		hws[i]->ccu_node = node;
		hws[i]->core_mask = 0x00010001 << i;
	}
	rk_mpp_kunit_add_regs(test, hws[1], "mpp-dec-1", RK_MPP_RKVDEC2_MIN_REG_SIZE);
	rk_mpp_kunit_add_regs(test, hws[0], "mpp-dec-0", RK_MPP_RKVDEC2_MIN_REG_SIZE);
	hw = hws[0];
	link = kunit_kzalloc(test, 0x60, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);
	hw->regs[RK_MPP_RKVDEC_LINK_REGION] = (void __iomem *)link;

	/* What a job that runs on the sibling holds. */
	for (i = 0; i < ARRAY_SIZE(hws); i++)
		KUNIT_ASSERT_EQ(test, rk_mpp_hw_power_on(hws[i]), 0);

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		kunit_info(test, "%s\n", cases[i].step);
		ccu->admit.online = i != 0;
		ccu->power.terminally_stopped = i == 1;
		hws[1]->power.terminally_stopped = i == 2;
		hw->reg_size[RK_MPP_RKVDEC_LINK_REGION] = i == 3 ? 0 : 0x60;
		*core_idle = 0;
		job = rk_mpp_kunit_alloc_job(test, session, hw);
		rk_mpp_hw_get(hw);

		KUNIT_EXPECT_EQ(test, rk_mpp_hw_start_job(hw, job), cases[i].ret);
		KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
		/* Both halves: disconnected, and connected again. */
		KUNIT_EXPECT_EQ(test, *core_idle,
				i == 4 ? hw->core_mask &
					 RK_MPP_RKVDEC_CCU_CORE_RW_MASK : 0);
		KUNIT_EXPECT_EQ(test, readl(hw->regs[0] + RK_MPP_RKVDEC_START_BASE),
				0U);

		rk_mpp_job_complete(job, RK_MPP_END_START_FAILURE, cases[i].ret);
		KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
		for (j = 0; j < ARRAY_SIZE(hws); j++) {
			KUNIT_EXPECT_EQ(test, hws[j]->io.count, 1U);
			KUNIT_EXPECT_EQ(test, refcount_read(&hws[j]->admit.refs), 1);
		}
	}
	for (i = 0; i < ARRAY_SIZE(hws); i++)
		rk_mpp_hw_power_off(hws[i]);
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
	hw->io.count = 1;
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
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_wait_bus_idle(hw),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.rkvdec_bus_not_idle_count), 0);

	hw->io.count = 1;
	regs[RK_MPP_RKVDEC_DEBUG_INT_BASE / sizeof(u32)] =
		RK_MPP_RKVDEC_DEBUG_BUS_IDLE;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_wait_bus_idle(hw), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.rkvdec_bus_not_idle_count), 0);

	regs[RK_MPP_RKVDEC_DEBUG_INT_BASE / sizeof(u32)] = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_wait_bus_idle(hw),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.rkvdec_bus_not_idle_count), 1);
}

static struct kunit_case rk_mpp_rkvdec2_test_cases[] = {
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_timeout_threshold_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_mode_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_soft_ccu_program_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_soft_ccu_start_failure_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_cache_config_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_wait_bus_idle_kunit),
	{}
};

static struct kunit_suite rk_mpp_rkvdec2_test_suite = {
	.name = "rk_mpp_rewrite_rkvdec2",
	.test_cases = rk_mpp_rkvdec2_test_cases,
};

kunit_test_suite(rk_mpp_rkvdec2_test_suite);
