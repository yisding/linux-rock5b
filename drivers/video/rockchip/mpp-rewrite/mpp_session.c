// SPDX-License-Identifier: GPL-2.0-only
/*
 * The life of an open file: create, reference, reset, close.
 *
 * Locking: session->lock protects the job list and the session state.
 * Does not: stop hardware; it asks mpp_run.c to end a running job.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_import.h"
#include "mpp_job.h"
#include "mpp_poll.h"
#include "mpp_run.h"
#include "mpp_sched.h"
#include "mpp_session.h"

void rk_mpp_session_get(struct rk_mpp_session *session)
{
	refcount_inc(&session->refs);
}

void rk_mpp_session_put(struct rk_mpp_session *session)
{
	if (session && refcount_dec_and_test(&session->refs))
		kfree(session);
}

void rk_mpp_session_abort_jobs(struct rk_mpp_session *session,
			       enum rk_mpp_end_reason reason)
{
	struct rk_mpp_job *job, *tmp;
	bool noted;
	LIST_HEAD(aborted);

	mutex_lock(&session->lock);
	session->state_seq++;
	list_for_each_entry_safe(job, tmp, &session->active_jobs, session_link) {
		WRITE_ONCE(job->canceled, true);
		list_move_tail(&job->session_link, &aborted);
		/*
		 * A completer fixes the result before it drains and publishes
		 * DONE.  A job caught in between is already beyond cancelling.
		 */
		if (job->state != RK_MPP_JOB_DONE &&
		    !rk_mpp_job_result_fixed_locked(job)) {
			noted = rk_mpp_job_note_end_locked(job, reason, -ECANCELED);
			WARN_ON_ONCE(!noted);
		}
	}
	mutex_unlock(&session->lock);
	rk_mpp_session_poll_notify(session);

	list_for_each_entry_safe(job, tmp, &aborted, session_link) {
		list_del_init(&job->session_link);
		if (job->state == RK_MPP_JOB_DONE) {
			rk_mpp_job_put(job);
			continue;
		}
		atomic_inc(&session->srv->counters.aborted_job_count);
		/*
		 * Every job is completed by exactly one owner: by whoever took
		 * it off the queue if it never reaches a core, else by whoever
		 * claims it there.
		 */
		if (rk_mpp_job_dequeue(job))
			rk_mpp_job_complete(job, RK_MPP_END_START_FAILURE,
					    -ECANCELED);
		else
			WARN_ON_ONCE(!rk_mpp_hw_abort_job(job, reason));
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_ABORT, -ECANCELED,
					0, 0);
		rk_mpp_job_put(job);
	}
}

/* Everything about a new session but its id. */
VISIBLE_IF_KUNIT void rk_mpp_session_init(struct rk_mpp_session *session,
					  struct rk_mpp_service *srv)
{
	session->srv = srv;
	session->client_type = RK_MPP_DEVICE_BUTT;
	mutex_init(&session->lock);
	mutex_init(&session->explicit_map_lock);
	init_waitqueue_head(&session->wait);
	refcount_set(&session->refs, 1);
	INIT_LIST_HEAD(&session->imports);
	INIT_LIST_HEAD(&session->active_jobs);
}

int rk_mpp_open(struct inode *inode, struct file *filp)
{
	/* misc_open() leaves the miscdevice here. */
	struct rk_mpp_service *srv = container_of(filp->private_data,
						  struct rk_mpp_service,
						  miscdev);
	struct rk_mpp_session *session;

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session)
		return -ENOMEM;

	rk_mpp_session_init(session, srv);
	session->id = (u32)atomic_inc_return(&srv->next_session_id);
	filp->private_data = session;

	return nonseekable_open(inode, filp);
}

int rk_mpp_release(struct inode *inode, struct file *filp)
{
	struct rk_mpp_session *session = filp->private_data;

	if (!session)
		return 0;

	rk_mpp_session_abort_jobs(session, RK_MPP_END_SESSION_CLOSE);
	rk_mpp_session_release_imports(session);
	rk_mpp_session_put(session);
	filp->private_data = NULL;

	return 0;
}
