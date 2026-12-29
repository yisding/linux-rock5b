// SPDX-License-Identifier: GPL-2.0-only
/*
 * DMA groups, permanent isolation of a core that cannot be stopped, the IOMMU
 * fault callback and the refresh after a reset.
 *
 * Locking: dma_group_lock protects the groups; fault_lock the list the callback searches.
 * Does not: translate register values (mpp_image.c).
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_hw.h"
#include "mpp_iommu.h"
#include "mpp_power.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_run.h"
#include "mpp_topology.h"

static struct rk_mpp_dma_group *
rk_mpp_dma_group_find_locked(struct rk_mpp_service *srv,
			     struct iommu_group *group)
{
	struct rk_mpp_dma_group *dma_group;

	lockdep_assert_held(&srv->dma_group_lock);

	list_for_each_entry(dma_group, &srv->dma_groups, link) {
		if (dma_group->group == group)
			return dma_group;
	}

	return NULL;
}

static int rk_mpp_dma_group_validate_device(struct device *dev, void *data)
{
	const struct of_device_id *match;

	match = of_match_device(rk_mpp_hw_of_match, dev);
	if (!match)
		return -EXDEV;
	if (!dev->iommu || dev->iommu->require_direct)
		return -EPERM;

	return 0;
}

int rk_mpp_dma_group_register(struct rk_mpp_hw *hw)
{
	struct rk_mpp_service *srv = hw->srv;
	struct iommu_domain *attached_domain;
	struct rk_mpp_dma_group *dma_group;
	struct iommu_group *group;
	int ret;

	INIT_LIST_HEAD(&hw->iommu.group_link);
	group = iommu_group_get(hw->dev);
	if (!group)
		return 0;

	attached_domain = iommu_get_domain_for_dev(hw->dev);
	if (!attached_domain ||
	    (!iommu_is_dma_domain(attached_domain) &&
	     attached_domain->type != IOMMU_DOMAIN_IDENTITY)) {
		ret = -EIO;
		goto err_put_group;
	}

	mutex_lock(&srv->dma_group_lock);
	dma_group = rk_mpp_dma_group_find_locked(srv, group);
	if (dma_group) {
		if (dma_group->isolated ||
		    attached_domain != dma_group->dma_domain ||
		    iommu_get_domain_for_dev(hw->dev) !=
			    dma_group->dma_domain) {
			ret = -EIO;
			goto err_unlock;
		}

		hw->iommu.group = dma_group;
		list_add_tail(&hw->iommu.group_link, &dma_group->members);
		dma_group->member_count++;
		mutex_unlock(&srv->dma_group_lock);
		iommu_group_put(group);
		return 0;
	}

	ret = iommu_group_for_each_dev(group, NULL,
				       rk_mpp_dma_group_validate_device);
	if (ret)
		goto err_unlock;

	dma_group = kzalloc(sizeof(*dma_group), GFP_KERNEL);
	if (!dma_group) {
		ret = -ENOMEM;
		goto err_unlock;
	}
	dma_group->isolate_domain = iommu_paging_domain_alloc(hw->dev);
	if (IS_ERR(dma_group->isolate_domain)) {
		ret = PTR_ERR(dma_group->isolate_domain);
		kfree(dma_group);
		goto err_unlock;
	}

	INIT_LIST_HEAD(&dma_group->members);
	dma_group->group = group;
	dma_group->dma_domain = attached_domain;
	dma_group->id = ++srv->dma_group_seq;
	dma_group->member_count = 1;
	hw->iommu.group = dma_group;
	list_add_tail(&hw->iommu.group_link, &dma_group->members);
	list_add_tail(&dma_group->link, &srv->dma_groups);
	mutex_unlock(&srv->dma_group_lock);

	return 0;

err_unlock:
	mutex_unlock(&srv->dma_group_lock);
err_put_group:
	iommu_group_put(group);
	return dev_err_probe(hw->dev, ret,
			     "DMA group cannot provide terminal isolation\n");
}

void rk_mpp_dma_group_unregister(struct rk_mpp_hw *hw)
{
	struct rk_mpp_dma_group *dma_group = hw->iommu.group;
	struct rk_mpp_service *srv = hw->srv;
	bool release = false;

	if (!dma_group)
		return;

	mutex_lock(&srv->dma_group_lock);
	if (!list_empty(&hw->iommu.group_link)) {
		list_del_init(&hw->iommu.group_link);
		dma_group->member_count--;
	}
	hw->iommu.group = NULL;
	if (!dma_group->member_count && !dma_group->isolated) {
		list_del_init(&dma_group->link);
		release = true;
	}
	mutex_unlock(&srv->dma_group_lock);

	if (!release)
		return;

	iommu_domain_free(dma_group->isolate_domain);
	iommu_group_put(dma_group->group);
	kfree(dma_group);
}

/*
 * Permanently switch the complete IOMMU group to a preallocated empty domain.
 * Reset failure is a fatal hardware event, so this driver intentionally never
 * restores a poisoned group: doing so could reopen DMA from a coordinator or
 * sibling core whose stop was never proved. A later probe detects the
 * non-default domain and fails; reboot is the recovery boundary.
 */
static int rk_mpp_dma_group_isolate(struct rk_mpp_hw *hw, int error)
{
	struct rk_mpp_dma_group *dma_group = hw->iommu.group;
	struct rk_mpp_service *srv = hw->srv;
	struct rk_mpp_hw *member;
	int ret;

	if (!dma_group)
		return -ENODEV;

	mutex_lock(&srv->dma_group_lock);
	if (dma_group->isolated) {
		mutex_unlock(&srv->dma_group_lock);
		return 0;
	}

	ret = iommu_group_for_each_dev(dma_group->group, NULL,
				       rk_mpp_dma_group_validate_device);
	if (ret)
		goto err_unlock;
	if (iommu_get_domain_for_dev(hw->dev) != dma_group->dma_domain) {
		ret = -EBUSY;
		goto err_unlock;
	}

	/*
	 * Bar admission on every bound client before changing the group-wide
	 * translation. Existing jobs retain their resources until the empty
	 * domain is attached; their timeout/removal paths can then finish them.
	 */
	list_for_each_entry(member, &dma_group->members, iommu.group_link)
		rk_mpp_hw_fail(member, error);

	ret = iommu_attach_group(dma_group->isolate_domain,
				 dma_group->group);
	if (ret)
		goto err_unlock;
	if (iommu_get_domain_for_dev(hw->dev) !=
	    dma_group->isolate_domain) {
		ret = -EIO;
		goto err_unlock;
	}

	dma_group->isolated = true;
	list_for_each_entry(member, &dma_group->members, iommu.group_link)
		WRITE_ONCE(member->power.terminally_stopped, true);
	mutex_unlock(&srv->dma_group_lock);

	dev_crit(hw->dev,
		 "DMA group permanently isolated after terminal recovery failure\n");
	return 0;

err_unlock:
	mutex_unlock(&srv->dma_group_lock);
	return ret;
}

void rk_mpp_dma_groups_destroy(struct rk_mpp_service *srv)
{
	struct rk_mpp_dma_group *dma_group;
	struct rk_mpp_dma_group *tmp;
	LIST_HEAD(orphaned);

	mutex_lock(&srv->dma_group_lock);
	list_splice_init(&srv->dma_groups, &orphaned);
	mutex_unlock(&srv->dma_group_lock);

	list_for_each_entry_safe(dma_group, tmp, &orphaned, link) {
		list_del_init(&dma_group->link);
		WARN_ON_ONCE(dma_group->member_count);
		if (dma_group->isolated) {
			/*
			 * The group still references this domain. Leaking the
			 * domain and group reference is deliberate: freeing or
			 * detaching either would reopen DMA after an unproved
			 * hardware stop.
			 */
			pr_crit("leaving terminally isolated DMA group wedged until reboot\n");
		} else {
			iommu_domain_free(dma_group->isolate_domain);
			iommu_group_put(dma_group->group);
		}
		kfree(dma_group);
	}
}

int rk_mpp_hw_terminal_isolate(struct rk_mpp_hw *hw)
{
	bool power_off;
	int dma_ret;

	/*
	 * A completed local proof is permanent: an empty group stays attached,
	 * while a physical power-off has already destroyed coordinator state.
	 * Do not invalidate that proof if a shared genpd is repowered later.
	 */
	if (READ_ONCE(hw->power.terminally_stopped) &&
	    READ_ONCE(hw->power.terminally_drained))
		return 0;

	dma_ret = rk_mpp_dma_group_isolate(hw, -EIO);
	power_off = rk_mpp_hw_terminal_drain_power(hw);
	/*
	 * A core with an IOMMU group must remain blocked even if its shared
	 * power domain happens to be off now: a sibling or coordinator can
	 * repower that domain later. Physical power-off is a terminal proof
	 * only for coordinator devices which have no DMA group of their own.
	 */
	if ((!hw->iommu.group && power_off) || (hw->iommu.group && !dma_ret)) {
		WRITE_ONCE(hw->power.terminally_stopped, true);
		return 0;
	}

	dev_crit(hw->dev,
		 "cannot prove terminal DMA isolation (IOMMU %d, genpd on)\n",
		 dma_ret);
	return dma_ret == -ENODEV ? -EIO : dma_ret;
}

/*
 * Drop the cached translations of @hw's domain.  Every core attached to the
 * domain shares them, so one call serves all of them.
 */
void rk_mpp_iommu_flush(struct rk_mpp_hw *hw)
{
	if (hw->iommu.domain && hw->iommu.domain->ops)
		iommu_flush_iotlb_all(hw->iommu.domain);
}

/*
 * Put the MMU serving @hw back into translation after @hw's reset. The reset
 * pulses the block that embeds the MMU, so this has to be a per-device
 * reprogram of directory address, fault interrupts and paging; a domain-wide
 * IOTLB flush restores none of those and cannot fail. The Rockchip restore
 * replays the provider's enable sequence, so its callers hold dma_group_lock
 * to keep the group-wide isolation attach out.
 *
 * That sequence takes the MMU through paging off, which is bypass on this IP,
 * so it may run only behind a reset this driver issued on @hw (@core_reset):
 * the pulse is what proves the core's DMA stopped, and what makes a reprogram
 * necessary. A refresh that no reset of @hw precedes keeps the flush. Whoever
 * retired the job in that case either reset and restored the core or never
 * started it, and in HARD-CCU mode the coordinator may already be running a
 * peer's descriptor on the core.
 *
 * Only a reset issued by this driver is followed by the restore. A core that
 * resets itself on a status its backend does not treat as an error, as RKVDEC2
 * does for a bus error outside err_mask, completes its job without a reset
 * pulse and so without a restore. Whether such a self-reset reaches the MMU
 * is not known.
 */
int
__rk_mpp_hw_refresh_iommu(struct rk_mpp_hw *hw, struct rk_mpp_service *srv,
			  bool core_reset)
{
	int ret = 0;

	if (!hw->iommu.domain)
		return 0;

	switch (hw->iommu.provider) {
	case RK_MPP_IOMMU_VSI:
		ret = vsi_iommu_refresh(hw->dev);
		break;
	case RK_MPP_IOMMU_ROCKCHIP:
		if (core_reset) {
			ret = rockchip_iommu_restore(hw->dev);
			break;
		}
		fallthrough;
	default:
		rk_mpp_iommu_flush(hw);
		break;
	}
	if (ret)
		return ret;
	if (srv)
		atomic_inc(&srv->counters.iommu_refresh_count);

	return 0;
}

int rk_mpp_hw_refresh_iommu(struct rk_mpp_hw *hw,
			    struct rk_mpp_job *job, bool core_reset)
{
	struct rk_mpp_service *srv = job && job->session ?
					     job->session->srv : hw->srv;
	int ret = 0;

	lockdep_assert_held(&hw->run_lock);
	if (READ_ONCE(hw->power.terminally_stopped) ||
	    READ_ONCE(hw->power.terminally_drained))
		return 0;
	if (!core_reset || hw->iommu.provider != RK_MPP_IOMMU_ROCKCHIP)
		return __rk_mpp_hw_refresh_iommu(hw, srv, core_reset);

	/*
	 * A sibling sharing this core's IOMMU group can attach the isolation
	 * domain to every member while holding only dma_group_lock, which
	 * reprograms this core's MMU too. Never interleave the restore with
	 * that attach; once it has run there is nothing left to restore.
	 */
	mutex_lock(&hw->srv->dma_group_lock);
	if (!READ_ONCE(hw->power.terminally_stopped))
		ret = __rk_mpp_hw_refresh_iommu(hw, srv, true);
	mutex_unlock(&hw->srv->dma_group_lock);

	return ret;
}

VISIBLE_IF_KUNIT struct rk_mpp_hw *
rk_mpp_iommu_find_fault_hw(struct list_head *fault_hws,
			   struct iommu_domain *domain,
			   struct device *iommu_dev)
{
	struct rk_mpp_hw *fallback = NULL;
	struct rk_mpp_hw *hw;

	list_for_each_entry(hw, fault_hws, iommu.fault_link) {
		if (hw->iommu.domain != domain)
			continue;

		if (!fallback)
			fallback = hw;
		if (iommu_dev && (hw->dev == iommu_dev || (iommu_dev->of_node &&
							   hw->iommu.node ==
							   iommu_dev->of_node)))
			return hw;
	}

	/* A reported source must match exactly within a shared domain. */
	return iommu_dev ? NULL : fallback;
}

static int rk_mpp_iommu_fault_handler(struct iommu_domain *domain,
				      struct device *iommu_dev,
				      unsigned long iova, int status,
				      void *arg)
{
	struct rk_mpp_service *srv = arg;
	struct rk_mpp_hw *source = NULL;
	struct rk_mpp_hw *target = NULL;
	unsigned long flags;
	u32 descriptor_iova = 0;
	bool descriptor_valid = false;

	atomic_inc(&srv->counters.iommu_fault_count);

	spin_lock_irqsave(&srv->fault_lock, flags);
	source = rk_mpp_iommu_find_fault_hw(&srv->fault_hws, domain,
					    iommu_dev);
	if (source) {
		target = source;
		descriptor_valid = rk_mpp_hard_fault_descriptor_iova(
			source, &descriptor_iova);
		target = rk_mpp_hard_fault_owner(&srv->fault_hws, source,
						 descriptor_iova, descriptor_valid);
		rk_mpp_hw_get(target);
		if (rk_mpp_hw_mark_iommu_fault(target))
			schedule_work(&target->iommu_fault_work);
		if (target != source)
			dev_err_ratelimited(source->dev,
					    "IOMMU fault iova %#lx status %#x descriptor %#x; recovering owner %s\n",
					    iova, status, descriptor_iova,
					    dev_name(target->dev));
		else
			dev_err_ratelimited(source->dev,
					    "IOMMU fault iova %#lx status %#x\n",
					    iova, status);
	}
	spin_unlock_irqrestore(&srv->fault_lock, flags);
	if (target)
		rk_mpp_debug_record_active(target, RK_MPP_DEBUG_IOMMU_FAULT,
					   -EIO, status, iova);

	if (!source) {
		pr_err_ratelimited("unmatched IOMMU fault iova %#lx status %#x\n",
				   iova, status);
		return -ENODEV;
	}
	rk_mpp_hw_put(target);

	return 0;
}

int rk_mpp_iommu_register_fault_handler(struct rk_mpp_hw *hw)
{
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	int ret;

	hw->iommu.domain = iommu_get_domain_for_dev(hw->dev);
	if (!hw->iommu.domain)
		return 0;

	/*
	 * Publish the lookup entry before the provider can invoke the callback.
	 * Provider identity must also be visible before making that callback
	 * callable, including a pending-fault replay performed by the setter.
	 */
	spin_lock_irqsave(&srv->fault_lock, flags);
	list_add_tail(&hw->iommu.fault_link, &srv->fault_hws);
	spin_unlock_irqrestore(&srv->fault_lock, flags);

	WRITE_ONCE(hw->iommu.provider, RK_MPP_IOMMU_ROCKCHIP);
	ret = rockchip_iommu_set_fault_handler(hw->dev,
					       rk_mpp_iommu_fault_handler, srv);
	if (ret == -ENODEV) {
		WRITE_ONCE(hw->iommu.provider, RK_MPP_IOMMU_VSI);
		ret = vsi_iommu_set_fault_handler(hw->dev,
						  rk_mpp_iommu_fault_handler,
						  srv);
	}
	if (ret) {
		WRITE_ONCE(hw->iommu.provider, RK_MPP_IOMMU_NONE);
		spin_lock_irqsave(&srv->fault_lock, flags);
		list_del_init(&hw->iommu.fault_link);
		spin_unlock_irqrestore(&srv->fault_lock, flags);
		return dev_err_probe(hw->dev, ret,
				     "no supported unregisterable IOMMU fault handler\n");
	}
	hw->iommu.handler_registered = true;

	return 0;
}

int
rk_mpp_iommu_unregister_fault_handler(struct rk_mpp_hw *hw,
				      bool dma_quiesced)
{
	struct rk_mpp_service *srv = hw->srv;
	enum rk_mpp_iommu_provider provider = hw->iommu.provider;
	unsigned long flags;
	int ret;

	if (!hw->iommu.handler_registered)
		return 0;

	/*
	 * Reverse registration: stop future callbacks, drain any callback that
	 * already snapshotted the handler while fault_link is still visible,
	 * then unpublish the lookup entry and finish its refresh owner work.
	 */
	switch (provider) {
	case RK_MPP_IOMMU_ROCKCHIP:
		ret = rockchip_iommu_set_fault_handler(hw->dev, NULL, NULL);
		break;
	case RK_MPP_IOMMU_VSI:
		ret = vsi_iommu_set_fault_handler(hw->dev, NULL, NULL);
		break;
	default:
		ret = -ENODEV;
		break;
	}
	if (ret) {
		dev_err(hw->dev, "failed to clear IOMMU fault handler: %pe\n",
			ERR_PTR(ret));
		return ret;
	}

	if (provider == RK_MPP_IOMMU_VSI)
		ret = vsi_iommu_sync_fault_handler(hw->dev);
	else
		ret = rockchip_iommu_sync_fault_handler(hw->dev);
	if (ret) {
		dev_err(hw->dev, "failed to synchronize IOMMU fault handler: %pe\n",
			ERR_PTR(ret));
		return ret;
	}

	spin_lock_irqsave(&srv->fault_lock, flags);
	if (!list_empty(&hw->iommu.fault_link))
		list_del_init(&hw->iommu.fault_link);
	spin_unlock_irqrestore(&srv->fault_lock, flags);

	flush_work(&hw->iommu_fault_work);
	if (provider == RK_MPP_IOMMU_VSI && dma_quiesced)
		vsi_iommu_clear_fault(hw->dev);
	WRITE_ONCE(hw->iommu.provider, RK_MPP_IOMMU_NONE);
	hw->iommu.handler_registered = false;

	return 0;
}

int rk_mpp_iommu_sync_registered_handler(struct rk_mpp_hw *hw)
{
	if (!hw->iommu.handler_registered)
		return 0;

	switch (READ_ONCE(hw->iommu.provider)) {
	case RK_MPP_IOMMU_ROCKCHIP:
		return rockchip_iommu_sync_fault_handler(hw->dev);
	case RK_MPP_IOMMU_VSI:
		return vsi_iommu_sync_fault_handler(hw->dev);
	default:
		return -ENODEV;
	}
}
