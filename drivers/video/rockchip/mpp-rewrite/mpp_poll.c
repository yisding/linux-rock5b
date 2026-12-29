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
 * Returns 0 with a dequeued record, -ENODATA when the fifo is empty and the
 * last slice has already been queued (the stream is complete), or -EAGAIN when
 * more slices are still expected.  The stream-complete decision must be made
 * under the same lock as the emptiness observation: a caller that saw the fifo
 * empty and then checked slice_done separately would race with the IRQ
 * pushing the remaining slices in between, and conclude the stream ended while
 * undelivered records sit in the fifo.
 *
 * With @hold_last a final record at the head of the fifo is left queued and
 * reported as -EAGAIN, for a caller that may not take it yet.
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
 * Publish a poll-visible state change. The increment must follow the state
 * update and precede the wakeup: a poller that sampled the old sequence then
 * missed the update under session->lock is guaranteed to see the sequence
 * move rather than sleeping across the change.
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
	 * Sample completion before draining the fifo.  Every path that
	 * completes a job the poller can still reach quiesces the hard IRQ
	 * first -- the line is IRQF_ONESHOT so the handler that pushes records
	 * cannot run alongside the threaded handler that completes, and the
	 * timeout, fault and abort paths all synchronize_hardirq() before
	 * completing -- so once the job is observed done the fifo can no longer
	 * grow and a subsequent empty pop is conclusive.
	 * (rk_mpp_session_abort_jobs() marks jobs done before draining the IRQ,
	 * but it empties session->active_jobs in the same critical section, so
	 * a poller gets -EIO rather than a truncated stream.)  Sampling after
	 * the pop instead would let the IRQ push the remaining slices and
	 * complete the job inside the window, and the stale empty result would
	 * end the stream with undelivered slices still queued -- userspace
	 * never sees the last flag, keeps polling, and consumes the next job's
	 * slices as this frame's.
	 */
	done = rk_mpp_job_is_done(job);

	/*
	 * The final record and the completion go to the caller in one call:
	 * success with bit 31 set means the job was reaped and its readback
	 * copied.  A blocking caller gets that by waiting for the completion.
	 * A non-blocking caller with a result buffer cannot wait, and the final
	 * record is queued before the job is marked done, so until then leave
	 * that record in the fifo rather than copy it out and fail the
	 * completion poll with -EAGAIN.  Discarding callers have no record to
	 * lose.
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
