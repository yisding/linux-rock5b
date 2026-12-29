// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_poll.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_poll.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_session.h"

static void rk_mpp_poll_irq_check_size_kunit(struct kunit *test)
{
	u32 base = sizeof(struct rk_mpp_rkvenc_poll_slice_cfg);

	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(1, base + 4), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(8, base + 32), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(1, base + 8), 0);

	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(0, base), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(-1, base), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(1, base - 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(1, base), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(S32_MAX, base),
			-EINVAL);
}

static void rk_mpp_session_poll_nonblock_pending_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.active_job_count = 1,
	};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_POLL_HW_IRQ,
	};
	struct rk_mpp_job *job;
	u32 value;

	rk_mpp_session_init(&session, NULL);

	job = rk_mpp_kunit_alloc_job(test, &session, NULL);

	job->state = RK_MPP_JOB_ACTIVE;
	job->result = -EINPROGRESS;
	list_add_tail(&job->session_link, &session.active_jobs);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_job(&session,
						MPP_FLAGS_POLL_NON_BLOCK),
			-EAGAIN);
	KUNIT_EXPECT_FALSE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 1U);
	KUNIT_EXPECT_EQ(test, job->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_ACTIVE);
	KUNIT_EXPECT_EQ(test, job->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	/* Empty-buffer nonblocking slice poll deliberately drains and discards. */
	job->rkvenc2.slice_mode = true;
	rk_mpp_job_push_rkvenc_slice(job, 0x1234);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_irq(&session, &req,
						MPP_FLAGS_POLL_NON_BLOCK),
			-EAGAIN);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_take_rkvenc_slice(job, &value, false),
			-EAGAIN);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	list_del_init(&job->session_link);
}

struct rk_mpp_kunit_poll_slice_buf {
	struct rk_mpp_rkvenc_poll_slice_cfg cfg;
	u32 slice_info[4];
};

static void rk_mpp_session_poll_irq_nonblock_last_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.active_job_count = 1,
	};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_POLL_HW_IRQ,
		.size = sizeof(struct rk_mpp_kunit_poll_slice_buf),
	};
	struct rk_mpp_kunit_poll_slice_buf *buf;
	struct rk_mpp_job *job;

	rk_mpp_session_init(&session, NULL);

	buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	buf->cfg.count_max = ARRAY_SIZE(buf->slice_info);
	req.data = rk_mpp_kunit_user_payload(test, buf, sizeof(*buf));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	job = rk_mpp_kunit_alloc_job(test, &session, NULL);

	job->state = RK_MPP_JOB_ACTIVE;
	job->result = -EINPROGRESS;
	job->rkvenc2.slice_mode = true;
	refcount_set(&job->refs, 2);
	list_add_tail(&job->session_link, &session.active_jobs);

	/*
	 * The final record is queued before the job completes.  A buffered
	 * nonblocking poll returns what precedes it and leaves it queued...
	 */
	rk_mpp_job_push_rkvenc_slice(job, 0x100);
	rk_mpp_job_push_rkvenc_slice(job, RK_MPP_RKVENC_SLICE_LAST | 0x200);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_irq(&session, &req,
						MPP_FLAGS_POLL_NON_BLOCK), 0);
	KUNIT_ASSERT_EQ(test, copy_from_user(buf, req.data, sizeof(*buf)),
			0UL);
	KUNIT_EXPECT_EQ(test, buf->cfg.count_ret, 1);
	KUNIT_EXPECT_EQ(test, buf->slice_info[0], 0x100U);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_ready(job));

	/* ...and -EAGAIN means that nothing at all was handed over. */
	memset(buf, 0, sizeof(*buf));
	buf->cfg.count_max = ARRAY_SIZE(buf->slice_info);
	KUNIT_ASSERT_EQ(test, copy_to_user(req.data, buf, sizeof(*buf)), 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_irq(&session, &req,
						MPP_FLAGS_POLL_NON_BLOCK),
			-EAGAIN);
	KUNIT_ASSERT_EQ(test, copy_from_user(buf, req.data, sizeof(*buf)),
			0UL);
	KUNIT_EXPECT_EQ(test, buf->cfg.count_ret, 0);
	KUNIT_EXPECT_EQ(test, buf->slice_info[0], 0U);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_ready(job));
	KUNIT_EXPECT_FALSE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);

	/* The final record arrives with the completion it announces. */
	job->state = RK_MPP_JOB_DONE;
	job->result = 0;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_irq(&session, &req,
						MPP_FLAGS_POLL_NON_BLOCK), 0);
	KUNIT_ASSERT_EQ(test, copy_from_user(buf, req.data, sizeof(*buf)),
			0UL);
	KUNIT_EXPECT_EQ(test, buf->cfg.count_ret, 1);
	KUNIT_EXPECT_EQ(test, buf->slice_info[0],
			RK_MPP_RKVENC_SLICE_LAST | 0x200);
	KUNIT_EXPECT_TRUE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
}

/* Poll with a buffer for @count_max records while a signal is pending. */
static int rk_mpp_kunit_poll_interrupted(struct kunit *test,
					 struct rk_mpp_session *session,
					 struct rk_mpp_request *req,
					 s32 count_max)
{
	struct rk_mpp_rkvenc_poll_slice_cfg cfg = { .count_max = count_max };
	int ret;

	req->size = count_max ? sizeof(cfg) + count_max * sizeof(u32) : 0;
	KUNIT_ASSERT_EQ(test, copy_to_user(req->data, &cfg, sizeof(cfg)), 0UL);
	set_thread_flag(TIF_SIGPENDING);
	ret = rk_mpp_session_poll_irq(session, req, 0);
	clear_thread_flag(TIF_SIGPENDING);

	return ret;
}

/*
 * A signal restarts a poll only as long as that loses nothing: a record that
 * was handed over, or thrown away, does not come a second time.
 */
static void rk_mpp_session_poll_irq_interrupted_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.active_job_count = 1,
	};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_POLL_HW_IRQ,
	};
	struct rk_mpp_kunit_poll_slice_buf buf = {};
	struct rk_mpp_job *job;

	rk_mpp_session_init(&session, NULL);
	req.data = rk_mpp_kunit_user_payload(test, &buf, sizeof(buf));
	KUNIT_ASSERT_NOT_NULL(test, req.data);
	job = rk_mpp_kunit_alloc_job(test, &session, NULL);
	job->state = RK_MPP_JOB_ACTIVE;
	job->rkvenc2.slice_mode = true;
	list_add_tail(&job->session_link, &session.active_jobs);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_poll_interrupted(test, &session, &req, 4),
			-ERESTARTSYS);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_poll_interrupted(test, &session, &req, 0),
			-ERESTARTSYS);

	rk_mpp_job_push_rkvenc_slice(job, 0x100);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_poll_interrupted(test, &session, &req, 4),
			-EINTR);
	KUNIT_ASSERT_EQ(test, copy_from_user(&buf, req.data, sizeof(buf)), 0UL);
	KUNIT_EXPECT_EQ(test, buf.cfg.count_ret, 1);
	KUNIT_EXPECT_EQ(test, buf.slice_info[0], 0x100U);

	rk_mpp_job_push_rkvenc_slice(job, 0x200);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_poll_interrupted(test, &session, &req, 0),
			-EINTR);

	/* The last record is out, and the wait is for the completion. */
	rk_mpp_job_push_rkvenc_slice(job, RK_MPP_RKVENC_SLICE_LAST | 0x300);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_poll_interrupted(test, &session, &req, 4),
			-EINTR);

	list_del_init(&job->session_link);
}

/* The buffer ends the poll, or else the end of the frame does. */
static void rk_mpp_session_poll_irq_ends_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.active_job_count = 1,
	};
	struct rk_mpp_kunit_poll_slice_buf buf = { .cfg.count_max = 2 };
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_POLL_HW_IRQ,
		.size = sizeof(buf),
	};
	struct rk_mpp_job *job;

	rk_mpp_session_init(&session, NULL);
	req.data = rk_mpp_kunit_user_payload(test, &buf, sizeof(buf));
	KUNIT_ASSERT_NOT_NULL(test, req.data);
	job = rk_mpp_kunit_alloc_job(test, &session, NULL);
	job->state = RK_MPP_JOB_ACTIVE;
	job->rkvenc2.slice_mode = true;
	refcount_set(&job->refs, 2);
	list_add_tail(&job->session_link, &session.active_jobs);
	rk_mpp_job_push_rkvenc_slice(job, 0x100);
	rk_mpp_job_push_rkvenc_slice(job, 0x200);
	rk_mpp_job_push_rkvenc_slice(job, 0x300);

	KUNIT_EXPECT_EQ(test, rk_mpp_session_poll_irq(&session, &req, 0), 0);
	KUNIT_ASSERT_EQ(test, copy_from_user(&buf, req.data, sizeof(buf)), 0UL);
	KUNIT_EXPECT_EQ(test, buf.cfg.count_ret, 2);
	KUNIT_EXPECT_EQ(test, buf.slice_info[1], 0x200U);
	KUNIT_EXPECT_EQ(test, buf.slice_info[2], 0U);
	KUNIT_EXPECT_FALSE(test, list_empty(&session.active_jobs));

	/* The core was stopped before the last record. */
	job->state = RK_MPP_JOB_DONE;
	job->result = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_irq(&session, &req,
						MPP_FLAGS_POLL_NON_BLOCK),
			-ETIMEDOUT);
	KUNIT_ASSERT_EQ(test, copy_from_user(&buf, req.data, sizeof(buf)), 0UL);
	KUNIT_EXPECT_EQ(test, buf.cfg.count_ret, 1);
	KUNIT_EXPECT_EQ(test, buf.slice_info[0], 0x300U);
	KUNIT_EXPECT_TRUE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
}

/* A frame that ends @delay_ns after somebody has a look at its job. */
struct rk_mpp_kunit_ending_frame {
	struct rk_mpp_job *job;
	u32 delay_ns;
	struct completion ready;
};

static int rk_mpp_kunit_end_frame(void *data)
{
	struct rk_mpp_kunit_ending_frame *frame = data;
	struct rk_mpp_job *job = frame->job;

	complete(&frame->ready);
	while (refcount_read(&job->refs) == 2 && !kthread_should_stop())
		cpu_relax();
	ndelay(frame->delay_ns);
	mutex_lock(&job->session->lock);
	rk_mpp_job_push_rkvenc_slice(job, RK_MPP_RKVENC_SLICE_LAST | 0x100);
	job->state = RK_MPP_JOB_DONE;
	mutex_unlock(&job->session->lock);
	while (!kthread_should_stop())
		schedule_timeout_interruptible(1);

	return 0;
}

/*
 * The last record and the completion can arrive between any two steps of a
 * poll.  It returns both or neither.
 */
static void rk_mpp_session_poll_irq_race_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_kunit_poll_slice_buf buf;
	struct rk_mpp_kunit_ending_frame frame;
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_POLL_HW_IRQ,
		.size = sizeof(buf),
	};
	struct task_struct *task;
	struct rk_mpp_job *job;
	u32 round;
	int ret;

	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs");

	rk_mpp_session_init(&session, NULL);
	memset(&buf, 0, sizeof(buf));
	req.data = rk_mpp_kunit_user_payload(test, &buf, sizeof(buf));
	KUNIT_ASSERT_NOT_NULL(test, req.data);
	job = rk_mpp_kunit_alloc_job(test, &session, NULL);
	job->rkvenc2.slice_mode = true;
	frame.job = job;

	for (round = 0; round < 300; round++) {
		buf = (struct rk_mpp_kunit_poll_slice_buf) { .cfg.count_max = 4 };
		KUNIT_ASSERT_EQ(test, copy_to_user(req.data, &buf, sizeof(buf)),
				0UL);
		job->state = RK_MPP_JOB_ACTIVE;
		job->rkvenc2.slice_done = false;
		refcount_set(&job->refs, 2);
		list_add_tail(&job->session_link, &session.active_jobs);

		frame.delay_ns = 10 * round;
		init_completion(&frame.ready);
		task = kthread_run(rk_mpp_kunit_end_frame, &frame,
				   "mpp-end-frame");
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
		wait_for_completion(&frame.ready);
		ret = rk_mpp_session_poll_irq(&session, &req,
					      MPP_FLAGS_POLL_NON_BLOCK);
		kthread_stop(task);
		if (ret == -EAGAIN)
			ret = rk_mpp_session_poll_irq(&session, &req,
						      MPP_FLAGS_POLL_NON_BLOCK);

		KUNIT_ASSERT_EQ(test, ret, 0);
		KUNIT_ASSERT_TRUE(test, list_empty(&session.active_jobs));
		KUNIT_ASSERT_EQ(test, copy_from_user(&buf, req.data, sizeof(buf)),
				0UL);
		KUNIT_ASSERT_EQ(test, buf.cfg.count_ret, 1);
		KUNIT_ASSERT_EQ(test, buf.slice_info[0],
				RK_MPP_RKVENC_SLICE_LAST | 0x100);
	}
}

static void rk_mpp_session_poll_irq_nonslice_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.active_job_count = 1,
	};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_POLL_HW_IRQ,
		.size = 1,
	};
	struct rk_mpp_job *job;
	u8 payload = 0;

	rk_mpp_session_init(&session, NULL);
	req.data = rk_mpp_kunit_user_payload(test, &payload, sizeof(payload));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	job = rk_mpp_kunit_alloc_job(test, &session, NULL);

	job->state = RK_MPP_JOB_DONE;
	job->result = 0;
	refcount_set(&job->refs, 2);
	list_add_tail(&job->session_link, &session.active_jobs);

	/* A non-slice job must not interpret the slice-result payload. */
	KUNIT_EXPECT_EQ(test, rk_mpp_session_poll_irq(&session, &req, 0), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, rk_mpp_session_poll_irq(&session, &req, 0),
			-EIO);
}

static struct kunit_case rk_mpp_poll_test_cases[] = {
	KUNIT_CASE(rk_mpp_poll_irq_check_size_kunit),
	KUNIT_CASE(rk_mpp_session_poll_nonblock_pending_kunit),
	KUNIT_CASE(rk_mpp_session_poll_irq_nonblock_last_kunit),
	KUNIT_CASE(rk_mpp_session_poll_irq_interrupted_kunit),
	KUNIT_CASE(rk_mpp_session_poll_irq_ends_kunit),
	KUNIT_CASE(rk_mpp_session_poll_irq_race_kunit),
	KUNIT_CASE(rk_mpp_session_poll_irq_nonslice_kunit),
	{}
};

static struct kunit_suite rk_mpp_poll_test_suite = {
	.name = "rk_mpp_rewrite_poll",
	.test_cases = rk_mpp_poll_test_cases,
};

kunit_test_suite(rk_mpp_poll_test_suite);
