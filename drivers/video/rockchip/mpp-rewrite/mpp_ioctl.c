// SPDX-License-Identifier: GPL-2.0-only
/*
 * The ioctl entry points: reading messages from userspace, checking and running one
 * command at a time, and collecting a batch of jobs.
 *
 * Locking: takes session->lock for short sections; holds no lock while copying.
 * Does not: wait for results (mpp_poll.c) or choose a core (mpp_topology.c).
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_drv.h"
#include "mpp_image.h"
#include "mpp_import.h"
#include "mpp_ioctl.h"
#include "mpp_job.h"
#include "mpp_poll.h"
#include "mpp_run.h"
#include "mpp_sched.h"
#include "mpp_session.h"
#include "mpp_topology.h"

#define RK_MPP_MAX_BATCH_REQS		RK_MPP_MAX_BATCH_WAIT_MSGS
#define RK_MPP_TRANSPORT_FLAGS		(MPP_FLAGS_MULTI_MSG | \
					 MPP_FLAGS_LAST_MSG)

#define RK_MPP_JOB_FLAGS		(MPP_FLAGS_REG_FD_NO_TRANS | \
					 MPP_FLAGS_SCL_FD_NO_TRANS | \
					 MPP_FLAGS_REG_OFFSET_ALONE)

#define RK_MPP_KNOWN_FLAGS		(RK_MPP_TRANSPORT_FLAGS | \
					 RK_MPP_JOB_FLAGS | \
					 MPP_FLAGS_POLL_NON_BLOCK | \
					 MPP_FLAGS_SECURE_MODE)

#define RK_MPP_ENC_INFO_BUTT		RK_MPP_CODEC_INFO_MAX
#define RK_MPP_CODEC_INFO_FLAG_NULL	0
#define RK_MPP_MSG_V1_ABI_SIZE			24
#define RK_MPP_MSG_V1_DATA_PTR_ABI_OFFSET	16
#define RK_MPP_BAT_MSG_ABI_SIZE		16
#define RK_MPP_BAT_MSG_RET_ABI_OFFSET		12

static_assert(sizeof(struct rk_mpp_msg_v1) == RK_MPP_MSG_V1_ABI_SIZE);

static_assert(offsetof(struct rk_mpp_msg_v1, data_ptr) ==
	      RK_MPP_MSG_V1_DATA_PTR_ABI_OFFSET);

static_assert(sizeof(struct mpp_bat_msg) == RK_MPP_BAT_MSG_ABI_SIZE);

static_assert(offsetof(struct mpp_bat_msg, ret) ==
	      RK_MPP_BAT_MSG_RET_ABI_OFFSET);

static_assert(_IOC_TYPE(MPP_IOC_CFG_V1) == MPP_IOC_MAGIC);

static_assert(_IOC_NR(MPP_IOC_CFG_V1) == 1);

static_assert(_IOC_DIR(MPP_IOC_CFG_V1) == _IOC_WRITE);

static_assert(_IOC_SIZE(MPP_IOC_CFG_V1) == sizeof(unsigned int));

VISIBLE_IF_KUNIT int rk_mpp_check_cmd_v1(__u32 cmd)
{
	bool found;

	found = cmd < MPP_CMD_QUERY_BUTT;
	found = (cmd >= MPP_CMD_INIT_BASE && cmd < MPP_CMD_INIT_BUTT) ? true : found;
	found = (cmd >= MPP_CMD_SEND_BASE && cmd < MPP_CMD_SEND_BUTT) ? true : found;
	found = (cmd >= MPP_CMD_POLL_BASE && cmd < MPP_CMD_POLL_BUTT) ? true : found;
	found = (cmd >= MPP_CMD_CONTROL_BASE && cmd < MPP_CMD_CONTROL_BUTT) ? true : found;

	return found ? 0 : -EINVAL;
}

VISIBLE_IF_KUNIT int rk_mpp_check_msg_flags(__u32 cmd, __u32 flags)
{
	__u32 allowed = RK_MPP_TRANSPORT_FLAGS;

	if (flags & ~RK_MPP_KNOWN_FLAGS)
		return -EINVAL;
	if (flags & MPP_FLAGS_SECURE_MODE)
		return -EOPNOTSUPP;

	if ((cmd >= MPP_CMD_SEND_BASE && cmd < MPP_CMD_SEND_BUTT &&
	     cmd != MPP_CMD_SET_SESSION_FD) ||
	    (cmd >= MPP_CMD_POLL_BASE && cmd < MPP_CMD_POLL_BUTT))
		allowed |= RK_MPP_JOB_FLAGS;
	if (cmd >= MPP_CMD_POLL_BASE && cmd < MPP_CMD_POLL_BUTT)
		allowed |= MPP_FLAGS_POLL_NON_BLOCK;

	return flags & ~allowed ? -EINVAL : 0;
}

static bool rk_mpp_cmd_is_poll(__u32 cmd)
{
	return cmd == MPP_CMD_POLL_HW_FINISH || cmd == MPP_CMD_POLL_HW_IRQ;
}

VISIBLE_IF_KUNIT int rk_mpp_job_check_poll_request(const struct rk_mpp_job *job,
						   __u32 cmd)
{
	if (rk_mpp_cmd_is_poll(cmd) && job->poll_cnt)
		return -EINVAL;

	return 0;
}

int rk_mpp_poll_interrupt_result(int ret, bool progressed)
{
	if (ret == -ERESTARTSYS && progressed)
		return -EINTR;

	return ret;
}

VISIBLE_IF_KUNIT __u32 rk_mpp_get_cmd_butt(__u32 cmd)
{
	switch (cmd) {
	case MPP_CMD_QUERY_BASE:
		return MPP_CMD_QUERY_BUTT;
	case MPP_CMD_INIT_BASE:
		return MPP_CMD_INIT_BUTT;
	case MPP_CMD_SEND_BASE:
		return MPP_CMD_SEND_BUTT;
	case MPP_CMD_POLL_BASE:
		return MPP_CMD_POLL_BUTT;
	case MPP_CMD_CONTROL_BASE:
		return MPP_CMD_CONTROL_BUTT;
	default:
		return 0;
	}
}

VISIBLE_IF_KUNIT void rk_mpp_msg_v1_to_request(const struct rk_mpp_msg_v1 *msg,
					       struct rk_mpp_request *req)
{
	req->cmd = msg->cmd;
	req->flags = msg->flags;
	req->size = msg->size;
	req->offset = msg->offset;
	req->data = (void __user *)(uintptr_t)msg->data_ptr;
}

static int rk_mpp_copy_in_discard(struct rk_mpp_request *req)
{
	u8 stack_buf[128];
	void *buf = stack_buf;
	int ret = 0;

	if (!req->size)
		return 0;
	if (req->size > PAGE_SIZE)
		return -ENOMEM;
	if (req->size > sizeof(stack_buf)) {
		buf = kmalloc(req->size, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
	}

	if (copy_from_user(buf, req->data, req->size))
		ret = -EINVAL;

	if (buf != stack_buf)
		kfree(buf);

	return ret;
}

static u32 rk_mpp_session_codec_info_limit(const struct rk_mpp_session *session)
{
	switch (session->client_type) {
	case RK_MPP_DEVICE_RKVDEC:
		return RK_MPP_DEC_INFO_BUTT;
	case RK_MPP_DEVICE_RKVENC:
		return RK_MPP_ENC_INFO_BUTT;
	default:
		return RK_MPP_CODEC_INFO_MAX;
	}
}

VISIBLE_IF_KUNIT int rk_mpp_store_codec_info(struct rk_mpp_session *session,
					     const struct rk_mpp_request *req)
{
	struct rk_mpp_codec_info_elem elems[RK_MPP_CODEC_INFO_MAX] = {};
	u32 limit = rk_mpp_session_codec_info_limit(session);
	u32 count;
	u32 i;

	if (!req->size)
		return 0;
	if (!req->data)
		return -EINVAL;

	count = req->size / sizeof(elems[0]);
	if (count > ARRAY_SIZE(elems))
		count = ARRAY_SIZE(elems);
	if (count > limit)
		count = limit;
	if (!count)
		return 0;

	if (copy_from_user(elems, req->data, count * sizeof(elems[0])))
		return -EINVAL;

	mutex_lock(&session->lock);
	for (i = 0; i < count; i++) {
		u32 type = elems[i].type;
		u32 flag = elems[i].flag;

		if (type > 0 && type < limit &&
		    flag > RK_MPP_CODEC_INFO_FLAG_NULL &&
		    flag < RK_MPP_CODEC_INFO_FLAG_BUTT)
			session->codec_info[type] = elems[i].data;
	}
	mutex_unlock(&session->lock);

	return 0;
}

VISIBLE_IF_KUNIT bool rk_mpp_cmd_copies_payload(u32 cmd)
{
	switch (cmd) {
	case MPP_CMD_SET_REG_WRITE:
	case MPP_CMD_SET_REG_ADDR_OFFSET:
	case MPP_CMD_SET_RCB_INFO:
		return true;
	default:
		return false;
	}
}

VISIBLE_IF_KUNIT void rk_mpp_batch_release_jobs(struct rk_mpp_batch_state *batch)
{
	struct rk_mpp_job *job, *tmp;

	list_for_each_entry_safe(job, tmp, &batch->jobs, link) {
		list_del(&job->link);
		rk_mpp_job_put(job);
	}
	batch->cur_job = NULL;
}

static void rk_mpp_batch_cancel_session_jobs(struct rk_mpp_batch_state *batch,
					     struct rk_mpp_session *session)
{
	struct rk_mpp_job *job, *tmp;

	if (!batch)
		return;

	list_for_each_entry_safe(job, tmp, &batch->jobs, link) {
		if (job->session != session)
			continue;
		if (batch->cur_job == job)
			batch->cur_job = NULL;
		list_del_init(&job->link);
		rk_mpp_job_put(job);
	}
}

VISIBLE_IF_KUNIT struct rk_mpp_job *
rk_mpp_batch_get_job(struct rk_mpp_batch_state *batch,
		     struct rk_mpp_session *session)
{
	struct rk_mpp_job *job = batch->cur_job;

	if (job && job->session == session)
		return job;

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return ERR_PTR(-ENOMEM);

	rk_mpp_job_init(job, session);
	mutex_lock(&session->lock);
	job->session_seq = session->state_seq;
	job->client_type = session->client_type;
	job->session_initialized = session->initialized;
	job->trans_count = session->trans_count;
	memcpy(job->trans_table, session->trans_table,
	       job->trans_count * sizeof(job->trans_table[0]));
	job->reg_image.rcb_count = session->rcb_count;
	memcpy(job->reg_image.rcb_descs, session->rcb_descs,
	       job->reg_image.rcb_count * sizeof(job->reg_image.rcb_descs[0]));
	memcpy(job->codec_info, session->codec_info,
	       sizeof(job->codec_info));
	mutex_unlock(&session->lock);
	rk_mpp_session_get(session);
	list_add_tail(&job->link, &batch->jobs);
	batch->cur_job = job;

	return job;
}

static int rk_mpp_job_add_request(struct rk_mpp_session *session,
				  struct rk_mpp_request *req,
				  struct rk_mpp_batch_state *batch)
{
	struct rk_mpp_job_req *job_req;
	struct rk_mpp_job *job;
	bool copy_payload;
	int ret;

	job = rk_mpp_batch_get_job(batch, session);
	if (IS_ERR(job))
		return PTR_ERR(job);

	/*
	 * These reject malformed userspace requests, so they record the same
	 * request-fail event as a materialize failure below rather than
	 * failing silently.
	 */
	if (job->req_cnt >= RK_MPP_MAX_MSG_NUM)
		ret = -EINVAL;
	else if (rk_mpp_job_check_poll_request(job, req->cmd))
		ret = -EINVAL;
	else if (req->size > RK_MPP_MAX_JOB_PAYLOAD)
		ret = -ENOMEM;
	else if (req->size && !req->data)
		ret = -EINVAL;
	else
		ret = 0;
	if (ret) {
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_REQUEST_FAIL, ret,
					0, req->cmd);
		return ret;
	}

	copy_payload = rk_mpp_cmd_copies_payload(req->cmd);
	if (req->size && !copy_payload && !access_ok(req->data, req->size)) {
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_REQUEST_FAIL, -EFAULT,
					0, req->cmd);
		return -EFAULT;
	}

	job_req = &job->reqs[job->req_cnt];
	job_req->req = *req;
	if (copy_payload && req->size) {
		job_req->payload = memdup_user(req->data, req->size);
		if (IS_ERR(job_req->payload)) {
			void *payload = job_req->payload;

			job_req->payload = NULL;
			memset(job_req, 0, sizeof(*job_req));
			rk_mpp_debug_record_job(job, RK_MPP_DEBUG_REQUEST_FAIL,
						PTR_ERR(payload), 0, req->cmd);
			return PTR_ERR(payload);
		}
	}

	ret = rk_mpp_job_materialize_request(job, job_req);
	if (ret) {
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_REQUEST_FAIL, ret,
					0, req->cmd);
		kfree(job_req->payload);
		memset(job_req, 0, sizeof(*job_req));
		return ret;
	}

	job->req_cnt++;
	job->flags |= req->flags;

	switch (req->cmd) {
	case MPP_CMD_SET_REG_WRITE:
	case MPP_CMD_SET_REG_READ:
	case MPP_CMD_SET_REG_ADDR_OFFSET:
	case MPP_CMD_SET_RCB_INFO:
		job->set_cnt++;
		break;
	case MPP_CMD_POLL_HW_FINISH:
	case MPP_CMD_POLL_HW_IRQ:
		job->poll_cnt++;
		job->poll_irq = req->cmd == MPP_CMD_POLL_HW_IRQ;
		job->poll_req = *req;
		break;
	default:
		break;
	}

	return 0;
}

static int rk_mpp_job_session_status(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	int ret = 0;

	if (!job->session_initialized)
		return -EINVAL;

	mutex_lock(&session->lock);
	if (job->session_seq != session->state_seq)
		ret = -ECANCELED;
	mutex_unlock(&session->lock);

	return ret;
}

/*
 * Turn one collected job into queued hardware work.  A failure is recorded
 * with the detail that tells its causes apart, and leaves the job holding no
 * core.
 */
static int rk_mpp_batch_submit_job(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	int ret;

	ret = rk_mpp_job_session_status(job);
	if (ret) {
		/* The epoch ties the refusal to the reset that superseded it. */
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_SUBMIT_FAIL, ret, 0,
					job->session_seq);
		goto refused;
	}

	ret = rk_mpp_job_select_hw(job);
	if (ret) {
		/*
		 * Explicit-IOVA and ordinary selection both fail with -ENODEV;
		 * the flags separate them.
		 */
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_SELECT_FAIL, ret, 0,
					job->flags);
		goto refused;
	}

	ret = rk_mpp_job_translate_reg_image(job);
	if (ret) {
		/* No register index means the whole image was refused. */
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_TRANSLATE_FAIL, ret,
					0,
					(u32)job->reg_image.fail_index);
		goto release_hw;
	}
	rk_mpp_job_sync_rkvenc_inputs(job);

	ret = rk_mpp_job_submit(job);
	if (ret) {
		if (ret == -EOPNOTSUPP)
			atomic_inc(&srv->counters.unsupported_count);
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_SUBMIT_FAIL, ret, 0,
					job->req_cnt);
		goto release_hw;
	}

	return 0;

release_hw:
	WARN_ON_ONCE(!rk_mpp_activation_release_selected_hw(job->current_activation));
refused:
	/*
	 * One count per job refused during assembly, before any hardware work.
	 * A conformance run can gate on this without parsing the event ring.
	 */
	atomic_inc(&srv->counters.rejected_job_count);
	return ret;
}

static int rk_mpp_batch_poll_job(struct rk_mpp_job *job)
{
	int ret;

	ret = rk_mpp_job_session_status(job);
	if (!ret)
		ret = job->poll_irq ?
			rk_mpp_session_poll_irq(job->session, &job->poll_req,
						job->flags) :
			rk_mpp_session_poll_job(job->session, job->flags);
	if (ret && ret != -EAGAIN && ret != -ERESTARTSYS)
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_POLL_FAIL, ret, 0,
					job->poll_req.cmd);

	return ret;
}

/*
 * Submit every job of the batch, then collect every completion it asked for,
 * and report the first error.  One refused job does not end the batch: the
 * jobs around it may belong to other sessions, and a submitted job whose poll
 * is skipped leaves its completion at the head of its session, where the next
 * poll takes it for a later frame's.
 */
VISIBLE_IF_KUNIT int rk_mpp_execute_jobs(struct rk_mpp_batch_state *batch)
{
	bool progressed = batch->restart_unsafe;
	struct rk_mpp_job *job;
	int first_error = 0;
	int ret;

	list_for_each_entry(job, &batch->jobs, link) {
		if (!job->set_cnt)
			continue;
		ret = rk_mpp_batch_submit_job(job);
		if (!ret)
			progressed = true;
		else if (!first_error)
			first_error = ret;
		/* A refused job has no completion of its own to wait for. */
		if (ret)
			job->poll_cnt = 0;
	}

	list_for_each_entry(job, &batch->jobs, link) {
		if (!job->poll_cnt)
			continue;
		ret = rk_mpp_batch_poll_job(job);
		if (!ret)
			progressed = true;
		else if (!first_error)
			first_error = ret;
		if (ret == -ERESTARTSYS || ret == -EINTR)
			break;
	}

	/*
	 * -ERESTARTSYS restarts the whole ioctl, which would submit every job
	 * of this batch a second time: the frame is encoded twice into the same
	 * buffer and the duplicate is never reaped, offsetting the session's
	 * completion stream for good.  A successful poll cannot be repeated
	 * either, because it consumed its completion or slice record.  Restart
	 * only while the ioctl has had no effect.
	 */
	return rk_mpp_poll_interrupt_result(first_error, progressed);
}

static bool rk_mpp_session_initialized(struct rk_mpp_session *session)
{
	bool initialized;

	mutex_lock(&session->lock);
	initialized = session->initialized;
	mutex_unlock(&session->lock);

	return initialized;
}

/*
 * Commands that act while the batch is still being collected and do something
 * else when they run again: TRANS_FD_TO_IOVA replaces the caller's fds with
 * IOVAs, a repeated RELEASE_FD finds nothing to release, and a repeated reset
 * aborts work queued since the first one.
 */
VISIBLE_IF_KUNIT bool rk_mpp_cmd_restart_unsafe(u32 cmd)
{
	return cmd == MPP_CMD_TRANS_FD_TO_IOVA || cmd == MPP_CMD_RELEASE_FD ||
	       cmd == MPP_CMD_RESET_SESSION;
}

VISIBLE_IF_KUNIT int rk_mpp_process_request(struct rk_mpp_session *session,
					    struct rk_mpp_request *req,
					    struct rk_mpp_batch_state *batch)
{
	u32 value;
	int ret;

	switch (req->cmd) {
	case MPP_CMD_QUERY_HW_SUPPORT:
		value = rk_mpp_get_hw_support(session->srv);
		if (put_user(value, (u32 __user *)req->data))
			return -EFAULT;
		return 0;
	case MPP_CMD_QUERY_HW_ID:
		mutex_lock(&session->lock);
		if (session->initialized) {
			value = session->client_type;
			mutex_unlock(&session->lock);
		} else {
			mutex_unlock(&session->lock);
			if (get_user(value, (u32 __user *)req->data))
				return -EFAULT;
		}
		if (value >= RK_MPP_DEVICE_BUTT ||
		    !(rk_mpp_get_hw_support(session->srv) & BIT(value)))
			return -EINVAL;
		value = rk_mpp_get_hw_id(session->srv, value);
		if (put_user(value, (u32 __user *)req->data))
			return -EFAULT;
		return 0;
	case MPP_CMD_QUERY_CMD_SUPPORT:
		if (get_user(value, (u32 __user *)req->data))
			return -EINVAL;
		value = rk_mpp_get_cmd_butt(value);
		if (put_user(value, (u32 __user *)req->data))
			return -EFAULT;
		return 0;
	case MPP_CMD_INIT_CLIENT_TYPE:
		if (get_user(value, (u32 __user *)req->data))
			return -EFAULT;
		if (value >= RK_MPP_DEVICE_BUTT ||
		    !(rk_mpp_get_hw_support(session->srv) & BIT(value)))
			return -EINVAL;
		mutex_lock(&session->lock);
		if (session->initialized && session->client_type != value) {
			mutex_unlock(&session->lock);
			return -EBUSY;
		}
		session->client_type = value;
		session->initialized = true;
		mutex_unlock(&session->lock);
		if (batch)
			batch->cur_job = NULL;
		return 0;
	case MPP_CMD_INIT_DRIVER_DATA:
		if (!rk_mpp_session_initialized(session))
			return -EINVAL;
		if (get_user(value, (u32 __user *)req->data))
			return -EFAULT;
		return 0;
	case MPP_CMD_INIT_TRANS_TABLE: {
		u16 trans_table[RK_MPP_MAX_REG_TRANS_NUM] = {};

		if (req->size > sizeof(trans_table))
			return -ENOMEM;
		if (req->size % sizeof(trans_table[0]))
			return -EINVAL;
		if (req->size && copy_from_user(trans_table, req->data, req->size))
			return -EINVAL;

		mutex_lock(&session->lock);
		memcpy(session->trans_table, trans_table,
		       sizeof(session->trans_table));
		session->trans_count = req->size / sizeof(trans_table[0]);
		mutex_unlock(&session->lock);
		if (batch)
			batch->cur_job = NULL;
		return 0;
	}
	case MPP_CMD_SET_REG_WRITE:
	case MPP_CMD_SET_REG_READ:
	case MPP_CMD_SET_REG_ADDR_OFFSET:
	case MPP_CMD_SET_RCB_INFO:
	case MPP_CMD_POLL_HW_FINISH:
	case MPP_CMD_POLL_HW_IRQ:
		return rk_mpp_job_add_request(session, req, batch);
	case MPP_CMD_RESET_SESSION:
		if (!rk_mpp_session_initialized(session))
			return -EINVAL;
		rk_mpp_batch_cancel_session_jobs(batch, session);
		rk_mpp_session_abort_jobs(session, RK_MPP_END_SESSION_RESET);
		rk_mpp_session_release_imports(session);
		return 0;
	case MPP_CMD_TRANS_FD_TO_IOVA:
		return rk_mpp_trans_fd_to_iova(session, req);
	case MPP_CMD_RELEASE_FD:
		return rk_mpp_release_fds(session, req);
	case MPP_CMD_SEND_CODEC_INFO:
		if (!rk_mpp_session_initialized(session))
			return -EINVAL;
		ret = rk_mpp_store_codec_info(session, req);
		if (!ret && batch)
			batch->cur_job = NULL;
		return ret;
	case MPP_CMD_SET_ERR_REF_HACK:
		if (!rk_mpp_session_initialized(session))
			return -EINVAL;
		return rk_mpp_copy_in_discard(req);
	default:
		return -EINVAL;
	}
}

static bool
rk_mpp_batch_server_wait_set_valid(const struct rk_mpp_msg_v1 *msg,
				   u32 msg_idx,
				   struct mpp_bat_msg __user *status_base)
{
	unsigned long expected;

	if (msg_idx % 2)
		return false;
	if (msg->cmd != MPP_CMD_SET_SESSION_FD ||
	    msg->flags != MPP_FLAGS_MULTI_MSG ||
	    msg->offset || msg->size != sizeof(struct mpp_bat_msg))
		return false;

	expected = (unsigned long)status_base;
	expected += (msg_idx / 2) * sizeof(struct mpp_bat_msg);

	return msg->data_ptr == expected;
}

static bool rk_mpp_batch_server_wait_poll_valid(const struct rk_mpp_msg_v1 *msg,
						u32 msg_idx)
{
	u32 flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG |
		    MPP_FLAGS_POLL_NON_BLOCK;

	if (!(msg_idx % 2))
		return false;

	return msg->cmd == MPP_CMD_POLL_HW_FINISH &&
	       msg->flags == flags && !msg->offset &&
	       !msg->size && !msg->data_ptr;
}

VISIBLE_IF_KUNIT bool
rk_mpp_is_batch_server_wait_ioctl(void __user *msg_base,
				  const struct rk_mpp_msg_v1 *first)
{
	struct mpp_bat_msg __user *status_base;
	unsigned long base = (unsigned long)msg_base;
	unsigned long data = (unsigned long)(uintptr_t)first->data_ptr;
	unsigned long span;
	u32 limit;
	u32 i;

	if (first->cmd != MPP_CMD_SET_SESSION_FD ||
	    first->flags != MPP_FLAGS_MULTI_MSG ||
	    first->offset || first->size != sizeof(struct mpp_bat_msg))
		return false;
	if (data <= base)
		return false;

	span = data - base;
	if (span % sizeof(struct rk_mpp_msg_v1))
		return false;

	limit = span / sizeof(struct rk_mpp_msg_v1);
	if (limit < 2 || limit > RK_MPP_MAX_BATCH_WAIT_MSGS || limit % 2)
		return false;

	status_base = (struct mpp_bat_msg __user *)(uintptr_t)first->data_ptr;
	for (i = 0; i < limit; i++) {
		struct rk_mpp_msg_v1 msg;

		if (i) {
			void __user *src;

			src = (u8 __user *)msg_base +
			      i * sizeof(struct rk_mpp_msg_v1);
			if (copy_from_user(&msg, src, sizeof(msg)))
				return false;
		} else {
			msg = *first;
		}

		if (i % 2) {
			if (!rk_mpp_batch_server_wait_poll_valid(&msg, i))
				return false;
		} else {
			if (!rk_mpp_batch_server_wait_set_valid(&msg, i,
								status_base))
				return false;
		}
	}

	return true;
}

VISIBLE_IF_KUNIT int rk_mpp_switch_session(struct rk_mpp_session **session,
					   struct fd *held_fd,
					   const struct rk_mpp_msg_v1 *msg,
					   bool *skip_group)
{
	struct mpp_bat_msg bat_msg;
	struct mpp_bat_msg __user *ubatch;
	struct fd f;
	int ret = 0;

	ubatch = (struct mpp_bat_msg __user *)(uintptr_t)msg->data_ptr;
	if (copy_from_user(&bat_msg, ubatch, sizeof(bat_msg)))
		return -EFAULT;

	*skip_group = false;

	if (bat_msg.flag & MPP_BAT_MSG_DONE) {
		*skip_group = true;
		return 0;
	}

	f = fdget(bat_msg.fd);
	if (!fd_file(f)) {
		ret = -EBADF;
		if (copy_to_user(&ubatch->ret, &ret, sizeof(ubatch->ret)))
			pr_debug("failed to write bad-fd result\n");
		*skip_group = true;
		return 0;
	}

	if (fd_file(f)->f_op != &rk_mpp_fops || !fd_file(f)->private_data) {
		fdput(f);
		return -EINVAL;
	}

	if (fd_file(*held_fd))
		fdput(*held_fd);
	*held_fd = f;
	*session = fd_file(f)->private_data;

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_collect_msgs(struct rk_mpp_session *session,
					 unsigned int cmd, void __user *arg)
{
	struct rk_mpp_batch_state batch;
	struct fd held_fd = {};
	u32 msg_count = 0;
	int ret = 0;

	if (cmd != MPP_IOC_CFG_V1)
		return -EINVAL;

	memset(&batch, 0, sizeof(batch));
	INIT_LIST_HEAD(&batch.jobs);

	for (;;) {
		struct rk_mpp_msg_v1 msg;
		struct rk_mpp_request req;
		void __user *msg_user = arg;
		bool last;

		if (msg_count >= RK_MPP_MAX_BATCH_MSGS) {
			ret = -EINVAL;
			break;
		}
		msg_count++;

		if (copy_from_user(&msg, arg, sizeof(msg))) {
			ret = -EFAULT;
			break;
		}
		arg += sizeof(msg);

		if (rk_mpp_check_cmd_v1(msg.cmd)) {
			ret = -EFAULT;
			break;
		}
		ret = rk_mpp_check_msg_flags(msg.cmd, msg.flags);
		if (ret)
			break;

		last = !(msg.flags & MPP_FLAGS_MULTI_MSG) ||
		       (msg.flags & MPP_FLAGS_LAST_MSG);

		if (msg.cmd == MPP_CMD_SET_SESSION_FD) {
			if (rk_mpp_is_batch_server_wait_ioctl(msg_user, &msg)) {
				ret = -EOPNOTSUPP;
				break;
			}
			ret = rk_mpp_switch_session(&session, &held_fd, &msg,
						    &batch.skip_group);
			batch.cur_job = NULL;
			if (ret)
				break;
			if (last)
				break;
			continue;
		}

		if (batch.skip_group) {
			if (last)
				break;
			continue;
		}

		if (batch.req_cnt >= RK_MPP_MAX_BATCH_REQS) {
			ret = -EINVAL;
			break;
		}
		batch.req_cnt++;

		rk_mpp_msg_v1_to_request(&msg, &req);

		ret = rk_mpp_process_request(session, &req, &batch);
		if (ret)
			break;
		if (rk_mpp_cmd_restart_unsafe(req.cmd))
			batch.restart_unsafe = true;
		if (last)
			break;
	}

	if (!ret)
		ret = rk_mpp_execute_jobs(&batch);

	rk_mpp_batch_release_jobs(&batch);

	if (fd_file(held_fd))
		fdput(held_fd);

	return ret;
}

long rk_mpp_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct rk_mpp_session *session = filp->private_data;

	if (!session)
		return -EINVAL;

	atomic_inc(&session->srv->counters.ioctl_count);

	return rk_mpp_collect_msgs(session, cmd, (void __user *)arg);
}
