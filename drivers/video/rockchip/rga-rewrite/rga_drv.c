// SPDX-License-Identifier: GPL-2.0
/*
 * Rockchip RGA: the module, /dev/rga, and the platform driver of a core.
 *
 * All cores and all open files hang off one service object.  rga->hw_lock
 * protects the list of cores, rga->session_lock the list of sessions.  This
 * file brings cores in and takes them out: probe, remove, sleep, shutdown.  A
 * core goes only after its engine has stopped; as long as that cannot be
 * proven, remove and shutdown keep trying.
 *
 * ABI.rst describes what librga and other users rely on.
 *
 * Provenance: an independent implementation written against the Rockchip BSP
 * driver as a behavioural reference. No BSP source is compiled, adapted, or
 * copied here; register offsets, bit positions and table contents are
 * functional facts about the silicon, and the comments that depend on a BSP
 * contract name the file and function they were derived from. This is not a
 * Chinese-wall reimplementation and does not claim to be.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

#define RK_RGA_REWRITE_VERSION		"rk3588-rga-rewrite-0.1"

/* One /dev/rga, however many cores the board has. */
static struct rk_rga_service rk_rga;

VISIBLE_IF_KUNIT void rk_rga_service_state_init(struct rk_rga_service *rga)
{
	memset(rga, 0, sizeof(*rga));
	mutex_init(&rga->hw_lock);
	mutex_init(&rga->session_lock);
	INIT_LIST_HEAD(&rga->hw_list);
	INIT_LIST_HEAD(&rga->sessions);
	spin_lock_init(&rga->fence_lock);
	raw_spin_lock_init(&rga->debug_lock);
	atomic_long_set(&rga->pinned_userptr_pages, 0);
	rga->debug_trace_mask = RK_RGA_DEBUG_TRACE_DEFAULT;
}

/*
 * Runs in the hard interrupt of the core's IOMMU.  An IOMMU keeps one handler
 * with one token, which is enough as long as it serves one core.  Two cores
 * behind the same IOMMU would need a list to find out whose fault it is.
 */
static int rk_rga_iommu_fault_handler(struct iommu_domain *domain,
				      struct device *iommu_dev,
				      unsigned long iova, int status,
				      void *arg)
{
	struct rk_rga_hw *hw = arg;

	atomic_inc(&hw->rga->stats.iommu_fault_count);
	rk_rga_hw_note_fault(hw);
	dev_err_ratelimited(hw->dev, "IOMMU fault iova %#lx status %#x\n", iova,
			    status);

	return 0;
}

/* After the IOMMU has taken the hook once, at probe, this cannot fail. */
static int rk_rga_hw_hook_faults(struct rk_rga_hw *hw)
{
	int ret;

	if (!hw->has_iommu)
		return 0;

	ret = rockchip_iommu_set_fault_handler(hw->dev,
					       rk_rga_iommu_fault_handler, hw);
	if (ret)
		return dev_err_probe(hw->dev, ret,
				     "failed to register IOMMU fault handler\n");

	return 0;
}

/*
 * When this returns, no handler that could use @hw still runs.  Neither call
 * can fail: they need the same Rockchip IOMMU that took the hook.
 */
static void rk_rga_hw_unhook_faults(struct rk_rga_hw *hw)
{
	if (!hw->has_iommu)
		return;

	rockchip_iommu_set_fault_handler(hw->dev, NULL, NULL);
	rockchip_iommu_sync_fault_handler(hw->dev);
}

/*
 * Mask the line for as long as a core is asleep or shut down.  A core whose
 * resume fails goes to sleep again without having been awake, and the one good
 * resume after that has to undo it all, so the line is masked only once.
 */
static void rk_rga_hw_mask_line(struct rk_rga_hw *hw)
{
	if (!hw->irq_masked_for_sleep)
		disable_irq(hw->irq);
	hw->irq_masked_for_sleep = true;
}

static void rk_rga_hw_unmask_line(struct rk_rga_hw *hw)
{
	if (hw->irq_masked_for_sleep)
		enable_irq(hw->irq);
	hw->irq_masked_for_sleep = false;
}

static const struct of_device_id rk_rga_of_match[] = {
	{ .compatible = "rockchip,rga2", .data = &rk_rga2_engine },
	{ .compatible = "rockchip,rga2_core0", .data = &rk_rga2_engine },
	{ .compatible = "rockchip,rk3588-rga", .data = &rk_rga2_engine },
	{ .compatible = "rockchip,rk3288-rga", .data = &rk_rga2_engine },
	{ .compatible = "rockchip,rga3", .data = &rk_rga3_engine },
	{ .compatible = "rockchip,rga3_core0", .data = &rk_rga3_engine },
	{ .compatible = "rockchip,rga3_core1", .data = &rk_rga3_engine },
	{ .compatible = "rockchip,rk3588-rga3", .data = &rk_rga3_engine },
	{ }
};

MODULE_DEVICE_TABLE(of, rk_rga_of_match);

/* Refuse a version that the driver was not written for. */
VISIBLE_IF_KUNIT int rk_rga_hw_read_version(struct rk_rga_hw *hw,
					    u32 *raw_version)
{
	const struct rk_rga_engine *engine = hw->engine;
	struct rga_version_t *version = &hw->version;

	*raw_version = engine->read_version(hw, version);
	snprintf((char *)version->str, sizeof(version->str), "%x.%01x.%05x",
		 version->major, version->minor, version->revision);

	if (version->major != engine->version_major ||
	    version->minor != engine->version_minor ||
	    version->revision != engine->version_revision)
		return -ENODEV;

	return 0;
}

static int rk_rga_hw_detect_version(struct rk_rga_hw *hw, u32 *raw_version)
{
	int ret;

	ret = rk_rga_hw_power_on_internal(hw, false);
	if (ret)
		return ret;

	ret = rk_rga_hw_read_version(hw, raw_version);
	rk_rga_hw_power_off(hw);

	return ret;
}

/* What a core needs before it can take jobs, whatever hardware it has. */
VISIBLE_IF_KUNIT void rk_rga_hw_state_init(struct rk_rga_hw *hw)
{
	refcount_set(&hw->refs, 1);
	init_waitqueue_head(&hw->idle);
	spin_lock_init(&hw->job_lock);
	mutex_init(&hw->run_lock);
	INIT_DELAYED_WORK(&hw->recover_work, rk_rga_hw_recover_work);
	INIT_LIST_HEAD(&hw->job_queue);
	INIT_LIST_HEAD(&hw->node);
}

static int rk_rga_hw_probe(struct platform_device *pdev)
{
	const struct rk_rga_engine *engine;
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct rk_rga_hw *hw;
	u32 raw_version = 0;
	int irq;
	int ret;

	engine = of_device_get_match_data(dev);
	if (!engine)
		return -EINVAL;

	hw = devm_kzalloc(dev, sizeof(*hw), GFP_KERNEL);
	if (!hw)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < engine->min_reg_size)
		return dev_err_probe(dev, -EINVAL,
				     "%s register window is missing or too small\n",
				     engine->name);

	hw->regs = devm_ioremap_resource(dev, res);
	if (IS_ERR(hw->regs))
		return PTR_ERR(hw->regs);

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	hw->irq = irq;

	hw->num_clks = devm_clk_bulk_get_all(dev, &hw->clks);
	if (hw->num_clks <= 0)
		return hw->num_clks ?: -EINVAL;

	hw->resets = devm_reset_control_array_get_optional_exclusive(dev);
	if (IS_ERR(hw->resets))
		return PTR_ERR(hw->resets);

	hw->dev = dev;
	hw->rga = &rk_rga;
	hw->engine = engine;
	ret = rk_rga_hw_reset_controls(hw);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to reset %s hardware\n",
				     engine->name);

	ret = dma_set_mask(dev, engine->dma_mask);
	if (ret)
		return ret;

	ret = dma_set_coherent_mask(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ret = engine->init(hw);
	if (ret)
		return ret;

	/*
	 * Contiguous dma-buf imports routinely exceed the 64 KiB default
	 * segment size; leaving it in place makes dma_map_sgtable() refuse to
	 * merge a multi-entry table into the single IOVA span the import path
	 * requires (and trips DMA-debug on any single span above 64 KiB).
	 * Advertise a 4 GiB segment ceiling instead.
	 */
	dma_set_max_seg_size(dev, DMA_BIT_MASK(32));

	rk_rga_hw_state_init(hw);
	platform_set_drvdata(pdev, hw);

	ret = devm_request_threaded_irq(dev, hw->irq, rk_rga_irq_handler,
					rk_rga_irq_thread, engine->irq_flags,
					dev_name(dev), hw);
	if (ret)
		return ret;

	pm_runtime_enable(dev);
	ret = rk_rga_hw_detect_version(hw, &raw_version);
	if (ret) {
		pm_runtime_disable(dev);
		if (ret == -ENODEV)
			return dev_err_probe(dev, ret,
				"unsupported %s hardware version %#010x (%s)\n",
				engine->name, raw_version,
				(char *)hw->version.str);
		return dev_err_probe(dev, ret,
				     "failed to read %s hardware version\n",
				     engine->name);
	}

	hw->has_iommu = iommu_get_domain_for_dev(dev);
	ret = rk_rga_hw_hook_faults(hw);
	if (ret) {
		pm_runtime_disable(dev);
		return ret;
	}

	mutex_lock(&hw->rga->hw_lock);
	hw->core_mask =
		rk_rga_find_free_core_mask(&hw->rga->hw_list, engine);
	if (!hw->core_mask) {
		mutex_unlock(&hw->rga->hw_lock);
		ret = -ENOSPC;
		goto err_unhook_faults;
	}
	hw->index = __ffs(hw->core_mask);
	list_add_tail(&hw->node, &hw->rga->hw_list);
	hw->rga->hw_count++;
	mutex_unlock(&hw->rga->hw_lock);

	dev_info(dev,
		 "registered %s %s core %d mask %#x irq %d clocks %d\n",
		 engine->name, (char *)hw->version.str, hw->index,
		 hw->core_mask, hw->irq, hw->num_clks);

	return 0;

err_unhook_faults:
	rk_rga_hw_unhook_faults(hw);
	cancel_delayed_work_sync(&hw->recover_work);
	pm_runtime_disable(dev);

	return dev_err_probe(dev, ret, "no free public core slot\n");
}

static void rk_rga_hw_remove(struct platform_device *pdev)
{
	struct rk_rga_hw *hw = platform_get_drvdata(pdev);
	unsigned long flags;
	unsigned int stop_attempt = 0;
	int stop_ret;

	mutex_lock(&hw->rga->hw_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	hw->removing = true;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	list_del_init(&hw->node);
	hw->rga->hw_count--;
	mutex_unlock(&hw->rga->hw_lock);

	rk_rga_jobs_abort_stranded(hw->rga, -ENODEV);
	do {
		stop_ret = rk_rga_hw_abort_jobs(hw, -ENODEV);
		if (stop_ret) {
			if (!(stop_attempt++ % 10))
				dev_crit(hw->dev,
					 "unbind retrying: active DMA is not yet stopped or isolated: %d\n",
					 stop_ret);
			msleep(1000);
		}
	} while (stop_ret);
	rk_rga_hw_unhook_faults(hw);
	cancel_delayed_work_sync(&hw->recover_work);
	wait_event(hw->idle, rk_rga_hw_unreferenced(hw));
	/*
	 * The line may be shared with the IOMMU, so leave it as it was found.
	 * The handler ignores what a dead core still raises.
	 */
	rk_rga_hw_unmask_line(hw);
	if (hw->recovery_failed)
		enable_irq(hw->irq);
	devm_free_irq(&pdev->dev, hw->irq, hw);
	pm_runtime_disable(&pdev->dev);
}

static bool rk_rga_hw_suspend_busy(struct rk_rga_hw *hw)
{
	unsigned long flags;
	bool busy;

	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	busy = hw->active || hw->queued_jobs || hw->regs_live_count;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	mutex_unlock(&hw->run_lock);

	return busy;
}

static void rk_rga_hw_set_suspended(struct rk_rga_hw *hw, bool suspended)
{
	guard(spinlock_irqsave)(&hw->job_lock);
	hw->suspended = suspended;
}

VISIBLE_IF_KUNIT int rk_rga_hw_suspend(struct device *dev)
{
	struct rk_rga_hw *hw = dev_get_drvdata(dev);
	int ret;

	if (!hw)
		return 0;

	/*
	 * Close the dispatch gate before proving the core idle.  Work that
	 * becomes runnable from here on parks on the queue: it either turns
	 * a busy check below into -EBUSY or waits for resume.
	 */
	rk_rga_hw_set_suspended(hw, true);
	if (rk_rga_hw_suspend_busy(hw)) {
		ret = -EBUSY;
		goto restore_admission;
	}

	cancel_delayed_work_sync(&hw->recover_work);
	if (hw->has_iommu) {
		ret = rockchip_iommu_sync_fault_handler(hw->dev);
		if (ret)
			goto restore_admission;
		cancel_delayed_work_sync(&hw->recover_work);
	}
	/* A callback already in flight may have published work after snapshot 1. */
	if (rk_rga_hw_suspend_busy(hw)) {
		ret = -EBUSY;
		goto restore_admission;
	}

	rk_rga_hw_unhook_faults(hw);
	rk_rga_hw_mask_line(hw);
	ret = pm_runtime_force_suspend(dev);
	if (ret) {
		rk_rga_hw_unmask_line(hw);
		rk_rga_hw_hook_faults(hw);
		goto restore_admission;
	}

	return 0;

restore_admission:
	rk_rga_hw_set_suspended(hw, false);
	/* Starts what parked meanwhile. */
	rk_rga_sched_dispatch(hw);
	return ret;
}

/*
 * A core that does not come back stays shut until a later resume succeeds.  What
 * parked on it would wait for that without end, so it fails.
 */
VISIBLE_IF_KUNIT int rk_rga_hw_resume(struct device *dev)
{
	struct rk_rga_hw *hw = dev_get_drvdata(dev);
	int ret;

	if (!hw)
		return 0;

	ret = pm_runtime_force_resume(dev);
	if (!ret) {
		rk_rga_hw_hook_faults(hw);
		rk_rga_hw_unmask_line(hw);
	}
	scoped_guard(spinlock_irqsave, &hw->job_lock) {
		hw->resume_failed = ret;
		hw->suspended = false;
	}
	/* Starts what parked while the core slept, or fails it. */
	rk_rga_sched_dispatch(hw);

	return ret;
}

static void rk_rga_hw_shutdown(struct platform_device *pdev)
{
	struct rk_rga_hw *hw = platform_get_drvdata(pdev);
	unsigned long flags;
	unsigned int stop_attempt = 0;
	int ret;

	if (!hw)
		return;

	spin_lock_irqsave(&hw->job_lock, flags);
	hw->removing = true;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	rk_rga_jobs_abort_stranded(hw->rga, -ESHUTDOWN);

	do {
		ret = rk_rga_hw_abort_jobs(hw, -ESHUTDOWN);
		if (ret) {
			if (!(stop_attempt++ % 10))
				dev_crit(hw->dev,
					 "shutdown retrying until active DMA is stopped or isolated: %d\n",
					 ret);
			msleep(1000);
		}
	} while (ret);

	rk_rga_hw_mask_line(hw);
	rk_rga_hw_unhook_faults(hw);
	cancel_delayed_work_sync(&hw->recover_work);
}

static DEFINE_SIMPLE_DEV_PM_OPS(rk_rga_hw_pm_ops,
				rk_rga_hw_suspend, rk_rga_hw_resume);

static struct platform_driver rk_rga_platform_driver = {
	.probe = rk_rga_hw_probe,
	.remove = rk_rga_hw_remove,
	.shutdown = rk_rga_hw_shutdown,
	.driver = {
		.name = "rockchip-rga-rewrite",
		.of_match_table = rk_rga_of_match,
		.pm = pm_ptr(&rk_rga_hw_pm_ops),
	},
};

static int __init rk_rga_init(void)
{
	int ret;

	rk_rga_service_state_init(&rk_rga);
	/* Before the platform driver, so that a probe can already record. */
	rk_rga_debugfs_init(&rk_rga);

	ret = platform_driver_register(&rk_rga_platform_driver);
	if (ret)
		goto err_debugfs;

	rk_rga.miscdev.minor = MISC_DYNAMIC_MINOR;
	rk_rga.miscdev.name = "rga";
	rk_rga.miscdev.fops = &rk_rga_fops;

	ret = misc_register(&rk_rga.miscdev);
	if (ret)
		goto err_platform;

	pr_info("registered /dev/rga (%s), hw_count=%u\n",
		RK_RGA_REWRITE_VERSION, rk_rga.hw_count);

	return 0;

err_platform:
	platform_driver_unregister(&rk_rga_platform_driver);
err_debugfs:
	rk_rga_debugfs_exit(&rk_rga);

	return ret;
}

static void __exit rk_rga_exit(void)
{
	misc_deregister(&rk_rga.miscdev);
	platform_driver_unregister(&rk_rga_platform_driver);
	/* Last: until here a job could still record an event. */
	rk_rga_debugfs_exit(&rk_rga);
}

module_init(rk_rga_init);
module_exit(rk_rga_exit);

MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Minimal Rockchip RGA compatibility rewrite");
MODULE_AUTHOR("Yi Ding <yi.s.ding@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_VERSION(RK_RGA_REWRITE_VERSION);
