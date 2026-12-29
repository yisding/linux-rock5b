// SPDX-License-Identifier: GPL-2.0-only
/*
 * Reset lines, and proving that a core has stopped.
 *
 * Locking: a reset mutex covers each pulse; nothing sleeps for long or calls out under it.
 * Does not: decide what happens to the job.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_iommu.h"
#include "mpp_irq.h"
#include "mpp_power.h"
#include "mpp_reset.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_topology.h"

static const struct rk_mpp_reset_backend_ops
	rk_mpp_reset_control_backend_ops;

VISIBLE_IF_KUNIT void
rk_mpp_reset_domain_init(struct rk_mpp_reset_domain *domain,
			 struct device_node *node)
{
	domain->node = node;
	domain->backend_ops = &rk_mpp_reset_control_backend_ops;
	mutex_init(&domain->lock);
	INIT_LIST_HEAD(&domain->members);
	domain->reset_domain_state = RK_MPP_RESET_DOMAIN_IDLE;
}

/* The caller transfers one OF-node reference only when a slot is added. */
VISIBLE_IF_KUNIT struct rk_mpp_reset_domain *
rk_mpp_reset_domain_get_locked(struct rk_mpp_service *srv,
			       struct device_node *node, bool *added)
{
	struct rk_mpp_reset_domain *domain;
	u32 i;

	lockdep_assert_held(&srv->hw_lock);
	*added = false;
	for (i = 0; i < srv->reset_domain_count; i++) {
		domain = &srv->reset_domains[i];
		if (domain->node == node)
			return domain;
	}
	if (srv->reset_domain_count >= ARRAY_SIZE(srv->reset_domains))
		return ERR_PTR(-ENOSPC);

	domain = &srv->reset_domains[srv->reset_domain_count++];
	rk_mpp_reset_domain_init(domain, node);
	*added = true;

	return domain;
}

VISIBLE_IF_KUNIT int
rk_mpp_reset_domain_register_member(struct rk_mpp_reset_domain *domain,
				    struct rk_mpp_hw *hw)
{
	int ret = 0;

	mutex_lock(&domain->lock);
	if (READ_ONCE(hw->power.reset_domain) ||
	    !list_empty(&hw->power.reset_domain_link)) {
		ret = -EEXIST;
		goto out_unlock;
	}

	list_add_tail(&hw->power.reset_domain_link, &domain->members);
	domain->reset_domain_member_count++;
	WRITE_ONCE(hw->power.reset_domain, domain);
out_unlock:
	mutex_unlock(&domain->lock);

	return ret;
}

VISIBLE_IF_KUNIT int rk_mpp_reset_domain_unregister_member(struct rk_mpp_hw *hw)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->power.reset_domain);
	int ret = 0;

	if (!domain)
		return 0;

	mutex_lock(&domain->lock);
	if (WARN_ON_ONCE(domain->reset_domain_responsible == hw)) {
		domain->reset_domain_responsible = NULL;
		WRITE_ONCE(domain->reset_domain_state,
			   RK_MPP_RESET_DOMAIN_FAILED);
	}
	if (WARN_ON_ONCE(list_empty(&hw->power.reset_domain_link) ||
			 !domain->reset_domain_member_count)) {
		ret = -ENOENT;
		goto out_unlock;
	}

	list_del_init(&hw->power.reset_domain_link);
	domain->reset_domain_member_count--;
	WRITE_ONCE(hw->power.reset_domain, NULL);
out_unlock:
	mutex_unlock(&domain->lock);

	return ret;
}

static void rk_mpp_reset_domain_unregister_action(void *data)
{
	struct rk_mpp_hw *hw = data;

	WARN_ON_ONCE(rk_mpp_reset_domain_unregister_member(hw));
}

/*
 * Begin one complete reset-domain transaction and return with the innermost
 * leaf mutex held. FAILED is an observed outcome, not a permanent admission
 * bar: a later operation may retry.
 */
int
rk_mpp_reset_domain_begin(struct rk_mpp_hw *hw,
			  enum rk_mpp_reset_domain_state operation,
			  const struct rk_mpp_cluster_reset_request *request)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->power.reset_domain);
	int ret = 0;

	if (WARN_ON_ONCE(!domain))
		return -ENODEV;
	if (WARN_ON_ONCE(operation != RK_MPP_RESET_DOMAIN_POWER_DEASSERT &&
			 operation != RK_MPP_RESET_DOMAIN_RESETTING))
		return -EINVAL;

	mutex_lock(&domain->lock);
	if (READ_ONCE(hw->power.reset_domain) != domain ||
	    list_empty(&hw->power.reset_domain_link)) {
		ret = -ENODEV;
		goto out_unlock;
	}

	if (WARN_ON_ONCE(domain->reset_domain_responsible ||
			 (domain->reset_domain_state != RK_MPP_RESET_DOMAIN_IDLE &&
			  domain->reset_domain_state != RK_MPP_RESET_DOMAIN_FAILED))) {
		ret = -EBUSY;
		goto out_unlock;
	}
	if (request) {
		ret = rk_mpp_cluster_reset_valid_locked(domain, request);
		if (ret)
			goto out_unlock;
	}

	domain->reset_domain_responsible = hw;
	WRITE_ONCE(domain->reset_domain_state, operation);
	if (operation == RK_MPP_RESET_DOMAIN_RESETTING) {
		domain->reset_domain_epoch++;
		if (!domain->reset_domain_epoch)
			domain->reset_domain_epoch++;
	}

	return 0;

out_unlock:
	mutex_unlock(&domain->lock);
	return ret;
}

void rk_mpp_reset_domain_finish(struct rk_mpp_hw *hw, int error)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->power.reset_domain);

	lockdep_assert_held(&domain->lock);
	WARN_ON_ONCE(domain->reset_domain_responsible != hw);

	WRITE_ONCE(domain->reset_domain_state,
		   error ? RK_MPP_RESET_DOMAIN_FAILED :
		   RK_MPP_RESET_DOMAIN_IDLE);
	domain->reset_domain_responsible = NULL;
	mutex_unlock(&domain->lock);
}

/* No raw MPP reset-control write belongs outside these two backend leaves. */
static int
rk_mpp_reset_control_backend_assert(struct rk_mpp_reset_domain *domain,
				    struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&domain->lock);
	return reset_control_assert(hw->power.resets);
}

static int
rk_mpp_reset_control_backend_deassert(struct rk_mpp_reset_domain *domain,
				      struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&domain->lock);
	return reset_control_deassert(hw->power.resets);
}

static const struct rk_mpp_reset_backend_ops
rk_mpp_reset_control_backend_ops = {
	.assert = rk_mpp_reset_control_backend_assert,
	.deassert = rk_mpp_reset_control_backend_deassert,
};

int rk_mpp_reset_domain_assert(struct rk_mpp_hw *hw)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->power.reset_domain);

	lockdep_assert_held(&domain->lock);
	return domain->backend_ops->assert(domain, hw);
}

int rk_mpp_reset_domain_deassert(struct rk_mpp_hw *hw)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->power.reset_domain);

	lockdep_assert_held(&domain->lock);
	return domain->backend_ops->deassert(domain, hw);
}

/*
 * Complete single-target operations. Failure handling remains outside the
 * domain mutex because rk_mpp_hw_fail() takes srv->hw_lock.
 */
int rk_mpp_reset_domain_power_deassert(struct rk_mpp_hw *hw)
{
	int ret;

	ret = rk_mpp_reset_domain_begin(hw,
					RK_MPP_RESET_DOMAIN_POWER_DEASSERT,
					NULL);
	if (ret)
		return ret;

	if (atomic_read(&hw->power.reset_pulse_active))
		atomic_inc(&hw->srv->counters.reset_deassert_contended_count);
	ret = rk_mpp_reset_domain_deassert(hw);
	rk_mpp_reset_domain_finish(hw, ret);

	return ret;
}

static int
rk_mpp_reset_domain_recovery_pulse(struct rk_mpp_hw *hw, u64 *epoch)
{
	struct rk_mpp_reset_domain *domain;
	int ret;

	ret = rk_mpp_reset_domain_begin(hw, RK_MPP_RESET_DOMAIN_RESETTING,
					NULL);
	if (ret)
		return ret;

	domain = hw->power.reset_domain;
	if (epoch)
		*epoch = domain->reset_domain_epoch;
	rk_mpp_hw_close_window(hw, domain->reset_domain_epoch);
	atomic_inc(&hw->power.reset_pulse_active);
	ret = rk_mpp_reset_domain_assert(hw);
	if (ret)
		goto out_finish;

	fsleep(10);
	ret = rk_mpp_reset_domain_deassert(hw);
out_finish:
	atomic_dec(&hw->power.reset_pulse_active);
	rk_mpp_reset_domain_finish(hw, ret);

	return ret;
}

/*
 * Bind every device to a stable authority before runtime PM/read-ID. CCU
 * members use their coordinator phandle; coordinators and standalone devices
 * use their own node. Table publication and member publication deliberately
 * use non-nested locks.
 */
int rk_mpp_hw_init_reset_domain(struct rk_mpp_hw *hw)
{
	struct rk_mpp_service *srv = hw->srv;
	struct device_node *identity = hw->ccu_node ?: hw->dev->of_node;
	struct device_node *identity_ref;
	struct rk_mpp_reset_domain *domain;
	bool added;
	int ret;

	if (WARN_ON_ONCE(!srv || !identity))
		return -EINVAL;
	identity_ref = of_node_get(identity);
	if (!identity_ref)
		return -ENODEV;

	mutex_lock(&srv->hw_lock);
	domain = rk_mpp_reset_domain_get_locked(srv, identity_ref, &added);
	mutex_unlock(&srv->hw_lock);
	if (IS_ERR(domain) || !added)
		of_node_put(identity_ref);

	if (IS_ERR(domain))
		return PTR_ERR(domain);

	ret = rk_mpp_reset_domain_register_member(domain, hw);
	if (ret)
		return ret;

	return devm_add_action_or_reset(hw->dev,
					rk_mpp_reset_domain_unregister_action,
					hw);
}

void rk_mpp_reset_domains_destroy(struct rk_mpp_service *srv)
{
	u32 i;

	for (i = 0; i < srv->reset_domain_count; i++) {
		struct rk_mpp_reset_domain *domain = &srv->reset_domains[i];

		WARN_ON_ONCE(domain->reset_domain_member_count ||
			     !list_empty(&domain->members));
		of_node_put(domain->node);
		domain->node = NULL;
	}
	srv->reset_domain_count = 0;
}

void
rk_mpp_recovery_result_init(struct rk_mpp_cluster_recovery_result *result)
{
	memset(result, 0, sizeof(*result));
}

void
rk_mpp_recovery_result_terminal(struct rk_mpp_cluster_recovery_result *result)
{
	result->reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED;
	result->quiesced = true;
	result->reusable = false;
}

static int
rk_mpp_hw_reset_active(struct rk_mpp_hw *hw,
		       struct rk_mpp_cluster_recovery_result *result)
{
	int ret;

	if (!hw->power.resets)
		return 0;

	atomic_inc(&hw->srv->counters.reset_count);
	rk_mpp_count_core(hw->srv->counters.reset_core_count, hw);
	ret = rk_mpp_reset_domain_recovery_pulse(hw, &result->reset_epoch);
	if (!ret) {
		result->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
		result->quiesced = true;
		return 0;
	}

	result->reset_error = ret;
	dev_err_ratelimited(hw->dev, "hardware reset failed: %d\n", ret);
	rk_mpp_hw_fail(hw, ret);
	return ret;
}

static int
rk_mpp_hw_stop_active(struct rk_mpp_hw *hw,
		      struct rk_mpp_cluster_recovery_result *result)
{
	int isolate_ret;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	rk_mpp_recovery_result_init(result);
	if (READ_ONCE(hw->power.terminally_stopped)) {
		rk_mpp_recovery_result_terminal(result);
		return 0;
	}
	if (READ_ONCE(hw->power.terminally_drained)) {
		isolate_ret = rk_mpp_hw_terminal_isolate(hw);
		result->isolation_error = isolate_ret;
		if (!isolate_ret)
			rk_mpp_recovery_result_terminal(result);
		return isolate_ret;
	}

	rk_mpp_hw_deactivate_aux_irqs(hw);
	if (!hw->power.resets) {
		ret = -EOPNOTSUPP;
		result->reset_error = ret;
		rk_mpp_hw_fail(hw, ret);
		isolate_ret = rk_mpp_hw_terminal_isolate(hw);
		result->isolation_error = isolate_ret;
		if (!isolate_ret)
			rk_mpp_recovery_result_terminal(result);
		return isolate_ret ?: 0;
	}

	ret = rk_mpp_hw_reset_active(hw, result);
	if (!ret && !hw->match->reset_requires_terminal_isolation)
		return 0;
	if (!ret) {
		/*
		 * AV1 exposes no documented idle handshake proving that its
		 * reset pulse has retired every VCD/AFBC DMA transaction.  Keep
		 * abnormal recovery fail-closed until hardware evidence supplies
		 * such a proof.
		 */
		atomic_inc(&hw->srv->counters.av1_reset_idle_unproven_count);
		rk_mpp_hw_fail(hw, -EOPNOTSUPP);
		isolate_ret = rk_mpp_hw_terminal_isolate(hw);
		result->isolation_error = isolate_ret;
		if (!isolate_ret)
			rk_mpp_recovery_result_terminal(result);
		return isolate_ret;
	}

	isolate_ret = rk_mpp_hw_terminal_isolate(hw);
	result->isolation_error = isolate_ret;
	if (!isolate_ret)
		rk_mpp_recovery_result_terminal(result);
	return isolate_ret ?: 0;
}

/*
 * Complete the DMA side of one reset before any caller may report the core as
 * reusable. A failed refresh permanently closes admission and attempts
 * terminal isolation, but a successful physical reset remains sufficient to
 * retire the current job even when that final isolation proof also fails.
 * @core_reset says whether this recovery pulsed @hw's reset lines itself.
 */
static int
rk_mpp_hw_finish_recovery(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			  struct rk_mpp_cluster_recovery_result *result,
			  bool core_reset)
{
	int isolate_ret;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (result->reset_effect == RK_MPP_RESET_TERMINALLY_ISOLATED)
		return 0;
	if (WARN_ON_ONCE(result->reset_effect !=
			 RK_MPP_RESET_TRANSLATIONS_LOST ||
			 !result->quiesced))
		return -EIO;

	ret = rk_mpp_hw_refresh_iommu(hw, job, core_reset);
	if (!ret) {
		result->reusable = rk_mpp_hw_usable(hw);
		return 0;
	}

	result->refresh_error = ret;
	rk_mpp_hw_fail(hw, ret);
	isolate_ret = rk_mpp_hw_terminal_isolate(hw);
	result->isolation_error = isolate_ret;
	if (!isolate_ret)
		rk_mpp_recovery_result_terminal(result);

	return 0;
}

int
rk_mpp_hw_stop_and_recover(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			   struct rk_mpp_cluster_recovery_result *result)
{
	int ret;

	ret = rk_mpp_hw_stop_active(hw, result);
	if (ret)
		return ret;

	return rk_mpp_hw_finish_recovery(hw, job, result, true);
}

/*
 * Refresh for a provider fault whose job was retired before the fault worker
 * could claim it. No reset is issued here; the effect is recorded only so the
 * common refresh and failure handling apply.
 */
int
rk_mpp_hw_recover_iommu_fault(struct rk_mpp_hw *hw,
			      struct rk_mpp_cluster_recovery_result *result)
{
	rk_mpp_recovery_result_init(result);
	result->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
	result->quiesced = true;

	return rk_mpp_hw_finish_recovery(hw, NULL, result, false);
}
