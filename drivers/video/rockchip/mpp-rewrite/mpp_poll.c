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

VISIBLE_IF_KUNIT int rk_mpp_poll_irq_check_size(s32 count_max, u32 req_size)
{
	size_t slice_bytes;
	size_t needed;

	if (req_size < sizeof(struct rk_mpp_rkvenc_poll_slice_cfg))
		return -EINVAL;
	if (count_max <= 0)
		return -EINVAL;
	if (check_mul_overflow((size_t)count_max, sizeof(u32),
			       &slice_bytes) ||
	    check_add_overflow(sizeof(struct rk_mpp_rkvenc_poll_slice_cfg),
			       slice_bytes, &needed) ||
	    req_size < needed)
		return -EINVAL;

	return 0;
}

static struct rk_mpp_job *
rk_mpp_session_first_job_get(struct rk_mpp_session *session)
{
	struct rk_mpp_job *job;

	mutex_lock(&session->lock);
	job = list_first_entry_or_null(&session->active_jobs,
				       struct rk_mpp_job, session_link);
	if (job)
		rk_mpp_job_get(job);
	mutex_unlock(&session->lock);

	return job;
}

static bool rk_mpp_job_is_done(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	bool done;

	mutex_lock(&session->lock);
	done = job->state == RK_MPP_JOB_DONE;
	mutex_unlock(&session->lock);

	return done;
}

bool rk_mpp_job_rkvenc_slice_ready(struct rk_mpp_job *job)
{
	unsigned long flags;
	bool ready;

	spin_lock_irqsave(&job->rkvenc2.slice_lock, flags);
	ready = !kfifo_is_empty(&job->rkvenc2.slice_fifo);
	spin_unlock_irqrestore(&job->rkvenc2.slice_lock, flags);

	return ready;
}

bool rk_mpp_job_rkvenc_slice_done(struct rk_mpp_job *job)
{
	unsigned long flags;
	bool done;

	spin_lock_irqsave(&job->rkvenc2.slice_lock, flags);
	done = job->rkvenc2.slice_done;
	spin_unlock_irqrestore(&job->rkvenc2.slice_lock, flags);

	return done;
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
	unsigned long flags;
	int ret = -EAGAIN;
	u32 head;

	spin_lock_irqsave(&job->rkvenc2.slice_lock, flags);
	if (hold_last && kfifo_peek(&job->rkvenc2.slice_fifo, &head) &&
	    (head & RK_MPP_RKVENC_SLICE_LAST)) {
		ret = -EAGAIN;
	} else if (kfifo_out(&job->rkvenc2.slice_fifo, value, 1) == 1) {
		ret = 0;
	} else if (job->rkvenc2.slice_done) {
		ret = -ENODATA;
	}
	spin_unlock_irqrestore(&job->rkvenc2.slice_lock, flags);

	return ret;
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

int rk_mpp_session_poll_job(struct rk_mpp_session *session, u32 flags)
{
	struct rk_mpp_job *job;
	u64 seq;
	int ret;

	for (;;) {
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

		if (flags & MPP_FLAGS_POLL_NON_BLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(session->wait,
					       atomic64_read(&session->poll_seq) !=
					       seq);
		if (ret)
			return ret;
	}
}

static int rk_mpp_poll_irq_validate_req(const struct rk_mpp_request *req,
					struct rk_mpp_rkvenc_poll_slice_cfg *cfg,
					bool *copy_slices)
{
	int ret;

	*copy_slices = req && req->size && req->data;
	if (!*copy_slices)
		return 0;
	if (req->size < sizeof(*cfg))
		return -EINVAL;
	if (copy_from_user(cfg, req->data, sizeof(*cfg)))
		return -EFAULT;

	ret = rk_mpp_poll_irq_check_size(cfg->count_max, req->size);
	if (ret)
		return ret;

	cfg->count_ret = 0;

	return 0;
}

static int rk_mpp_poll_irq_put_slice(const struct rk_mpp_request *req,
				     s32 count_ret, u32 value)
{
	struct rk_mpp_rkvenc_poll_slice_cfg __user *ucfg = req->data;
	u32 __user *dst = (u32 __user *)(ucfg + 1);

	if (put_user(value, dst + count_ret))
		return -EFAULT;
	if (put_user(count_ret + 1, &ucfg->count_ret))
		return -EFAULT;

	return 0;
}

/*
 * End a slice poll with the completion poll.  -EAGAIN tells the caller that
 * this call handed it nothing, so a non-blocking call that already copied
 * records out reports those instead and leaves the pending completion to the
 * next poll, like every other exit of rk_mpp_session_poll_irq().
 */
static int rk_mpp_poll_irq_finish(struct rk_mpp_session *session, u32 flags,
				  bool progressed, bool delivered)
{
	int ret = rk_mpp_session_poll_job(session, flags);

	if (ret == -EAGAIN && delivered)
		return 0;

	return rk_mpp_poll_interrupt_result(ret, progressed);
}

int rk_mpp_session_poll_irq(struct rk_mpp_session *session,
			    const struct rk_mpp_request *req, u32 flags)
{
	struct rk_mpp_rkvenc_poll_slice_cfg cfg = {};
	bool copy_slices = false;
	bool progressed = false;
	bool req_validated = false;
	int ret;

	for (;;) {
		struct rk_mpp_job *job;
		bool done_before_pop;
		bool hold_last;
		u32 slice_info = 0;
		u64 seq;

		seq = atomic64_read(&session->poll_seq);
		job = rk_mpp_session_first_job_get(session);
		if (!job)
			return -EIO;

		if (!job->rkvenc2.slice_mode) {
			rk_mpp_job_put(job);
			return rk_mpp_session_poll_job(session, flags);
		}
		if (!req_validated) {
			ret = rk_mpp_poll_irq_validate_req(req, &cfg,
							   &copy_slices);
			if (ret) {
				rk_mpp_job_put(job);
				return ret;
			}
			req_validated = true;
		}

		/*
		 * Sample completion before draining the fifo.  Every path that
		 * completes a job the poller can still reach quiesces the hard
		 * IRQ first -- the line is IRQF_ONESHOT so the handler that
		 * pushes records cannot run alongside the threaded handler that
		 * completes, and the timeout, fault and abort paths all
		 * synchronize_hardirq() before completing -- so once the job is
		 * observed done the fifo can no longer grow and a subsequent
		 * empty pop is conclusive.  (rk_mpp_session_abort_jobs() marks
		 * jobs done before draining the IRQ, but it empties
		 * session->active_jobs in the same critical section, so a
		 * poller reaches the -EIO path below rather than reaping a
		 * truncated stream.)  Sampling after the pop instead would let
		 * the IRQ push the remaining slices and complete the job inside
		 * the window, and the stale empty result would end the stream
		 * with undelivered slices still queued -- userspace never sees
		 * the last flag, keeps polling, and consumes the next job's
		 * slices as this frame's.
		 */
		done_before_pop = rk_mpp_job_is_done(job);

		/*
		 * The final record and the completion go to the caller in one
		 * call: success with bit 31 set means the job was reaped and
		 * its readback copied.  A blocking caller gets that by waiting
		 * below.  A non-blocking caller with a result buffer cannot
		 * wait, and the final record is queued before the job is
		 * marked done, so until then leave that record in the fifo
		 * rather than copy it out and fail the completion poll with
		 * -EAGAIN.  Discarding callers have no record to lose.
		 */
		hold_last = copy_slices && !done_before_pop &&
			    (flags & MPP_FLAGS_POLL_NON_BLOCK);

		ret = rk_mpp_job_take_rkvenc_slice(job, &slice_info, hold_last);
		if (!ret) {
			bool last = slice_info & RK_MPP_RKVENC_SLICE_LAST;

			progressed = true;

			if (copy_slices && cfg.count_ret < cfg.count_max) {
				ret = rk_mpp_poll_irq_put_slice(req,
							       cfg.count_ret,
							       slice_info);
				if (ret) {
					rk_mpp_job_put(job);
					return ret;
				}
				cfg.count_ret++;
			}

			rk_mpp_job_put(job);

			if (last)
				return rk_mpp_poll_irq_finish(session, flags,
							      progressed,
							      copy_slices &&
							      cfg.count_ret > 0);
			if (copy_slices && cfg.count_ret >= cfg.count_max)
				return 0;
			continue;
		}

		if (ret == -ENODATA || (ret == -EAGAIN && done_before_pop)) {
			rk_mpp_job_put(job);
			return rk_mpp_poll_irq_finish(session, flags,
						      progressed,
						      copy_slices &&
						      cfg.count_ret > 0);
		}

		rk_mpp_job_put(job);

		/*
		 * Blocking callers keep waiting with their collected records
		 * intact -- those were already written to the caller's buffer
		 * and cfg survives the sleep -- so only the non-blocking return
		 * has to carry them out.
		 */
		if (flags & MPP_FLAGS_POLL_NON_BLOCK)
			return (copy_slices && cfg.count_ret > 0) ? 0 : -EAGAIN;

		ret = wait_event_interruptible(session->wait,
					       atomic64_read(&session->poll_seq) !=
					       seq);
		if (ret)
			return rk_mpp_poll_interrupt_result(ret, progressed);
	}
}
