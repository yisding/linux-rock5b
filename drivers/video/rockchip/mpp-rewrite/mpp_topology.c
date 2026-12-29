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
#include "mpp_run.h"
#include "mpp_topology.h"

bool rk_mpp_hw_is_coordinator(const struct rk_mpp_hw *hw)
{
	return hw && hw->match && hw->match->type == RK_MPP_DEVICE_BUTT;
}

/* The node of the coordinator that @hw belongs to or is. */
struct device_node *rk_mpp_hw_ccu_node(const struct rk_mpp_hw *hw)
{
	return rk_mpp_hw_is_coordinator(hw) ? hw->dev->of_node : hw->ccu_node;
}

/* Are the two cores of one coordinator, or is one of them that coordinator? */
bool rk_mpp_hw_same_ccu(const struct rk_mpp_hw *a, const struct rk_mpp_hw *b)
{
	struct device_node *node = rk_mpp_hw_ccu_node(a);

	return node && node == rk_mpp_hw_ccu_node(b);
}

/* Is @core of no use without @hw?  @hw is that core itself or its coordinator. */
bool rk_mpp_hw_depends_on(const struct rk_mpp_hw *core, const struct rk_mpp_hw *hw)
{
	return core == hw || (rk_mpp_hw_is_coordinator(hw) &&
			      rk_mpp_hw_same_ccu(core, hw));
}

static bool rk_mpp_hw_ccu_online_locked(struct rk_mpp_service *srv,
					struct rk_mpp_hw *core)
{
	struct rk_mpp_hw *hw;

	if (!core->ccu_node)
		return true;

	list_for_each_entry(hw, &srv->hw_list, admit.link) {
		if (hw->dev->of_node == core->ccu_node &&
		    rk_mpp_hw_usable(hw))
			return true;
	}

	return false;
}

/* Can the engine that @hw is a part of work with the cores online now? */
bool rk_mpp_hw_group_ready_locked(struct rk_mpp_hw *hw)
{
	return !hw->group_ops || hw->group_ops->can_serve(hw);
}

/* @hw takes jobs now: usable itself, and so is the coordinator it needs. */
bool rk_mpp_hw_serving_locked(struct rk_mpp_service *srv,
			      struct rk_mpp_hw *hw)
{
	return rk_mpp_hw_usable(hw) && !rk_mpp_hw_is_coordinator(hw) &&
	       rk_mpp_hw_ccu_online_locked(srv, hw) &&
	       rk_mpp_hw_group_ready_locked(hw);
}

bool
rk_mpp_job_hw_available_locked(struct rk_mpp_service *srv,
			       const struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);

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
	list_for_each_entry(hw, &srv->hw_list, admit.link) {
		if (hw->dev->of_node == core->ccu_node &&
		    rk_mpp_hw_usable(hw)) {
			refcount_inc(&hw->admit.refs);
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

	list_for_each_entry(hw, &srv->hw_list, admit.link) {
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
		refcount_inc(&hw->admit.refs);
}

void rk_mpp_hw_put(struct rk_mpp_hw *hw)
{
	if (hw && refcount_dec_and_test(&hw->admit.refs))
		complete(&hw->admit.released);
}

static u32 rk_mpp_hw_load(struct rk_mpp_hw *hw)
{
	return (rk_mpp_hw_is_idle(hw) ? 0 : 1) +
	       atomic_read(&hw->admit.queued);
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
	list_for_each_entry(hw, &srv->hw_list, admit.link) {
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
		refcount_inc(&selected->admit.refs);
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
	list_for_each_entry(hw, &srv->hw_list, admit.link) {
		if (hw->match->type != client_type || (dev && hw->dev != dev) ||
		    !rk_mpp_hw_serving_locked(srv, hw))
			continue;

		refcount_inc(&hw->admit.refs);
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

	list_for_each_entry(hw, &srv->hw_list, admit.link) {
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

	list_for_each_entry(hw, &srv->hw_list, admit.link) {
		if (hw->match->type == match->type &&
		    hw->ccu_node == ccu_node && hw->core_mask & core_mask)
			return -EEXIST;
	}

	return 0;
}

static void rk_mpp_hw_mark_failed_locked(struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->srv->hw_lock);
	if (READ_ONCE(hw->admit.failed))
		return;
	WRITE_ONCE(hw->admit.failed, true);
	rk_mpp_hw_disable_irq(hw);
}

/**
 * rk_mpp_hw_fail - nothing may run on a core any more
 * @hw: the core, or a coordinator: then the same goes for all of its cores
 * @error: why, for the log
 *
 * The caller may hold a run_lock or dma_group_lock, so this only marks them.  The
 * scheduler ends the jobs that wait for them.
 */
void rk_mpp_hw_fail(struct rk_mpp_hw *hw, int error)
{
	struct rk_mpp_service *srv = hw->srv;
	struct rk_mpp_hw *core;

	scoped_guard(mutex, &srv->hw_lock) {
		if (READ_ONCE(hw->admit.failed))
			return;
		/* It need not be on the list: remove takes it off, then stops it. */
		rk_mpp_hw_mark_failed_locked(hw);
		list_for_each_entry(core, &srv->hw_list, admit.link) {
			if (rk_mpp_hw_depends_on(core, hw))
				rk_mpp_hw_mark_failed_locked(core);
		}
		rk_mpp_refresh_hw_support_locked(srv);
	}

	atomic_inc(&srv->counters.recovery_failure_count);
	dev_err(hw->dev, "%s core %d quarantined after recovery failure: %d\n",
		hw->match->name, hw->core_id, error);
	schedule_work(&srv->sched_work);
}
