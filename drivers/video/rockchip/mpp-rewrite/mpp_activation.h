/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_ACTIVATION_H__
#define __MPP_ACTIVATION_H__

#include "mpp.h"

/*
 * An activation is one attempt to run a job.  Only the files that start, end and
 * resend jobs need this header; all others use rk_mpp_job_hw().
 */

/*
 * Why a job left its core.  When several things happen to a job,
 * rk_mpp_transition_priority() says which one userspace hears about.
 */
enum rk_mpp_end_reason {
	RK_MPP_END_NONE,
	RK_MPP_END_START_FAILURE,
	RK_MPP_END_IRQ,
	RK_MPP_END_CCU_DONE,
	RK_MPP_END_TIMEOUT,
	RK_MPP_END_IOMMU_FAULT,
	RK_MPP_END_SESSION_RESET,
	RK_MPP_END_SESSION_CLOSE,
	RK_MPP_END_REMOVE,
	RK_MPP_END_SHUTDOWN,
	RK_MPP_END_CCU_DEPENDENT_ABORT,
	RK_MPP_END_RETRY_REPLACED,
	RK_MPP_END_COUNT,
};

enum rk_mpp_activation_slot_state {
	RK_MPP_ACTIVATION_UNINSTALLED,
	RK_MPP_ACTIVATION_SLOTTED,
	RK_MPP_ACTIVATION_CLAIMED,
	RK_MPP_ACTIVATION_SUPERSEDED,
	RK_MPP_ACTIVATION_RETIRED,
	RK_MPP_ACTIVATION_QUARANTINED,
};

enum rk_mpp_activation_resource_state {
	RK_MPP_ACTIVATION_RESOURCES_PRISTINE,
	RK_MPP_ACTIVATION_RESOURCES_OWNED,
	RK_MPP_ACTIVATION_RESOURCES_HANDED_OFF,
	RK_MPP_ACTIVATION_RESOURCES_DRAINED,
	RK_MPP_ACTIVATION_RESOURCES_QUARANTINED,
};

enum rk_mpp_activation_closure_state {
	RK_MPP_ACTIVATION_CLOSURE_NONE,
	RK_MPP_ACTIVATION_CLOSURE_PENDING,
	RK_MPP_ACTIVATION_CLOSURE_RETIRED,
	RK_MPP_ACTIVATION_CLOSURE_QUARANTINED,
};

enum rk_mpp_activation_retirement_scope {
	RK_MPP_ACTIVATION_RETIREMENT_NONE,
	RK_MPP_ACTIVATION_RETIREMENT_CORE,
	RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP,
};

enum rk_mpp_activation_terminal_observation {
	RK_MPP_ACTIVATION_OBSERVATION_NONE,
	RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
	RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
	RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED,
	RK_MPP_ACTIVATION_OBSERVATION_COUNT,
};

struct rk_mpp_activation_recovery_record {
	struct rk_mpp_cluster_recovery_result result;
	int status;
	bool valid;
};

/*
 * Immutable backend observation for a terminal that needed no recovery.
 * This fixes the attempt's terminal identity and policy decision; it is not
 * a reset, isolation, DMA-quiescence, or future-reuse proof.  RKVDEC records
 * its advisory BUS_IDLE poll separately so a later reclaimability gate cannot
 * mistake an accepted completion for a successful drain.
 */
struct rk_mpp_activation_observation_record {
	enum rk_mpp_activation_terminal_observation kind;
	u32 hw_status;
	int bus_idle_status;
	bool bus_idle_checked;
	bool valid;
};

/*
 * Immutable proof for a retry predecessor. The group record proves that the
 * old HARD-CCU descriptor chain and its DMA translations are retired. The
 * later per-core record decides whether the already-published successor may
 * restart; its failure does not invalidate the earlier retirement proof.
 */
struct rk_mpp_activation_closure {
	enum rk_mpp_activation_closure_state state;
	struct rk_mpp_activation_recovery_record group;
	struct rk_mpp_activation_recovery_record core;
	struct rk_mpp_activation_recovery_record terminal;
	enum rk_mpp_activation_retirement_scope terminal_scope;
	struct rk_mpp_activation_observation_record observation;
};

/*
 * One dereference-capable activation owner. A nonempty value owns exactly one
 * activation reference and one reference to the containing job. The copied
 * generation is immutable attempt identity, not a second generation owner.
 */
struct rk_mpp_activation_ref {
	struct rk_mpp_activation *activation;
	u64 generation;
};

/*
 * Exact active-slot reference ownership. A nonempty token owns the one
 * activation/job reference pair transferred out of hw->active_ref. It may only
 * restore that pair, release it after cleanup, or transfer it to the service
 * quarantine list. Retry predecessor tokens use the separate owning type above
 * because their closure rules differ from ordinary terminal claims.
 */
struct rk_mpp_activation_claim_token {
	struct rk_mpp_activation_ref ref;
	enum rk_mpp_end_reason reason;
};

/*
 * Attempt identity owned by one admitted job. The list/base reference keeps
 * storage alive, while every dereference-capable external owner carries a
 * typed activation reference paired with a containing-job reference. The
 * first object is embedded in the job and every hard-CCU retry allocates a
 * distinct successor, so a timeout worker never observes reused storage.
 */
struct rk_mpp_activation {
	refcount_t refs;
	struct list_head job_link;
	struct list_head quarantine_link;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *selected_hw;
	enum rk_mpp_activation_slot_state slot_state;
	enum rk_mpp_activation_resource_state resource_state;
	enum rk_mpp_end_reason transition_reason;
	/* The strongest reason reported so far; written under session->lock. */
	enum rk_mpp_end_reason outcome_reason;
	int outcome_result;
	bool outcome_finalized;
	u64 generation;
	unsigned long watchdog_deadline;
	bool watchdog_deadline_valid;
	struct rk_mpp_activation_closure closure;
};

#endif /* __MPP_ACTIVATION_H__ */
