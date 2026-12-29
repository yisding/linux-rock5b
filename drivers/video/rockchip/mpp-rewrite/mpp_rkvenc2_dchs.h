/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RKVENC2_DCHS_H__
#define __MPP_RKVENC2_DCHS_H__

#include "mpp.h"

struct mutex *rk_mpp_rkvenc2_dchs_lifecycle_lock(struct rk_mpp_job *job);
void rk_mpp_rkvenc2_dchs_lifecycle_unlock(struct mutex *lock);
int rk_mpp_rkvenc2_dchs_patch(struct rk_mpp_job *job);
void rk_mpp_rkvenc2_dchs_release(struct rk_mpp_job *job);

#endif /* __MPP_RKVENC2_DCHS_H__ */
