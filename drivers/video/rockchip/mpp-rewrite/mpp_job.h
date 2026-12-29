/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_JOB_H__
#define __MPP_JOB_H__

#include "mpp.h"
#include "mpp_activation.h"
#include "mpp_image.h"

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
 * @rkvdec_ccu_node: in the chain of a coordinator (hard CCU)
 * @activations: every attempt to run the job; more than one after a resend
 * @session: the session it belongs to; holds a reference
 * @first_activation: the first attempt, so that it needs no allocation
 * @activation: the current attempt.  Use rk_mpp_job_hw() for its core.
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
 * @rkvenc_slice_mode: userspace wants to hear about every slice
 * @rkvenc_slice_done: the last slice is in the fifo
 * @rkvenc_slice_carry: length of the slices that the fifo had no room for
 * @rkvenc_bs_overflow: the output buffer was too small; under run_lock
 * @av1_afbc_enabled: the job uses the compressor behind the decoder
 * @session_initialized: the session had a client type when the job was built
 * @queued_ns: when it was queued
 * @rkvenc_slice_lock: guards the slice members
 * @rkvenc_slice_fifo: lengths of finished slices
 * @poll_req: the poll message
 * @trans_table: session->trans_table when the job was built
 * @trans_count: how many of its registers are used
 * @codec_info: session->codec_info when the job was built
 * @reg_image: the registers.  Only read once the job is queued.
 * @reg_result: what was read back
 * @reqs: the messages
 */
struct rk_mpp_job {
	struct list_head link;
	struct list_head session_link;
	struct list_head sched_link;
	struct list_head abort_link;
	struct list_head rkvdec_ccu_node;
	struct list_head activations;
	struct rk_mpp_session *session;
	struct rk_mpp_activation first_activation;
	struct rk_mpp_activation *activation;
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
	bool rkvenc_slice_mode;
	bool rkvenc_slice_done;
	u32 rkvenc_slice_carry;
	bool rkvenc_bs_overflow;
	bool av1_afbc_enabled;
	bool session_initialized;
	u64 queued_ns;
	spinlock_t rkvenc_slice_lock;
	DECLARE_KFIFO(rkvenc_slice_fifo, u32, RK_MPP_RKVENC_MAX_SLICE_FIFO);
	struct rk_mpp_request poll_req;
	u16 trans_table[RK_MPP_MAX_REG_TRANS_NUM];
	u32 trans_count;
	u64 codec_info[RK_MPP_CODEC_INFO_MAX];
	struct rk_mpp_reg_image reg_image;
	struct rk_mpp_reg_result reg_result;
	struct rk_mpp_job_req reqs[RK_MPP_MAX_MSG_NUM];
};

/* The core that @job was given to, or NULL. */
static inline struct rk_mpp_hw *rk_mpp_job_hw(const struct rk_mpp_job *job)
{
	return READ_ONCE(READ_ONCE(job->activation)->selected_hw);
}

static __always_inline struct rk_mpp_activation_resources *
rk_mpp_job_resources(const struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation =
		READ_ONCE(job->activation);

	return &activation->resources;
}

int rk_mpp_job_alloc_result(struct rk_mpp_job *job);
bool
rk_mpp_transition_yields_to_fault(enum rk_mpp_end_reason reason);
void rk_mpp_job_get(struct rk_mpp_job *job);
void rk_mpp_job_put(struct rk_mpp_job *job);
void rk_mpp_job_init(struct rk_mpp_job *job,
		     struct rk_mpp_session *session);
bool rk_mpp_job_note_end_locked(struct rk_mpp_job *job,
				enum rk_mpp_end_reason reason, int result);
bool rk_mpp_job_result_fixed_locked(struct rk_mpp_job *job);
bool rk_mpp_job_complete(struct rk_mpp_job *job, int result);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_reg_result_release(struct rk_mpp_reg_result *result);
bool rk_mpp_activation_note_reason(struct rk_mpp_activation *activation,
				   enum rk_mpp_end_reason reason, int result);
void rk_mpp_job_release_activation_storage(struct rk_mpp_job *job);
bool
rk_mpp_activation_finalize_result(struct rk_mpp_job *job, int result,
				  int *final_result);
#endif

#endif /* __MPP_JOB_H__ */
