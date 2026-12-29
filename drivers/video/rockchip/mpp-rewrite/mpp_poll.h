/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_POLL_H__
#define __MPP_POLL_H__

#include "mpp.h"

struct rk_mpp_rkvenc_poll_slice_cfg {
	s32 poll_type;
	s32 poll_ret;
	s32 count_max;
	s32 count_ret;
};

bool rk_mpp_job_rkvenc_slice_ready(struct rk_mpp_job *job);
bool rk_mpp_job_rkvenc_slice_done(struct rk_mpp_job *job);
void rk_mpp_session_poll_notify(struct rk_mpp_session *session);
int rk_mpp_session_poll_job(struct rk_mpp_session *session, u32 flags);
int rk_mpp_session_poll_irq(struct rk_mpp_session *session,
			    const struct mpp_request *req,
			    u32 flags);

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_poll_irq_check_size(s32 count_max, u32 req_size);
int rk_mpp_job_take_rkvenc_slice(struct rk_mpp_job *job, u32 *value,
				 bool hold_last);
#endif

#endif /* __MPP_POLL_H__ */
