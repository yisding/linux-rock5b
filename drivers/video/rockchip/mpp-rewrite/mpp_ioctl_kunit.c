// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_ioctl.c. */

#include <linux/anon_inodes.h>

#include "mpp.h"
#include "mpp_drv.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_ioctl.h"
#include "mpp_run.h"
#include "mpp_session.h"

static void rk_mpp_kunit_batch_release(void *data)
{
	rk_mpp_batch_release_jobs(data);
}

static struct rk_mpp_batch_state *rk_mpp_kunit_alloc_batch(struct kunit *test)
{
	struct rk_mpp_batch_state *batch;

	batch = kunit_kzalloc(test, sizeof(*batch), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, batch);
	INIT_LIST_HEAD(&batch->jobs);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  rk_mpp_kunit_batch_release,
						  batch), 0);

	return batch;
}

static void rk_mpp_check_cmd_v1_kunit(struct kunit *test)
{
	static const struct {
		u32 base;
		u32 butt;
	} groups[] = {
		{ MPP_CMD_QUERY_BASE, MPP_CMD_QUERY_BUTT },
		{ MPP_CMD_INIT_BASE, MPP_CMD_INIT_BUTT },
		{ MPP_CMD_SEND_BASE, MPP_CMD_SEND_BUTT },
		{ MPP_CMD_POLL_BASE, MPP_CMD_POLL_BUTT },
		{ MPP_CMD_CONTROL_BASE, MPP_CMD_CONTROL_BUTT },
	};
	u32 cmd;
	u32 i;

	/* Every number of every group is in the table, and no other. */
	for (i = 0; i < ARRAY_SIZE(groups); i++) {
		for (cmd = groups[i].base; cmd < groups[i].butt; cmd++) {
			const struct rk_mpp_command *command =
				rk_mpp_find_command(cmd);

			KUNIT_ASSERT_NOT_NULL_MSG(test, command, "%#x", cmd);
			KUNIT_EXPECT_EQ(test, command->cmd, cmd);
			KUNIT_EXPECT_EQ(test, !command->run,
					cmd == MPP_CMD_SET_SESSION_FD);
		}
		KUNIT_EXPECT_NULL(test, rk_mpp_find_command(groups[i].butt));
	}
	KUNIT_EXPECT_NULL(test, rk_mpp_find_command(U32_MAX));
}

static int rk_mpp_kunit_check_flags(u32 cmd, u32 flags)
{
	return rk_mpp_check_msg_flags(rk_mpp_find_command(cmd), flags);
}

static void rk_mpp_check_msg_flags_kunit(struct kunit *test)
{
	u32 job_flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_REG_FD_NO_TRANS |
			MPP_FLAGS_SCL_FD_NO_TRANS |
			MPP_FLAGS_REG_OFFSET_ALONE;
	u32 poll_flags = job_flags | MPP_FLAGS_LAST_MSG |
			 MPP_FLAGS_POLL_NON_BLOCK;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_check_flags(MPP_CMD_QUERY_HW_SUPPORT,
						 MPP_FLAGS_LAST_MSG), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_check_flags(MPP_CMD_SET_REG_WRITE,
						 job_flags), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_check_flags(MPP_CMD_POLL_HW_FINISH,
						 poll_flags), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_check_flags(MPP_CMD_QUERY_HW_SUPPORT,
						 MPP_FLAGS_REG_FD_NO_TRANS),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_check_flags(MPP_CMD_SET_REG_WRITE,
						 MPP_FLAGS_POLL_NON_BLOCK),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_check_flags(MPP_CMD_SET_REG_WRITE,
						 MPP_FLAGS_SECURE_MODE),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_check_flags(MPP_CMD_SET_REG_WRITE, BIT(31)),
			-EINVAL);
}

static void rk_mpp_get_cmd_butt_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, (__u32)MPP_CMD_QUERY_BASE,
			(__u32)MPP_CMD_QUERY_HW_SUPPORT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_QUERY_BASE),
			(__u32)MPP_CMD_QUERY_BUTT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_INIT_BASE),
			(__u32)MPP_CMD_INIT_BUTT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_SEND_BASE),
			(__u32)MPP_CMD_SEND_BUTT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_POLL_BASE),
			(__u32)MPP_CMD_POLL_BUTT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_CONTROL_BASE),
			(__u32)MPP_CMD_CONTROL_BUTT);
}

static void rk_mpp_msg_v1_to_request_kunit(struct kunit *test)
{
	struct rk_mpp_msg_v1 msg = {
		.cmd = MPP_CMD_SET_REG_WRITE,
		.flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG,
		.size = 128,
		.offset = 64,
		.data_ptr = 0x12345000,
	};
	struct rk_mpp_request req = {};

	rk_mpp_msg_v1_to_request(&msg, &req);

	KUNIT_EXPECT_EQ(test, req.cmd, msg.cmd);
	KUNIT_EXPECT_EQ(test, req.flags, msg.flags);
	KUNIT_EXPECT_EQ(test, req.size, msg.size);
	KUNIT_EXPECT_EQ(test, req.offset, msg.offset);
	KUNIT_EXPECT_EQ(test, (uintptr_t)req.data, (uintptr_t)msg.data_ptr);
}

static void rk_mpp_cmd_copies_payload_kunit(struct kunit *test)
{
	static const u32 copied[] = {
		MPP_CMD_SET_REG_WRITE, MPP_CMD_SET_REG_ADDR_OFFSET,
		MPP_CMD_SET_RCB_INFO,
	};
	static const u32 not_copied[] = {
		MPP_CMD_SET_REG_READ, MPP_CMD_POLL_HW_FINISH,
		MPP_CMD_TRANS_FD_TO_IOVA,
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(copied); i++)
		KUNIT_EXPECT_TRUE(test,
				  rk_mpp_find_command(copied[i])->copies_payload);
	for (i = 0; i < ARRAY_SIZE(not_copied); i++)
		KUNIT_EXPECT_FALSE(test,
				   rk_mpp_find_command(not_copied[i])->copies_payload);
}

static void rk_mpp_set_err_ref_hack_kunit(struct kunit *test)
{
	u8 heap_payload[129] = {};
	u32 stack_payload = 1;
	struct rk_mpp_batch_state batch = {};
	struct rk_mpp_session session = {};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_SET_ERR_REF_HACK,
		.size = sizeof(stack_payload),
	};

	rk_mpp_session_init(&session, NULL);
	req.data = rk_mpp_kunit_user_payload(test, &stack_payload,
					     sizeof(stack_payload));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch),
			-EINVAL);

	session.initialized = true;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch), 0);

	req.size = 0;
	req.data = NULL;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch), 0);

	req.size = sizeof(heap_payload);
	req.data = rk_mpp_kunit_user_payload(test, heap_payload,
					     sizeof(heap_payload));
	KUNIT_ASSERT_NOT_NULL(test, req.data);
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch), 0);

	req.size = PAGE_SIZE + 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch),
			-ENOMEM);

	req.size = sizeof(stack_payload);
	req.data = (void __user *)ULONG_MAX;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch),
			-EINVAL);
}

static void rk_mpp_store_codec_info_kunit(struct kunit *test)
{
	struct rk_mpp_codec_info_elem elems[] = {
		{
			.type = RK_MPP_DEC_INFO_WIDTH,
			.flag = 1,
			.data = 1920,
		}, {
			.type = 0,
			.flag = 1,
			.data = 111,
		}, {
			.type = RK_MPP_DEC_INFO_HEIGHT,
			.flag = 2,
			.data = 1080,
		}, {
			.type = RK_MPP_DEC_INFO_BITDEPTH,
			.flag = RK_MPP_CODEC_INFO_FLAG_BUTT,
			.data = 12,
		}, {
			.type = RK_MPP_DEC_INFO_BUTT,
			.flag = 1,
			.data = 4096,
		}, {
			.type = RK_MPP_DEC_INFO_BITDEPTH,
			.flag = 1,
			.data = 10,
		},
	};
	u8 payload[sizeof(elems) + 3] = {};
	struct rk_mpp_batch_state batch = {};
	struct rk_mpp_session session = {};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_SEND_CODEC_INFO,
		.size = sizeof(payload),
	};

	rk_mpp_session_init(&session, NULL);
	session.client_type = RK_MPP_DEVICE_RKVDEC;
	session.initialized = true;
	memcpy(payload, elems, sizeof(elems));
	req.data = rk_mpp_kunit_user_payload(test, payload, sizeof(payload));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch), 0);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_WIDTH], 1920ULL);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_HEIGHT], 1080ULL);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_BITDEPTH], 10ULL);
	KUNIT_EXPECT_EQ(test, session.codec_info[0], 0ULL);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_BUTT], 0ULL);
}

static void rk_mpp_init_trans_table_kunit(struct kunit *test)
{
	u16 entries[] = { 7, 1024, U16_MAX };
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.trans_count = 9,
	};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_INIT_TRANS_TABLE,
		.size = sizeof(entries),
	};
	struct rk_mpp_batch_state batch = {
		.cur_job = (struct rk_mpp_job *)0x1,
	};
	int ret;

	srv = rk_mpp_kunit_alloc_service(test);
	memset(session.trans_table, 0xa5, sizeof(session.trans_table));
	rk_mpp_session_init(&session, srv);
	req.data = rk_mpp_kunit_user_payload(test, entries, sizeof(entries));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	ret = rk_mpp_process_request(&session, &req, &batch);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, batch.cur_job, NULL);
	KUNIT_EXPECT_EQ(test, session.trans_count, (u32)ARRAY_SIZE(entries));
	KUNIT_EXPECT_EQ(test, session.trans_table[0], entries[0]);
	KUNIT_EXPECT_EQ(test, session.trans_table[1], entries[1]);
	KUNIT_EXPECT_EQ(test, session.trans_table[2], entries[2]);

	req.size = sizeof(session.trans_table) + 1;
	session.trans_count = 3;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch),
			-ENOMEM);
	KUNIT_EXPECT_EQ(test, session.trans_count, 3U);

	req.size = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, session.trans_count, 3U);

	req.size = sizeof(u16);
	req.data = (void __user *)TASK_SIZE;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, session.trans_count, 3U);

	req.size = 0;
	req.data = NULL;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch), 0);
	KUNIT_EXPECT_EQ(test, session.trans_count, 0U);
}

static void rk_mpp_poll_request_limit_kunit(struct kunit *test)
{
	static const struct {
		u32 cmd;
		int ret;
		u32 size;
	} steps[] = {
		/* A size without data behind it. */
		{ MPP_CMD_SET_REG_ADDR_OFFSET, -EINVAL, 8 },
		{ MPP_CMD_POLL_HW_FINISH, 0 },
		{ MPP_CMD_POLL_HW_FINISH, -EINVAL },
		{ MPP_CMD_POLL_HW_IRQ, -EINVAL },
		{ MPP_CMD_SET_REG_READ, 0 },
	};
	struct rk_mpp_session *session;
	struct rk_mpp_batch_state *batch;
	struct rk_mpp_job *job;
	u32 i;

	session = rk_mpp_kunit_alloc_session(test,
					     rk_mpp_kunit_alloc_service(test));
	batch = rk_mpp_kunit_alloc_batch(test);

	/* A job has one completion, so its batch can wait for it once. */
	for (i = 0; i < ARRAY_SIZE(steps); i++) {
		struct rk_mpp_request req = {
			.cmd = steps[i].cmd,
			.size = steps[i].size,
		};

		KUNIT_EXPECT_EQ(test,
				rk_mpp_process_request(session, &req, batch),
				steps[i].ret);
	}

	job = batch->cur_job;
	KUNIT_ASSERT_NOT_NULL(test, job);
	KUNIT_EXPECT_EQ(test, job->poll_cnt, 1U);
	KUNIT_EXPECT_EQ(test, job->set_cnt, 1U);
	KUNIT_EXPECT_EQ(test, job->req_cnt, 2U);
	KUNIT_EXPECT_FALSE(test, job->poll_irq);
	/* Each refusal left an event. */
	KUNIT_EXPECT_EQ(test, session->srv->debug_event_next_seq, 3ULL);
}

static void rk_mpp_poll_interrupt_result_kunit(struct kunit *test)
{
	static const u32 unsafe[] = {
		MPP_CMD_TRANS_FD_TO_IOVA, MPP_CMD_RELEASE_FD,
		MPP_CMD_RESET_SESSION,
	};
	u32 i;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_poll_interrupt_result(-ERESTARTSYS, false),
			-ERESTARTSYS);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_poll_interrupt_result(-ERESTARTSYS, true),
			-EINTR);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_interrupt_result(-EIO, true), -EIO);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_interrupt_result(0, true), 0);

	for (i = 0; i < ARRAY_SIZE(unsafe); i++)
		KUNIT_EXPECT_TRUE(test,
				  rk_mpp_find_command(unsafe[i])->restart_unsafe);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_find_command(MPP_CMD_POLL_HW_FINISH)->restart_unsafe);
}

/* What a command does to the batch around it, and what it needs before that. */
static void rk_mpp_command_effects_kunit(struct kunit *test)
{
	static const struct {
		u32 cmd;
		bool needs_client;
		bool ends_job;
		bool restart_unsafe;
	} cmds[] = {
		{ MPP_CMD_QUERY_HW_SUPPORT },
		{ MPP_CMD_INIT_DRIVER_DATA, .needs_client = true },
		{ MPP_CMD_INIT_TRANS_TABLE, .ends_job = true },
		{ MPP_CMD_RESET_SESSION, .needs_client = true,
		  .ends_job = true, .restart_unsafe = true },
		{ MPP_CMD_SEND_CODEC_INFO, .needs_client = true,
		  .ends_job = true },
		{ MPP_CMD_SET_ERR_REF_HACK, .needs_client = true },
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_job *cur_job = (struct rk_mpp_job *)0x1;
	struct rk_mpp_request req = { .size = sizeof(u64) };
	u64 payload = 0;
	u32 i;

	req.data = rk_mpp_kunit_user_payload(test, &payload, sizeof(payload));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	for (i = 0; i < ARRAY_SIZE(cmds); i++) {
		struct rk_mpp_session *session =
			rk_mpp_kunit_alloc_session(test, srv);
		struct rk_mpp_batch_state batch = {
			.jobs = LIST_HEAD_INIT(batch.jobs),
			.cur_job = cur_job,
		};

		req.cmd = cmds[i].cmd;
		if (cmds[i].needs_client) {
			KUNIT_EXPECT_EQ_MSG(test,
					    rk_mpp_process_request(session, &req,
								   &batch),
					    -EINVAL, "%#x", req.cmd);
			KUNIT_EXPECT_PTR_EQ(test, batch.cur_job, cur_job);
			KUNIT_EXPECT_FALSE(test, batch.restart_unsafe);
		}

		session->client_type = RK_MPP_DEVICE_RKVDEC;
		session->initialized = true;
		KUNIT_EXPECT_EQ_MSG(test,
				    rk_mpp_process_request(session, &req,
							   &batch),
				    0, "%#x", req.cmd);
		KUNIT_EXPECT_EQ_MSG(test, !batch.cur_job, cmds[i].ends_job,
				    "%#x", req.cmd);
		KUNIT_EXPECT_EQ_MSG(test, batch.restart_unsafe,
				    cmds[i].restart_unsafe, "%#x", req.cmd);
	}
}

/*
 * A refused job must leave the rest of its batch alone: the completion another
 * session is waiting for is still collected, and the refusal is what the ioctl
 * reports.
 */
static void rk_mpp_batch_refused_job_kunit(struct kunit *test)
{
	struct rk_mpp_batch_state batch = {};
	struct rk_mpp_session *sessions[2];
	struct rk_mpp_job *jobs[3];
	struct rk_mpp_service *srv;
	struct rk_mpp_job *refused, *poller, *finished;
	u32 i;

	srv = rk_mpp_kunit_alloc_service(test);
	for (i = 0; i < ARRAY_SIZE(sessions); i++) {
		sessions[i] = kunit_kzalloc(test, sizeof(*sessions[i]),
					    GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, sessions[i]);
		sessions[i]->srv = srv;
		mutex_init(&sessions[i]->lock);
		init_waitqueue_head(&sessions[i]->wait);
		INIT_LIST_HEAD(&sessions[i]->active_jobs);
	}
	for (i = 0; i < ARRAY_SIZE(jobs); i++) {
		jobs[i] = kunit_kzalloc(test, sizeof(*jobs[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, jobs[i]);
		jobs[i]->session = sessions[!!i];
		jobs[i]->session_initialized = true;
		refcount_set(&jobs[i]->refs, 2);
	}
	refused = jobs[0];
	poller = jobs[1];
	finished = jobs[2];

	/* A session reset overtook this one while it was being collected. */
	refused->set_cnt = 1;
	refused->poll_cnt = 1;
	sessions[0]->state_seq = 1;

	poller->poll_cnt = 1;
	finished->state = RK_MPP_JOB_DONE;
	list_add_tail(&finished->session_link, &sessions[1]->active_jobs);
	sessions[1]->active_job_count = 1;

	INIT_LIST_HEAD(&batch.jobs);
	list_add_tail(&refused->link, &batch.jobs);
	list_add_tail(&poller->link, &batch.jobs);

	KUNIT_EXPECT_EQ(test, rk_mpp_execute_jobs(&batch), -ECANCELED);
	KUNIT_EXPECT_TRUE(test, list_empty(&sessions[1]->active_jobs));
	KUNIT_EXPECT_EQ(test, sessions[1]->active_job_count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&finished->refs), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.rejected_job_count), 1);
}

static void rk_mpp_switch_session_status_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_batch_state batch = { .session = &session };
	struct mpp_bat_msg bat = {
		.fd = U32_MAX,
		.ret = 1234,
	};
	struct mpp_bat_msg out = {};
	struct rk_mpp_msg_v1 msg = {};
	void __user *user;
	unsigned long uncopied;

	user = rk_mpp_kunit_user_payload(test, &bat, sizeof(bat));
	KUNIT_ASSERT_NOT_NULL(test, user);
	msg.data_ptr = (uintptr_t)user;
	msg.size = sizeof(bat);

	KUNIT_EXPECT_EQ(test, rk_mpp_switch_session(&batch, &msg), 0);
	KUNIT_EXPECT_PTR_EQ(test, batch.session, &session);
	KUNIT_EXPECT_PTR_EQ(test, fd_file(batch.held_fd), NULL);
	KUNIT_EXPECT_TRUE(test, batch.skip_group);
	uncopied = copy_from_user(&out, user, sizeof(out));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, out.ret, -EBADF);
	KUNIT_EXPECT_EQ(test, out.fd, U32_MAX);
	KUNIT_EXPECT_EQ(test, out.flag, 0ULL);

	bat.flag = MPP_BAT_MSG_DONE;
	bat.fd = U32_MAX;
	bat.ret = 77;
	out = (struct mpp_bat_msg){};
	user = rk_mpp_kunit_user_payload(test, &bat, sizeof(bat));
	KUNIT_ASSERT_NOT_NULL(test, user);
	msg.data_ptr = (uintptr_t)user;
	batch.skip_group = false;

	KUNIT_EXPECT_EQ(test, rk_mpp_switch_session(&batch, &msg), 0);
	KUNIT_EXPECT_PTR_EQ(test, batch.session, &session);
	KUNIT_EXPECT_PTR_EQ(test, fd_file(batch.held_fd), NULL);
	KUNIT_EXPECT_TRUE(test, batch.skip_group);
	uncopied = copy_from_user(&out, user, sizeof(out));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, out.ret, 77);
	KUNIT_EXPECT_EQ(test, out.fd, U32_MAX);
	KUNIT_EXPECT_EQ(test, out.flag, (__u64)MPP_BAT_MSG_DONE);
}

static void rk_mpp_kunit_close_fd(void *data)
{
	close_fd((unsigned long)data);
}

/* Open the device of @srv.  The file may be released after the test. */
static int rk_mpp_kunit_open(struct kunit *test, struct rk_mpp_service *srv,
			     struct file **file)
{
	int fd;

	*file = anon_inode_getfile("kunit-mpp", &rk_mpp_fops, &srv->miscdev,
				   O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, *file);
	if (rk_mpp_open(file_inode(*file), *file)) {
		(*file)->private_data = NULL;
		fput(*file);
		KUNIT_FAIL_AND_ABORT(test, "no session");
	}
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		fput(*file);
		KUNIT_FAIL_AND_ABORT(test, "no file descriptor");
	}
	fd_install(fd, *file);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rk_mpp_kunit_close_fd,
						  (void *)(unsigned long)fd), 0);

	return fd;
}

/*
 * MPP_CMD_SET_SESSION_FD sends the messages behind it to another open file.  The
 * batch keeps that file open while it needs it, and no longer.
 */
static void rk_mpp_switch_session_files_kunit(struct kunit *test)
{
	struct {
		struct rk_mpp_msg_v1 msgs[9];
		struct mpp_bat_msg targets[4];
		u16 table[5];
	} user = {};
	/* The odd messages switch: to a file, another, none, and the first. */
	static const u8 target_of[] = { 0, 1, 2, 0 };
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_session *others[2];
	struct dma_buf *dmabuf = NULL;
	struct file *files[2];
	void __user *umsgs;
	uintptr_t base;
	long users;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(files); i++) {
		user.targets[i].fd = rk_mpp_kunit_open(test, srv, &files[i]);
		others[i] = files[i]->private_data;
	}
	user.targets[2].fd = U32_MAX;
	user.targets[3].fd = rk_mpp_kunit_dmabuf_fd(test, PAGE_SIZE, &dmabuf);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);
	users = file_count(dmabuf->file);

	umsgs = rk_mpp_kunit_user_payload(test, &user, sizeof(user));
	KUNIT_ASSERT_NOT_NULL(test, umsgs);
	base = (uintptr_t)umsgs;
	/* Message i sends a table of i / 2 + 1 registers, so it can be told. */
	for (i = 0; i < ARRAY_SIZE(user.msgs); i++) {
		struct rk_mpp_msg_v1 *msg = &user.msgs[i];

		msg->flags = MPP_FLAGS_MULTI_MSG;
		if (i % 2) {
			msg->cmd = MPP_CMD_SET_SESSION_FD;
			msg->size = sizeof(user.targets[0]);
			msg->data_ptr = base + offsetof(typeof(user), targets) +
					target_of[i / 2] * msg->size;
		} else {
			msg->cmd = MPP_CMD_INIT_TRANS_TABLE;
			msg->size = (i / 2 + 1) * sizeof(user.table[0]);
			msg->data_ptr = base + offsetof(typeof(user), table);
		}
	}
	user.msgs[8].flags |= MPP_FLAGS_LAST_MSG;
	KUNIT_ASSERT_EQ(test, copy_to_user(umsgs, &user, sizeof(user)), 0UL);

	KUNIT_EXPECT_EQ(test, rk_mpp_collect_msgs(session, umsgs), 0);
	KUNIT_EXPECT_EQ(test, session->trans_count, 1U);
	KUNIT_EXPECT_EQ(test, others[0]->trans_count, 5U);
	KUNIT_EXPECT_EQ(test, others[1]->trans_count, 3U);
	KUNIT_EXPECT_EQ(test, file_count(files[0]), 1);
	KUNIT_EXPECT_EQ(test, file_count(files[1]), 1);

	/* The second switch is to a file of another driver. */
	user.msgs[3].data_ptr = base + offsetof(typeof(user), targets[3]);
	KUNIT_ASSERT_EQ(test, copy_to_user(umsgs, &user, sizeof(user)), 0UL);
	KUNIT_EXPECT_EQ(test, rk_mpp_collect_msgs(session, umsgs), -EINVAL);
	KUNIT_EXPECT_EQ(test, others[0]->trans_count, 2U);
	KUNIT_EXPECT_EQ(test, file_count(files[0]), 1);
	KUNIT_EXPECT_EQ(test, file_count(dmabuf->file), users);
}

static void rk_mpp_batch_server_wait_detect_kunit(struct kunit *test)
{
	struct {
		struct rk_mpp_msg_v1 reqs[4];
		struct mpp_bat_msg bat[2];
	} layout = {};
	void __user *user;
	unsigned long uncopied;
	uintptr_t base;

	user = rk_mpp_kunit_user_payload(test, &layout, sizeof(layout));
	KUNIT_ASSERT_NOT_NULL(test, user);
	base = (uintptr_t)user;

	layout.reqs[0].cmd = MPP_CMD_SET_SESSION_FD;
	layout.reqs[0].flags = MPP_FLAGS_MULTI_MSG;
	layout.reqs[0].size = sizeof(struct mpp_bat_msg);
	layout.reqs[0].data_ptr = base + sizeof(layout.reqs);
	layout.reqs[1].cmd = MPP_CMD_POLL_HW_FINISH;
	layout.reqs[1].flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG |
				MPP_FLAGS_POLL_NON_BLOCK;
	layout.reqs[2].cmd = MPP_CMD_SET_SESSION_FD;
	layout.reqs[2].flags = MPP_FLAGS_MULTI_MSG;
	layout.reqs[2].size = sizeof(struct mpp_bat_msg);
	layout.reqs[2].data_ptr = base + sizeof(layout.reqs) +
				   sizeof(layout.bat[0]);
	layout.reqs[3].cmd = MPP_CMD_POLL_HW_FINISH;
	layout.reqs[3].flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG |
				MPP_FLAGS_POLL_NON_BLOCK;
	uncopied = copy_to_user(user, &layout, sizeof(layout));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_is_batch_server_wait_ioctl(user,
							    &layout.reqs[0]));

	layout.reqs[2] = (struct rk_mpp_msg_v1){};
	uncopied = copy_to_user(user, &layout, sizeof(layout));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_is_batch_server_wait_ioctl(user,
							     &layout.reqs[0]));

	layout.reqs[0].data_ptr = base +
		(RK_MPP_MAX_BATCH_WAIT_MSGS + 2) * sizeof(struct rk_mpp_msg_v1);
	uncopied = copy_to_user(user, &layout, sizeof(layout));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_is_batch_server_wait_ioctl(user,
							     &layout.reqs[0]));
}

static void rk_mpp_batch_server_wait_collect_reject_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {};
	struct {
		struct rk_mpp_msg_v1 reqs[2];
		struct mpp_bat_msg bat[1];
	} layout = {};
	struct mpp_bat_msg out = {};
	void __user *user;
	unsigned long uncopied;
	uintptr_t base;

	srv = rk_mpp_kunit_alloc_service(test);
	session.srv = srv;

	user = rk_mpp_kunit_user_payload(test, &layout, sizeof(layout));
	KUNIT_ASSERT_NOT_NULL(test, user);
	base = (uintptr_t)user;

	layout.reqs[0].cmd = MPP_CMD_SET_SESSION_FD;
	layout.reqs[0].flags = MPP_FLAGS_MULTI_MSG;
	layout.reqs[0].size = sizeof(struct mpp_bat_msg);
	layout.reqs[0].data_ptr = base + sizeof(layout.reqs);
	layout.reqs[1].cmd = MPP_CMD_POLL_HW_FINISH;
	layout.reqs[1].flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG |
				MPP_FLAGS_POLL_NON_BLOCK;
	layout.bat[0].fd = U32_MAX;
	layout.bat[0].ret = 123;
	uncopied = copy_to_user(user, &layout, sizeof(layout));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_EXPECT_EQ(test, rk_mpp_collect_msgs(&session, user),
			-EOPNOTSUPP);

	uncopied = copy_from_user(&out, (u8 __user *)user +
				  sizeof(layout.reqs), sizeof(out));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, out.ret, 123);
	KUNIT_EXPECT_EQ(test, out.fd, U32_MAX);
}

static void rk_mpp_collect_msg_limit_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {};
	struct {
		struct rk_mpp_msg_v1 reqs[RK_MPP_MAX_BATCH_MSGS + 1];
		struct mpp_bat_msg bat;
	} *layout;
	void __user *user;
	uintptr_t bat_user;
	u32 i;

	srv = rk_mpp_kunit_alloc_service(test);
	session.srv = srv;
	layout = kunit_kzalloc(test, sizeof(*layout), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, layout);
	layout->bat.flag = MPP_BAT_MSG_DONE;
	layout->bat.fd = U32_MAX;

	user = rk_mpp_kunit_user_payload(test, layout, sizeof(*layout));
	KUNIT_ASSERT_NOT_NULL(test, user);
	bat_user = (uintptr_t)((u8 __user *)user + offsetof(typeof(*layout), bat));
	for (i = 0; i < ARRAY_SIZE(layout->reqs); i++) {
		layout->reqs[i].cmd = MPP_CMD_SET_SESSION_FD;
		layout->reqs[i].flags = MPP_FLAGS_MULTI_MSG;
		layout->reqs[i].size = sizeof(layout->bat);
		layout->reqs[i].data_ptr = bat_user;
	}
	KUNIT_ASSERT_EQ(test, copy_to_user(user, layout, sizeof(*layout)), 0UL);

	KUNIT_EXPECT_EQ(test, rk_mpp_collect_msgs(&session, user),
			-EINVAL);

	/* One less is the most there can be. */
	layout->reqs[RK_MPP_MAX_BATCH_MSGS - 1].flags |= MPP_FLAGS_LAST_MSG;
	KUNIT_ASSERT_EQ(test, copy_to_user(user, layout, sizeof(*layout)), 0UL);
	KUNIT_EXPECT_EQ(test, rk_mpp_collect_msgs(&session, user), 0);
}

static void rk_mpp_batch_session_switch_split_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session0;
	struct rk_mpp_session *session1;
	struct rk_mpp_batch_state *batch;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job0_again;
	struct rk_mpp_job *job0_second;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *iter;

	/* Job release takes the lock of the service. */
	srv = rk_mpp_kunit_alloc_service(test);
	session0 = rk_mpp_kunit_alloc_session(test, srv);
	session1 = rk_mpp_kunit_alloc_session(test, srv);
	batch = rk_mpp_kunit_alloc_batch(test);

	job0 = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0));
	job0_again = rk_mpp_batch_get_job(batch, session0);
	KUNIT_EXPECT_PTR_EQ(test, job0_again, job0);
	KUNIT_EXPECT_TRUE(test, list_is_singular(&batch->jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 1);

	batch->cur_job = NULL;
	job1 = rk_mpp_batch_get_job(batch, session1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job1));
	KUNIT_EXPECT_PTR_NE(test, job1, job0);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 2);

	batch->cur_job = NULL;
	job0_second = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0_second));
	KUNIT_EXPECT_PTR_NE(test, job0_second, job0);
	KUNIT_EXPECT_PTR_NE(test, job0_second, job1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 2);

	iter = list_first_entry(&batch->jobs, struct rk_mpp_job, link);
	KUNIT_EXPECT_PTR_EQ(test, iter, job0);
	iter = list_next_entry(iter, link);
	KUNIT_EXPECT_PTR_EQ(test, iter, job1);
	iter = list_next_entry(iter, link);
	KUNIT_EXPECT_PTR_EQ(test, iter, job0_second);
	KUNIT_EXPECT_TRUE(test, list_is_last(&iter->link, &batch->jobs));

	kunit_release_action(test, rk_mpp_kunit_batch_release, batch);
	KUNIT_EXPECT_TRUE(test, list_empty(&batch->jobs));
	KUNIT_EXPECT_PTR_EQ(test, batch->cur_job, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 1);
}

static void rk_mpp_batch_session_snapshot_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_batch_state *batch;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;

	/* Job release takes the lock of the service. */
	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	batch = rk_mpp_kunit_alloc_batch(test);
	session->client_type = RK_MPP_DEVICE_RKVDEC;
	session->initialized = true;
	session->state_seq = 7;
	session->trans_count = 2;
	session->rcb_count = 1;
	session->trans_table[0] = 17;
	session->trans_table[1] = 29;
	session->rcb_descs[0].index = 4;
	session->rcb_descs[0].size = 0x100;
	session->codec_info[RK_MPP_DEC_INFO_WIDTH] = 1920;

	job0 = rk_mpp_batch_get_job(batch, session);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0));
	KUNIT_EXPECT_TRUE(test, job0->session_initialized);
	KUNIT_EXPECT_EQ(test, job0->session_seq, 7ULL);
	KUNIT_EXPECT_EQ(test, job0->client_type,
			(enum rk_mpp_device_type)RK_MPP_DEVICE_RKVDEC);
	KUNIT_EXPECT_EQ(test, job0->trans_count, 2U);
	KUNIT_EXPECT_EQ(test, job0->trans_table[0], (u16)17);
	KUNIT_EXPECT_EQ(test, job0->trans_table[1], (u16)29);
	KUNIT_EXPECT_EQ(test, job0->reg_image.rcb_count, 1U);
	KUNIT_EXPECT_EQ(test, job0->reg_image.rcb_descs[0].index, 4U);
	KUNIT_EXPECT_EQ(test,
			job0->codec_info[RK_MPP_DEC_INFO_WIDTH], 1920ULL);

	session->state_seq = 8;
	session->trans_table[0] = 31;
	session->codec_info[RK_MPP_DEC_INFO_WIDTH] = 3840;
	batch->cur_job = NULL;
	job1 = rk_mpp_batch_get_job(batch, session);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job1));
	KUNIT_EXPECT_EQ(test, job0->session_seq, 7ULL);
	KUNIT_EXPECT_EQ(test, job0->trans_table[0], (u16)17);
	KUNIT_EXPECT_EQ(test,
			job0->codec_info[RK_MPP_DEC_INFO_WIDTH], 1920ULL);
	KUNIT_EXPECT_EQ(test, job1->session_seq, 8ULL);
	KUNIT_EXPECT_EQ(test, job1->trans_table[0], (u16)31);
	KUNIT_EXPECT_EQ(test,
			job1->codec_info[RK_MPP_DEC_INFO_WIDTH], 3840ULL);

	kunit_release_action(test, rk_mpp_kunit_batch_release, batch);
	KUNIT_EXPECT_EQ(test, refcount_read(&session->refs), 1);
}

static void rk_mpp_reset_session_staged_cancel_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session0;
	struct rk_mpp_session *session1;
	struct rk_mpp_batch_state *batch;
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_RESET_SESSION,
	};
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job0_second;
	struct rk_mpp_job *new_job0;

	srv = rk_mpp_kunit_alloc_service(test);
	session0 = rk_mpp_kunit_alloc_session(test, srv);
	session1 = rk_mpp_kunit_alloc_session(test, srv);
	batch = rk_mpp_kunit_alloc_batch(test);
	session0->client_type = RK_MPP_DEVICE_RKVDEC;
	session0->initialized = true;
	session0->state_seq = 10;
	session1->client_type = RK_MPP_DEVICE_RKVENC;
	session1->initialized = true;

	job0 = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0));
	batch->cur_job = NULL;
	job1 = rk_mpp_batch_get_job(batch, session1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job1));
	batch->cur_job = NULL;
	job0_second = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0_second));

	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(session0, &req, batch),
			0);
	KUNIT_EXPECT_EQ(test, session0->state_seq, 11ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 2);
	KUNIT_EXPECT_PTR_EQ(test, batch->cur_job, NULL);
	KUNIT_EXPECT_TRUE(test, list_is_singular(&batch->jobs));
	KUNIT_EXPECT_PTR_EQ(test,
			    list_first_entry(&batch->jobs,
					     struct rk_mpp_job, link),
			    job1);

	new_job0 = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(new_job0));
	KUNIT_EXPECT_EQ(test, new_job0->session_seq, 11ULL);
	kunit_release_action(test, rk_mpp_kunit_batch_release, batch);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 1);
}

static void rk_mpp_session_reinit_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {};
	struct rk_mpp_batch_state batch = {};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_INIT_CLIENT_TYPE,
		.size = sizeof(u32),
	};
	struct rk_mpp_job *sentinel = (struct rk_mpp_job *)0x1;
	u32 client_type = RK_MPP_DEVICE_RKVDEC;

	srv = rk_mpp_kunit_alloc_service(test);
	srv->hw_support = BIT(RK_MPP_DEVICE_RKVDEC) |
			  BIT(RK_MPP_DEVICE_RKVENC);
	rk_mpp_session_init(&session, srv);
	req.data = rk_mpp_kunit_user_payload(test, &client_type,
					     sizeof(client_type));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	batch.cur_job = sentinel;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch), 0);
	KUNIT_EXPECT_TRUE(test, session.initialized);
	KUNIT_EXPECT_EQ(test, session.client_type,
			(enum rk_mpp_device_type)RK_MPP_DEVICE_RKVDEC);
	KUNIT_EXPECT_PTR_EQ(test, batch.cur_job, NULL);

	batch.cur_job = sentinel;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch), 0);
	KUNIT_EXPECT_PTR_EQ(test, batch.cur_job, NULL);

	client_type = RK_MPP_DEVICE_RKVENC;
	KUNIT_ASSERT_EQ(test, copy_to_user(req.data, &client_type,
					   sizeof(client_type)), 0UL);
	batch.cur_job = sentinel;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, session.client_type,
			(enum rk_mpp_device_type)RK_MPP_DEVICE_RKVDEC);
	KUNIT_EXPECT_PTR_EQ(test, batch.cur_job, sentinel);
}

static struct kunit_case rk_mpp_ioctl_test_cases[] = {
	KUNIT_CASE(rk_mpp_check_cmd_v1_kunit),
	KUNIT_CASE(rk_mpp_check_msg_flags_kunit),
	KUNIT_CASE(rk_mpp_get_cmd_butt_kunit),
	KUNIT_CASE(rk_mpp_msg_v1_to_request_kunit),
	KUNIT_CASE(rk_mpp_cmd_copies_payload_kunit),
	KUNIT_CASE(rk_mpp_set_err_ref_hack_kunit),
	KUNIT_CASE(rk_mpp_store_codec_info_kunit),
	KUNIT_CASE(rk_mpp_init_trans_table_kunit),
	KUNIT_CASE(rk_mpp_poll_request_limit_kunit),
	KUNIT_CASE(rk_mpp_poll_interrupt_result_kunit),
	KUNIT_CASE(rk_mpp_command_effects_kunit),
	KUNIT_CASE(rk_mpp_batch_refused_job_kunit),
	KUNIT_CASE(rk_mpp_switch_session_status_kunit),
	KUNIT_CASE(rk_mpp_switch_session_files_kunit),
	KUNIT_CASE(rk_mpp_batch_server_wait_detect_kunit),
	KUNIT_CASE(rk_mpp_batch_server_wait_collect_reject_kunit),
	KUNIT_CASE(rk_mpp_collect_msg_limit_kunit),
	KUNIT_CASE(rk_mpp_batch_session_switch_split_kunit),
	KUNIT_CASE(rk_mpp_batch_session_snapshot_kunit),
	KUNIT_CASE(rk_mpp_reset_session_staged_cancel_kunit),
	KUNIT_CASE(rk_mpp_session_reinit_kunit),
	{}
};

static struct kunit_suite rk_mpp_ioctl_test_suite = {
	.name = "rk_mpp_rewrite_ioctl",
	.test_cases = rk_mpp_ioctl_test_cases,
};

kunit_test_suite(rk_mpp_ioctl_test_suite);
