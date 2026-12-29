// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_run.c. */

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_power.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvenc2.h"
#include "mpp_run.h"
#include "mpp_slot.h"

static void rk_mpp_hw_take_active_if_kunit(struct kunit *test)
{
	static const enum rk_mpp_end_reason blocked[] = {
		RK_MPP_END_IRQ,
		RK_MPP_END_CCU_DONE,
		RK_MPP_END_TIMEOUT,
	};
	static const enum rk_mpp_end_reason allowed[] = {
		RK_MPP_END_START_FAILURE,
		RK_MPP_END_IOMMU_FAULT,
		RK_MPP_END_SESSION_RESET,
		RK_MPP_END_SESSION_CLOSE,
		RK_MPP_END_REMOVE,
		RK_MPP_END_SHUTDOWN,
		RK_MPP_END_CCU_DEPENDENT_ABORT,
	};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_activation *active;
	struct rk_mpp_activation *claimed;
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_activation_claim_token other_claim = {};
	unsigned long flags;
	bool collision_restored;
	bool restored;
	u64 refused_generation;
	u64 refused_sequence;
	u64 generation;
	u32 irq_status = 0;
	u32 i;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	job0 = rk_mpp_kunit_alloc_job(test, NULL, hw);
	job1 = rk_mpp_kunit_alloc_job(test, NULL, hw);

	active = job0->activation;
	hw->slot->last_generation = U64_MAX;
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job0);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_EQ(test, generation, 1ULL);
	KUNIT_EXPECT_EQ(test, hw->slot->last_generation, 1ULL);
	KUNIT_EXPECT_PTR_EQ(test, job0->activation->job, job0);
	KUNIT_EXPECT_EQ(test, job0->activation->generation, 1ULL);
	KUNIT_EXPECT_EQ(test, job0->activation->watchdog_deadline, 0UL);
	KUNIT_EXPECT_FALSE(test, job0->activation->watchdog_deadline_valid);
	KUNIT_EXPECT_EQ(test, job0->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_NONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job0->activation));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job1->activation));
	hw->io.irq_status = 0x1234;

	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_take_active_if(hw, job1,
							  &irq_status, &claim));
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, job0->activation);
	KUNIT_EXPECT_EQ(test, irq_status, 0U);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0x1234U);
	KUNIT_EXPECT_EQ(test, job0->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_NONE);
	spin_lock_irqsave(&hw->slot->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
						RK_MPP_END_NONE, &claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_PTR_EQ(test, claimed, NULL);
	spin_lock_irqsave(&hw->slot->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
						RK_MPP_END_COUNT, &claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_PTR_EQ(test, claimed, NULL);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, active);
	KUNIT_EXPECT_EQ(test, job0->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_NONE);

	hw->slot->fault_pending = true;
	for (i = 0; i < ARRAY_SIZE(blocked); i++) {
		spin_lock_irqsave(&hw->slot->lock, flags);
		claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
							blocked[i], &claim);
		spin_unlock_irqrestore(&hw->slot->lock, flags);
		KUNIT_EXPECT_PTR_EQ(test, claimed, NULL);
		KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation,
				    job0->activation);
		KUNIT_EXPECT_EQ(test, job0->activation->slot_state,
				(enum rk_mpp_activation_slot_state)
				RK_MPP_ACTIVATION_SLOTTED);
		KUNIT_EXPECT_EQ(test,
				job0->activation->transition_reason,
				(enum rk_mpp_end_reason)RK_MPP_END_NONE);
	}
	for (i = 0; i < ARRAY_SIZE(allowed); i++) {
		spin_lock_irqsave(&hw->slot->lock, flags);
		claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
							allowed[i], &claim);
		spin_unlock_irqrestore(&hw->slot->lock, flags);
		KUNIT_ASSERT_PTR_EQ(test, claimed, job0->activation);
		KUNIT_EXPECT_EQ(test, job0->activation->slot_state,
				(enum rk_mpp_activation_slot_state)
				RK_MPP_ACTIVATION_CLAIMED);
		KUNIT_EXPECT_EQ(test,
				job0->activation->transition_reason,
				(enum rk_mpp_end_reason)allowed[i]);
		spin_lock_irqsave(&hw->slot->lock, flags);
		restored = rk_mpp_hw_restore_active_locked(hw, &claim);
		spin_unlock_irqrestore(&hw->slot->lock, flags);
		KUNIT_ASSERT_TRUE(test, restored);
	}
	hw->slot->fault_pending = false;

	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_take_active_if(hw, job0,
							 &irq_status, &claim));
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, NULL);
	KUNIT_EXPECT_EQ(test, irq_status, 0x1234U);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0U);
	KUNIT_EXPECT_EQ(test, job0->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_EQ(test, job0->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_CCU_DONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job0->activation));

	spin_lock_irqsave(&hw->slot->lock, flags);
	refused_generation = rk_mpp_hw_install_active_locked(hw, job0);
	refused_sequence = hw->slot->last_generation;
	rk_mpp_hw_install_active_locked(hw, job1);
	collision_restored =
		rk_mpp_hw_restore_active_locked(hw, &claim);
	claimed = rk_mpp_hw_claim_active_locked(hw, job1->activation, 0,
						RK_MPP_END_START_FAILURE,
						&other_claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_EQ(test, refused_generation, 0ULL);
	KUNIT_EXPECT_EQ(test, refused_sequence, 1ULL);
	KUNIT_EXPECT_FALSE(test, collision_restored);
	KUNIT_EXPECT_PTR_EQ(test, claimed, job1->activation);
	KUNIT_EXPECT_EQ(test, job0->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_EQ(test, job0->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_CCU_DONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job1->activation));
	rk_mpp_activation_claim_put(&other_claim);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);

	spin_lock_irqsave(&hw->slot->lock, flags);
	restored = rk_mpp_hw_restore_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_TRUE(test, restored);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, job0->activation);
	KUNIT_EXPECT_EQ(test, job0->activation->generation, 1ULL);
	KUNIT_EXPECT_EQ(test, job0->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_NONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job0->activation));
	spin_lock_irqsave(&hw->slot->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(hw, job0->activation, 0,
						RK_MPP_END_START_FAILURE,
						&claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_PTR_EQ(test, claimed, job0->activation);
	rk_mpp_activation_claim_put(&claim);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->activation->refs), 1);
}

static void rk_mpp_activation_ref_ownership_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref active = {};
	struct rk_mpp_activation_ref timeout = {};
	struct rk_mpp_activation_ref moved = {};
	struct rk_mpp_activation_ref refused = {};
	struct rk_mpp_job *job;
	struct rk_mpp_activation *activation;

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	activation = job->activation;
	activation->generation = 17;

	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&active));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_refs_released(activation));
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&active, activation));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_ref_get(&active, activation));

	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_clone(&timeout, &active));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_clone(&refused, &active));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 4);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 4);
	refused.generation++;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_ref_clone(&moved, &refused));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&moved));
	refused.generation--;

	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_move(&moved, &active));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&active));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 4);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 4);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_ref_move(&timeout, &moved));

	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&timeout));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&refused));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&moved));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&moved));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_refs_released(activation));
}

static void rk_mpp_hw_take_spurious_irq_kunit(struct kunit *test)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_hw *hw;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	hw->io.irq_status = 0x1234;

	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_hw_take_active_job(hw,
							    RK_MPP_END_REMOVE,
							    &claim), NULL);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0U);
}

static void rk_mpp_iommu_fault_generation_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref active_ref = {};
	struct rk_mpp_activation_claim_token fault_claim = {};
	struct rk_mpp_activation_claim_token irq_claim = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *target;
	struct rk_mpp_job *replacement;
	struct rk_mpp_job *taken;
	bool consumed = false;
	bool fault_pending = false;
	bool queued;
	bool moved;
	u32 irq_status = 0;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	target = rk_mpp_kunit_alloc_job(test, NULL, hw);
	replacement = rk_mpp_kunit_alloc_job(test, NULL, NULL);

	target->activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	target->activation->generation = 1;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->active,
						    target->activation));
	hw->io.irq_status = 0x1234;
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_TRUE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_mark_iommu_fault(hw));
	taken = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending,
				       &irq_claim);
	KUNIT_EXPECT_PTR_EQ(test, taken, NULL);
	KUNIT_EXPECT_TRUE(test, fault_pending);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, target->activation);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0x1234U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_is_idle(hw));
	taken = rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &fault_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, taken, target);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, NULL);
	KUNIT_EXPECT_EQ(test, target->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_EQ(test, target->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_IOMMU_FAULT);
	KUNIT_EXPECT_FALSE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 0ULL);
	mutex_lock(&hw->run_lock);
	rk_mpp_hw_restore_job(hw, &fault_claim, true);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, target->activation);
	KUNIT_EXPECT_EQ(test, target->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, target->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_NONE);
	KUNIT_EXPECT_TRUE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 1ULL);
	taken = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending,
				       &irq_claim);
	KUNIT_EXPECT_PTR_EQ(test, taken, NULL);
	KUNIT_EXPECT_TRUE(test, fault_pending);
	taken = rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &fault_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, taken, target);
	rk_mpp_activation_claim_put(&fault_claim);
	KUNIT_EXPECT_EQ(test, refcount_read(&target->refs), 1);

	hw->iommu.provider = RK_MPP_IOMMU_VSI;
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_TRUE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 0ULL);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_mark_iommu_fault(hw));
	taken = rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &irq_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, taken, NULL);
	KUNIT_EXPECT_FALSE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));

	replacement->activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	replacement->activation->generation = 2;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->active,
						    replacement->activation));
	queued = schedule_delayed_work(&hw->slot->timeout_work,
				       msecs_to_jiffies(60000));
	KUNIT_ASSERT_TRUE(test, queued);

	hw->slot->fault_work.func(&hw->slot->fault_work);

	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation,
			    replacement->activation);
	KUNIT_EXPECT_EQ(test, replacement->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test,
			replacement->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_NONE);
	KUNIT_EXPECT_FALSE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 0ULL);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->slot->timeout_work));
	kunit_release_action(test, rk_mpp_kunit_cancel_hw_work, hw);
	spin_lock_irq(&hw->slot->lock);
	moved = rk_mpp_activation_ref_move(&active_ref, &hw->slot->active);
	spin_unlock_irq(&hw->slot->lock);
	KUNIT_ASSERT_TRUE(test, moved);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&active_ref));
}

/* A resend keeps the job where it is, but nothing from the last run may hit it. */
static void rk_mpp_hw_renew_job_kunit(struct kunit *test)
{
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, NULL);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session, hw);
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_activation_ref last_run;
	unsigned long deadline;
	u64 generation;
	bool consumed;

	generation = rk_mpp_kunit_run_job(test, hw, job);
	last_run = hw->slot->active;
	rk_mpp_hw_arm_watchdog(hw);
	/* As if it had run for a while. */
	job->activation->watchdog_deadline -= msecs_to_jiffies(400);
	deadline = job->activation->watchdog_deadline;
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	hw->io.irq_status = 0x1234;
	scoped_guard(mutex, &session->lock)
		KUNIT_ASSERT_TRUE(test,
				  rk_mpp_job_note_end_locked(job,
							     RK_MPP_END_SESSION_RESET,
							     -ECANCELED));

	mutex_lock(&hw->run_lock);
	rk_mpp_hw_renew_job(hw);
	mutex_unlock(&hw->run_lock);

	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_active_job_is(hw, job));
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(job), hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_runs_generation(hw, generation));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_generation(hw, generation + 1));

	/* Its interrupt, its fault and its watchdog are too late now. */
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0U);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &claim),
			    NULL);
	KUNIT_EXPECT_FALSE(test, consumed);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->slot->timeout_work));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_take_active_if_generation(hw, &last_run,
							       &claim));

	/* The next run has all of its time, and its own faults. */
	rk_mpp_hw_arm_watchdog(hw);
	KUNIT_EXPECT_TRUE(test,
			  time_after(job->activation->watchdog_deadline,
				     deadline));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, generation + 1);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &claim),
			    job);
	rk_mpp_hw_disarm_watchdog(hw);
	rk_mpp_activation_claim_put(&claim);

	/* A cancellation from before the resend still counts. */
	KUNIT_EXPECT_EQ(test, job->activation->outcome_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_SESSION_RESET);
}

static void rk_mpp_timeout_target_replacement_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref active_ref = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *target;
	struct rk_mpp_job *replacement;
	unsigned long deadline;
	bool moved;
	u64 generation;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	target = rk_mpp_kunit_alloc_job(test, NULL, hw);
	replacement = rk_mpp_kunit_alloc_job(test, NULL, hw);

	hw->slot->last_generation = 2;
	target->activation->slot_state = RK_MPP_ACTIVATION_CLAIMED;
	target->activation->transition_reason = RK_MPP_END_IRQ;
	target->activation->generation = 1;
	replacement->activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	replacement->activation->generation = 2;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->active,
						    replacement->activation));
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->timeout,
						    target->activation));

	hw->slot->timeout_work.work.func(&hw->slot->timeout_work.work);

	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation,
			    replacement->activation);
	KUNIT_EXPECT_EQ(test, replacement->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test,
			replacement->activation->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_NONE);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&target->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 2);
	KUNIT_EXPECT_EQ(test,
			refcount_read(&replacement->activation->refs), 2);

	rk_mpp_hw_arm_watchdog(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation,
			    replacement->activation);
	KUNIT_EXPECT_EQ(test, hw->slot->timeout.generation, 2ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 3);
	KUNIT_EXPECT_EQ(test,
			refcount_read(&replacement->activation->refs), 3);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->slot->timeout_work));

	/* A worker left over from the job before finds a watchdog not yet due. */
	hw->slot->timeout_work.work.func(&hw->slot->timeout_work.work);
	KUNIT_EXPECT_EQ(test, replacement->activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation,
			    replacement->activation);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 3);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->slot->timeout_work));

	/*
	 * Cancel and restore the watchdog for the same activation, as
	 * rk_mpp_hw_abort_job() does for a job it does not own. The deadline
	 * must stay where the activation put it: a restore that re-armed a
	 * fresh window would let an unrelated session postpone this job's
	 * watchdog forever.
	 */
	deadline = replacement->activation->watchdog_deadline;
	KUNIT_EXPECT_TRUE(test,
			  replacement->activation->watchdog_deadline_valid);
	rk_mpp_hw_disarm_watchdog_sync(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation, NULL);
	rk_mpp_hw_arm_watchdog(hw);
	KUNIT_EXPECT_EQ(test, replacement->activation->watchdog_deadline,
			deadline);
	KUNIT_EXPECT_EQ(test, replacement->activation->generation, 2ULL);
	KUNIT_EXPECT_TRUE(test,
			  replacement->activation->watchdog_deadline_valid);

	rk_mpp_hw_disarm_watchdog_sync(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation, NULL);
	generation = replacement->activation->generation;
	KUNIT_EXPECT_EQ(test, generation, 2ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 2);
	kunit_release_action(test, rk_mpp_kunit_cancel_hw_work, hw);
	spin_lock_irq(&hw->slot->lock);
	moved = rk_mpp_activation_ref_move(&active_ref, &hw->slot->active);
	spin_unlock_irq(&hw->slot->lock);
	KUNIT_ASSERT_TRUE(test, moved);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&active_ref));
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 1);
	KUNIT_EXPECT_EQ(test,
			refcount_read(&replacement->activation->refs), 1);
}

static void rk_mpp_hw_abort_defers_to_frame_kunit(struct kunit *test)
{
	struct rk_mpp_hw *hw;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	hw->admit.online = true;

	/* The verdict never depends on match data a fixture may lack. */
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_END_SESSION_CLOSE));

	/* No core has an engine stop, so a reusable reset defers as well. */
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_END_SESSION_CLOSE));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_END_SESSION_RESET));
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvenc2_core);
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_END_SESSION_CLOSE));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_END_SESSION_RESET));

	/* Only administrative cancels spare the frame. */
	rk_mpp_kunit_set_match(hw, &rk_mpp_av1_core);
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_END_SESSION_CLOSE));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_END_SESSION_RESET));
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_END_TIMEOUT));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_END_IOMMU_FAULT));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_END_REMOVE));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_END_SHUTDOWN));

	/* A quarantined or offline core has no engine left to preserve. */
	hw->admit.failed = true;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_END_SESSION_CLOSE));
	hw->admit.failed = false;
	hw->admit.online = false;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_END_SESSION_CLOSE));
}

struct rk_mpp_kunit_start_watch {
	struct rk_mpp_hw *hw;
	u32 reg;
	bool armed;
	bool open;
	struct completion ready;
};

/* Note what the hardware would find at the moment it sees START. */
static int rk_mpp_kunit_watch_start(void *data)
{
	struct rk_mpp_kunit_start_watch *watch = data;
	struct rk_mpp_hw *hw = watch->hw;

	complete(&watch->ready);
	while (!readl(hw->regs[0] + watch->reg) && !kthread_should_stop())
		cond_resched();
	watch->armed = delayed_work_pending(&hw->slot->timeout_work);
	watch->open = READ_ONCE(hw->io.window_open);
	while (!kthread_should_stop())
		schedule_timeout_interruptible(1);

	return 0;
}

static void rk_mpp_hw_start_order_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_start_watch watch = { .reg = 0x10 };
	struct task_struct *task;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *hw;
	void __iomem *start;
	u64 generation;
	u32 *regs;
	int round;
	int ret;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	regs = kunit_kzalloc(test, 0x20, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs[0] = (void __iomem *)regs;
	start = hw->regs[0] + watch.reg;
	watch.hw = hw;
	generation = rk_mpp_kunit_run_job(test, hw, job);

	/* The core has no power, so the window cannot open: nothing happens. */
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_start(hw, generation, 1, watch.reg);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, readl(start), 0U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->slot->timeout_work));

	hw->io.count = 1;
	for (round = 0; round < 32; round++) {
		init_completion(&watch.ready);
		task = kthread_run(rk_mpp_kunit_watch_start, &watch,
				   "mpp-start-watch");
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
		wait_for_completion(&watch.ready);
		mutex_lock(&hw->run_lock);
		ret = rk_mpp_hw_start(hw, generation, 1, watch.reg);
		mutex_unlock(&hw->run_lock);
		kthread_stop(task);
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_TRUE(test, watch.armed);
		KUNIT_EXPECT_TRUE(test, watch.open);

		rk_mpp_hw_disarm_watchdog(hw);
		rk_mpp_hw_close_window(hw);
		writel(0, start);
	}
	rk_mpp_kunit_drop_job(test, hw, job);
}

static struct kunit_case rk_mpp_run_test_cases[] = {
	KUNIT_CASE(rk_mpp_hw_take_active_if_kunit),
	KUNIT_CASE(rk_mpp_activation_ref_ownership_kunit),
	KUNIT_CASE(rk_mpp_hw_take_spurious_irq_kunit),
	KUNIT_CASE(rk_mpp_iommu_fault_generation_kunit),
	KUNIT_CASE(rk_mpp_hw_renew_job_kunit),
	KUNIT_CASE(rk_mpp_timeout_target_replacement_kunit),
	KUNIT_CASE(rk_mpp_hw_abort_defers_to_frame_kunit),
	KUNIT_CASE(rk_mpp_hw_start_order_kunit),
	{}
};

static struct kunit_suite rk_mpp_run_test_suite = {
	.name = "rk_mpp_rewrite_run",
	.test_cases = rk_mpp_run_test_cases,
};

kunit_test_suite(rk_mpp_run_test_suite);
