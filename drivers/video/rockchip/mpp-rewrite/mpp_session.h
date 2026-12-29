/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_SESSION_H__
#define __MPP_SESSION_H__

#include "mpp.h"
#include "mpp_job.h"

/**
 * struct rk_mpp_session - one open file of /dev/mpp_service
 * @srv: the service
 * @lock: guards the session, and the result and list membership of its jobs
 * @explicit_map_lock: held to import a buffer and to choose the device that
 *		       buffers are mapped for
 * @imports: mapped buffers
 * @active_jobs: submitted jobs that nobody has polled yet, oldest first
 * @wait: pollers sleep here
 * @poll_seq: goes up, before @wait is woken, with every change that a poller
 *	      can see.  A poller reads it before it checks under @lock and then
 *	      sleeps until it changes, so the wait condition needs no @lock.
 * @refs: the file holds one, and so does every job
 * @client_type: the kind of core, set by MPP_CMD_INIT_CLIENT_TYPE
 * @trans_table: registers that hold a file descriptor, if userspace said so
 * @trans_count: how many there are
 * @id: number for logs and debugfs
 * @next_job_id: number of the last job
 * @active_job_count: length of @active_jobs
 * @state_seq: goes up when the jobs of the session are aborted; jobs that were
 *	       built before that are not queued any more
 * @sched_defer_stamp: the scheduler scan that passed over a job of this
 *		       session.  The same scan starts no later job of it.
 *		       srv->sched_lock.
 * @explicit_map_dev: the device that buffers are mapped for, once chosen
 * @rcb_descs: row buffers for the next job
 * @rcb_count: how many there are
 * @codec_info: what userspace said about the stream
 * @initialized: @client_type is set
 */
struct rk_mpp_session {
	struct rk_mpp_service *srv;
	struct mutex lock; /* everything without a lock of its own */
	struct mutex explicit_map_lock; /* explicit_map_dev, importing */
	struct list_head imports;
	struct list_head active_jobs;
	wait_queue_head_t wait;
	atomic64_t poll_seq;
	refcount_t refs;
	u32 client_type;
	u16 trans_table[RK_MPP_MAX_REG_TRANS_NUM];
	u32 trans_count;
	u32 id;
	u32 next_job_id;
	u32 active_job_count;
	u64 state_seq;
	u64 sched_defer_stamp;
	struct device *explicit_map_dev;
	struct rk_mpp_rcb_desc rcb_descs[RK_MPP_MAX_RCB_ELEMS];
	u32 rcb_count;
	u64 codec_info[RK_MPP_CODEC_INFO_MAX];
	bool initialized;
};

void rk_mpp_session_get(struct rk_mpp_session *session);
void rk_mpp_session_put(struct rk_mpp_session *session);
void rk_mpp_session_abort_jobs(struct rk_mpp_session *session,
			       enum rk_mpp_end_reason reason);
int rk_mpp_open(struct inode *inode, struct file *filp);
int rk_mpp_release(struct inode *inode, struct file *filp);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_session_init(struct rk_mpp_session *session,
			 struct rk_mpp_service *srv);
#endif

#endif /* __MPP_SESSION_H__ */
