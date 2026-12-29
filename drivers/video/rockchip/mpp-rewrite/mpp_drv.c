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

struct rk_mpp_service rk_mpp_srv;

static struct rk_mpp_debug_event
	rk_mpp_debug_events[RK_MPP_DEBUG_EVENT_COUNT];

static bool rk_mpp_runtime_registered;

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
	if (srv == &rk_mpp_srv) {
		memset(rk_mpp_debug_events, 0, sizeof(rk_mpp_debug_events));
		srv->debug_events = rk_mpp_debug_events;
	}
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

static int rk_mpp_runtime_register(void)
{
	int ret;
	u32 i;

	rk_mpp_service_state_init(&rk_mpp_srv);

	ret = platform_driver_register(&rk_mpp_hw_driver);
	if (ret)
		return ret;

	rk_mpp_srv.miscdev.minor = MISC_DYNAMIC_MINOR;
	rk_mpp_srv.miscdev.name = "mpp_service";
	rk_mpp_srv.miscdev.fops = &rk_mpp_fops;

	ret = misc_register(&rk_mpp_srv.miscdev);
	if (ret)
		goto err_unregister_hw;

	ret = rk_mpp_create_procfs(&rk_mpp_srv);
	if (ret)
		goto err_deregister_misc;

	rk_mpp_srv.debugfs_root = debugfs_create_dir("rk_mpp_rewrite", NULL);
	debugfs_create_file("state", 0400, rk_mpp_srv.debugfs_root,
			    &rk_mpp_srv, &rk_mpp_debug_state_fops);
	debugfs_create_file("events", 0600, rk_mpp_srv.debugfs_root,
			    &rk_mpp_srv, &rk_mpp_debug_events_fops);
	debugfs_create_u32("trace_mask", 0644, rk_mpp_srv.debugfs_root,
			   &rk_mpp_srv.debug_trace_mask);
	debugfs_create_u32("hw_support", 0444, rk_mpp_srv.debugfs_root,
			   &rk_mpp_srv.hw_support);
	debugfs_create_u32("bound_hw_count", 0444, rk_mpp_srv.debugfs_root,
			   &rk_mpp_srv.bound_hw_count);
	for (i = 0; i < ARRAY_SIZE(rk_mpp_counters); i++)
		debugfs_create_atomic_t(rk_mpp_counters[i].name, 0444,
					rk_mpp_srv.debugfs_root,
					rk_mpp_counter(&rk_mpp_srv, i));
	rk_mpp_debugfs_create_core_counts("scheduled",
					  rk_mpp_srv.scheduled_core_count);
	rk_mpp_debugfs_create_core_counts("dispatched",
					  rk_mpp_srv.dispatched_core_count);
	rk_mpp_debugfs_create_core_counts("reset",
					  rk_mpp_srv.reset_core_count);
	rk_mpp_debugfs_create_core_counts("reset_deassert",
					  rk_mpp_srv.reset_deassert_core_count);
	rk_mpp_debugfs_create_core_counts("started",
					  rk_mpp_srv.started_core_count);
	rk_mpp_debugfs_create_atomic64("hw_total_ns", &rk_mpp_srv.hw_total_ns);
	rk_mpp_debugfs_create_atomic64("hw_max_ns", &rk_mpp_srv.hw_max_ns);
	rk_mpp_debugfs_create_core_times("hw_total_ns",
					 rk_mpp_srv.hw_total_core_ns);
	rk_mpp_debugfs_create_core_times("hw_max_ns",
					 rk_mpp_srv.hw_max_core_ns);
	rk_mpp_debugfs_create_atomic64("av1_vcd_to_afbc_observed_max_ns",
				       &rk_mpp_srv.av1_vcd_to_afbc_observed_max_ns);

	pr_info("registered /dev/mpp_service (%s), hw_support=0x%08x\n",
		RK_MPP_REWRITE_VERSION, rk_mpp_srv.hw_support);

	rk_mpp_runtime_registered = true;
	return 0;

err_deregister_misc:
	misc_deregister(&rk_mpp_srv.miscdev);
err_unregister_hw:
	platform_driver_unregister(&rk_mpp_hw_driver);
	rk_mpp_clusters_destroy(&rk_mpp_srv);
	rk_mpp_reset_domains_destroy(&rk_mpp_srv);
	rk_mpp_dma_groups_destroy();
	WRITE_ONCE(rk_mpp_srv.debug_ready, false);
	return ret;
}

static void rk_mpp_runtime_unregister(void)
{
	if (!rk_mpp_runtime_registered)
		return;

	rk_mpp_runtime_registered = false;
	rk_mpp_remove_procfs(&rk_mpp_srv);
	debugfs_remove_recursive(rk_mpp_srv.debugfs_root);
	misc_deregister(&rk_mpp_srv.miscdev);
	platform_driver_unregister(&rk_mpp_hw_driver);
	rk_mpp_clusters_destroy(&rk_mpp_srv);
	rk_mpp_reset_domains_destroy(&rk_mpp_srv);
	rk_mpp_dma_groups_destroy();
	flush_work(&rk_mpp_srv.sched_work);
	WRITE_ONCE(rk_mpp_srv.debug_ready, false);
}

static int __init rk_mpp_init(void)
{
	return rk_mpp_runtime_register();
}

static void __exit rk_mpp_exit(void)
{
	rk_mpp_runtime_unregister();
}

module_init(rk_mpp_init);

module_exit(rk_mpp_exit);

MODULE_IMPORT_NS("DMA_BUF");

MODULE_DESCRIPTION("Minimal Rockchip MPP service compatibility rewrite");

MODULE_AUTHOR("Yi Ding <yi.s.ding@gmail.com>");

MODULE_LICENSE("GPL");

MODULE_VERSION(RK_MPP_REWRITE_VERSION);
