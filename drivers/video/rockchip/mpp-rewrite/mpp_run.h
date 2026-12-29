/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RUN_H__
#define __MPP_RUN_H__

#include "mpp.h"
#include "mpp_job.h"

/**
 * struct rk_mpp_hw_activity - what a core is doing, for people to read
 * @session_id: session of the running job; 0 without one
 * @job_id: its number in the session
 * @client_type: its kind, RK_MPP_DEVICE_BUTT without a job
 * @start_ns: when it started
 * @irq_status: interrupt status that nobody has handled yet
 */
struct rk_mpp_hw_activity {
	u32 session_id;
	u32 job_id;
	u32 client_type;
	u32 irq_status;
	u64 start_ns;
};

int rk_mpp_hw_alloc_slot(struct rk_mpp_hw *hw);
struct rk_mpp_activation *
rk_mpp_hw_active_activation_locked(const struct rk_mpp_hw *hw);
struct rk_mpp_job *
rk_mpp_hw_active_job_locked(const struct rk_mpp_hw *hw);
u64 rk_mpp_hw_active_generation_locked(const struct rk_mpp_hw *hw);
void
rk_mpp_activation_storage_init(struct rk_mpp_activation *activation,
			       struct rk_mpp_job *job);
bool
rk_mpp_activation_closure_pristine(const struct rk_mpp_activation *activation);
void rk_mpp_activation_init(struct rk_mpp_job *job);
bool rk_mpp_job_activation_storage_released(struct rk_mpp_job *job);
bool rk_mpp_job_activation_hardware_released(struct rk_mpp_job *job);
u64
rk_mpp_activation_install_locked(struct rk_mpp_hw *hw,
				 struct rk_mpp_activation *activation);
bool rk_mpp_hw_is_idle(struct rk_mpp_hw *hw);
void rk_mpp_hw_get_activity(struct rk_mpp_hw *hw,
			    struct rk_mpp_hw_activity *activity);
bool
rk_mpp_activation_ref_empty(const struct rk_mpp_activation_ref *ref);
bool
rk_mpp_activation_ref_valid(const struct rk_mpp_activation_ref *ref);
bool
rk_mpp_activation_ref_get(struct rk_mpp_activation_ref *ref,
			  struct rk_mpp_activation *activation);
bool
rk_mpp_activation_ref_move(struct rk_mpp_activation_ref *dst,
			   struct rk_mpp_activation_ref *src);
bool rk_mpp_activation_ref_put(struct rk_mpp_activation_ref *ref);
bool
rk_mpp_activation_refs_released(const struct rk_mpp_activation *activation);
struct rk_mpp_hw *rk_mpp_job_get_hw(struct rk_mpp_job *job);
bool
rk_mpp_activation_take_selected_hw_locked(struct rk_mpp_activation *activation,
					  struct rk_mpp_hw *expected_hw,
					  struct rk_mpp_hw **selected_hw);
bool
rk_mpp_activation_release_selected_hw(struct rk_mpp_activation *activation);
bool rk_mpp_job_drop_hw(struct rk_mpp_job *job);
int rk_mpp_hw_begin_active_job(struct rk_mpp_hw *hw,
			       struct rk_mpp_job *job,
			       u64 *generation);
bool
rk_mpp_activation_claim_put(struct rk_mpp_activation_claim_token *token);
bool
rk_mpp_activation_complete_claim(struct rk_mpp_job *job,
				 struct rk_mpp_activation_claim_token *token,
				 int result);
bool
rk_mpp_activation_finish_terminal(struct rk_mpp_hw *hw,
				  struct rk_mpp_hw *ccu,
				  struct rk_mpp_activation_claim_token *token,
				  int core_status,
				  const struct rk_mpp_cluster_recovery_result *core,
				  int group_status,
				  const struct rk_mpp_cluster_recovery_result *group);
bool
rk_mpp_activation_finish_observed_terminal(struct rk_mpp_hw *hw,
					   struct rk_mpp_hw *ccu,
					   struct rk_mpp_activation_claim_token *token,
					   enum rk_mpp_activation_terminal_observation observation,
					   u32 hw_status,
					   bool bus_idle_checked,
					   int bus_idle_status);
void rk_mpp_activation_quarantine_locked(struct rk_mpp_service *srv,
					 struct rk_mpp_activation_ref *ref,
					 enum rk_mpp_end_reason reason);
bool
rk_mpp_activation_claim_quarantine(struct rk_mpp_hw *hw,
				   struct rk_mpp_hw *ccu,
				   struct rk_mpp_activation_claim_token *token,
				   int quarantine_error,
				   int core_status,
				   const struct rk_mpp_cluster_recovery_result *core,
				   int group_status,
				   const struct rk_mpp_cluster_recovery_result *group);
bool
rk_mpp_hw_restore_or_quarantine(struct rk_mpp_hw *hw,
				struct rk_mpp_hw *ccu,
				struct rk_mpp_activation_claim_token *token,
				bool force_iommu_fault, int quarantine_error,
				int core_status,
				const struct rk_mpp_cluster_recovery_result *core,
				int group_status,
				const struct rk_mpp_cluster_recovery_result *group);
bool rk_mpp_hw_has_quarantined_activation(struct rk_mpp_hw *hw);
bool rk_mpp_hw_clear_active_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				enum rk_mpp_end_reason reason,
				struct rk_mpp_activation_claim_token *token);
struct rk_mpp_job *
rk_mpp_hw_take_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       bool *fault_pending,
		       struct rk_mpp_activation_claim_token *token);
struct rk_mpp_job *
rk_mpp_hw_peek_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       u64 *generation, bool *fault_pending);
bool rk_mpp_hw_take_active_if(struct rk_mpp_hw *hw,
			      struct rk_mpp_job *match,
			      u32 *irq_status,
			      struct rk_mpp_activation_claim_token *token);
void rk_mpp_hw_disarm_watchdog(struct rk_mpp_hw *hw);
void rk_mpp_hw_disarm_watchdog_sync(struct rk_mpp_hw *hw);
void rk_mpp_hw_report_iommu_fault(struct rk_mpp_hw *hw);
void rk_mpp_hw_flush_iommu_fault(struct rk_mpp_hw *hw);
bool
rk_mpp_hw_active_job_is(struct rk_mpp_hw *hw, const struct rk_mpp_job *match);
struct rk_mpp_hw *
rk_mpp_hw_get_active_ccu_if(struct rk_mpp_hw *hw,
			    const struct rk_mpp_activation *match,
			    u64 generation);
bool rk_mpp_hw_abort_job(struct rk_mpp_job *job, enum rk_mpp_end_reason reason,
			 int result, bool queue_owner);
void rk_mpp_hw_arm_watchdog(struct rk_mpp_hw *hw);
int rk_mpp_hw_start(struct rk_mpp_hw *hw, u64 generation, u32 value, u32 reg);
int rk_mpp_hw_abort_active(struct rk_mpp_hw *hw, int result,
			   enum rk_mpp_end_reason reason);
int
rk_mpp_hw_abort_active_recovery_locked(struct rk_mpp_hw *hw,
				       struct rk_mpp_hw *ccu,
				       int result,
				       enum rk_mpp_end_reason reason,
				       const struct rk_mpp_cluster_recovery_result *group);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_slot_init(struct rk_mpp_hw *hw, struct rk_mpp_slot *slot);
bool rk_mpp_hw_mark_iommu_fault(struct rk_mpp_hw *hw);
bool
rk_mpp_activation_storage_released(const struct rk_mpp_activation *activation);
u64 rk_mpp_hw_install_active_locked(struct rk_mpp_hw *hw,
				    struct rk_mpp_job *job);
struct rk_mpp_activation *
rk_mpp_hw_claim_active_locked(struct rk_mpp_hw *hw,
			      struct rk_mpp_activation *match, u64 generation,
			      enum rk_mpp_end_reason reason,
			      struct rk_mpp_activation_claim_token *token);
bool rk_mpp_hw_restore_active_locked(struct rk_mpp_hw *hw,
				     struct rk_mpp_activation_claim_token *token);
bool rk_mpp_hw_abort_defers_to_frame(const struct rk_mpp_hw *hw,
				     enum rk_mpp_end_reason reason);
bool
rk_mpp_activation_ref_clone(struct rk_mpp_activation_ref *dst,
			    const struct rk_mpp_activation_ref *src);
struct rk_mpp_job *
rk_mpp_hw_take_active_job(struct rk_mpp_hw *hw, enum rk_mpp_end_reason reason,
			  struct rk_mpp_activation_claim_token *token);
bool
rk_mpp_hw_take_active_if_generation(struct rk_mpp_hw *hw,
				    const struct rk_mpp_activation_ref *match,
				    struct rk_mpp_activation_claim_token *token);
struct rk_mpp_job *
rk_mpp_hw_take_iommu_fault_job(struct rk_mpp_hw *hw, bool *consumed,
			       struct rk_mpp_activation_claim_token *token);
bool
rk_mpp_hw_job_is_quarantined(struct rk_mpp_hw *hw,
			     const struct rk_mpp_job *job);
#endif

#endif /* __MPP_RUN_H__ */
