/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_SESSION_H__
#define __MPP_SESSION_H__

#include "mpp.h"

void rk_mpp_session_get(struct rk_mpp_session *session);
void rk_mpp_session_put(struct rk_mpp_session *session);
void
rk_mpp_session_abort_jobs(struct rk_mpp_session *session,
			  enum rk_mpp_activation_transition_reason reason);
int rk_mpp_open(struct inode *inode, struct file *filp);
int rk_mpp_release(struct inode *inode, struct file *filp);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_session_init(struct rk_mpp_session *session,
			 struct rk_mpp_service *srv);
#endif

#endif /* __MPP_SESSION_H__ */
