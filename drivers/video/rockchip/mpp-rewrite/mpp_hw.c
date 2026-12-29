// SPDX-License-Identifier: GPL-2.0-only
/*
 * The platform driver: probe, remove, shutdown, system sleep.
 *
 * Locking: none of its own.
 * Does not: schedule or run jobs.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_drv.h"
#include "mpp_hw.h"
#include "mpp_import.h"
#include "mpp_iommu.h"
#include "mpp_irq.h"
#include "mpp_power.h"
#include "mpp_reset.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2.h"
#include "mpp_run.h"
#include "mpp_sched.h"
#include "mpp_topology.h"

/*
 * Coordinator (CCU) devices are rk_mpp_hw instances whose run_lock and lock
 * nest inside their cores' same-named locks. Distinct lockdep classes let
 * the core -> coordinator ordering be validated instead of reported as
 * same-class recursion, which would also disable lockdep for the boot.
 */
static struct lock_class_key rk_mpp_ccu_run_lock_key;

static struct lock_class_key rk_mpp_ccu_hw_lock_key;

/*
 * Every lock, list, completion, reference and work item of a hardware object
 * that does not depend on the device behind it.  Probe and the KUnit fixtures
 * both come through here, so a new member initialised in this function is
 * initialised in every fixture as well.
 */
VISIBLE_IF_KUNIT void rk_mpp_hw_state_init(struct rk_mpp_hw *hw, bool coordinator)
{
	refcount_set(&hw->refs, 1);
	init_completion(&hw->released);
	mutex_init(&hw->run_lock);
	mutex_init(&hw->ccu_recovery_lock);
	spin_lock_init(&hw->lock);
	raw_spin_lock_init(&hw->aux_lock);
	raw_spin_lock_init(&hw->regs_lock);
	if (coordinator) {
		lockdep_set_class(&hw->run_lock, &rk_mpp_ccu_run_lock_key);
		lockdep_set_class(&hw->lock, &rk_mpp_ccu_hw_lock_key);
	}
	atomic_set(&hw->irq_disable_depth, 0);
	atomic_set(&hw->power_count, 0);
	INIT_LIST_HEAD(&hw->fault_link);
	INIT_LIST_HEAD(&hw->reset_domain_link);
	INIT_LIST_HEAD(&hw->cluster_link);
	INIT_LIST_HEAD(&hw->rkvdec_ccu_jobs);
	INIT_DELAYED_WORK(&hw->timeout_work, rk_mpp_hw_timeout_work);
	INIT_WORK(&hw->iommu_fault_work, rk_mpp_hw_iommu_fault_work);
}

const struct of_device_id rk_mpp_hw_of_match[] = {
	{ .compatible = "rockchip,rkv-encoder-v2-core", .data = &rk_mpp_rkvenc2_core },
	{ .compatible = "rockchip,rkv-decoder-v2", .data = &rk_mpp_rkvdec2_core },
	{ .compatible = "rockchip,av1-decoder", .data = &rk_mpp_av1_core },
	{ .compatible = "rockchip,rkv-encoder-v2-ccu", .data = &rk_mpp_rkvenc2_ccu },
	{ .compatible = "rockchip,rkv-decoder-v2-ccu", .data = &rk_mpp_rkvdec2_ccu },
	{ }
};

MODULE_DEVICE_TABLE(of, rk_mpp_hw_of_match);

VISIBLE_IF_KUNIT int rk_mpp_validate_clock_count(bool required, int count)
{
	if (count < 0)
		return count;
	if (required && !count)
		return -EINVAL;

	return count;
}

VISIBLE_IF_KUNIT int rk_mpp_validate_mmio_size(resource_size_t minimum, int count,
					       resource_size_t size)
{
	if (!minimum)
		return 0;
	if (count < 1 || size < minimum)
		return -EINVAL;

	return 0;
}

VISIBLE_IF_KUNIT int
rk_mpp_validate_mmio_layout(const struct rk_mpp_reg_layout *layout, int count,
			    const resource_size_t sizes[RK_MPP_MAX_HW_REGS])
{
	u32 i;

	if (!layout || !layout->region_count ||
	    layout->region_count > RK_MPP_MAX_HW_REGS)
		return -EINVAL;
	if (count < layout->region_count)
		return -EINVAL;

	for (i = 0; i < layout->region_count; i++) {
		if (!layout->regions[i].size ||
		    sizes[i] < layout->regions[i].size)
			return -EINVAL;
	}

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_validate_hw_id(u32 expected, u32 actual)
{
	if (!expected || actual != expected)
		return -ENODEV;

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_validate_core_topology(bool ccu_required, bool ccu_present,
						   bool core_mask_required, u32 core_mask)
{
	u32 low_mask = core_mask & RK_MPP_RKVDEC_CCU_CORE_LOW_MASK;

	if (ccu_required && !ccu_present)
		return -EINVAL;
	if (core_mask_required &&
	    (hweight32(low_mask) != 1 ||
	     core_mask != (low_mask | low_mask << 16)))
		return -EINVAL;

	return 0;
}

static void rk_mpp_hw_pm_disable(void *data)
{
	struct device *dev = data;
	int ret;

	pm_runtime_dont_use_autosuspend(dev);
	if (pm_runtime_enabled(dev)) {
		pm_runtime_barrier(dev);
		ret = pm_runtime_suspend(dev);
		if (ret < 0)
			dev_warn(dev,
				 "failed to suspend before disabling runtime PM: %d\n",
				 ret);
	}
	pm_runtime_disable(dev);
}

static void rk_mpp_of_node_put(void *data)
{
	of_node_put(data);
}

static int rk_mpp_hw_read_rcb_info(struct rk_mpp_hw *hw)
{
	u32 vals[RK_MPP_MAX_RCB_ELEMS * 2];
	struct device *dev = hw->dev;
	int count;
	int ret;
	u32 i;

	count = device_property_count_u32(dev, "rockchip,rcb-info");
	if (count <= 0)
		return 0;
	if (count % 2 || count > (int)ARRAY_SIZE(vals)) {
		dev_warn(dev, "ignoring invalid rockchip,rcb-info count %d\n",
			 count);
		return 0;
	}

	ret = device_property_read_u32_array(dev, "rockchip,rcb-info",
					     vals, count);
	if (ret)
		return ret;

	hw->rcb_count = count / 2;
	for (i = 0; i < hw->rcb_count; i++) {
		hw->rcb_descs[i].index = vals[i * 2];
		hw->rcb_descs[i].size = vals[i * 2 + 1];
	}

	return 0;
}

static int rk_mpp_hw_alloc_rcb(struct rk_mpp_hw *hw)
{
	struct device *dev = hw->dev;
	u32 vals[2];
	size_t size;
	int ret;

	if (rk_mpp_hw_is_cluster_coordinator(hw))
		return 0;

	ret = device_property_read_u32_array(dev, "rockchip,rcb-iova",
					     vals, ARRAY_SIZE(vals));
	if (ret)
		return 0;

	size = PAGE_ALIGN(vals[1]);
	if (!size)
		return 0;

	hw->rcb_vaddr = dmam_alloc_coherent(dev, size, &hw->rcb_iova,
					    GFP_KERNEL);
	if (!hw->rcb_vaddr)
		return -ENOMEM;
	ret = rk_mpp_dma_u32_span(hw->rcb_iova, size);
	if (ret) {
		dev_err(dev, "reject RCB DMA span %pad size %zu: %d\n",
			&hw->rcb_iova, size, ret);
		return ret;
	}
	hw->rcb_size = size;

	of_property_read_u32(dev->of_node, "rockchip,rcb-min-width",
			     &hw->rcb_min_width);
	ret = rk_mpp_hw_read_rcb_info(hw);
	if (ret)
		return ret;

	dev_info(dev, "rcb scratch dma %pad size %zu min_width %u descs %u\n",
		 &hw->rcb_iova, hw->rcb_size, hw->rcb_min_width,
		 hw->rcb_count);

	return 0;
}

static int rk_mpp_hw_read_id(struct rk_mpp_hw *hw)
{
	int ret;

	if (rk_mpp_hw_is_cluster_coordinator(hw) || !hw->regs[0])
		return 0;

	ret = rk_mpp_hw_power_on(hw);
	if (ret)
		return ret;

	hw->hw_id = readl(hw->regs[0]);
	rk_mpp_hw_power_off(hw);
	ret = rk_mpp_validate_hw_id(hw->match->expected_hw_id, hw->hw_id);
	if (ret)
		return dev_err_probe(hw->dev, ret,
				     "%s hardware id %#x does not match expected %#x\n",
				     hw->match->name, hw->hw_id,
				     hw->match->expected_hw_id);

	return 0;
}

static int rk_mpp_hw_probe(struct platform_device *pdev)
{
	const struct rk_mpp_hw_match *match;
	struct rk_mpp_hw *hw;
	struct device *dev = &pdev->dev;
	int alias_id;
	bool hard_ccu_dma_ready;
	int ret;
	int i;

	match = of_device_get_match_data(dev);
	if (!match)
		return -ENODEV;

	hw = devm_kzalloc(dev, sizeof(*hw), GFP_KERNEL);
	if (!hw)
		return -ENOMEM;

	hw->dev = dev;
	hw->srv = &rk_mpp_srv;
	hw->match = match;
	hw->genpd_attached = !IS_ERR_OR_NULL(dev->pm_domain) &&
			     of_property_present(dev->of_node,
						 "power-domains");
	hw->irq = -1;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	rk_mpp_hw_state_init(hw, match->type == RK_MPP_DEVICE_BUTT);

	hw->ccu_node = of_parse_phandle(dev->of_node, "rockchip,ccu", 0);
	if (hw->ccu_node) {
		ret = devm_add_action_or_reset(dev, rk_mpp_of_node_put,
					       hw->ccu_node);
		if (ret)
			return ret;
	}

	of_property_read_u32(dev->of_node, "rockchip,task-capacity",
			     &hw->task_capacity);
	of_property_read_u32(dev->of_node, "rockchip,core-mask",
			     &hw->core_mask);
	ret = rk_mpp_validate_core_topology(!!match->ccu_compatible,
					    !!hw->ccu_node,
					    match->requires_core_mask,
					    hw->core_mask);
	if (ret)
		return dev_err_probe(dev, ret,
				     "%s has no required %s\n", match->name,
				     !hw->ccu_node ? "CCU" : "core mask");
	if (match->ccu_compatible &&
	    !of_device_is_compatible(hw->ccu_node, match->ccu_compatible))
		return dev_err_probe(dev, -EINVAL,
				     "%s references an incompatible CCU\n",
				     match->name);
	if (match->ccu_compatible && !of_device_is_available(hw->ccu_node))
		return dev_err_probe(dev, -ENODEV,
				     "%s references a disabled CCU\n",
				     match->name);
	rk_mpp_hw_read_rkvdec_ccu_mode(hw);
	hw->iommu_node = of_parse_phandle(dev->of_node, "iommus", 0);
	if (hw->iommu_node) {
		ret = devm_add_action_or_reset(dev, rk_mpp_of_node_put,
					       hw->iommu_node);
		if (ret)
			return ret;
	}

	for (i = 0; i < RK_MPP_MAX_HW_REGS; i++) {
		struct resource *res;

		res = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (!res)
			break;

		hw->regs[i] = devm_ioremap_resource(dev, res);
		if (IS_ERR(hw->regs[i]))
			return PTR_ERR(hw->regs[i]);

		hw->reg_size[i] = resource_size(res);
		hw->num_regs++;
	}
	if (match->reg_layout)
		ret = rk_mpp_validate_mmio_layout(match->reg_layout,
						  hw->num_regs,
						  hw->reg_size);
	else
		ret = rk_mpp_validate_mmio_size(match->min_reg_size,
						hw->num_regs,
						hw->reg_size[0]);
	if (ret)
		return dev_err_probe(dev, ret,
				     "%s register window is missing or too small\n",
				     match->name);

	ret = platform_get_irq_optional(pdev, 0);
	if (ret < 0 && ret != -ENXIO)
		return ret;
	if (ret >= 0)
		hw->irq = ret;

	ret = rk_mpp_validate_clock_count(match->requires_clocks,
					  devm_clk_bulk_get_all(dev, &hw->clks));
	if (ret < 0)
		return ret;
	hw->num_clks = ret;

	ret = rk_mpp_hw_read_clk_rates(hw);
	if (ret)
		return ret;

	hw->resets = devm_reset_control_array_get_optional_exclusive(dev);
	if (IS_ERR(hw->resets))
		return PTR_ERR(hw->resets);

	/*
	 * Reset controls and the immutable topology identity are now complete.
	 * Publish domain membership before runtime PM or read-ID can deassert.
	 */
	ret = rk_mpp_hw_init_reset_domain(hw);
	if (ret)
		return dev_err_probe(dev, ret,
				     "cannot register reset-domain authority\n");

	ret = rk_mpp_hw_alloc_rcb(hw);
	if (ret)
		return ret;

	ret = rk_mpp_hw_alloc_rkvdec_link(hw);
	if (ret)
		return ret;

	pm_runtime_set_autosuspend_delay(dev, 200);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	ret = devm_add_action_or_reset(dev, rk_mpp_hw_pm_disable, dev);
	if (ret)
		return ret;

	ret = rk_mpp_hw_read_id(hw);
	if (ret)
		return ret;

	if (match->ops && match->ops->irq) {
		if (hw->irq < 0)
			return -ENODEV;
		ret = devm_request_threaded_irq(dev, hw->irq, rk_mpp_hw_irq,
						rk_mpp_hw_irq_thread,
						IRQF_ONESHOT, dev_name(dev), hw);
		if (ret)
			return ret;
		hw->irq_registered = true;
	}

	if (match->aux_irq_count > RK_MPP_MAX_AUX_IRQS)
		return -E2BIG;
	hw->aux_irq_count = match->aux_irq_count;
	for (i = 0; i < hw->aux_irq_count; i++) {
		struct rk_mpp_aux_irq *aux = &hw->aux_irqs[i];
		const struct rk_mpp_aux_irq_desc *desc = &match->aux_irqs[i];

		if (!desc->name || !desc->handler)
			return -EINVAL;
		aux->irq = platform_get_irq(pdev, desc->index);
		if (aux->irq < 0)
			return aux->irq;
		aux->hw = hw;
		aux->desc = desc;
		ret = devm_request_irq(dev, aux->irq, rk_mpp_hw_aux_irq, 0,
				       desc->name, aux);
		if (ret)
			return ret;
		aux->registered = true;
	}

	ret = rk_mpp_iommu_register_fault_handler(hw);
	if (ret)
		return ret;

	ret = rk_mpp_dma_group_register(hw);
	if (ret)
		goto err_unregister_fault_handler;

	mutex_lock(&rk_mpp_srv.hw_lock);
	if (match->alias) {
		alias_id = of_alias_get_id(dev->of_node, match->alias);
	} else {
		alias_id = -ENODEV;
	}
	ret = rk_mpp_alloc_core_id_locked(&rk_mpp_srv, match, alias_id);
	if (ret < 0)
		goto err_unlock_identity;
	hw->core_id = ret;
	ret = rk_mpp_validate_core_mask_locked(&rk_mpp_srv, match,
					       hw->ccu_node, hw->core_mask);
	if (ret)
		goto err_unlock_identity;
	ret = rk_mpp_hw_init_cluster_locked(hw);
	if (ret)
		goto err_unlock_identity;
	hw->online = true;
	list_add_tail(&hw->link, &rk_mpp_srv.hw_list);
	WARN_ON_ONCE(hw->cluster &&
		     !rk_mpp_cluster_contains_published_view_locked(&rk_mpp_srv,
							       hw->cluster));
	hard_ccu_dma_ready =
		rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(&rk_mpp_srv, hw);
	rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
	mutex_unlock(&rk_mpp_srv.hw_lock);
	if (!hard_ccu_dma_ready)
		dev_err(dev,
			"hard-CCU decoder cores do not share one DMA/IOMMU domain; hardware support disabled\n");

	platform_set_drvdata(pdev, hw);

	dev_info(dev, "bound %s core %d hw_id %#x irq %d regs %d clocks %d%s%s\n",
		 match->name, hw->core_id, hw->hw_id, hw->irq,
		 hw->num_regs, hw->num_clks,
		 hw->ccu_node ? " ccu-gated" : "",
		 rk_mpp_rkvdec2_soft_ccu_enabled(hw) ? " soft-ccu" :
		 rk_mpp_rkvdec2_hard_ccu_enabled(hw) ? " hard-ccu" : "");

	return 0;

err_unlock_identity:
	mutex_unlock(&rk_mpp_srv.hw_lock);
	rk_mpp_dma_group_unregister(hw);
err_unregister_fault_handler:
	while (rk_mpp_iommu_unregister_fault_handler(hw, true)) {
		dev_crit(dev,
			 "probe unwind blocked until IOMMU callback ownership is released\n");
		msleep(1000);
	}

	return dev_err_probe(dev, ret,
			     "duplicate, invalid, or exhausted core identity\n");
}

static void rk_mpp_hw_remove(struct platform_device *pdev)
{
	struct rk_mpp_hw *hw = platform_get_drvdata(pdev);
	struct rk_mpp_hw *ccu = NULL;
	struct rk_mpp_cluster_recovery_result ccu_recovery;
	bool ccu_was_online = false;
	bool dma_unquiesced = false;
	unsigned int stop_attempt = 0;
	int stop_ret = 0;

	mutex_lock(&rk_mpp_srv.hw_lock);
	WRITE_ONCE(hw->online, false);
	list_del_init(&hw->link);
	rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
	mutex_unlock(&rk_mpp_srv.hw_lock);

	/* Only a hard-CCU chain can hold this core's work in another core's job. */
	if (!rk_mpp_hw_is_cluster_coordinator(hw) && hw->ccu_node &&
	    rk_mpp_rkvdec2_hard_ccu_enabled(hw)) {
		/*
		 * An active job pins its exact coordinator even after that CCU
		 * has been made offline or removed from the service list.
		 */
		ccu = rk_mpp_hw_get_active_ccu_if(hw, NULL, 0);
		if (!ccu)
			ccu = rk_mpp_hw_get_ccu_for_core(hw->srv, hw);
	}
retry_stop:
	dma_unquiesced = false;
	stop_ret = 0;
	if (ccu) {
		mutex_lock(&rk_mpp_srv.hw_lock);
		if (ccu->online && !list_empty(&ccu->link)) {
			WRITE_ONCE(ccu->online, false);
			ccu_was_online = true;
			rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
		}
		mutex_unlock(&rk_mpp_srv.hw_lock);
	}

	if (ccu) {
		mutex_lock(&ccu->ccu_recovery_lock);
		stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
		if (!stop_ret)
			stop_ret = rk_mpp_hw_abort_ccu_dependents(ccu,
								  &ccu_recovery, -ENODEV,
								  RK_MPP_TRANSITION_REMOVE);
		if (stop_ret) {
			dma_unquiesced = true;
			rk_mpp_hw_handle_reset_failure(hw, stop_ret);
		}
		mutex_unlock(&ccu->ccu_recovery_lock);
	} else if (rk_mpp_hw_is_cluster_coordinator(hw)) {
		bool chain;

		/*
		 * Encoder and soft-CCU jobs run outside the coordinator and are
		 * stopped core by core; only a chain has a group stop to prove.
		 */
		mutex_lock(&hw->ccu_recovery_lock);
		chain = rk_mpp_hw_has_ccu_chain(hw);
		if (chain)
			stop_ret = rk_mpp_rkvdec2_force_stop_ccu(hw,
								 &ccu_recovery);
		if (!stop_ret)
			stop_ret = rk_mpp_hw_abort_ccu_dependents(hw,
								  chain ? &ccu_recovery :
								  NULL, -ENODEV,
								  RK_MPP_TRANSITION_REMOVE);
		if (stop_ret)
			dma_unquiesced = true;
		mutex_unlock(&hw->ccu_recovery_lock);
	}
	rk_mpp_hw_abort_queued(hw, -ENODEV, RK_MPP_TRANSITION_REMOVE);
	if (!dma_unquiesced) {
		stop_ret = rk_mpp_hw_abort_active(hw, -ENODEV,
						  RK_MPP_TRANSITION_REMOVE);
		if (stop_ret)
			dma_unquiesced = true;
	}
	/*
	 * A submitter already holding run_lock can arm timeout_work after
	 * abort_active()'s initial cancellation but before its job is taken.
	 * With online already false, no new submit can pass after this drain.
	 */
	rk_mpp_hw_cancel_timeout_sync(hw);
	if (rk_mpp_hw_has_quarantined_activation(hw)) {
		dma_unquiesced = true;
		if (!stop_ret)
			stop_ret = -EUCLEAN;
	}
	if (dma_unquiesced) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "unbind retrying: active DMA is not yet stopped or isolated\n");
		/*
		 * Keep the initial hardware reference and provider callback
		 * alive while retrying. Returning would let devres free
		 * MMIO/IRQs below a DMA master whose quiescence was not proved.
		 */
		msleep(1000);
		goto retry_stop;
	}
	while (rk_mpp_iommu_unregister_fault_handler(hw, true)) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "unbind retrying until IOMMU callback ownership is released\n");
		msleep(1000);
	}
	if (ccu) {
		if (ccu_was_online && !dma_unquiesced) {
			mutex_lock(&rk_mpp_srv.hw_lock);
			if (!list_empty(&ccu->link))
				WRITE_ONCE(ccu->online, true);
			rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
			mutex_unlock(&rk_mpp_srv.hw_lock);
		}
		rk_mpp_hw_put(ccu);
	}
	rk_mpp_hw_put(hw);
	wait_for_completion(&hw->released);
	if (hw->irq_registered) {
		/* The fail-fast handler makes balancing safe before IRQ teardown. */
		rk_mpp_hw_restore_irq_depth(hw);
		devm_free_irq(&pdev->dev, hw->irq, hw);
		hw->irq_registered = false;
	}
	for (u32 i = 0; i < hw->aux_irq_count; i++) {
		struct rk_mpp_aux_irq *aux = &hw->aux_irqs[i];

		if (!aux->registered)
			continue;
		devm_free_irq(&pdev->dev, aux->irq, aux);
		aux->registered = false;
	}
	mutex_lock(&rk_mpp_srv.hw_lock);
	WARN_ON_ONCE(rk_mpp_cluster_unregister_member_locked(hw));
	mutex_unlock(&rk_mpp_srv.hw_lock);
	rk_mpp_dma_group_unregister(hw);
}

static void rk_mpp_hw_set_suspend_online(struct rk_mpp_hw *hw, bool online)
{
	mutex_lock(&rk_mpp_srv.hw_lock);
	if (!list_empty(&hw->link))
		WRITE_ONCE(hw->online, online);
	rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
	mutex_unlock(&rk_mpp_srv.hw_lock);
}

static int rk_mpp_hw_suspend(struct device *dev)
{
	struct rk_mpp_hw *hw = dev_get_drvdata(dev);
	unsigned long flags;
	bool busy;
	int ret;

	if (!hw)
		return 0;

	hw->suspend_was_online = READ_ONCE(hw->online);
	rk_mpp_hw_set_suspend_online(hw, false);

	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->lock, flags);
	busy = rk_mpp_hw_active_job_locked(hw) ||
	       hw->iommu_fault_pending;
	spin_unlock_irqrestore(&hw->lock, flags);
	busy |= atomic_read(&hw->queued_job_count) > 0;
	busy |= atomic_read(&hw->power_count) > 0;
	mutex_unlock(&hw->run_lock);
	if (busy) {
		ret = -EBUSY;
		goto restore_online;
	}

	rk_mpp_hw_cancel_timeout_sync(hw);
	flush_work(&hw->iommu_fault_work);
	if (hw->iommu_provider == RK_MPP_IOMMU_VSI) {
		ret = vsi_iommu_prepare_dma(hw->dev);
		if (ret == -EBUSY) {
			flush_work(&hw->iommu_fault_work);
			ret = vsi_iommu_prepare_dma(hw->dev);
		}
		if (ret)
			goto restore_online;
	}
	ret = rk_mpp_iommu_sync_registered_handler(hw);
	if (ret)
		goto restore_online;
	flush_work(&hw->iommu_fault_work);

	/*
	 * The device is offline, so the second check closes the interval in
	 * which a provider callback already in flight could publish fault work
	 * after the first idle snapshot.
	 */
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->lock, flags);
	busy = rk_mpp_hw_active_job_locked(hw) ||
	       hw->iommu_fault_pending;
	spin_unlock_irqrestore(&hw->lock, flags);
	busy |= atomic_read(&hw->queued_job_count) > 0;
	busy |= atomic_read(&hw->power_count) > 0;
	mutex_unlock(&hw->run_lock);
	if (busy) {
		ret = -EBUSY;
		goto restore_online;
	}

	ret = rk_mpp_iommu_unregister_fault_handler(hw, true);
	if (ret) {
		rk_mpp_hw_handle_reset_failure(hw, ret);
		goto restore_online;
	}
	hw->suspend_fault_handler_unregistered = true;
	hw->suspend_irq_disabled = rk_mpp_hw_disable_irq(hw);
	ret = pm_runtime_force_suspend(dev);
	if (ret) {
		int register_ret;

		rk_mpp_hw_enable_irq(hw, hw->suspend_irq_disabled);
		hw->suspend_irq_disabled = false;
		register_ret = rk_mpp_iommu_register_fault_handler(hw);
		if (!register_ret)
			hw->suspend_fault_handler_unregistered = false;
		else
			rk_mpp_hw_handle_reset_failure(hw, register_ret);
		goto restore_online;
	}

	return 0;

restore_online:
	if (hw->suspend_was_online && !READ_ONCE(hw->recovery_failed) &&
	    !READ_ONCE(hw->terminally_stopped)) {
		rk_mpp_hw_set_suspend_online(hw, true);
		schedule_work(&hw->srv->sched_work);
	}
	return ret;
}

static int rk_mpp_hw_resume(struct device *dev)
{
	struct rk_mpp_hw *hw = dev_get_drvdata(dev);
	int ret;

	if (!hw)
		return 0;

	ret = pm_runtime_force_resume(dev);
	if (ret)
		return ret;
	if (hw->suspend_fault_handler_unregistered) {
		ret = rk_mpp_iommu_register_fault_handler(hw);
		if (ret) {
			rk_mpp_hw_handle_reset_failure(hw, ret);
			return ret;
		}
		hw->suspend_fault_handler_unregistered = false;
	}
	rk_mpp_hw_enable_irq(hw, hw->suspend_irq_disabled);
	hw->suspend_irq_disabled = false;

	if (hw->suspend_was_online && !READ_ONCE(hw->recovery_failed) &&
	    !READ_ONCE(hw->terminally_stopped)) {
		rk_mpp_hw_set_suspend_online(hw, true);
		schedule_work(&hw->srv->sched_work);
	}

	return 0;
}

static void rk_mpp_hw_shutdown(struct platform_device *pdev)
{
	struct rk_mpp_hw *hw = platform_get_drvdata(pdev);
	unsigned int stop_attempt = 0;
	int stop_ret;

	if (!hw)
		return;

	rk_mpp_hw_set_suspend_online(hw, false);
	rk_mpp_hw_abort_queued(hw, -ESHUTDOWN,
			       RK_MPP_TRANSITION_SHUTDOWN);
retry_stop:
	/*
	 * A failed coordinator stop leaves its jobs in their slots.  Do not let
	 * the per-core abort retire one of them on a core-only proof.
	 */
	stop_ret = rk_mpp_hw_shutdown_hard_ccu(hw);
	if (!stop_ret)
		stop_ret = rk_mpp_hw_abort_active(hw, -ESHUTDOWN,
						  RK_MPP_TRANSITION_SHUTDOWN);
	rk_mpp_hw_cancel_timeout_sync(hw);
	if (rk_mpp_hw_has_quarantined_activation(hw)) {
		dev_crit(hw->dev,
			 "shutdown retaining quarantined DMA ownership until reboot\n");
		rk_mpp_hw_disable_irq(hw);
		return;
	}
	if (stop_ret) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "shutdown retrying until active DMA is stopped or isolated: %d\n",
				 stop_ret);
		msleep(1000);
		goto retry_stop;
	}

	rk_mpp_hw_disable_irq(hw);
	while (rk_mpp_iommu_unregister_fault_handler(hw, true)) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "shutdown retrying until IOMMU callback ownership is released\n");
		msleep(1000);
	}
}

static DEFINE_SIMPLE_DEV_PM_OPS(rk_mpp_hw_pm_ops,
				rk_mpp_hw_suspend, rk_mpp_hw_resume);

struct platform_driver rk_mpp_hw_driver = {
	.probe = rk_mpp_hw_probe,
	.remove = rk_mpp_hw_remove,
	.shutdown = rk_mpp_hw_shutdown,
	.driver = {
		.name = "rk-mpp-rewrite-hw",
		.of_match_table = rk_mpp_hw_of_match,
		.pm = pm_ptr(&rk_mpp_hw_pm_ops),
	},
};
