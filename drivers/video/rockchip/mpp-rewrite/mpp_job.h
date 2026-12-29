/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_JOB_H__
#define __MPP_JOB_H__

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_image.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvenc2.h"

/**
 * enum rk_mpp_job_state - what userspace can see of a job; under session->lock
 * @RK_MPP_JOB_STAGED: being put together by an ioctl
 * @RK_MPP_JOB_ACTIVE: submitted
 * @RK_MPP_JOB_DONE: rk_mpp_job.result is final and the core has been given back
 */
enum rk_mpp_job_state {
	RK_MPP_JOB_STAGED,
	RK_MPP_JOB_ACTIVE,
	RK_MPP_JOB_DONE,
};

/*
 * What ended a job.  When several things do, rk_mpp_end_priority() says which one
 * userspace hears about.
 */
enum rk_mpp_end_reason {
	RK_MPP_END_NONE,
	RK_MPP_END_START_FAILURE,
	RK_MPP_END_IRQ,
	RK_MPP_END_TIMEOUT,
	RK_MPP_END_IOMMU_FAULT,
	RK_MPP_END_SESSION_RESET,
	RK_MPP_END_SESSION_CLOSE,
	RK_MPP_END_REMOVE,
	RK_MPP_END_SHUTDOWN,
	RK_MPP_END_CCU_DEPENDENT_ABORT,
};

/**
 * struct rk_mpp_outcome - how a job ended, as far as we know
 * @reason: the strongest reason so far
 * @result: what userspace gets for it
 * @fixed: the job is being completed, so nothing changes any more
 */
struct rk_mpp_outcome {
	enum rk_mpp_end_reason reason;
	int result;
	bool fixed;
};

/* A message that belongs to a job, and the kernel's copy of its data. */
struct rk_mpp_job_req {
	struct rk_mpp_request req;
	void *payload;
};

/**
 * struct rk_mpp_job - one frame to decode or encode
 * @link: in the batch of the ioctl that is building the job
 * @session_link: in session->active_jobs, from submit until userspace polls
 * @sched_link: in srv->queued_jobs until the job starts.  Whoever takes it off
 *		that list owns the reference of the queue, so it must stay empty
 *		afterwards.
 * @abort_link: list of whoever aborts the job.  Not @sched_link: see there.
 * @session: the session it belongs to; holds a reference
 * @hw: the core it was given to; holds a reference.  Changes under
 *	session->lock; rk_mpp_job_hw() reads it.
 * @outcome: under session->lock
 * @state: under session->lock
 * @refs: reference count
 * @session_seq: session->state_seq when the job was built
 * @id: number in the session
 * @client_type: the kind of core it is for
 * @req_cnt: how many of @reqs are used
 * @set_cnt: how many of them set up registers; without any there is no job
 * @poll_cnt: 1 if the same batch also polls
 * @flags: MPP_FLAGS_* of all messages together
 * @result: 0 or an errno, valid in state RK_MPP_JOB_DONE; under session->lock
 * @poll_irq: the poll is MPP_CMD_POLL_HW_IRQ
 * @canceled: must not start any more
 * @powered: its start has powered @hw.  Like the next one only for undoing a
 *	     start that failed.
 * @maybe_started: @hw may work on it all the same
 * @session_initialized: the session had a client type when the job was built
 * @queued_ns: when it was queued
 * @hw_start_ns: when it started; 0 while it is not on a core
 * @hw_elapsed_ns: how long earlier attempts took together
 * @poll_req: the poll message
 * @trans_table: session->trans_table when the job was built
 * @trans_count: how many of its registers are used
 * @codec_info: session->codec_info when the job was built
 * @reg_image: the registers.  Only read once the job is queued.
 * @reg_result: what was read back
 * @rkvenc2: only for the encoder, like the next two for their cores.  The
 *	     others stay zero.
 * @rkvdec2: only for the decoder
 * @av1: only for the AV1 decoder
 * @reqs: the messages
 */
struct rk_mpp_job {
	struct list_head link;
	struct list_head session_link;
	struct list_head sched_link;
	struct list_head abort_link;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *hw;
	struct rk_mpp_outcome outcome;
	enum rk_mpp_job_state state;
	refcount_t refs;
	u64 session_seq;
	u32 id;
	u32 client_type;
	u32 req_cnt;
	u32 set_cnt;
	u32 poll_cnt;
	u32 flags;
	int result;
	bool poll_irq;
	bool canceled;
	bool powered;
	bool maybe_started;
	bool session_initialized;
	u64 queued_ns;
	u64 hw_start_ns;
	u64 hw_elapsed_ns;
	struct rk_mpp_request poll_req;
	u16 trans_table[RK_MPP_MAX_REG_TRANS_NUM];
	u32 trans_count;
	u64 codec_info[RK_MPP_CODEC_INFO_MAX];
	struct rk_mpp_reg_image reg_image;
	struct rk_mpp_reg_result reg_result;
	struct rk_mpp_rkvenc2_job rkvenc2;
	struct rk_mpp_rkvdec2_job rkvdec2;
	struct rk_mpp_av1_job av1;
	struct rk_mpp_job_req reqs[RK_MPP_MAX_MSG_NUM];
};

/* The core that @job was given to, or NULL. */
static inline struct rk_mpp_hw *rk_mpp_job_hw(const struct rk_mpp_job *job)
{
	return READ_ONCE(job->hw);
}

int rk_mpp_job_alloc_result(struct rk_mpp_job *job);
void rk_mpp_job_get(struct rk_mpp_job *job);
void rk_mpp_job_put(struct rk_mpp_job *job);
void rk_mpp_job_init(struct rk_mpp_job *job,
		     struct rk_mpp_session *session);
bool rk_mpp_job_note_end_locked(struct rk_mpp_job *job,
				enum rk_mpp_end_reason reason, int result);
bool rk_mpp_job_result_fixed_locked(struct rk_mpp_job *job);
struct rk_mpp_hw *rk_mpp_job_get_hw(struct rk_mpp_job *job);
void rk_mpp_job_drop_hw(struct rk_mpp_job *job);
void rk_mpp_job_complete(struct rk_mpp_job *job, enum rk_mpp_end_reason reason,
			 int result);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_reg_result_release(struct rk_mpp_reg_result *result);
bool rk_mpp_job_fix_result(struct rk_mpp_job *job,
			   enum rk_mpp_end_reason reason, int *result);
#endif

#endif /* __MPP_JOB_H__ */
