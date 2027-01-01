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

/*
 * For what ends a run or a fence wait.  Both start the next task, so soon is good,
 * on any CPU.  Our own, because unloading the module has to wait for what is on it.
 */
struct workqueue_struct *rk_rga_wq;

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

/* What a core needs before it can take jobs, whatever hardware it has. */
VISIBLE_IF_KUNIT void rk_rga_hw_state_init(struct rk_rga_hw *hw)
{
	refcount_set(&hw->refs, 1);
	init_waitqueue_head(&hw->idle);
	spin_lock_init(&hw->job_lock);
	mutex_init(&hw->run_lock);
	INIT_DELAYED_WORK(&hw->end_work, rk_rga_hw_end_work);
	INIT_LIST_HEAD(&hw->job_queue);
	INIT_LIST_HEAD(&hw->node);
}

static int rk_rga_hw_get_resources(struct rk_rga_hw *hw,
				   struct platform_device *pdev)
{
	struct device *dev = hw->dev;
	struct resource *res;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < hw->engine->min_reg_size)
		return dev_err_probe(dev, -EINVAL,
				     "%s register window is missing or too small\n",
				     hw->engine->name);

	hw->regs = devm_ioremap_resource(dev, res);
	if (IS_ERR(hw->regs))
		return PTR_ERR(hw->regs);

	hw->irq = platform_get_irq(pdev, 0);
	if (hw->irq < 0)
		return hw->irq;

	hw->num_clks = devm_clk_bulk_get_all(dev, &hw->clks);
	if (hw->num_clks <= 0)
		return hw->num_clks ?: -EINVAL;

	hw->resets = devm_reset_control_array_get_optional_exclusive(dev);

	return PTR_ERR_OR_ZERO(hw->resets);
}

static int rk_rga_hw_init_dma(struct rk_rga_hw *hw)
{
	int ret;

	ret = dma_set_mask(hw->dev, hw->engine->dma_mask);
	if (ret)
		return ret;

	ret = dma_set_coherent_mask(hw->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/*
	 * Contiguous dma-buf imports routinely exceed the 64 KiB default
	 * segment size; leaving it in place makes dma_map_sgtable() refuse to
	 * merge a multi-entry table into the single IOVA span the import path
	 * requires (and trips DMA-debug on any single span above 64 KiB).
	 * Advertise a 4 GiB segment ceiling instead.
	 */
	dma_set_max_seg_size(hw->dev, DMA_BIT_MASK(32));

	return hw->engine->init(hw);
}

/* The first access to the registers: is this the hardware we know? */
static int rk_rga_hw_identify(struct rk_rga_hw *hw)
{
	u32 raw_version = 0;
	int ret;

	ret = rk_rga_hw_power_on(hw);
	if (!ret) {
		ret = rk_rga_hw_read_version(hw, &raw_version);
		rk_rga_hw_power_off(hw);
	}
	if (ret == -ENODEV)
		return dev_err_probe(hw->dev, ret,
				     "unsupported %s hardware version %#010x (%s)\n",
				     hw->engine->name, raw_version,
				     (char *)hw->version.str);
	if (ret)
		return dev_err_probe(hw->dev, ret,
				     "failed to read %s hardware version\n",
				     hw->engine->name);

	return 0;
}

/* From here on, jobs can come. */
static int rk_rga_hw_publish(struct rk_rga_hw *hw)
{
	struct rk_rga_service *rga = hw->rga;

	guard(mutex)(&rga->hw_lock);
	hw->core_mask = rk_rga_find_free_core_mask(&rga->hw_list, hw->engine);
	if (!hw->core_mask)
		return dev_err_probe(hw->dev, -ENOSPC,
				     "no free public core slot\n");

	hw->index = __ffs(hw->core_mask);
	list_add_tail(&hw->node, &rga->hw_list);
	rga->hw_count++;

	return 0;
}

static int rk_rga_hw_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rk_rga_hw *hw;
	int ret;

	hw = devm_kzalloc(dev, sizeof(*hw), GFP_KERNEL);
	if (!hw)
		return -ENOMEM;

	hw->dev = dev;
	hw->rga = &rk_rga;
	hw->engine = of_device_get_match_data(dev);
	if (!hw->engine)
		return -EINVAL;

	ret = rk_rga_hw_get_resources(hw, pdev);
	if (ret)
		return ret;

	/* Firmware may have left it running.  Stop it before it gets memory. */
	ret = rk_rga_hw_reset_controls(hw);
	if (ret)
		return dev_err_probe(dev, ret, "failed to reset %s hardware\n",
				     hw->engine->name);

	ret = rk_rga_hw_init_dma(hw);
	if (ret)
		return ret;

	/* The line may be shared, so the handler can run once it is there. */
	rk_rga_hw_state_init(hw);
	platform_set_drvdata(pdev, hw);
	ret = devm_request_irq(dev, hw->irq, rk_rga_irq_handler,
			       hw->engine->irq_flags, dev_name(dev), hw);
	if (ret)
		return ret;

	pm_runtime_enable(dev);
	ret = rk_rga_hw_identify(hw);
	if (ret)
		goto err_disable_pm;

	hw->has_iommu = iommu_get_domain_for_dev(dev);
	ret = rk_rga_hw_hook_faults(hw);
	if (ret)
		goto err_disable_pm;

	ret = rk_rga_hw_publish(hw);
	if (ret)
		goto err_unhook_faults;

	dev_info(dev,
		 "registered %s %s core %d mask %#x irq %d clocks %d\n",
		 hw->engine->name, (char *)hw->version.str, hw->index,
		 hw->core_mask, hw->irq, hw->num_clks);

	return 0;

err_unhook_faults:
	rk_rga_hw_unhook_faults(hw);
	cancel_delayed_work_sync(&hw->end_work);
err_disable_pm:
	pm_runtime_disable(dev);

	return ret;
}

/* End all work of a core and let no more in. */
static void rk_rga_hw_stop(struct rk_rga_hw *hw, int result, const char *who)
{
	scoped_guard(spinlock_irqsave, &hw->job_lock)
		hw->removing = true;

	rk_rga_jobs_abort_stranded(hw->rga, result);
	rk_rga_sched_stop(hw, NULL, result, who);
}

VISIBLE_IF_KUNIT void rk_rga_hw_remove(struct platform_device *pdev)
{
	struct rk_rga_hw *hw = platform_get_drvdata(pdev);

	scoped_guard(mutex, &hw->rga->hw_lock) {
		list_del_init(&hw->node);
		hw->rga->hw_count--;
	}
	rk_rga_hw_stop(hw, -ENODEV, "unbind");

	rk_rga_hw_unhook_faults(hw);
	cancel_delayed_work_sync(&hw->end_work);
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
	guard(mutex)(&hw->run_lock);
	guard(spinlock_irqsave)(&hw->job_lock);

	return hw->active || hw->queued_jobs || hw->regs_live_count;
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

	cancel_delayed_work_sync(&hw->end_work);
	if (hw->has_iommu) {
		ret = rockchip_iommu_sync_fault_handler(hw->dev);
		if (ret)
			goto restore_admission;
		cancel_delayed_work_sync(&hw->end_work);
	}
	/* Look again: a callback in flight may have queued work meanwhile. */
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

VISIBLE_IF_KUNIT void rk_rga_hw_shutdown(struct platform_device *pdev)
{
	struct rk_rga_hw *hw = platform_get_drvdata(pdev);

	if (!hw)
		return;

	rk_rga_hw_stop(hw, -ESHUTDOWN, "shutdown");

	rk_rga_hw_mask_line(hw);
	rk_rga_hw_unhook_faults(hw);
	cancel_delayed_work_sync(&hw->end_work);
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
	rk_rga_wq = alloc_workqueue("rk_rga", WQ_HIGHPRI | WQ_UNBOUND, 0);
	if (!rk_rga_wq)
		return -ENOMEM;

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
	destroy_workqueue(rk_rga_wq);

	return ret;
}

static void __exit rk_rga_exit(void)
{
	misc_deregister(&rk_rga.miscdev);
	platform_driver_unregister(&rk_rga_platform_driver);
	/* The last job can be gone while its work is still returning. */
	destroy_workqueue(rk_rga_wq);
	/* Last: until here a job could still record an event. */
	rk_rga_debugfs_exit(&rk_rga);
	/*
	 * Somebody may still be returning from rk_rga_fence_release(), which has
	 * given back the last reference on the module.  Linux 6.18 calls it
	 * outside of RCU, so what frees the module would not wait for that.
	 */
	synchronize_rcu_tasks();
}

module_init(rk_rga_init);
module_exit(rk_rga_exit);

MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Rockchip RK3588 RGA 2D engine driver, compatible with librga");
MODULE_AUTHOR("Yi Ding <yi.s.ding@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_VERSION(RK_RGA_REWRITE_VERSION);
