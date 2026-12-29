/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RKVENC2_H__
#define __MPP_RKVENC2_H__

#include "mpp.h"

#define RK_MPP_RKVENC_MAX_SLICE_FIFO	256

/**
 * struct rk_mpp_rkvenc2_job - what an encoder job needs besides its registers
 * @slice_mode: userspace wants to hear about every slice
 * @slice_done: the last slice is in @slice_fifo
 * @slice_carry: length of the slices that @slice_fifo had no room for
 * @slice_lock: guards @slice_done, @slice_carry and @slice_fifo
 * @slice_fifo: lengths of finished slices
 * @bs_overflow: the output buffer was too small; under the core's run_lock
 * @dchs_active: the job has a channel between the two encoder cores, and an
 *		 entry in srv->rkvenc_dchs that points to it
 * @dchs_core_id: index of that entry
 * @dchs_override_valid: @dchs_value replaces what userspace put in the register
 * @dchs_value: the value of the channel register
 */
struct rk_mpp_rkvenc2_job {
	bool slice_mode;
	bool slice_done;
	u32 slice_carry;
	spinlock_t slice_lock; /* slice_done, slice_carry, slice_fifo */
	DECLARE_KFIFO(slice_fifo, u32, RK_MPP_RKVENC_MAX_SLICE_FIFO);
	bool bs_overflow;
	bool dchs_active;
	u32 dchs_core_id;
	bool dchs_override_valid;
	u32 dchs_value;
};

extern const struct rk_mpp_hw_match rk_mpp_rkvenc2_core;
extern const struct rk_mpp_hw_match rk_mpp_rkvenc2_ccu;
extern const struct rk_mpp_codec rk_mpp_rkvenc2_codec;

#if IS_ENABLED(CONFIG_KUNIT)
bool rk_mpp_job_rkvenc_slice_mode(struct rk_mpp_job *job);
void rk_mpp_job_rkvenc_fixup_slice_flush(struct rk_mpp_job *job);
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
