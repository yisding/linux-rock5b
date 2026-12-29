// SPDX-License-Identifier: GPL-2.0-only
/*
 * The list of cores: references, which cores may take jobs, choosing one, finding
 * a core's coordinator, and barring a core whose recovery failed.
 *
 * Locking: hw_lock protects the list, the online flag and the support mask.
 * Does not: start or stop a core.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_irq.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_run.h"
#include "mpp_sched.h"
#include "mpp_topology.h"

bool rk_mpp_hw_is_cluster_coordinator(const struct rk_mpp_hw *hw)
{
	return hw && hw->match && hw->match->type == RK_MPP_DEVICE_BUTT;
}

static struct device_node *
rk_mpp_hw_cluster_identity(const struct rk_mpp_hw *hw)
{
	if (!hw)
		return NULL;
	if (hw->ccu_node)
		return hw->ccu_node;
	if (rk_mpp_hw_is_cluster_coordinator(hw) && hw->dev)
		return hw->dev->of_node;

	return NULL;
}

VISIBLE_IF_KUNIT void rk_mpp_cluster_init(struct rk_mpp_cluster *cluster,
					  struct device_node *node)
{
	cluster->node = node;
	cluster->member_type = RK_MPP_DEVICE_BUTT;
	INIT_LIST_HEAD(&cluster->members);
}

int rk_mpp_cluster_validate_ccu(const struct rk_mpp_cluster *cluster,
				const struct rk_mpp_hw *ccu)
{
	if (!cluster || !ccu)
		return -EINVAL;
	if (READ_ONCE(ccu->cluster) != cluster ||
	    READ_ONCE(cluster->coordinator) != ccu)
		return -EXDEV;

	return 0;
}

int rk_mpp_cluster_validate_job(const struct rk_mpp_cluster *cluster,
				const struct rk_mpp_job *job)
{
	int ret;

	if (!job || !job->current_activation->selected_hw)
		return -EINVAL;
	ret = rk_mpp_cluster_validate_ccu(cluster, rk_mpp_job_resources(job)->rkvdec_ccu);
	if (ret)
		return ret;
	if (READ_ONCE(job->current_activation->selected_hw->cluster) != cluster)
		return -EXDEV;

	return 0;
}

/* The caller transfers one OF-node reference only when a slot is added. */
VISIBLE_IF_KUNIT struct rk_mpp_cluster *
rk_mpp_cluster_get_locked(struct rk_mpp_service *srv,
			  struct device_node *node, bool *added)
{
	struct rk_mpp_cluster *cluster;
	u32 i;

	lockdep_assert_held(&srv->hw_lock);
	*added = false;
	for (i = 0; i < srv->cluster_count; i++) {
		cluster = &srv->clusters[i];
		if (cluster->node == node)
			return cluster;
	}
	if (srv->cluster_count >= ARRAY_SIZE(srv->clusters))
		return ERR_PTR(-ENOSPC);

	cluster = &srv->clusters[srv->cluster_count++];
	rk_mpp_cluster_init(cluster, node);
	*added = true;

	return cluster;
}

static void rk_mpp_cluster_rebuild_locked(struct rk_mpp_cluster *cluster)
{
	struct rk_mpp_reset_domain *reset_domain = NULL;
	struct rk_mpp_hw *coordinator = NULL;
	struct rk_mpp_hw *member;

	cluster->member_type = RK_MPP_DEVICE_BUTT;
	cluster->member_count = 0;
	cluster->core_count = 0;

	list_for_each_entry(member, &cluster->members, cluster_link) {
		cluster->member_count++;
		if (rk_mpp_hw_is_cluster_coordinator(member)) {
			/*
			 * A replacement may attach while the old coordinator is
			 * draining after leaving hw_list. The newest attachment is
			 * the construction view; two published coordinators remain
			 * an invariant violation.
			 */
			WARN_ON_ONCE(coordinator &&
				     (READ_ONCE(coordinator->online) ||
				      !list_empty(&coordinator->link)) &&
				     (READ_ONCE(member->online) ||
				      !list_empty(&member->link)));
			coordinator = member;
		} else {
			if (cluster->core_count)
				WARN_ON_ONCE(cluster->member_type !=
					     member->match->type);
			else
				cluster->member_type = member->match->type;
			cluster->core_count++;
		}

		if (reset_domain)
			WARN_ON_ONCE(reset_domain != member->reset_domain);
		else
			reset_domain = member->reset_domain;
	}

	/* A sibling core may be starting a job: it must never see these empty. */
	WRITE_ONCE(cluster->coordinator, coordinator);
	WRITE_ONCE(cluster->reset_domain, reset_domain);
}

VISIBLE_IF_KUNIT int
rk_mpp_cluster_register_member_locked(struct rk_mpp_cluster *cluster,
				      struct rk_mpp_hw *hw)
{
	struct device_node *identity = rk_mpp_hw_cluster_identity(hw);
	bool coordinator = rk_mpp_hw_is_cluster_coordinator(hw);

	lockdep_assert_held(&hw->srv->hw_lock);
	if (!identity || identity != cluster->node || !hw->reset_domain)
		return -EINVAL;
	if (hw->cluster || !list_empty(&hw->cluster_link))
		return -EEXIST;
	if (coordinator && cluster->coordinator &&
	    (READ_ONCE(cluster->coordinator->online) ||
	     !list_empty(&cluster->coordinator->link)))
		return -EEXIST;
	if (!coordinator && cluster->core_count &&
	    cluster->member_type != hw->match->type)
		return -EXDEV;
	if (cluster->reset_domain &&
	    cluster->reset_domain != hw->reset_domain)
		return -EXDEV;

	list_add_tail(&hw->cluster_link, &cluster->members);
	WRITE_ONCE(hw->cluster, cluster);
	rk_mpp_cluster_rebuild_locked(cluster);

	return 0;
}

int rk_mpp_cluster_unregister_member_locked(struct rk_mpp_hw *hw)
{
	struct rk_mpp_cluster *cluster = hw->cluster;

	lockdep_assert_held(&hw->srv->hw_lock);
	if (!cluster)
		return 0;
	if (WARN_ON_ONCE(list_empty(&hw->cluster_link)))
		return -ENOENT;

	list_del_init(&hw->cluster_link);
	WRITE_ONCE(hw->cluster, NULL);
	rk_mpp_cluster_rebuild_locked(cluster);

	return 0;
}

/*
 * Publish a fully acquired member into the stable service-owned cluster. No
 * later probe step can fail after this helper succeeds. A newly allocated,
 * still-empty slot is rolled back if its first member cannot be attached.
 */
int rk_mpp_hw_init_cluster_locked(struct rk_mpp_hw *hw)
{
	struct rk_mpp_service *srv = hw->srv;
	struct device_node *identity = rk_mpp_hw_cluster_identity(hw);
	struct device_node *identity_ref;
	struct rk_mpp_cluster *cluster;
	bool added;
	int ret;

	lockdep_assert_held(&srv->hw_lock);
	if (!identity)
		return 0;
	if (WARN_ON_ONCE(hw->cluster || !list_empty(&hw->cluster_link)))
		return -EEXIST;

	identity_ref = of_node_get(identity);
	if (!identity_ref)
		return -ENODEV;
	cluster = rk_mpp_cluster_get_locked(srv, identity_ref, &added);
	if (IS_ERR(cluster) || !added)
		of_node_put(identity_ref);
	if (IS_ERR(cluster))
		return PTR_ERR(cluster);

	ret = rk_mpp_cluster_register_member_locked(cluster, hw);
	if (ret && added) {
		WARN_ON_ONCE(!list_empty(&cluster->members));
		WARN_ON_ONCE(cluster != &srv->clusters[srv->cluster_count - 1]);
		cluster->node = NULL;
		srv->cluster_count--;
		of_node_put(identity_ref);
	}

	return ret;
}

bool
rk_mpp_cluster_contains_published_view_locked(struct rk_mpp_service *srv,
					      struct rk_mpp_cluster *cluster)
{
	struct rk_mpp_hw *hw;

	lockdep_assert_held(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (rk_mpp_hw_cluster_identity(hw) == cluster->node &&
		    hw->cluster != cluster)
			return false;
	}

	return true;
}

u32
rk_mpp_cluster_dma_group_count_locked(const struct rk_mpp_cluster *cluster)
{
	struct rk_mpp_hw *previous;
	struct rk_mpp_hw *member;
	u32 count = 0;

	list_for_each_entry(member, &cluster->members, cluster_link) {
		bool seen = false;

		if (!member->dma_group)
			continue;
		list_for_each_entry(previous, &cluster->members, cluster_link) {
			if (previous == member)
				break;
			if (previous->dma_group == member->dma_group) {
				seen = true;
				break;
			}
		}
		if (!seen)
			count++;
	}

	return count;
}

void rk_mpp_clusters_destroy(struct rk_mpp_service *srv)
{
	u32 i;

	for (i = 0; i < srv->cluster_count; i++) {
		struct rk_mpp_cluster *cluster = &srv->clusters[i];

		WARN_ON_ONCE(cluster->member_count ||
			     !list_empty(&cluster->members));
		of_node_put(cluster->node);
		cluster->node = NULL;
	}
	srv->cluster_count = 0;
}

static bool rk_mpp_hw_ccu_online_locked(struct rk_mpp_service *srv,
					struct rk_mpp_hw *core)
{
	struct rk_mpp_hw *hw;

	if (!core->ccu_node)
		return true;

	list_for_each_entry(hw, &srv->hw_list, link) {
		if (hw->dev->of_node == core->ccu_node &&
		    rk_mpp_hw_usable(hw))
			return true;
	}

	return false;
}

/* @hw takes jobs now: usable itself, and so is the coordinator it needs. */
bool rk_mpp_hw_serving_locked(struct rk_mpp_service *srv,
			      struct rk_mpp_hw *hw)
{
	return rk_mpp_hw_usable(hw) && !rk_mpp_hw_is_cluster_coordinator(hw) &&
	       rk_mpp_hw_ccu_online_locked(srv, hw) &&
	       rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, hw);
}

bool
rk_mpp_job_hw_available_locked(struct rk_mpp_service *srv,
			       const struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;

	return hw && rk_mpp_hw_serving_locked(srv, hw);
}

bool rk_mpp_hw_ccu_online(struct rk_mpp_service *srv,
			  struct rk_mpp_hw *core)
{
	bool online;

	mutex_lock(&srv->hw_lock);
	online = rk_mpp_hw_ccu_online_locked(srv, core);
	mutex_unlock(&srv->hw_lock);

	return online;
}

struct rk_mpp_hw *rk_mpp_hw_get_ccu_for_core(struct rk_mpp_service *srv,
					     struct rk_mpp_hw *core)
{
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu = NULL;

	if (!core->ccu_node)
		return NULL;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (hw->dev->of_node == core->ccu_node &&
		    rk_mpp_hw_usable(hw)) {
			refcount_inc(&hw->refs);
			ccu = hw;
			break;
		}
	}
	mutex_unlock(&srv->hw_lock);

	return ccu;
}

void rk_mpp_refresh_hw_support_locked(struct rk_mpp_service *srv)
{
	struct rk_mpp_hw *hw;
	u32 support = 0;
	u32 count = 0;

	list_for_each_entry(hw, &srv->hw_list, link) {
		if (rk_mpp_hw_serving_locked(srv, hw)) {
			support |= BIT(hw->match->type);
			count++;
		}
	}

	srv->hw_support = support;
	srv->bound_hw_count = count;
}

u32 rk_mpp_get_hw_support(struct rk_mpp_service *srv)
{
	u32 support;

	mutex_lock(&srv->hw_lock);
	support = srv->hw_support;
	mutex_unlock(&srv->hw_lock);

	return support;
}

void rk_mpp_hw_get(struct rk_mpp_hw *hw)
{
	if (hw)
		refcount_inc(&hw->refs);
}

void rk_mpp_hw_put(struct rk_mpp_hw *hw)
{
	if (hw && refcount_dec_and_test(&hw->refs))
		complete(&hw->released);
}

static u32 rk_mpp_hw_load(struct rk_mpp_hw *hw)
{
	return (rk_mpp_hw_is_idle(hw) ? 0 : 1) +
	       atomic_read(&hw->queued_job_count);
}

static u32 rk_mpp_hw_core_distance(const struct rk_mpp_hw *hw, u32 start)
{
	u32 core_id;

	if (hw->core_id < 0 || hw->core_id >= RK_MPP_CORE_COUNTER_COUNT)
		return U32_MAX;

	core_id = hw->core_id;
	return (core_id + RK_MPP_CORE_COUNTER_COUNT -
		(start % RK_MPP_CORE_COUNTER_COUNT)) %
	       RK_MPP_CORE_COUNTER_COUNT;
}

static bool rk_mpp_hw_tie_better(struct rk_mpp_hw *selected,
				 struct rk_mpp_hw *candidate, u32 start)
{
	if (!selected)
		return true;

	return rk_mpp_hw_core_distance(candidate, start) <
	       rk_mpp_hw_core_distance(selected, start);
}

/* The least loaded core of @client_type. */
struct rk_mpp_hw *
rk_mpp_hw_get_idlest(struct rk_mpp_service *srv, u32 client_type)
{
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *selected = NULL;
	u32 selected_load = U32_MAX;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		u32 load;

		if (hw->match->type != client_type ||
		    !rk_mpp_hw_serving_locked(srv, hw))
			continue;

		load = rk_mpp_hw_load(hw);
		if (!selected || load < selected_load ||
		    (load == selected_load &&
		     rk_mpp_hw_tie_better(selected, hw, srv->core_select_seq))) {
			selected = hw;
			selected_load = load;
		}
	}
	if (selected) {
		refcount_inc(&selected->refs);
		if (selected->core_id >= 0 &&
		    selected->core_id < RK_MPP_CORE_COUNTER_COUNT)
			srv->core_select_seq = selected->core_id + 1;
	}
	mutex_unlock(&srv->hw_lock);

	return selected;
}

/* The first core of @client_type, or the one that is @dev. */
struct rk_mpp_hw *
rk_mpp_hw_get_first(struct rk_mpp_service *srv, u32 client_type,
		    struct device *dev)
{
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *selected = NULL;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (hw->match->type != client_type || (dev && hw->dev != dev) ||
		    !rk_mpp_hw_serving_locked(srv, hw))
			continue;

		refcount_inc(&hw->refs);
		selected = hw;
		break;
	}
	mutex_unlock(&srv->hw_lock);

	return selected;
}

u32 rk_mpp_get_hw_id(struct rk_mpp_service *srv, u32 client_type)
{
	struct rk_mpp_hw *hw = rk_mpp_hw_get_first(srv, client_type, NULL);
	u32 hw_id = hw ? hw->hw_id : 0;

	rk_mpp_hw_put(hw);

	return hw_id;
}

int rk_mpp_alloc_core_id_locked(struct rk_mpp_service *srv,
				const struct rk_mpp_hw_match *match,
				int alias_id)
{
	struct rk_mpp_hw *hw;
	bool used[RK_MPP_CORE_COUNTER_COUNT] = {};
	int id;

	list_for_each_entry(hw, &srv->hw_list, link) {
		if (hw->match->type == match->type && hw->core_id >= 0 &&
		    hw->core_id < RK_MPP_CORE_COUNTER_COUNT)
			used[hw->core_id] = true;
	}

	if (alias_id >= 0) {
		if (alias_id >= RK_MPP_CORE_COUNTER_COUNT)
			return -ERANGE;

		return used[alias_id] ? -EEXIST : alias_id;
	}

	for (id = 0; id < RK_MPP_CORE_COUNTER_COUNT; id++) {
		if (!used[id])
			return id;
	}

	return -ENOSPC;
}

int
rk_mpp_validate_core_mask_locked(struct rk_mpp_service *srv,
				 const struct rk_mpp_hw_match *match,
				 const struct device_node *ccu_node,
				 u32 core_mask)
{
	struct rk_mpp_hw *hw;

	if (!match->requires_core_mask)
		return 0;

	list_for_each_entry(hw, &srv->hw_list, link) {
		if (hw->match->type == match->type &&
		    hw->ccu_node == ccu_node && hw->core_mask & core_mask)
			return -EEXIST;
	}

	return 0;
}

void rk_mpp_hw_handle_reset_failure(struct rk_mpp_hw *hw, int error)
{
	struct rk_mpp_service *srv = hw->srv;
	struct rk_mpp_hw *dependent;
	bool ccu_failure;
	bool newly_failed = false;

	ccu_failure = rk_mpp_hw_is_cluster_coordinator(hw);
	mutex_lock(&srv->hw_lock);
	/*
	 * Removal drops the object from hw_list before it attempts the final
	 * stop. A failed stop still has to quarantine that exact object (and,
	 * for a coordinator, every remaining dependent), so list membership
	 * cannot gate the failed state.
	 */
	if (!READ_ONCE(hw->recovery_failed)) {
		WRITE_ONCE(hw->recovery_failed, true);
		rk_mpp_hw_quarantine_irq(hw);
		newly_failed = true;

		if (ccu_failure) {
			list_for_each_entry(dependent, &srv->hw_list, link) {
				if (dependent->ccu_node != hw->dev->of_node ||
				    READ_ONCE(dependent->recovery_failed))
					continue;

				WRITE_ONCE(dependent->recovery_failed, true);
				rk_mpp_hw_quarantine_irq(dependent);
			}
		}
		rk_mpp_refresh_hw_support_locked(srv);
	}
	mutex_unlock(&srv->hw_lock);

	if (!newly_failed)
		return;

	atomic_inc(&srv->recovery_failure_count);
	dev_err(hw->dev, "%s core %d quarantined after recovery failure: %d\n",
		hw->match->name, hw->core_id, error);
	if (ccu_failure)
		rk_mpp_hw_abort_ccu_queued(hw, -EIO,
					   RK_MPP_TRANSITION_CCU_DEPENDENT_ABORT);
	else
		rk_mpp_hw_abort_queued(hw, -EIO,
				       RK_MPP_TRANSITION_START_FAILURE);
}
