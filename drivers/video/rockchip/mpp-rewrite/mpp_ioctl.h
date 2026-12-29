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

struct rk_mpp_batch_state {
	struct list_head jobs;
	struct rk_mpp_job *cur_job;
	u32 req_cnt;
	bool skip_group;
	bool restart_unsafe; /* a collected command must not run twice */
};

int rk_mpp_poll_interrupt_result(int ret, bool progressed);
long rk_mpp_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_check_cmd_v1(__u32 cmd);
int rk_mpp_check_msg_flags(__u32 cmd, __u32 flags);
int rk_mpp_job_check_poll_request(const struct rk_mpp_job *job,
				  __u32 cmd);
__u32 rk_mpp_get_cmd_butt(__u32 cmd);
void rk_mpp_msg_v1_to_request(const struct rk_mpp_msg_v1 *msg,
			      struct rk_mpp_request *req);
int rk_mpp_store_codec_info(struct rk_mpp_session *session,
			    const struct rk_mpp_request *req);
bool rk_mpp_cmd_copies_payload(u32 cmd);
void rk_mpp_batch_release_jobs(struct rk_mpp_batch_state *batch);
struct rk_mpp_job *
rk_mpp_batch_get_job(struct rk_mpp_batch_state *batch,
		     struct rk_mpp_session *session);
int rk_mpp_execute_jobs(struct rk_mpp_batch_state *batch);
bool rk_mpp_cmd_restart_unsafe(u32 cmd);
int rk_mpp_process_request(struct rk_mpp_session *session,
			   struct rk_mpp_request *req,
			   struct rk_mpp_batch_state *batch);
bool
rk_mpp_is_batch_server_wait_ioctl(void __user *msg_base,
				  const struct rk_mpp_msg_v1 *first);
int rk_mpp_switch_session(struct rk_mpp_session **session,
			  struct fd *held_fd,
			  const struct rk_mpp_msg_v1 *msg,
			  bool *skip_group);
int rk_mpp_collect_msgs(struct rk_mpp_session *session,
			unsigned int cmd, void __user *arg);
#endif

#endif /* __MPP_IOCTL_H__ */
