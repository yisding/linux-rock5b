/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_IOCTL_H__
#define __MPP_IOCTL_H__

#include "mpp.h"

#define RK_MPP_MAX_BATCH_WAIT_MSGS	64
#define RK_MPP_MAX_BATCH_MSGS		RK_MPP_MAX_BATCH_WAIT_MSGS
#define RK_MPP_DEC_INFO_BUTT		6
#define RK_MPP_CODEC_INFO_FLAG_BUTT	3

struct rk_mpp_msg_v1 {
	__u32 cmd;
	__u32 flags;
	__u32 size;
	__u32 offset;
	__u64 data_ptr;
};

struct rk_mpp_codec_info_elem {
	__u32 type;
	__u32 flag;
	__u64 data;
};

/**
 * struct rk_mpp_batch_state - what one ioctl collects before it submits it
 * @jobs: the jobs, in the order of their first message
 * @cur_job: the job that takes the next message; NULL to start a new one
 * @session: the session that takes it
 * @held_fd: keeps @session open if MPP_CMD_SET_SESSION_FD chose it
 * @skip_group: MPP_CMD_SET_SESSION_FD chose no session: the messages up to the
 *		next one are ignored
 * @restart_unsafe: a command has acted that must not run twice
 */
struct rk_mpp_batch_state {
	struct list_head jobs;
	struct rk_mpp_job *cur_job;
	struct rk_mpp_session *session;
	struct fd held_fd;
	bool skip_group;
	bool restart_unsafe;
};

/**
 * struct rk_mpp_command - what happens for one MPP_CMD_*
 * @cmd: its number
 * @run: carry it out.  NULL for MPP_CMD_SET_SESSION_FD: that one chooses the
 *	 session of the messages behind it, see rk_mpp_switch_session().
 * @flags: the MPP_FLAGS_* it takes besides those that separate messages
 * @copies_payload: the kernel copies the data now.  Of the other messages that
 *		    belong to a job, userspace's buffer receives the result.
 * @is_poll: it waits for the job; the others that belong to a job set it up
 * @needs_client: refused before MPP_CMD_INIT_CLIENT_TYPE
 * @changes_session: a job has a copy of the session's state, so the messages
 *		     behind this one start a new job
 * @restart_unsafe: it acts at once and must not run again when a signal
 *		    restarts the ioctl.  A second MPP_CMD_TRANS_FD_TO_IOVA would
 *		    find addresses where the fds were, MPP_CMD_RELEASE_FD nothing
 *		    to release, and MPP_CMD_RESET_SESSION would abort jobs
 *		    submitted since the first.
 */
struct rk_mpp_command {
	u32 cmd;
	int (*run)(struct rk_mpp_session *session,
		   const struct rk_mpp_request *req,
		   struct rk_mpp_batch_state *batch);
	u32 flags;
	bool copies_payload;
	bool is_poll;
	bool needs_client;
	bool changes_session;
	bool restart_unsafe;
};

int rk_mpp_poll_interrupt_result(int ret, bool progressed);
long rk_mpp_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);

#if IS_ENABLED(CONFIG_KUNIT)
const struct rk_mpp_command *rk_mpp_find_command(u32 cmd);
int rk_mpp_check_msg_flags(const struct rk_mpp_command *command, u32 flags);
__u32 rk_mpp_get_cmd_butt(__u32 cmd);
void rk_mpp_msg_v1_to_request(const struct rk_mpp_msg_v1 *msg,
			      struct rk_mpp_request *req);
void rk_mpp_batch_release_jobs(struct rk_mpp_batch_state *batch);
struct rk_mpp_job *
rk_mpp_batch_get_job(struct rk_mpp_batch_state *batch,
		     struct rk_mpp_session *session);
int rk_mpp_execute_jobs(struct rk_mpp_batch_state *batch);
int rk_mpp_process_request(struct rk_mpp_session *session,
			   const struct rk_mpp_request *req,
			   struct rk_mpp_batch_state *batch);
bool
rk_mpp_is_batch_server_wait_ioctl(void __user *msg_base,
				  const struct rk_mpp_msg_v1 *first);
int rk_mpp_switch_session(struct rk_mpp_batch_state *batch,
			  const struct rk_mpp_msg_v1 *msg);
int rk_mpp_collect_msgs(struct rk_mpp_session *session,
			struct rk_mpp_msg_v1 __user *umsg);
#endif

#endif /* __MPP_IOCTL_H__ */
