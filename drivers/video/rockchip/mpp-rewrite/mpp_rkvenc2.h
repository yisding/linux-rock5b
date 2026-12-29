/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RKVENC2_H__
#define __MPP_RKVENC2_H__

#include "mpp.h"

extern const struct rk_mpp_hw_match rk_mpp_rkvenc2_core;
extern const struct rk_mpp_hw_match rk_mpp_rkvenc2_ccu;
bool rk_mpp_job_rkvenc_slice_mode(struct rk_mpp_job *job);
void rk_mpp_job_rkvenc_fixup_slice_flush(struct rk_mpp_job *job);

#if IS_ENABLED(CONFIG_KUNIT)
u32
rk_mpp_rkvenc2_watchdog_threshold(u32 watchdog, u32 resolution, u64 core_rate);
void rk_mpp_job_push_rkvenc_slice(struct rk_mpp_job *job, u32 value);
bool rk_mpp_rkvenc2_read_slice_len(struct rk_mpp_hw *hw,
				   struct rk_mpp_job *job,
				   u32 *irq_status);
u32 rk_mpp_rkvenc2_advance_bs_write(u32 write, u32 top, u32 bottom);
bool rk_mpp_rkvenc2_irq_needs_reset(u32 irq_status);
#endif

#endif /* __MPP_RKVENC2_H__ */
