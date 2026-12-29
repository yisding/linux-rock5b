// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal Rockchip RGA compatibility rewrite.
 *
 * The driver owns /dev/rga and preserves the userspace ioctl surface used by
 * librga.  Buffer import/release, request lifetime, prepared job resource
 * ownership, and the first RK3588 RGA2/RGA3 execution paths are implemented.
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
#include "rga2_regs.h"
#include "rga3_regs.h"

#define RK_RGA_REWRITE_VERSION		"rk3588-rga-rewrite-0.1"
#define RK_RGA_QUIRK_SHARED_IOMMU_IRQ	BIT(2)
#define RK_RGA_VERSION_REVISION	GENMASK(19, 0)

struct rk_rga_service rk_rga;

static bool rk_rga_runtime_registered;

VISIBLE_IF_KUNIT void rk_rga_service_state_init(struct rk_rga_service *rga)
{
	memset(rga, 0, sizeof(*rga));
	mutex_init(&rga->hw_lock);
	mutex_init(&rga->session_lock);
	spin_lock_init(&rga->fault_lock);
	INIT_LIST_HEAD(&rga->hw_list);
	INIT_LIST_HEAD(&rga->sessions);
	INIT_LIST_HEAD(&rga->fault_hws);
	spin_lock_init(&rga->fence_lock);
	raw_spin_lock_init(&rga->debug_lock);
	atomic_long_set(&rga->pinned_userptr_pages, 0);
	rga->debug_trace_mask = RK_RGA_DEBUG_TRACE_DEFAULT;
}

static void rk_rga_of_node_put(void *data)
{
	of_node_put(data);
}

static void rk_rga_set_version(struct rga_version_t *version, __u32 major,
			       __u32 minor, __u32 revision)
{
	version->major = major;
	version->minor = minor;
	version->revision = revision;
	snprintf((char *)version->str, sizeof(version->str), "%x.%01x.%05x",
		 major, minor, revision);
}

static int rk_rga_decode_hw_version(enum rk_rga_hw_type type, u32 raw,
				    struct rga_version_t *version)
{
	u32 major;
	u32 minor;

	switch (type) {
	case RK_RGA_HW_RGA2:
		major = FIELD_GET(RK_RGA2_VERSION_MAJOR, raw);
		minor = FIELD_GET(RK_RGA2_VERSION_MINOR, raw);
		break;
	case RK_RGA_HW_RGA3:
		major = FIELD_GET(RK_RGA3_VERSION_MAJOR, raw);
		minor = FIELD_GET(RK_RGA3_VERSION_MINOR, raw);
		break;
	default:
		return -EINVAL;
	}

	rk_rga_set_version(version, major, minor,
			   FIELD_GET(RK_RGA_VERSION_REVISION, raw));

	return 0;
}

VISIBLE_IF_KUNIT int rk_rga_validate_hw_version(const struct rk_rga_hw_match *match,
						u32 raw,
						struct rga_version_t *version)
{
	int ret;

	ret = rk_rga_decode_hw_version(match->type, raw, version);
	if (ret)
		return ret;

	if (version->major != match->version_major ||
	    version->minor != match->version_minor ||
	    version->revision != match->version_revision)
		return -ENODEV;

	return 0;
}

static void rk_rga_set_iommu_dma_limit(struct device *dev)
{
	if (!dev->bus_dma_limit || dev->bus_dma_limit > RK_RGA_IOMMU_DMA_LIMIT)
		dev->bus_dma_limit = RK_RGA_IOMMU_DMA_LIMIT;
}

VISIBLE_IF_KUNIT unsigned int
rk_rga_hw_min_dma_align_mask(enum rk_rga_hw_type type)
{
	return type == RK_RGA_HW_RGA2 ? PAGE_SIZE - 1 : 0;
}

VISIBLE_IF_KUNIT int rk_rga_validate_clock_count(int count)
{
	if (count < 0)
		return count;

	return count ?: -EINVAL;
}

VISIBLE_IF_KUNIT int rk_rga_validate_mmio_size(u32 minimum, resource_size_t size)
{
	return size < minimum ? -EINVAL : 0;
}

static unsigned long rk_rga_irq_flags(u32 quirks)
{
	return quirks & RK_RGA_QUIRK_SHARED_IOMMU_IRQ ? IRQF_SHARED : IRQF_ONESHOT;
}

VISIBLE_IF_KUNIT struct rk_rga_hw *
rk_rga_iommu_find_fault_hw(struct list_head *fault_hws,
			   struct iommu_domain *domain,
			   struct device *iommu_dev)
{
	struct rk_rga_hw *fallback = NULL;
	struct rk_rga_hw *match = NULL;
	struct rk_rga_hw *hw;

	list_for_each_entry(hw, fault_hws, fault_node) {
		if (hw->iommu_domain != domain)
			continue;

		if (!fallback)
			fallback = hw;
		if (iommu_dev &&
		    (hw->dev == iommu_dev ||
		     (iommu_dev->of_node &&
		      hw->iommu_node == iommu_dev->of_node))) {
			match = hw;
			break;
		}
	}

	/* A reported source must match exactly within a shared domain. */
	return iommu_dev ? match : fallback;
}

static int rk_rga_iommu_fault_handler(struct iommu_domain *domain,
				      struct device *iommu_dev,
				      unsigned long iova, int status,
				      void *arg)
{
	struct rk_rga_service *rga = arg;
	struct rk_rga_hw *match = NULL;
	unsigned long flags;

	atomic_inc(&rga->iommu_fault_count);

	spin_lock_irqsave(&rga->fault_lock, flags);
	match = rk_rga_iommu_find_fault_hw(&rga->fault_hws, domain,
					   iommu_dev);
	if (match) {
		if (rk_rga_hw_mark_iommu_fault(match))
			schedule_work(&match->iommu_fault_work);
		dev_err_ratelimited(match->dev,
				    "IOMMU fault iova %#lx status %#x\n",
				    iova, status);
	}
	spin_unlock_irqrestore(&rga->fault_lock, flags);

	if (!match) {
		pr_err_ratelimited("unmatched RGA IOMMU fault iova %#lx status %#x\n",
				   iova, status);
		return -ENODEV;
	}

	return 0;
}

static int rk_rga_iommu_register_fault_handler(struct rk_rga_hw *hw)
{
	unsigned long flags;
	int ret;

	hw->iommu_domain = iommu_get_domain_for_dev(hw->dev);
	if (!hw->iommu_domain)
		return 0;

	/* Publish lookup state before the provider can deliver the first fault. */
	spin_lock_irqsave(&hw->rga->fault_lock, flags);
	list_add_tail(&hw->fault_node, &hw->rga->fault_hws);
	spin_unlock_irqrestore(&hw->rga->fault_lock, flags);

	ret = rockchip_iommu_set_fault_handler(hw->dev,
					       rk_rga_iommu_fault_handler,
					       hw->rga);
	if (ret) {
		spin_lock_irqsave(&hw->rga->fault_lock, flags);
		list_del_init(&hw->fault_node);
		spin_unlock_irqrestore(&hw->rga->fault_lock, flags);
		return dev_err_probe(hw->dev, ret,
				     "failed to register IOMMU fault handler\n");
	}
	hw->iommu_fault_handler_registered = true;

	return 0;
}

static int rk_rga_iommu_unregister_fault_handler(struct rk_rga_hw *hw)
{
	unsigned long flags;
	int ret;
	int sync_ret;

	if (!hw->iommu_fault_handler_registered)
		return 0;

	/* Provider callbacks are per IOMMU, even when the DMA domain is shared. */
	/*
	 * The clear fails only as -ENODEV, when the device has no Rockchip
	 * IOMMU: there is then no provider IRQ to mask and no stored token to
	 * invoke, so this path cannot leave a stale callback behind. MPP's
	 * equivalent teardown reports the same failure and returns.
	 */
	ret = rockchip_iommu_set_fault_handler(hw->dev, NULL, NULL);
	if (ret) {
		dev_warn(hw->dev, "failed to clear IOMMU fault handler: %pe\n",
			 ERR_PTR(ret));
		return ret;
	}
	/* rga may be freed after unbind; wait out every in-flight callback. */
	sync_ret = rockchip_iommu_sync_fault_handler(hw->dev);
	if (sync_ret) {
		dev_warn(hw->dev,
			 "failed to synchronize IOMMU fault handler: %pe\n",
			 ERR_PTR(sync_ret));
		return sync_ret;
	}

	/*
	 * Keep the lookup node reachable until callback execution is proven
	 * finished: the provider token points at rga and resolves the core by
	 * walking this list.
	 */
	spin_lock_irqsave(&hw->rga->fault_lock, flags);
	if (!list_empty(&hw->fault_node))
		list_del_init(&hw->fault_node);
	spin_unlock_irqrestore(&hw->rga->fault_lock, flags);
	hw->iommu_fault_handler_registered = false;

	return 0;
}

static const struct rk_rga_hw_match rk_rga2_match = {
	.type = RK_RGA_HW_RGA2,
	.name = "rga2",
	.version_major = 3,
	.version_minor = 2,
	.version_revision = 0x63318,
	.min_reg_size = RK_RGA2_MIN_REG_SIZE,
	.quirks = RK_RGA_QUIRK_RGA2_DISABLE_AUTO_RST,
};

static const struct rk_rga_hw_match rk_rga3_match = {
	.type = RK_RGA_HW_RGA3,
	.name = "rga3",
	.version_major = 3,
	.version_minor = 0,
	.version_revision = 0x76831,
	.min_reg_size = RK_RGA3_MIN_REG_SIZE,
	.quirks = RK_RGA_QUIRK_RGA3_LOGIC_CLK_ON |
		  RK_RGA_QUIRK_SHARED_IOMMU_IRQ,
};

static const struct of_device_id rk_rga_of_match[] = {
	{ .compatible = "rockchip,rga2", .data = &rk_rga2_match },
	{ .compatible = "rockchip,rga2_core0", .data = &rk_rga2_match },
	{ .compatible = "rockchip,rk3588-rga", .data = &rk_rga2_match },
	{ .compatible = "rockchip,rk3288-rga", .data = &rk_rga2_match },
	{ .compatible = "rockchip,rga3", .data = &rk_rga3_match },
	{ .compatible = "rockchip,rga3_core0", .data = &rk_rga3_match },
	{ .compatible = "rockchip,rga3_core1", .data = &rk_rga3_match },
	{ .compatible = "rockchip,rk3588-rga3", .data = &rk_rga3_match },
	{ }
};

MODULE_DEVICE_TABLE(of, rk_rga_of_match);

static int rk_rga_hw_detect_version(struct rk_rga_hw *hw, u32 *raw_version)
{
	int ret;

	ret = rk_rga_hw_power_on_internal(hw, false);
	if (ret)
		return ret;

	*raw_version = rk_rga_read(hw,
				   hw->type == RK_RGA_HW_RGA3 ?
				   RK_RGA3_VERSION_NUM : RK_RGA2_VERSION_NUM);
	rk_rga_hw_power_off(hw);

	return rk_rga_validate_hw_version(hw->match, *raw_version,
					  &hw->version);
}

/* What a core needs before it can take jobs, whatever hardware it has. */
VISIBLE_IF_KUNIT void rk_rga_hw_state_init(struct rk_rga_hw *hw)
{
	refcount_set(&hw->refs, 1);
	atomic_set(&hw->irq_disable_depth, 0);
	init_waitqueue_head(&hw->idle);
	spin_lock_init(&hw->job_lock);
	mutex_init(&hw->run_lock);
	INIT_DELAYED_WORK(&hw->timeout_work, rk_rga_hw_timeout_work);
	INIT_WORK(&hw->iommu_fault_work, rk_rga_hw_iommu_fault_work);
	INIT_LIST_HEAD(&hw->iommu_fault_events);
	INIT_LIST_HEAD(&hw->fault_node);
	INIT_LIST_HEAD(&hw->job_queue);
	INIT_LIST_HEAD(&hw->node);
}

static int rk_rga_hw_probe(struct platform_device *pdev)
{
	const struct rk_rga_hw_match *match;
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct rk_rga_hw *hw;
	u32 raw_version = 0;
	unsigned long irq_flags;
	int irq;
	int ret;

	match = of_device_get_match_data(dev);
	if (!match)
		return -EINVAL;

	hw = devm_kzalloc(dev, sizeof(*hw), GFP_KERNEL);
	if (!hw)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	ret = rk_rga_validate_mmio_size(match->min_reg_size,
					res ? resource_size(res) : 0);
	if (ret)
		return dev_err_probe(dev, ret,
				     "%s register window is missing or too small\n",
				     match->name);

	hw->regs = devm_ioremap_resource(dev, res);
	if (IS_ERR(hw->regs))
		return PTR_ERR(hw->regs);

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	hw->irq = irq;

	ret = rk_rga_validate_clock_count(devm_clk_bulk_get_all(dev,
								&hw->clks));
	if (ret < 0)
		return ret;
	hw->num_clks = ret;

	hw->resets = devm_reset_control_array_get_optional_exclusive(dev);
	if (IS_ERR(hw->resets))
		return PTR_ERR(hw->resets);

	hw->dev = dev;
	hw->rga = &rk_rga;
	hw->type = match->type;
	hw->match = match;
	ret = rk_rga_hw_reset_controls(hw);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to reset %s hardware\n",
				     match->name);

	ret = dma_set_mask(dev, hw->type == RK_RGA_HW_RGA3 ?
			   DMA_BIT_MASK(40) : DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ret = dma_set_coherent_mask(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/*
	 * RGA2's internal MMU consumes page-granular entries. Preserve a
	 * USERPTR segment's page offset when SWIOTLB bounces it, so adjacent
	 * source pages still end and begin on RGA2 page-table boundaries.
	 */
	if (hw->type == RK_RGA_HW_RGA2)
		dma_set_min_align_mask(dev,
				       rk_rga_hw_min_dma_align_mask(hw->type));

	if (hw->type == RK_RGA_HW_RGA2) {
		size_t sink_size = RK_RGA2_MMU_SINK_PAGES * PAGE_SIZE;

		hw->rga2_mmu_sink = dmam_alloc_coherent(dev, sink_size,
							&hw->rga2_mmu_sink_dma,
							GFP_KERNEL);
		if (!hw->rga2_mmu_sink)
			return -ENOMEM;
		if (upper_32_bits(hw->rga2_mmu_sink_dma + sink_size - 1))
			return dev_err_probe(dev, -EOVERFLOW,
					     "RGA2 MMU sink above 4 GiB\n");
		memset(hw->rga2_mmu_sink, RK_RGA2_MMU_SINK_POISON, sink_size);
	}

	/*
	 * Contiguous dma-buf imports routinely exceed the 64 KiB default
	 * segment size; leaving it in place makes dma_map_sgtable() refuse to
	 * merge a multi-entry table into the single IOVA span the import path
	 * requires (and trips DMA-debug on any single span above 64 KiB).
	 * Advertise a 4 GiB segment ceiling instead.
	 */
	dma_set_max_seg_size(dev, DMA_BIT_MASK(32));

	if (hw->type == RK_RGA_HW_RGA3)
		rk_rga_set_iommu_dma_limit(dev);

	rk_rga_hw_state_init(hw);
	platform_set_drvdata(pdev, hw);

	hw->iommu_node = of_parse_phandle(dev->of_node, "iommus", 0);
	if (hw->iommu_node) {
		ret = devm_add_action_or_reset(dev, rk_rga_of_node_put,
					       hw->iommu_node);
		if (ret)
			return ret;
	}
	/*
	 * RK3588 RGA3 shares its level IRQ with the external IOMMU. The hard
	 * handler clears RGA status before waking the completion thread, so
	 * masking the entire shared line until that thread exits is unnecessary
	 * and conflicts with rockchip-iommu's non-oneshot IRQ registration.
	 */
	irq_flags = rk_rga_irq_flags(match->quirks);

	ret = devm_request_threaded_irq(dev, hw->irq, rk_rga_irq_handler,
					rk_rga_irq_thread, irq_flags,
					dev_name(dev), hw);
	if (ret)
		return ret;
	hw->irq_registered = true;

	pm_runtime_enable(dev);
	ret = rk_rga_hw_detect_version(hw, &raw_version);
	if (ret) {
		pm_runtime_disable(dev);
		if (ret == -ENODEV)
			return dev_err_probe(dev, ret,
				"unsupported %s hardware version %#010x (%s)\n",
				match->name, raw_version,
				(char *)hw->version.str);
		return dev_err_probe(dev, ret,
				     "failed to read %s hardware version\n",
				     match->name);
	}

	ret = rk_rga_iommu_register_fault_handler(hw);
	if (ret) {
		pm_runtime_disable(dev);
		return ret;
	}

	mutex_lock(&hw->rga->hw_lock);
	hw->core_mask =
		rk_rga_find_free_core_mask(&hw->rga->hw_list, hw->type);
	if (!hw->core_mask) {
		mutex_unlock(&hw->rga->hw_lock);
		ret = -ENOSPC;
		goto err_unregister_fault_handler;
	}
	hw->index = __ffs(hw->core_mask);
	list_add_tail(&hw->node, &hw->rga->hw_list);
	hw->rga->hw_count++;
	mutex_unlock(&hw->rga->hw_lock);

	dev_info(dev,
		 "registered %s %s core %d mask %#x irq %d clocks %d\n",
		 match->name, (char *)hw->version.str, hw->index,
		 hw->core_mask, hw->irq, hw->num_clks);

	return 0;

err_unregister_fault_handler:
	while (rk_rga_iommu_unregister_fault_handler(hw))
		msleep(1000);
	cancel_work_sync(&hw->iommu_fault_work);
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

	rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -ENODEV);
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
	while ((stop_ret = rk_rga_iommu_unregister_fault_handler(hw))) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "unbind retrying until IOMMU callback ownership is released: %d\n",
				 stop_ret);
		msleep(1000);
	}
	cancel_work_sync(&hw->iommu_fault_work);
	wait_event(hw->idle, rk_rga_hw_unreferenced(hw));
	/* The fail-fast handler makes balancing safe before devres frees the IRQ. */
	rk_rga_hw_restore_irq_depth(hw);
	devm_free_irq(&pdev->dev, hw->irq, hw);
	hw->irq_registered = false;
	pm_runtime_disable(&pdev->dev);
}

static bool rk_rga_hw_suspend_busy(struct rk_rga_hw *hw)
{
	unsigned long flags;
	bool busy;

	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	busy = rk_rga_hw_active_job_locked(hw) || hw->queued_jobs ||
	       hw->regs_live_count;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	mutex_unlock(&hw->run_lock);

	return busy;
}

static int rk_rga_hw_suspend(struct device *dev)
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
	WRITE_ONCE(hw->suspended, true);
	if (rk_rga_hw_suspend_busy(hw)) {
		ret = -EBUSY;
		goto restore_admission;
	}

	rk_rga_hw_cancel_timeout_sync(hw);
	flush_work(&hw->iommu_fault_work);
	if (hw->iommu_fault_handler_registered) {
		ret = rockchip_iommu_sync_fault_handler(hw->dev);
		if (ret)
			goto restore_admission;
		flush_work(&hw->iommu_fault_work);
	}
	/* A callback already in flight may have published work after snapshot 1. */
	if (rk_rga_hw_suspend_busy(hw)) {
		ret = -EBUSY;
		goto restore_admission;
	}

	ret = rk_rga_iommu_unregister_fault_handler(hw);
	if (ret) {
		rk_rga_hw_mark_recovery_failed(hw, ret);
		goto restore_admission;
	}
	hw->suspend_fault_handler_unregistered = true;
	hw->suspend_irq_disabled = rk_rga_hw_disable_irq(hw);
	ret = pm_runtime_force_suspend(dev);
	if (ret) {
		int register_ret;

		rk_rga_hw_enable_irq(hw, hw->suspend_irq_disabled);
		hw->suspend_irq_disabled = false;
		register_ret = rk_rga_iommu_register_fault_handler(hw);
		if (!register_ret)
			hw->suspend_fault_handler_unregistered = false;
		else
			rk_rga_hw_mark_recovery_failed(hw, register_ret);
		goto restore_admission;
	}

	return 0;

restore_admission:
	WRITE_ONCE(hw->suspended, false);
	/* Starts parked work; a core quarantined above fails it instead. */
	rk_rga_hw_dispatch(hw);
	return ret;
}

static int rk_rga_hw_resume(struct device *dev)
{
	struct rk_rga_hw *hw = dev_get_drvdata(dev);
	unsigned long flags;
	int ret;

	if (!hw)
		return 0;

	ret = pm_runtime_force_resume(dev);
	if (ret) {
		rk_rga_hw_fail_resume(hw);
		return ret;
	}
	if (hw->suspend_fault_handler_unregistered) {
		ret = rk_rga_iommu_register_fault_handler(hw);
		if (ret) {
			rk_rga_hw_mark_recovery_failed(hw, ret);
			rk_rga_hw_fail_resume(hw);
			return ret;
		}
		hw->suspend_fault_handler_unregistered = false;
	}
	rk_rga_hw_enable_irq(hw, hw->suspend_irq_disabled);
	hw->suspend_irq_disabled = false;
	spin_lock_irqsave(&hw->job_lock, flags);
	hw->resume_failed = false;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	WRITE_ONCE(hw->suspended, false);
	/* Starts the work that parked while the core slept. */
	rk_rga_hw_dispatch(hw);

	return 0;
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
	rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -ESHUTDOWN);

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

	rk_rga_hw_disable_irq(hw);
	while ((ret = rk_rga_iommu_unregister_fault_handler(hw))) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "shutdown retrying until IOMMU callback ownership is released: %d\n",
				 ret);
		msleep(1000);
	}
	cancel_work_sync(&hw->iommu_fault_work);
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

static int rk_rga_debug_events_show(struct seq_file *sf, void *unused)
{
	struct rk_rga_service *rga = sf->private;
	struct rk_rga_debug_event *snapshot;
	unsigned long flags;
	u32 count;
	u32 head;
	u32 i;

	if (!rga->debug_events)
		return 0;

	/*
	 * Copy under the lock and format outside it: the ring is written from
	 * hard-IRQ context, and seq_printf() into a userspace-sized buffer is
	 * not something to do with a raw spinlock held.
	 */
	snapshot = kcalloc(RK_RGA_DEBUG_EVENT_COUNT, sizeof(*snapshot),
			   GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;

	raw_spin_lock_irqsave(&rga->debug_lock, flags);
	count = rga->debug_event_count;
	head = rga->debug_event_head;
	memcpy(snapshot, rga->debug_events,
	       RK_RGA_DEBUG_EVENT_COUNT * sizeof(*snapshot));
	raw_spin_unlock_irqrestore(&rga->debug_lock, flags);

	seq_puts(sf,
		 "seq\ttime_ns\tevent\tresult\trga3\trga2\ttask\trender\tjob\tsession\thw\n");
	for (i = 0; i < count; i++) {
		u32 idx = (head + RK_RGA_DEBUG_EVENT_COUNT - count + i) %
			  RK_RGA_DEBUG_EVENT_COUNT;
		struct rk_rga_debug_event *e = &snapshot[idx];

		seq_printf(sf,
			   "%llu\t%llu\t%s\t%d\t%d\t%d\t%u\t%u\t%p\t%p\t%s\n",
			   e->seq, e->timestamp_ns,
			   rk_rga_debug_event_name(e->type), e->result,
			   e->rga3_result, e->rga2_result, e->task_index,
			   e->render_mode, e->job, e->session,
			   e->hw_name[0] ? e->hw_name : "-");
	}
	kfree(snapshot);

	return 0;
}

DEFINE_SHOW_ATTRIBUTE(rk_rga_debug_events);

static int rk_rga_runtime_register(void)
{
	int ret;

	rk_rga_service_state_init(&rk_rga);

	/*
	 * Allocated before the platform driver so a core probing immediately
	 * can already record. A failure here is not fatal: rk_rga_debug_record()
	 * tolerates a NULL ring and the driver simply runs without rejection
	 * diagnostics.
	 */
	rk_rga.debug_events = kcalloc(RK_RGA_DEBUG_EVENT_COUNT,
				      sizeof(*rk_rga.debug_events), GFP_KERNEL);

	ret = platform_driver_register(&rk_rga_platform_driver);
	if (ret) {
		kfree(rk_rga.debug_events);
		rk_rga.debug_events = NULL;
		return ret;
	}

	rk_rga.miscdev.minor = MISC_DYNAMIC_MINOR;
	rk_rga.miscdev.name = "rga";
	rk_rga.miscdev.fops = &rk_rga_fops;

	ret = misc_register(&rk_rga.miscdev);
	if (ret)
		goto err_unregister_platform;

	rk_rga.debugfs_root = debugfs_create_dir("rk_rga_rewrite", NULL);
	debugfs_create_file("events", 0444, rk_rga.debugfs_root, &rk_rga,
			    &rk_rga_debug_events_fops);
	debugfs_create_u32("trace_mask", 0644, rk_rga.debugfs_root,
			   &rk_rga.debug_trace_mask);
	debugfs_create_u32("hw_count", 0444, rk_rga.debugfs_root,
			   &rk_rga.hw_count);
	debugfs_create_atomic_t("ioctl_count", 0444, rk_rga.debugfs_root,
				&rk_rga.ioctl_count);
	debugfs_create_atomic_t("import_count", 0444, rk_rga.debugfs_root,
				&rk_rga.import_count);
	debugfs_create_atomic_t("prepared_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.prepared_job_count);
	debugfs_create_atomic_t("release_fence_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.release_fence_count);
	debugfs_create_atomic_t("completed_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.completed_job_count);
	debugfs_create_atomic_t("scheduled_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.scheduled_job_count);
	rk_rga_debugfs_create_core_counts("scheduled",
					  rk_rga.scheduled_core_count);
	debugfs_create_atomic_t("dispatched_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.dispatched_job_count);
	rk_rga_debugfs_create_core_counts("dispatched",
					  rk_rga.dispatched_core_count);
	debugfs_create_atomic_t("started_job_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.started_job_count);
	rk_rga_debugfs_create_core_counts("started",
					  rk_rga.started_core_count);
	rk_rga_debugfs_create_atomic64("hw_total_ns", &rk_rga.hw_total_ns);
	rk_rga_debugfs_create_atomic64("hw_max_ns", &rk_rga.hw_max_ns);
	rk_rga_debugfs_create_core_times("hw_total_ns",
					 rk_rga.hw_total_core_ns);
	rk_rga_debugfs_create_core_times("hw_max_ns",
					 rk_rga.hw_max_core_ns);
	debugfs_create_atomic_t("cmd_alloc_count", 0444, rk_rga.debugfs_root,
				&rk_rga.cmd_alloc_count);
	debugfs_create_atomic_t("power_cycle_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.power_cycle_count);
	debugfs_create_atomic_t("irq_count", 0444, rk_rga.debugfs_root,
				&rk_rga.irq_count);
	debugfs_create_atomic_t("irq_thread_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.irq_thread_count);
	debugfs_create_atomic_t("irq_error_count", 0444, rk_rga.debugfs_root,
				&rk_rga.irq_error_count);
	debugfs_create_atomic_t("irq_spurious_count", 0444, rk_rga.debugfs_root,
				&rk_rga.irq_spurious_count);
	debugfs_create_atomic_t("misaligned_base_reject_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.misaligned_base_reject_count);
	debugfs_create_atomic_t("rga2_mmu_sink_hit_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.rga2_mmu_sink_hit_count);
	debugfs_create_atomic_t("rga2_config_error_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.rga2_config_error_count);
	debugfs_create_atomic_t("rga2_last_config_intr", 0444,
				rk_rga.debugfs_root,
				&rk_rga.rga2_last_config_intr);
	debugfs_create_atomic_t("rga2_last_parse_status", 0444,
				rk_rga.debugfs_root,
				&rk_rga.rga2_last_parse_status);
	debugfs_create_atomic_t("timeout_count", 0444, rk_rga.debugfs_root,
				&rk_rga.timeout_count);
	debugfs_create_atomic_t("iommu_fault_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.iommu_fault_count);
	debugfs_create_atomic_t("iommu_refresh_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.iommu_refresh_count);
	debugfs_create_atomic_t("recovery_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.recovery_failure_count);
	rk_rga_debugfs_create_route_b();
	debugfs_create_atomic_t("dmabuf_rga2_map_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.dmabuf_rga2_map_failure_count);
	debugfs_create_atomic_t("dmabuf_rga2_reroute_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.dmabuf_rga2_reroute_count);
	debugfs_create_atomic_t("userptr_rga2_map_attempt_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.userptr_rga2_map_attempt_count);
	debugfs_create_atomic_t("userptr_rga2_map_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.userptr_rga2_map_failure_count);
	debugfs_create_atomic_t("userptr_rga2_mmu_mapping_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.userptr_rga2_mmu_mapping_count);
	debugfs_create_atomic_t("userptr_rga2_mmu_prepare_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.userptr_rga2_mmu_prepare_failure_count);
	debugfs_create_atomic_t("shadow_head_active_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.shadow_head_active_count);
	debugfs_create_atomic_t("shadow_tail_active_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.shadow_tail_active_count);
	debugfs_create_atomic_t("shadow_setup_failure_count", 0444,
				rk_rga.debugfs_root,
				&rk_rga.shadow_setup_failure_count);
	rk_rga_debugfs_create_atomic64("shadow_copy_to_bytes",
				       &rk_rga.shadow_copy_to_bytes);
	rk_rga_debugfs_create_atomic64("shadow_copy_from_bytes",
				       &rk_rga.shadow_copy_from_bytes);
	debugfs_create_atomic_t("unsupported_count", 0444, rk_rga.debugfs_root,
				&rk_rga.unsupported_count);

	pr_info("registered /dev/rga (%s), hw_count=%u\n",
		RK_RGA_REWRITE_VERSION, rk_rga.hw_count);

	rk_rga_runtime_registered = true;
	return 0;

err_unregister_platform:
	platform_driver_unregister(&rk_rga_platform_driver);
	kfree(rk_rga.debug_events);
	rk_rga.debug_events = NULL;
	return ret;
}

static void rk_rga_runtime_unregister(void)
{
	if (!rk_rga_runtime_registered)
		return;

	rk_rga_runtime_registered = false;
	debugfs_remove_recursive(rk_rga.debugfs_root);
	misc_deregister(&rk_rga.miscdev);
	platform_driver_unregister(&rk_rga_platform_driver);
	/* After the driver is gone nothing can reach the ring. */
	kfree(rk_rga.debug_events);
	rk_rga.debug_events = NULL;
}

static int __init rk_rga_init(void)
{
	return rk_rga_runtime_register();
}

static void __exit rk_rga_exit(void)
{
	rk_rga_runtime_unregister();
}

module_init(rk_rga_init);

module_exit(rk_rga_exit);

MODULE_IMPORT_NS("DMA_BUF");

MODULE_DESCRIPTION("Minimal Rockchip RGA compatibility rewrite");

MODULE_AUTHOR("Yi Ding <yi.s.ding@gmail.com>");

MODULE_LICENSE("GPL");

MODULE_VERSION(RK_RGA_REWRITE_VERSION);
