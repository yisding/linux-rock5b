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
	bool finished;
	bool restored;
	u64 refused_generation;
	u64 refused_sequence;
	u64 generation;
	u32 irq_status = 0;
	u32 i;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	job0 = rk_mpp_kunit_alloc_job(test, NULL, hw);
	job1 = rk_mpp_kunit_alloc_job(test, NULL, hw);

	active = job0->current_activation;
	job0->current_activation->watchdog_deadline = 123;
	job0->current_activation->watchdog_deadline_valid = true;
	hw->slot->last_generation = U64_MAX;
	/*
	 * Only a pristine activation installs.  One that still carries a
	 * watchdog deadline is refused before it consumes a generation.
	 */
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job0);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_EQ(test, generation, 0ULL);
	KUNIT_EXPECT_EQ(test, hw->slot->last_generation, U64_MAX);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&hw->slot->active));
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_UNINSTALLED);
	job0->current_activation->watchdog_deadline = 0;
	job0->current_activation->watchdog_deadline_valid = false;
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job0);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_EQ(test, generation, 1ULL);
	KUNIT_EXPECT_EQ(test, hw->slot->last_generation, 1ULL);
	KUNIT_EXPECT_PTR_EQ(test, job0->current_activation->job, job0);
	KUNIT_EXPECT_EQ(test, job0->current_activation->generation, 1ULL);
	KUNIT_EXPECT_EQ(test, job0->current_activation->watchdog_deadline, 0UL);
	KUNIT_EXPECT_FALSE(test, job0->current_activation->watchdog_deadline_valid);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_NONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job0->current_activation));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job1->current_activation));
	hw->io.irq_status = 0x1234;

	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_take_active_if(hw, job1,
							  &irq_status, &claim));
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, job0->current_activation);
	KUNIT_EXPECT_EQ(test, irq_status, 0U);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0x1234U);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_NONE);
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
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_NONE);

	hw->slot->fault_pending = true;
	for (i = 0; i < ARRAY_SIZE(blocked); i++) {
		spin_lock_irqsave(&hw->slot->lock, flags);
		claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
							blocked[i], &claim);
		spin_unlock_irqrestore(&hw->slot->lock, flags);
		KUNIT_EXPECT_PTR_EQ(test, claimed, NULL);
		KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation,
				    job0->current_activation);
		KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
				(enum rk_mpp_activation_slot_state)
				RK_MPP_ACTIVATION_SLOTTED);
		KUNIT_EXPECT_EQ(test,
				job0->current_activation->transition_reason,
				(enum rk_mpp_end_reason) RK_MPP_END_NONE);
	}
	for (i = 0; i < ARRAY_SIZE(allowed); i++) {
		spin_lock_irqsave(&hw->slot->lock, flags);
		claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
							allowed[i], &claim);
		spin_unlock_irqrestore(&hw->slot->lock, flags);
		KUNIT_ASSERT_PTR_EQ(test, claimed, job0->current_activation);
		KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
				(enum rk_mpp_activation_slot_state)
				RK_MPP_ACTIVATION_CLAIMED);
		KUNIT_EXPECT_EQ(test,
				job0->current_activation->transition_reason,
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
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_CCU_DONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job0->current_activation));

	spin_lock_irqsave(&hw->slot->lock, flags);
	refused_generation = rk_mpp_hw_install_active_locked(hw, job0);
	refused_sequence = hw->slot->last_generation;
	rk_mpp_hw_install_active_locked(hw, job1);
	collision_restored =
		rk_mpp_hw_restore_active_locked(hw, &claim);
	claimed = rk_mpp_hw_claim_active_locked(hw, job1->current_activation, 0,
						RK_MPP_END_START_FAILURE,
						&other_claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_EQ(test, refused_generation, 0ULL);
	KUNIT_EXPECT_EQ(test, refused_sequence, 1ULL);
	KUNIT_EXPECT_FALSE(test, collision_restored);
	KUNIT_EXPECT_PTR_EQ(test, claimed, job1->current_activation);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_CCU_DONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job1->current_activation));
	mutex_lock(&hw->run_lock);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &other_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_claim_put(&other_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);

	spin_lock_irqsave(&hw->slot->lock, flags);
	restored = rk_mpp_hw_restore_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_TRUE(test, restored);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, job0->current_activation);
	KUNIT_EXPECT_EQ(test, job0->current_activation->generation, 1ULL);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_NONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job0->current_activation));
	spin_lock_irqsave(&hw->slot->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(hw, job0->current_activation, 0,
						RK_MPP_END_START_FAILURE,
						&claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_PTR_EQ(test, claimed, job0->current_activation);
	mutex_lock(&hw->run_lock);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->current_activation->refs), 1);
}

static void rk_mpp_activation_recovered_terminal_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref quarantine_ref = {};
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_activation_claim_token cleanup_claim = {};
	struct rk_mpp_activation_claim_token group_claim = {};
	struct rk_mpp_activation_claim_token quarantine_claim = {};
	struct rk_mpp_cluster_recovery_result core = {
		.reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED,
		.quiesced = true,
	};
	struct rk_mpp_cluster_recovery_result group = {
		.reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED,
		.quiesced = true,
	};
	struct rk_mpp_cluster_recovery_result bad_group = {};
	struct rk_mpp_cluster_recovery_result unproved = {};
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *hw;
	struct device *ccu_dev;
	struct device *hw_dev;
	struct rk_mpp_job *job;
	struct rk_mpp_job *group_job;
	struct rk_mpp_job *quarantined_job;
	struct rk_mpp_job *occupant;
	struct rk_mpp_job *claimed_job;
	struct rk_mpp_activation *quarantined_activation;
	unsigned long flags;
	bool finished;
	bool quarantine_linked;
	bool storage_released;
	bool restored;
	u64 generation;
	u64 quarantine_generation;
	struct rk_mpp_hw *peer;

	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	peer = rk_mpp_kunit_alloc_hw(test, false);
	peer->srv = srv;
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	ccu_dev = rk_mpp_kunit_device(test, "kunit-phase3h-ccu");
	hw_dev = rk_mpp_kunit_device(test, "kunit-phase3h-core");
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	job = rk_mpp_kunit_alloc_job(test, session, hw);
	group_job = rk_mpp_kunit_alloc_job(test, session, hw);
	quarantined_job = rk_mpp_kunit_alloc_job(test, session, hw);
	occupant = rk_mpp_kunit_alloc_job(test, session, hw);

	hw->srv = srv;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	hw->dev = hw_dev;
	hw->admit.online = true;
	ccu->srv = srv;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvdec2_ccu);
	ccu->dev = ccu_dev;
	ccu->admit.online = true;
	cluster->coordinator = ccu;
	cluster->member_type = RK_MPP_DEVICE_RKVDEC;
	WRITE_ONCE(hw->admit.cluster, cluster);
	WRITE_ONCE(ccu->admit.cluster, cluster);

	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	/* Every HARD-CCU owner takes recovery before a core run lock. */
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_END_TIMEOUT, &claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, job);
	KUNIT_EXPECT_PTR_EQ(test, claim.ref.activation, job->current_activation);
	KUNIT_EXPECT_EQ(test, claim.ref.generation, generation);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_valid(&claim.ref));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	finished = rk_mpp_activation_finish_terminal(hw, NULL, &claim, 0,
						     &core, 0, NULL);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test, job->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_RETIRED);
	KUNIT_EXPECT_EQ(test, job->current_activation->closure.terminal_scope,
			(enum rk_mpp_activation_retirement_scope)
			RK_MPP_ACTIVATION_RETIREMENT_CORE);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	rk_mpp_job_resources(group_job)->rkvdec_ccu = ccu;
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, group_job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_END_REMOVE,
						&group_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, group_job);
	finished = rk_mpp_activation_finish_terminal(hw, ccu, &group_claim, 0,
						     &core, 0, &bad_group);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_EQ(test, group_job->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	finished = rk_mpp_activation_finish_terminal(hw, ccu, &group_claim,
						     -EIO, &unproved, 0,
						     &group);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test, group_job->current_activation->closure.terminal_scope,
			(enum rk_mpp_activation_retirement_scope)
			RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP);
	KUNIT_EXPECT_TRUE(test,
			  group_job->current_activation->closure.group.valid);
	KUNIT_EXPECT_TRUE(test,
			  group_job->current_activation->closure.core.valid);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&group_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&group_job->refs), 1);

	rk_mpp_job_resources(quarantined_job)->rkvdec_ccu = ccu;
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, quarantined_job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	quarantined_activation = quarantined_job->current_activation;
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_END_SHUTDOWN,
						&quarantine_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, quarantined_job);
	quarantine_generation = quarantine_claim.ref.generation;
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, occupant);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	finished = rk_mpp_activation_finish_terminal(hw, NULL, &quarantine_claim,
						     0, &core, 0, NULL);
	KUNIT_EXPECT_FALSE(test, finished);
	quarantined_activation->generation++;
	quarantined_activation->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
	quarantined_activation->transition_reason = RK_MPP_END_NONE;
	restored = rk_mpp_hw_restore_or_quarantine(hw, ccu, &quarantine_claim,
						   false, -EUCLEAN, -EIO, &unproved,
						   0, &bad_group);
	KUNIT_EXPECT_FALSE(test, restored);
	KUNIT_EXPECT_PTR_EQ(test, quarantine_claim.ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, quarantined_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_QUARANTINED);
	quarantine_linked =
		!list_empty(&quarantined_activation->quarantine_link);
	KUNIT_EXPECT_TRUE(test, quarantine_linked);
	KUNIT_EXPECT_EQ(test, quarantined_activation->closure.terminal_scope,
			(enum rk_mpp_activation_retirement_scope)
			RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP);
	KUNIT_EXPECT_TRUE(test, quarantined_activation->closure.group.valid);
	KUNIT_EXPECT_EQ(test, quarantined_activation->closure.group.status, 0);
	KUNIT_EXPECT_TRUE(test, quarantined_activation->closure.core.valid);
	KUNIT_EXPECT_EQ(test, quarantined_activation->closure.core.status, -EIO);
	storage_released =
		rk_mpp_activation_storage_released(quarantined_activation);
	KUNIT_EXPECT_FALSE(test, storage_released);
	KUNIT_EXPECT_TRUE(test, hw->admit.failed);
	KUNIT_EXPECT_TRUE(test, ccu->admit.failed);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_job_is_quarantined(hw,
							     quarantined_job));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_has_quarantined_activation(hw));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_has_quarantined_activation(ccu));
	/* Only a device that shares something with the core is held back. */
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_has_quarantined_activation(peer));
	peer->iommu.group = (struct rk_mpp_dma_group *)&peer->iommu.group_link;
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_has_quarantined_activation(peer));
	hw->iommu.group = peer->iommu.group;
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_has_quarantined_activation(peer));
	hw->iommu.group = NULL;
	WRITE_ONCE(peer->admit.cluster, cluster);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_has_quarantined_activation(peer));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.quarantine_count), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&quarantined_job->refs), 2);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_END_START_FAILURE,
						&cleanup_claim);
	KUNIT_EXPECT_PTR_EQ(test, claimed_job, occupant);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &cleanup_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&cleanup_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&occupant->refs), 1);

	mutex_lock(&srv->quarantine_lock);
	quarantine_ref.activation = quarantined_activation;
	quarantine_ref.generation = quarantine_generation;
	list_del_init(&quarantined_activation->quarantine_link);
	atomic_dec(&srv->counters.quarantine_count);
	mutex_unlock(&srv->quarantine_lock);
	quarantined_activation->generation = quarantine_ref.generation;
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&quarantine_ref));
	KUNIT_EXPECT_EQ(test, refcount_read(&quarantined_job->refs), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.quarantine_count), 0);
}

static void rk_mpp_activation_observed_terminal_kunit(struct kunit *test)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_activation_claim_token ccu_claim = {};
	struct rk_mpp_activation_claim_token decoder_claim = {};
	struct rk_mpp_activation_claim_token irq_claim = {};
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *ccu_job;
	struct rk_mpp_job *decoder_job;
	struct rk_mpp_job *irq_job;
	struct rk_mpp_job *start_job;
	struct rk_mpp_job *claimed_job;
	unsigned long flags;
	bool finished;
	u64 generation;

	start_job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	irq_job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	decoder_job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	ccu_job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	hw = rk_mpp_kunit_alloc_hw(test, false);

	cluster->coordinator = ccu;
	WRITE_ONCE(hw->admit.cluster, cluster);
	WRITE_ONCE(ccu->admit.cluster, cluster);
	/* Every HARD-CCU owner takes recovery before a core run lock. */
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);

	start_job->client_type = RK_MPP_DEVICE_RKVENC;
	start_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, start_job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job =
		rk_mpp_hw_take_active_job(hw, RK_MPP_END_START_FAILURE, &claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, start_job);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(start_job->current_activation));
	KUNIT_EXPECT_FALSE(test, rk_mpp_activation_claim_put(&claim));
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NONE, 0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_COUNT, 0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_EQ(test, start_job->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_FALSE(test,
			   start_job->current_activation->closure.observation.valid);
	claim.ref.generation++;
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	claim.ref.generation--;
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
					     1, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_EQ(test, start_job->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_RETIRED);
	KUNIT_EXPECT_EQ(test,
			start_job->current_activation->closure.observation.kind,
			(enum rk_mpp_activation_terminal_observation)
			RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED);
	KUNIT_EXPECT_TRUE(test,
			  start_job->current_activation->closure.observation.valid);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(start_job->current_activation));
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&claim));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(start_job->current_activation));
	KUNIT_EXPECT_EQ(test, refcount_read(&start_job->refs), 1);

	irq_job->client_type = RK_MPP_DEVICE_RKVENC;
	irq_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, irq_job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_END_IRQ, &irq_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, irq_job);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &irq_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
					     0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &irq_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
			0x40, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test,
			irq_job->current_activation->closure.observation.hw_status,
			0x40U);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&irq_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&irq_job->refs), 1);

	decoder_job->client_type = RK_MPP_DEVICE_RKVDEC;
	decoder_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, decoder_job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_END_IRQ,
						&decoder_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, decoder_job);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &decoder_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
					     1, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &decoder_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
			1, true, -ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_TRUE(test,
			  decoder_job->current_activation->closure.observation
				  .bus_idle_checked);
	KUNIT_EXPECT_EQ(test,
			decoder_job->current_activation->closure.observation
				.bus_idle_status,
			-ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&decoder_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&decoder_job->refs), 1);

	ccu_job->client_type = RK_MPP_DEVICE_RKVDEC;
	rk_mpp_job_resources(ccu_job)->rkvdec_ccu = ccu;
	ccu_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, ccu_job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job =
		rk_mpp_hw_take_active_job(hw, RK_MPP_END_CCU_DONE, &ccu_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, ccu_job);
	finished =
		rk_mpp_kunit_finish_observed(hw, ccu, &ccu_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED,
			0x80, false, -EOPNOTSUPP);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test,
			ccu_job->current_activation->closure.observation
				.bus_idle_status,
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test,
			   ccu_job->current_activation->closure.terminal.valid);
	KUNIT_EXPECT_FALSE(test,
			   ccu_job->current_activation->closure.group.valid);
	ccu_job->current_activation->closure.terminal.valid = true;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(ccu_job->current_activation));
	ccu_job->current_activation->closure.terminal.valid = false;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(ccu_job->current_activation));
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&ccu_claim));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(ccu_job->current_activation));
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu_job->refs), 1);
	mutex_unlock(&hw->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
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
	activation = job->current_activation;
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
	struct rk_mpp_cluster_recovery_result recovery = {
		.reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED,
		.quiesced = true,
	};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *target;
	struct rk_mpp_job *replacement;
	struct rk_mpp_job *taken;
	bool consumed = false;
	bool fault_pending = false;
	bool finished;
	bool queued;
	bool restored;
	bool moved;
	u32 irq_status = 0;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	target = rk_mpp_kunit_alloc_job(test, NULL, hw);
	replacement = rk_mpp_kunit_alloc_job(test, NULL, NULL);

	target->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	target->current_activation->generation = 1;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->active,
						    target->current_activation));
	hw->io.irq_status = 0x1234;
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_TRUE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_mark_iommu_fault(hw));
	taken = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending,
				       &irq_claim);
	KUNIT_EXPECT_PTR_EQ(test, taken, NULL);
	KUNIT_EXPECT_TRUE(test, fault_pending);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, target->current_activation);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0x1234U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_is_idle(hw));
	taken = rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &fault_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, taken, target);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, NULL);
	KUNIT_EXPECT_EQ(test, target->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_EQ(test, target->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_IOMMU_FAULT);
	KUNIT_EXPECT_FALSE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 0ULL);
	spin_lock_irq(&hw->slot->lock);
	restored = rk_mpp_hw_restore_active_locked(hw, &fault_claim);
	if (restored) {
		hw->slot->fault_pending = true;
		hw->slot->fault_generation =
			rk_mpp_hw_active_generation_locked(hw);
	}
	spin_unlock_irq(&hw->slot->lock);
	KUNIT_ASSERT_TRUE(test, restored);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, target->current_activation);
	KUNIT_EXPECT_EQ(test, target->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, target->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_NONE);
	KUNIT_EXPECT_TRUE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 1ULL);
	taken = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending,
				       &irq_claim);
	KUNIT_EXPECT_PTR_EQ(test, taken, NULL);
	KUNIT_EXPECT_TRUE(test, fault_pending);
	taken = rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &fault_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, taken, target);
	mutex_lock(&hw->run_lock);
	finished = rk_mpp_activation_finish_terminal(hw, NULL, &fault_claim, 0,
						     &recovery, 0, NULL);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&fault_claim));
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

	replacement->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	replacement->current_activation->generation = 2;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->active,
						    replacement->current_activation));
	queued = schedule_delayed_work(&hw->slot->timeout_work,
				       msecs_to_jiffies(60000));
	KUNIT_ASSERT_TRUE(test, queued);

	hw->slot->fault_work.func(&hw->slot->fault_work);

	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation,
			    replacement->current_activation);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test,
			replacement->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_NONE);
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
	target->current_activation->slot_state = RK_MPP_ACTIVATION_CLAIMED;
	target->current_activation->transition_reason = RK_MPP_END_IRQ;
	target->current_activation->generation = 1;
	replacement->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	replacement->current_activation->generation = 2;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->active,
						    replacement->current_activation));
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->timeout,
						    target->current_activation));

	hw->slot->timeout_work.work.func(&hw->slot->timeout_work.work);

	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation,
			    replacement->current_activation);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test,
			replacement->current_activation->transition_reason,
			(enum rk_mpp_end_reason) RK_MPP_END_NONE);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&target->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 2);
	KUNIT_EXPECT_EQ(test,
			refcount_read(&replacement->current_activation->refs), 2);

	rk_mpp_hw_arm_watchdog(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation,
			    replacement->current_activation);
	KUNIT_EXPECT_EQ(test, hw->slot->timeout.generation, 2ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 3);
	KUNIT_EXPECT_EQ(test,
			refcount_read(&replacement->current_activation->refs), 3);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->slot->timeout_work));

	/* A worker left over from the job before finds a watchdog not yet due. */
	hw->slot->timeout_work.work.func(&hw->slot->timeout_work.work);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation,
			    replacement->current_activation);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 3);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->slot->timeout_work));

	/*
	 * Cancel and restore the watchdog for the same activation, as
	 * rk_mpp_hw_abort_job() does for a job it does not own. The deadline
	 * must stay where the activation put it: a restore that re-armed a
	 * fresh window would let an unrelated session postpone this job's
	 * watchdog forever.
	 */
	deadline = replacement->current_activation->watchdog_deadline;
	KUNIT_EXPECT_TRUE(test,
			  replacement->current_activation->watchdog_deadline_valid);
	rk_mpp_hw_disarm_watchdog_sync(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation, NULL);
	rk_mpp_hw_arm_watchdog(hw);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->watchdog_deadline,
			deadline);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->generation, 2ULL);
	KUNIT_EXPECT_TRUE(test,
			  replacement->current_activation->watchdog_deadline_valid);

	rk_mpp_hw_disarm_watchdog_sync(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->timeout.activation, NULL);
	generation = replacement->current_activation->generation;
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
			refcount_read(&replacement->current_activation->refs), 1);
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
		rk_mpp_hw_close_window(hw, 0);
		writel(0, start);
	}
	rk_mpp_kunit_drop_job(test, hw, job);
}

static struct kunit_case rk_mpp_run_test_cases[] = {
	KUNIT_CASE(rk_mpp_hw_take_active_if_kunit),
	KUNIT_CASE(rk_mpp_activation_recovered_terminal_kunit),
	KUNIT_CASE(rk_mpp_activation_observed_terminal_kunit),
	KUNIT_CASE(rk_mpp_activation_ref_ownership_kunit),
	KUNIT_CASE(rk_mpp_hw_take_spurious_irq_kunit),
	KUNIT_CASE(rk_mpp_iommu_fault_generation_kunit),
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
