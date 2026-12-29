// SPDX-License-Identifier: GPL-2.0-only
/*
 * The event ring and the counters.
 *
 * Locking: debug_lock (raw, innermost) protects the ring; counters are atomic.
 * Does not: change driver state.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_run.h"

#define RK_MPP_DEBUG_TRACE_LIFECYCLE	BIT(0)
#define RK_MPP_DEBUG_TRACE_IRQ		BIT(1)
#define RK_MPP_DEBUG_TRACE_ERROR		BIT(2)

const char *rk_mpp_debug_event_name(enum rk_mpp_debug_event_type type)
{
	switch (type) {
	case RK_MPP_DEBUG_REQUEST_FAIL:
		return "request-fail";
	case RK_MPP_DEBUG_SELECT_FAIL:
		return "select-fail";
	case RK_MPP_DEBUG_TRANSLATE_FAIL:
		return "translate-fail";
	case RK_MPP_DEBUG_RCB_FAIL:
		return "rcb-fail";
	case RK_MPP_DEBUG_SUBMIT_FAIL:
		return "submit-fail";
	case RK_MPP_DEBUG_POLL_FAIL:
		return "poll-fail";
	case RK_MPP_DEBUG_QUEUED:
		return "queued";
	case RK_MPP_DEBUG_DISPATCH:
		return "dispatch";
	case RK_MPP_DEBUG_STARTED:
		return "started";
	case RK_MPP_DEBUG_IRQ:
		return "irq";
	case RK_MPP_DEBUG_DONE:
		return "done";
	case RK_MPP_DEBUG_TIMEOUT:
		return "timeout";
	case RK_MPP_DEBUG_IOMMU_FAULT:
		return "iommu-fault";
	case RK_MPP_DEBUG_ABORT:
		return "abort";
	case RK_MPP_DEBUG_SPURIOUS_IRQ:
		return "spurious-irq";
	default:
		return "unknown";
	}
}

static u32 rk_mpp_debug_event_trace_bit(enum rk_mpp_debug_event_type type)
{
	switch (type) {
	case RK_MPP_DEBUG_QUEUED:
	case RK_MPP_DEBUG_DISPATCH:
	case RK_MPP_DEBUG_STARTED:
	case RK_MPP_DEBUG_DONE:
		return RK_MPP_DEBUG_TRACE_LIFECYCLE;
	case RK_MPP_DEBUG_IRQ:
	case RK_MPP_DEBUG_SPURIOUS_IRQ:
		/*
		 * A spurious interrupt is interrupt activity, not a job error.
		 * Tracing interrupts without it hides the pathology the IRQ
		 * trace bit exists to find.
		 */
		return RK_MPP_DEBUG_TRACE_IRQ;
	default:
		return RK_MPP_DEBUG_TRACE_ERROR;
	}
}

VISIBLE_IF_KUNIT void rk_mpp_debug_ring_push(struct rk_mpp_service *srv,
					     struct rk_mpp_debug_event *event)
{
	unsigned long flags;

	if (WARN_ON_ONCE(!srv->debug_events))
		return;

	raw_spin_lock_irqsave(&srv->debug_lock, flags);
	event->seq = ++srv->debug_event_next_seq;
	srv->debug_events[srv->debug_event_head] = *event;
	srv->debug_event_head = (srv->debug_event_head + 1) %
				RK_MPP_DEBUG_EVENT_COUNT;
	if (srv->debug_event_count < RK_MPP_DEBUG_EVENT_COUNT)
		srv->debug_event_count++;
	raw_spin_unlock_irqrestore(&srv->debug_lock, flags);
}

void
rk_mpp_debug_record_values(struct rk_mpp_service *srv, struct rk_mpp_hw *hw,
			   enum rk_mpp_debug_event_type type,
			   u32 session_id, u32 job_id, u32 client_type,
			   int result, u32 irq_status, u64 data)
{
	struct rk_mpp_debug_event event = {
		.timestamp_ns = ktime_get_mono_fast_ns(),
		.data = data,
		.session_id = session_id,
		.job_id = job_id,
		.client_type = client_type,
		.irq_status = irq_status,
		.core_id = hw ? hw->core_id : -1,
		.result = result,
		.type = type,
	};

	if (!srv || !READ_ONCE(srv->debug_ready))
		return;

	if (hw) {
		/*
		 * A debug event must not fault on a core that is still being
		 * set up: it may have no match data, no device, or a device
		 * whose name is not set yet.
		 */
		const char *name = hw->dev ? dev_name(hw->dev) : NULL;

		strscpy(event.hw_name, hw->match && hw->match->name ?
			hw->match->name : "none", sizeof(event.hw_name));
		strscpy(event.dev_name, name ?: "none",
			sizeof(event.dev_name));
	} else {
		strscpy(event.hw_name, "none", sizeof(event.hw_name));
		strscpy(event.dev_name, "none", sizeof(event.dev_name));
	}

	rk_mpp_debug_ring_push(srv, &event);

	if (READ_ONCE(srv->debug_trace_mask) &
	    rk_mpp_debug_event_trace_bit(type))
		pr_info("event=%s dev=%s hw=%s core=%d session=%u job=%u client=%u result=%d irq=%#x data=%#llx\n",
			rk_mpp_debug_event_name(type), event.dev_name,
			event.hw_name, event.core_id, event.session_id,
			event.job_id, event.client_type, event.result,
			event.irq_status, event.data);
}

void rk_mpp_debug_record_job(struct rk_mpp_job *job,
			     enum rk_mpp_debug_event_type type,
			     int result, u32 irq_status, u64 data)
{
	struct rk_mpp_session *session;

	if (!job || !job->session)
		return;
	session = job->session;
	/* A completion elsewhere may drop the job's core; it needs this lock. */
	mutex_lock(&session->lock);
	rk_mpp_debug_record_values(session->srv,
				   job->current_activation->selected_hw, type,
				   session->id, job->id, job->client_type,
				   result, irq_status, data);
	mutex_unlock(&session->lock);
}

void rk_mpp_debug_record_active(struct rk_mpp_hw *hw,
				enum rk_mpp_debug_event_type type,
				int result, u32 irq_status, u64 data)
{
	struct rk_mpp_job *job;
	unsigned long flags;
	u32 session_id = 0;
	u32 job_id = 0;
	u32 client_type = RK_MPP_DEVICE_BUTT;

	spin_lock_irqsave(&hw->lock, flags);
	job = rk_mpp_hw_active_job_locked(hw);
	if (job) {
		session_id = job->session->id;
		job_id = job->id;
		client_type = job->client_type;
	}
	spin_unlock_irqrestore(&hw->lock, flags);

	rk_mpp_debug_record_values(hw->srv, hw, type, session_id, job_id,
				   client_type, result, irq_status, data);
}

static int rk_mpp_debug_client_index(enum rk_mpp_device_type type)
{
	switch (type) {
	case RK_MPP_DEVICE_AV1DEC:
		return RK_MPP_DEBUG_CLIENT_AV1;
	case RK_MPP_DEVICE_RKVDEC:
		return RK_MPP_DEBUG_CLIENT_RKVDEC;
	case RK_MPP_DEVICE_RKVENC:
		return RK_MPP_DEBUG_CLIENT_RKVENC;
	default:
		return -EINVAL;
	}
}

VISIBLE_IF_KUNIT int rk_mpp_core_counter_index(const struct rk_mpp_hw *hw)
{
	if (!hw || !hw->match)
		return -EINVAL;
	if (rk_mpp_debug_client_index(hw->match->type) < 0)
		return -EINVAL;
	if (hw->core_id < 0 || hw->core_id >= RK_MPP_CORE_COUNTER_COUNT)
		return -EINVAL;

	return hw->core_id;
}

void
rk_mpp_count_core(atomic_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
				   [RK_MPP_CORE_COUNTER_COUNT],
		  const struct rk_mpp_hw *hw)
{
	int client = hw && hw->match ?
		     rk_mpp_debug_client_index(hw->match->type) : -EINVAL;
	int index = rk_mpp_core_counter_index(hw);

	if (client < 0 || index < 0)
		return;

	atomic_inc(&counters[client][index]);
}

void rk_mpp_atomic64_max(atomic64_t *counter, u64 value)
{
	s64 old = atomic64_read(counter);

	while ((u64)old < value) {
		s64 prev = atomic64_cmpxchg(counter, old, value);

		if (prev == old)
			break;
		old = prev;
	}
}

VISIBLE_IF_KUNIT void
rk_mpp_count_core_ns(atomic64_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
					[RK_MPP_CORE_COUNTER_COUNT],
		     const struct rk_mpp_hw *hw, u64 value, bool max)
{
	int client = hw && hw->match ?
		     rk_mpp_debug_client_index(hw->match->type) : -EINVAL;
	int index = rk_mpp_core_counter_index(hw);
	atomic64_t *counter;

	if (client < 0 || index < 0)
		return;

	counter = &counters[client][index];

	if (max)
		rk_mpp_atomic64_max(counter, value);
	else
		atomic64_add(value, counter);
}

void rk_mpp_job_note_hw_done(struct rk_mpp_job *job)
{
	u64 elapsed;
	u64 start = rk_mpp_job_resources(job)->hw_start_ns;

	if (!start)
		return;

	elapsed = ktime_get_ns() - start;
	rk_mpp_job_resources(job)->hw_elapsed_ns += elapsed;
	rk_mpp_job_resources(job)->hw_start_ns = 0;
	rk_mpp_count_core_ns(job->session->srv->counters.hw_total_core_ns,
			     job->current_activation->selected_hw,
			     elapsed, false);
	rk_mpp_count_core_ns(job->session->srv->counters.hw_max_core_ns,
			     job->current_activation->selected_hw,
			     elapsed, true);
}

void rk_mpp_job_record_hw_stats(struct rk_mpp_job *job)
{
	u64 elapsed = rk_mpp_job_resources(job)->hw_elapsed_ns;

	if (!elapsed)
		return;

	atomic64_add(elapsed, &job->session->srv->counters.hw_total_ns);
	rk_mpp_atomic64_max(&job->session->srv->counters.hw_max_ns, elapsed);
	rk_mpp_job_resources(job)->hw_elapsed_ns = 0;
}

void rk_mpp_count_scheduled_core(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;

	atomic_inc(&srv->counters.scheduled_job_count);
	rk_mpp_count_core(srv->counters.scheduled_core_count, job->current_activation->selected_hw);
}

void rk_mpp_count_dispatched_core(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;

	atomic_inc(&srv->counters.dispatched_job_count);
	rk_mpp_count_core(srv->counters.dispatched_core_count, job->current_activation->selected_hw);
}

void rk_mpp_count_started_core(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;

	rk_mpp_job_note_hw_done(job);
	rk_mpp_job_resources(job)->hw_start_ns = ktime_get_ns();
	atomic_inc(&srv->counters.started_job_count);
	rk_mpp_count_core(srv->counters.started_core_count, job->current_activation->selected_hw);
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_STARTED, 0, 0,
				job->reg_image.reg_words);
}
