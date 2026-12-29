/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_ACTIVATION_H__
#define __MPP_ACTIVATION_H__

#include "mpp.h"

/*
 * An activation says where a job is with its core.  Only the files that start
 * and end jobs need this header; all others use rk_mpp_job_hw().
 */

/*
 * Why a job left its core.  When several things happen to a job,
 * rk_mpp_end_priority() says which one userspace hears about.
 */
enum rk_mpp_end_reason {
	RK_MPP_END_NONE,
	RK_MPP_END_START_FAILURE,
	RK_MPP_END_IRQ,
	RK_MPP_END_TIMEOUT,
	RK_MPP_END_IOMMU_FAULT,
	RK_MPP_END_SESSION_RESET,
	RK_MPP_END_SESSION_CLOSE,
	RK_MPP_END_REMOVE,
	RK_MPP_END_SHUTDOWN,
	RK_MPP_END_CCU_DEPENDENT_ABORT,
	RK_MPP_END_COUNT,
};

/* A part of the job, and it lives as long. */
struct rk_mpp_activation {
	struct rk_mpp_hw *selected_hw;
	/* The strongest reason reported so far; written under session->lock. */
	enum rk_mpp_end_reason outcome_reason;
	int outcome_result;
	bool outcome_finalized;
};

#endif /* __MPP_ACTIVATION_H__ */
