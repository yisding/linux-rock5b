// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal Rockchip MPP service compatibility rewrite.
 *
 * This is an ABI-first char device for /dev/mpp_service.  It deliberately
 * keeps the BSP userspace ABI while rebuilding the RK3588 execution paths on
 * top of public DMA/IOMMU APIs.
 *
 * Provenance: an independent implementation written against the Rockchip BSP
 * driver as a behavioural reference. No BSP source is compiled, adapted, or
 * copied here; register offsets, bit positions and table contents are
 * functional facts about the silicon, and the comments that depend on a BSP
 * contract name the file and function they were derived from. This is not a
 * Chinese-wall reimplementation and does not claim to be.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debugfs.h"
#include "mpp_drv.h"
#include "mpp_hw.h"
#include "mpp_ioctl.h"
#include "mpp_iommu.h"
#include "mpp_procfs.h"
#include "mpp_reset.h"
#include "mpp_sched.h"
#include "mpp_session.h"
#include "mpp_topology.h"

static struct rk_mpp_service rk_mpp_srv;

static struct rk_mpp_debug_event rk_mpp_debug_events[RK_MPP_DEBUG_EVENT_COUNT];

struct rk_mpp_service *rk_mpp_service(void)
{
	return &rk_mpp_srv;
}

VISIBLE_IF_KUNIT void rk_mpp_service_state_init(struct rk_mpp_service *srv)
{
	memset(srv, 0, sizeof(*srv));
	mutex_init(&srv->hw_lock);
	mutex_init(&srv->dma_group_lock);
	mutex_init(&srv->sched_lock);
	mutex_init(&srv->quarantine_lock);
	mutex_init(&srv->rkvenc_dchs_lifecycle_lock);
	spin_lock_init(&srv->fault_lock);
	spin_lock_init(&srv->rkvenc_dchs_lock);
	raw_spin_lock_init(&srv->debug_lock);
	WRITE_ONCE(srv->debug_ready, true);
	INIT_LIST_HEAD(&srv->hw_list);
	INIT_LIST_HEAD(&srv->dma_groups);
	INIT_LIST_HEAD(&srv->fault_hws);
	INIT_LIST_HEAD(&srv->queued_jobs);
	INIT_LIST_HEAD(&srv->quarantined_activations);
	INIT_WORK(&srv->sched_work, rk_mpp_scheduler_work);
}

const struct file_operations rk_mpp_fops = {
	.owner		= THIS_MODULE,
	.open		= rk_mpp_open,
	.release	= rk_mpp_release,
	.unlocked_ioctl	= rk_mpp_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= rk_mpp_ioctl,
#endif
	.llseek		= noop_llseek,
};

static void rk_mpp_unregister_hw(struct rk_mpp_service *srv)
{
	platform_driver_unregister(&rk_mpp_hw_driver);
	rk_mpp_clusters_destroy(srv);
	rk_mpp_reset_domains_destroy(srv);
	rk_mpp_dma_groups_destroy(srv);
	flush_work(&srv->sched_work);
	WRITE_ONCE(srv->debug_ready, false);
}

static int __init rk_mpp_init(void)
{
	struct rk_mpp_service *srv = &rk_mpp_srv;
	int ret;

	rk_mpp_service_state_init(srv);
	srv->debug_events = rk_mpp_debug_events;

	ret = platform_driver_register(&rk_mpp_hw_driver);
	if (ret)
		return ret;

	srv->miscdev.minor = MISC_DYNAMIC_MINOR;
	srv->miscdev.name = "mpp_service";
	srv->miscdev.fops = &rk_mpp_fops;

	ret = misc_register(&srv->miscdev);
	if (ret)
		goto err_unregister_hw;

	ret = rk_mpp_create_procfs(srv);
	if (ret)
		goto err_deregister_misc;

	rk_mpp_debugfs_init(srv);

	pr_info("registered /dev/mpp_service (%s), hw_support=0x%08x\n",
		RK_MPP_REWRITE_VERSION, srv->hw_support);
	return 0;

err_deregister_misc:
	misc_deregister(&srv->miscdev);
err_unregister_hw:
	rk_mpp_unregister_hw(srv);
	return ret;
}

static void __exit rk_mpp_exit(void)
{
	struct rk_mpp_service *srv = &rk_mpp_srv;

	rk_mpp_remove_procfs(srv);
	rk_mpp_debugfs_exit(srv);
	misc_deregister(&srv->miscdev);
	rk_mpp_unregister_hw(srv);
}

module_init(rk_mpp_init);
module_exit(rk_mpp_exit);

MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Minimal Rockchip MPP service compatibility rewrite");
MODULE_AUTHOR("Yi Ding <yi.s.ding@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_VERSION(RK_MPP_REWRITE_VERSION);
