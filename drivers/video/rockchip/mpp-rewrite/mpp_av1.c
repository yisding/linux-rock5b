// SPDX-License-Identifier: GPL-2.0-only
/*
 * The AV1 decoder: registers, start, interrupt status.
 *
 * Locking: aux_lock (raw) covers the AFBC block, which has its own interrupt.
 * Does not: compute the AFBC setup (mpp_av1_afbc.c).
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_av1_afbc.h"
#include "mpp_av1_regs.h"
#include "mpp_debug.h"
#include "mpp_image.h"
#include "mpp_irq.h"
#include "mpp_power.h"
#include "mpp_regio.h"
#include "mpp_reset.h"
#include "mpp_run.h"
#include "mpp_topology.h"

static const struct rk_mpp_backend_ops rk_mpp_av1_backend_ops;

static const struct rk_mpp_aux_irq_desc rk_mpp_av1_aux_irqs[] = {
	{
		.name = "av1dec-afbc",
		.index = 2,
		.handler = rk_mpp_av1_afbc_irq,
	},
};

const struct rk_mpp_hw_match rk_mpp_av1_core = {
	.name = "av1dec",
	.alias = "av1dec",
	.type = RK_MPP_DEVICE_AV1DEC,
	.requires_clocks = true,
	.reset_requires_terminal_isolation = true,
	.min_reg_size = RK_MPP_AV1_VCD_MIN_REG_SIZE,
	.reg_layout = &rk_mpp_av1_reg_layout,
	.aux_irqs = rk_mpp_av1_aux_irqs,
	.aux_irq_count = ARRAY_SIZE(rk_mpp_av1_aux_irqs),
	.expected_hw_id = RK_MPP_AV1_HW_ID,
	.ops = &rk_mpp_av1_backend_ops,
};

VISIBLE_IF_KUNIT int rk_mpp_av1_publish_and_start(struct rk_mpp_hw *hw, u64 generation,
						  bool afbc_enabled, u32 start_value)
{
	void __iomem *afbc = hw->regs[2];
	unsigned long flags;
	u32 status;
	int ret;

	lockdep_assert_held(&hw->run_lock);

	if (!afbc_enabled) {
		ret = rk_mpp_hw_publish_register_lease(hw, generation);
		if (ret)
			return ret;
		/* Publish every decoder register before the START doorbell. */
		wmb();
		writel(start_value, hw->regs[0] + RK_MPP_AV1_IRQ_BASE);
		return 0;
	}

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	raw_spin_lock(&hw->aux_lock);
	/*
	 * Keep the dedicated AFBC source masked while stale UPDATE status is
	 * drained and this generation is published.  START and unmask are in
	 * the same hard-IRQ-safe critical section: an old status cannot satisfy
	 * the new observation, and a real status cannot be cleared as
	 * pre-start.
	 */
	rk_mpp_av1_afbc_ack_locked(hw);
	ret = readl_poll_timeout_atomic(afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE,
					status, !(status & BIT(0)), 1, 100);
	if (ret) {
		raw_spin_unlock(&hw->aux_lock);
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		atomic_inc(&hw->srv->av1_afbc_stale_status_timeout_count);
		dev_err_ratelimited(hw->dev,
				    "AFBC status did not deassert before START: %d (status %#x)\n",
				    ret, status);
		return ret;
	}
	hw->av1_afbc_armed_generation = generation;
	hw->av1_afbc_status_generation = 0;
	hw->av1_start_ns = ktime_get_mono_fast_ns();
	WRITE_ONCE(hw->aux_irqs_active, true);
	ret = rk_mpp_hw_publish_register_lease_locked(hw, generation);
	if (ret) {
		WRITE_ONCE(hw->aux_irqs_active, false);
		hw->av1_afbc_armed_generation = 0;
		raw_spin_unlock(&hw->aux_lock);
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		return ret;
	}
	/* Publish all decoder/AFBC registers and the owner before START. */
	wmb();
	writel(start_value, hw->regs[0] + RK_MPP_AV1_IRQ_BASE);
	writel(1, afbc + RK_MPP_AV1_AFBC_INT_ENABLE);
	readl(afbc + RK_MPP_AV1_AFBC_INT_ENABLE);
	raw_spin_unlock(&hw->aux_lock);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	return 0;
}

static int
rk_mpp_av1_activation_publish_and_start(struct rk_mpp_job *job,
					u64 generation, bool afbc_enabled,
					u32 start_value)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	rk_mpp_hw_schedule_timeout(hw);
	ret = rk_mpp_av1_publish_and_start(hw, generation, afbc_enabled,
					   start_value);
	if (ret)
		rk_mpp_hw_cancel_timeout(hw);

	return ret;
}

static void rk_mpp_av1_clear_cache(struct rk_mpp_hw *hw)
{
	static const u32 offsets[] = {
		RK_MPP_AV1_CACHE_STATUS0,
		RK_MPP_AV1_CACHE_STATUS1,
		RK_MPP_AV1_CACHE_MULTI_ID,
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(offsets); i++)
		writel_relaxed(0, hw->regs[1] + offsets[i]);
}

static int rk_mpp_av1_validate(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_av1_afbc_config config;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	int ret;

	ret = rk_mpp_job_validate_readbacks(job, image, hw);
	if (ret)
		return ret;
	ret = rk_mpp_job_validate_write_regs(job, image,
					     RK_MPP_AV1_IRQ_BASE);
	if (ret)
		return ret;

	return rk_mpp_av1_build_afbc_config(job, image, &config);
}

static int rk_mpp_av1_submit(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_av1_afbc_config config;
	struct rk_mpp_hw *hw;
	struct rk_mpp_cluster_recovery_result recovery;
	u32 start_value = 0;
	bool active_owned = false;
	bool cleared;
	bool finished;
	bool iommu_reserved = false;
	bool irq_disabled;
	bool quarantined;
	bool start_failed_untrusted = false;
	u64 generation = 0;
	int stop_ret;
	int ret;

	ret = rk_mpp_av1_build_afbc_config(job, image, &config);
	if (ret)
		return ret;
	job->av1_afbc_enabled = config.enabled;
	hw = rk_mpp_job_get_hw(job);
	if (!hw)
		return READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;

	mutex_lock(&hw->run_lock);
	if (READ_ONCE(job->current_activation->selected_hw) != hw ||
	    !rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_unlock;
	}

	ret = rk_mpp_hw_power_on(hw);
	if (ret)
		goto err_unlock;
	rk_mpp_hw_deactivate_aux_irqs(hw);
	rk_mpp_av1_disarm_afbc(hw);
	if (hw->iommu_provider == RK_MPP_IOMMU_VSI) {
		ret = vsi_iommu_prepare_dma(hw->dev);
		if (ret)
			goto err_power_off;
	}
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	ret = rk_mpp_job_write_regs(job, image, RK_MPP_AV1_IRQ_BASE,
				    &start_value);
	if (ret)
		goto err_power_off;
	rk_mpp_av1_program_afbc(hw, &config);
	if (hw->iommu_provider == RK_MPP_IOMMU_VSI) {
		ret = vsi_iommu_reserve_dma(hw->dev);
		if (ret)
			goto err_power_off;
		iommu_reserved = true;
	}
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}
	ret = rk_mpp_hw_begin_active_job(hw, job, &generation);
	if (ret)
		goto err_power_off;
	active_owned = true;
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	ret = rk_mpp_av1_activation_publish_and_start(job, generation,
						      config.enabled,
						      start_value);
	if (iommu_reserved) {
		vsi_iommu_release_dma(hw->dev);
		iommu_reserved = false;
	}
	if (ret) {
		start_failed_untrusted = config.enabled;
		goto err_power_off;
	}
	rk_mpp_count_started_core(job);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);

	return 0;

err_power_off:
	if (iommu_reserved)
		vsi_iommu_release_dma(hw->dev);
	if (active_owned)
		rk_mpp_hw_cancel_timeout(hw);
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	if (start_failed_untrusted && active_owned) {
		stop_ret = rk_mpp_hw_stop_and_recover(hw, job, &recovery);
		if (stop_ret) {
			rk_mpp_hw_handle_reset_failure(hw, stop_ret);
			/*
			 * Submission retains the failed active slot. Report acceptance
			 * so the scheduler does not complete it and drop the selected
			 * hardware while DMA quiescence remains unproved.
			 * Remove/shutdown retains and retries this ownership.
			 */
			mutex_unlock(&hw->run_lock);
			rk_mpp_hw_put(hw);
			return 0;
		}
	}
	if (active_owned) {
		cleared = rk_mpp_hw_clear_active_job(hw, job,
						     RK_MPP_TRANSITION_START_FAILURE, &claim);
		if (WARN_ON_ONCE(!cleared)) {
			rk_mpp_hw_handle_reset_failure(hw, -EUCLEAN);
			rk_mpp_hw_enable_irq(hw, irq_disabled);
			mutex_unlock(&hw->run_lock);
			rk_mpp_hw_put(hw);
			return 0;
		}
		if (start_failed_untrusted) {
			if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL,
									    &claim,
									 stop_ret,
									 &recovery, 0,
									 NULL))) {
				rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
								-EUCLEAN, stop_ret,
								&recovery,
								0, NULL);
				rk_mpp_hw_enable_irq(hw, irq_disabled);
				mutex_unlock(&hw->run_lock);
				rk_mpp_hw_put(hw);
				return 0;
			}
		} else {
			finished = rk_mpp_activation_finish_observed_terminal(hw, NULL,
									      &claim,
				RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
				0, false, 0);
			if (WARN_ON_ONCE(!finished)) {
				quarantined = rk_mpp_activation_claim_quarantine(hw, NULL,
										 &claim, -EUCLEAN,
					0, NULL, 0, NULL);
				WARN_ON_ONCE(!quarantined);
				rk_mpp_hw_enable_irq(hw, irq_disabled);
				mutex_unlock(&hw->run_lock);
				rk_mpp_hw_put(hw);
				return 0;
			}
		}
	}
	rk_mpp_hw_power_off(hw);
	if (active_owned)
		WARN_ON_ONCE(!rk_mpp_activation_claim_put(&claim));
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);
	return ret;
err_unlock:
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);
	return ret;
}

static irqreturn_t
rk_mpp_av1_irq(struct rk_mpp_hw *hw,
	       const struct rk_mpp_irq_register_lease *lease)
{
	unsigned long flags;
	u32 status;

	status = readl_relaxed(hw->regs[0] + RK_MPP_AV1_IRQ_BASE);
	if (!status)
		return IRQ_NONE;
	atomic_inc(&hw->srv->irq_count);
	writel(0, hw->regs[0] + RK_MPP_AV1_IRQ_BASE);

	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	hw->av1_vcd_irq_ns = ktime_get_mono_fast_ns();
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);
	rk_mpp_hw_record_irq_status(hw, lease, status);

	return IRQ_WAKE_THREAD;
}

static irqreturn_t rk_mpp_av1_thread(struct rk_mpp_hw *hw)
{
	struct rk_mpp_job *job;
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_cluster_recovery_result recovery;
	enum rk_mpp_activation_terminal_observation observation =
		RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED;
	bool fault_pending = false;
	bool finished;
	bool quarantined;
	u64 generation = 0;
	u32 irq_status = 0;
	u32 pp_config = 0;
	int reset_ret;
	int ret;

	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_peek_irq_job(hw, &irq_status,
				     &generation, &fault_pending);
	if (job && job->av1_afbc_enabled &&
	    !(irq_status & RK_MPP_AV1_ERR_MASK))
		rk_mpp_av1_observe_afbc_at_vcd(hw, generation);
	job = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending, &claim);
	if (!job) {
		if (fault_pending) {
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		atomic_inc(&hw->srv->spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_AV1DEC,
					   -ENOENT, irq_status, 0);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_IRQ, 0, irq_status, 0);
	rk_mpp_hw_cancel_timeout(hw);

	rk_mpp_av1_clear_cache(hw);
	if (!rk_mpp_av1_required_word(job, &job->reg_image,
				      RK_MPP_AV1_PP_CONFIG_WORD,
				      &pp_config) &&
	    (pp_config & RK_MPP_AV1_PP_TILE_MASK) ==
	    RK_MPP_AV1_PP_TILE_16X16)
		rk_mpp_av1_afbc_ack(hw);
	ret = rk_mpp_job_read_regs(job);
	if (!ret)
		ret = rk_mpp_job_store_result_word(job, RK_MPP_AV1_IRQ_BASE,
						   irq_status);

	if (!ret && (irq_status & RK_MPP_AV1_ERR_MASK))
		ret = -EIO;
	if (irq_status & RK_MPP_AV1_ERR_MASK) {
		reset_ret = rk_mpp_hw_stop_and_recover(hw, job, &recovery);
		if (reset_ret) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							reset_ret, reset_ret,
							&recovery, 0,
							NULL);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL,
								    &claim,
								       reset_ret,
								       &recovery, 0,
								       NULL))) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							-EUCLEAN, reset_ret,
							&recovery, 0,
							NULL);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		if (!ret)
			ret = reset_ret;
	}
	finished = !!(irq_status & RK_MPP_AV1_ERR_MASK) ||
		rk_mpp_activation_finish_observed_terminal(hw, NULL, &claim,
							   observation, irq_status,
								   false, 0);
	if (WARN_ON_ONCE(!finished)) {
		quarantined =
			rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
							   -EUCLEAN, 0, NULL, 0, NULL);
		WARN_ON_ONCE(!quarantined);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, ret));
	mutex_unlock(&hw->run_lock);

	return IRQ_HANDLED;
}

static const struct rk_mpp_backend_ops rk_mpp_av1_backend_ops = {
	.validate = rk_mpp_av1_validate,
	.submit = rk_mpp_av1_submit,
	.irq = rk_mpp_av1_irq,
	.thread = rk_mpp_av1_thread,
	.quiesce_aux_irqs = rk_mpp_av1_quiesce_aux_irqs,
};
