// SPDX-License-Identifier: GPL-2.0-only
/*
 * Handing results back: waiting for a job, copying registers out, encoder slice
 * lengths.
 *
 * Locking: takes session->lock; sleeps on session->wait without it.
 * Does not: read hardware registers.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_ioctl.h"
#include "mpp_job.h"
#include "mpp_poll.h"
#include "mpp_regio.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_session.h"

static struct rk_mpp_job *
rk_mpp_session_first_job_get(struct rk_mpp_session *session)
{
	struct rk_mpp_job *job;

	guard(mutex)(&session->lock);
	job = list_first_entry_or_null(&session->active_jobs,
				       struct rk_mpp_job, session_link);
	if (job)
		rk_mpp_job_get(job);

	return job;
}

static bool rk_mpp_job_is_done(struct rk_mpp_job *job)
{
	guard(mutex)(&job->session->lock);

	return job->state == RK_MPP_JOB_DONE;
}

bool rk_mpp_job_rkvenc_slice_ready(struct rk_mpp_job *job)
{
	guard(spinlock_irqsave)(&job->rkvenc2.slice_lock);

	return !kfifo_is_empty(&job->rkvenc2.slice_fifo);
}

bool rk_mpp_job_rkvenc_slice_done(struct rk_mpp_job *job)
{
	guard(spinlock_irqsave)(&job->rkvenc2.slice_lock);

	return job->rkvenc2.slice_done;
}

/*
 * Take the next record of @job.  Return: 0; -ENODATA if the last one is out;
 * -EAGAIN if more will come, or with @hold_last if the next is the last one, which
 * then stays.
 *
 * That the fifo is empty and that the last record has been queued must be seen
 * under one lock: in between, the interrupt handler could queue all the rest.
 */
VISIBLE_IF_KUNIT int rk_mpp_job_take_rkvenc_slice(struct rk_mpp_job *job, u32 *value,
						  bool hold_last)
{
	u32 head;

	guard(spinlock_irqsave)(&job->rkvenc2.slice_lock);
	if (hold_last && kfifo_peek(&job->rkvenc2.slice_fifo, &head) &&
	    head & RK_MPP_RKVENC_SLICE_LAST)
		return -EAGAIN;
	if (kfifo_out(&job->rkvenc2.slice_fifo, value, 1))
		return 0;

	return job->rkvenc2.slice_done ? -ENODATA : -EAGAIN;
}

/*
 * Tell the pollers of @session about a change, after it was made.  One that read
 * poll_seq before and did not see the change yet finds that poll_seq has moved,
 * and does not go to sleep.
 */
void rk_mpp_session_poll_notify(struct rk_mpp_session *session)
{
	atomic64_inc(&session->poll_seq);
	wake_up_all(&session->wait);
}

/* Wait for a change since @seq was read from poll_seq, if @flags allow it. */
static int rk_mpp_session_wait_change(struct rk_mpp_session *session, u64 seq,
				      u32 flags)
{
	if (flags & MPP_FLAGS_POLL_NON_BLOCK)
		return -EAGAIN;

	return wait_event_interruptible(session->wait,
					atomic64_read(&session->poll_seq) != seq);
}

int rk_mpp_session_poll_job(struct rk_mpp_session *session, u32 flags)
{
	struct rk_mpp_job *job;
	u64 seq;
	int ret;

	do {
		seq = atomic64_read(&session->poll_seq);
		mutex_lock(&session->lock);
		job = list_first_entry_or_null(&session->active_jobs,
					       struct rk_mpp_job, session_link);
		if (!job) {
			mutex_unlock(&session->lock);
			return -EIO;
		}
		if (job->state == RK_MPP_JOB_DONE) {
			list_del_init(&job->session_link);
			if (session->active_job_count)
				session->active_job_count--;
			ret = job->result;
			mutex_unlock(&session->lock);
			if (!ret)
				ret = rk_mpp_job_copy_readback(job);
			rk_mpp_job_put(job);
			return ret;
		}
		mutex_unlock(&session->lock);

		ret = rk_mpp_session_wait_change(session, seq, flags);
	} while (!ret);

	return ret;
}

/**
 * struct rk_mpp_slice_poll - one poll for the slices of a frame
 * @req: the request, with the caller's buffer
 * @flags: the flags of its job
 * @count_max: how many records the buffer holds; 0 without a buffer, and then
 *	       the records are thrown away
 * @count: how many are in it
 * @progressed: a record left the fifo, so the poll must not run again
 */
struct rk_mpp_slice_poll {
	const struct rk_mpp_request *req;
	u32 flags;
	s32 count_max;
	s32 count;
	bool progressed;
};

VISIBLE_IF_KUNIT int rk_mpp_poll_irq_check_size(s32 count_max, u32 req_size)
{
	if (count_max <= 0 ||
	    req_size < size_add(sizeof(struct rk_mpp_rkvenc_poll_slice_cfg),
				array_size(count_max, sizeof(u32))))
		return -EINVAL;

	return 0;
}

static int rk_mpp_slice_poll_read_header(struct rk_mpp_slice_poll *poll)
{
	const struct rk_mpp_request *req = poll->req;
	struct rk_mpp_rkvenc_poll_slice_cfg cfg;
	int ret;

	if (!req->size || !req->data)
		return 0;
	if (req->size < sizeof(cfg))
		return -EINVAL;
	if (copy_from_user(&cfg, req->data, sizeof(cfg)))
		return -EFAULT;
	ret = rk_mpp_poll_irq_check_size(cfg.count_max, req->size);
	if (ret)
		return ret;
	poll->count_max = cfg.count_max;

	return 0;
}

static int rk_mpp_slice_poll_put(struct rk_mpp_slice_poll *poll, u32 value)
{
	struct rk_mpp_rkvenc_poll_slice_cfg __user *ucfg = poll->req->data;
	u32 __user *records = (u32 __user *)(ucfg + 1);

	if (put_user(value, records + poll->count) ||
	    put_user(poll->count + 1, &ucfg->count_ret))
		return -EFAULT;
	poll->count++;

	return 0;
}

/*
 * Hand over the next record of @job.  Returns -EAGAIN if there is none yet and
 * -ENODATA if the last one is out.
 */
static int rk_mpp_slice_poll_step(struct rk_mpp_slice_poll *poll,
				  struct rk_mpp_job *job)
{
	bool hold_last;
	bool done;
	u32 value;
	int ret;

	/* Only now it is known that the job is one with slices. */
	if (!poll->count_max) {
		ret = rk_mpp_slice_poll_read_header(poll);
		if (ret)
			return ret;
	}

	/*
	 * Look at the job before the fifo.  Whoever ends a job that a poll can
	 * still find has stopped its interrupt handler first, so no record can
	 * follow after "done", and an empty fifo is the end.  The other way round,
	 * the handler could queue the last records and the job could end in
	 * between.  The poll would then end without them, and userspace would take
	 * the slices of the next frame for those of this one.
	 */
	done = rk_mpp_job_is_done(job);

	/*
	 * The last record and the end of the job go to userspace in one call.  A
	 * caller that may sleep waits for the end of the job.  For one that may
	 * not, the last record stays in the fifo until the job has ended.
	 * Without a buffer there is no record to lose.
	 */
	hold_last = poll->count_max && !done &&
		    poll->flags & MPP_FLAGS_POLL_NON_BLOCK;

	ret = rk_mpp_job_take_rkvenc_slice(job, &value, hold_last);
	if (ret)
		return done ? -ENODATA : ret;
	poll->progressed = true;

	if (poll->count_max) {
		ret = rk_mpp_slice_poll_put(poll, value);
		if (ret)
			return ret;
	}

	return value & RK_MPP_RKVENC_SLICE_LAST ? -ENODATA : 0;
}

/* Until the buffer is full, or until the last record and the completion. */
static int rk_mpp_slice_poll_run(struct rk_mpp_session *session,
				 struct rk_mpp_slice_poll *poll)
{
	struct rk_mpp_job *job;
	u64 seq;
	int ret;

	do {
		seq = atomic64_read(&session->poll_seq);
		job = rk_mpp_session_first_job_get(session);
		if (!job)
			return -EIO;
		ret = job->rkvenc2.slice_mode ?
			rk_mpp_slice_poll_step(poll, job) : -ENODATA;
		rk_mpp_job_put(job);

		if (ret == -ENODATA)
			return rk_mpp_session_poll_job(session, poll->flags);
		if (ret == -EAGAIN)
			ret = rk_mpp_session_wait_change(session, seq,
							 poll->flags);
	} while (!ret && (!poll->count_max || poll->count < poll->count_max));

	return ret;
}

int rk_mpp_session_poll_irq(struct rk_mpp_session *session,
			    const struct rk_mpp_request *req, u32 flags)
{
	struct rk_mpp_slice_poll poll = { .req = req, .flags = flags };
	int ret = rk_mpp_slice_poll_run(session, &poll);

	/*
	 * -EAGAIN tells the caller that this call handed it nothing.  If it did
	 * hand over records, report those and leave the rest to the next poll.
	 */
	if (ret == -EAGAIN && poll.count)
		return 0;

	return rk_mpp_poll_interrupt_result(ret, poll.progressed);
}
