/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RKVDEC2_H__
#define __MPP_RKVDEC2_H__

#include "mpp.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_rkvdec2_link.h"

#define RK_MPP_RKVDEC_CCU_MODE_SOFT	1
#define RK_MPP_RKVDEC_CCU_MODE_HARD	2
/* For a device tree that does not say. */
#define RK_MPP_RKVDEC_CCU_MODE_DEFAULT	RK_MPP_RKVDEC_CCU_MODE_SOFT
#define RK_MPP_CCU_STOP_TIMEOUT_US	1000

/**
 * struct rk_mpp_core_hold - keeps all cores of a decoder powered
 * @cores: the cores, with one power reference and one device reference on each
 * @count: how many; 0 if the job has no hold
 *
 * In a hard-CCU chain one job has it.  When that job leaves the chain, the next
 * one takes over, under the lock of the chain.
 *
 * The coordinator's own power is not part of it: every job holds that for
 * itself.
 */
struct rk_mpp_core_hold {
	struct rk_mpp_hw *cores[RK_MPP_RKVDEC_MAX_CCU_CORES];
	u32 count;
};

/**
 * struct rk_mpp_rkvdec2_job - what a decoder job needs besides its registers
 * @ccu: the coordinator, if the core has one; holds a reference
 * @ccu_powered: the job holds a power reference on @ccu
 * @hold: power for all cores of the coordinator
 * @stream_addr: address of the bitstream, to tell how much was decoded
 * @hard: only under hard CCU
 */
struct rk_mpp_rkvdec2_job {
	struct rk_mpp_hw *ccu;
	bool ccu_powered;
	struct rk_mpp_core_hold hold;
	u32 stream_addr;
	struct rk_mpp_hard_ccu_job hard;
};

extern const struct rk_mpp_hw_match rk_mpp_rkvdec2_core;
extern const struct rk_mpp_hw_match rk_mpp_rkvdec2_ccu;
extern const struct rk_mpp_codec rk_mpp_rkvdec2_codec;
int rk_mpp_rkvdec2_acquire_ccu_power(struct rk_mpp_job *job,
				     struct rk_mpp_hw *ccu,
				     bool *acquired_now);
void rk_mpp_rkvdec2_release_ccu_power(struct rk_mpp_job *job,
				      struct rk_mpp_hw *ccu);
int rk_mpp_core_hold_acquire(struct rk_mpp_job *job, u32 core_mask);
void rk_mpp_core_hold_release(struct rk_mpp_job *job);
void rk_mpp_rkvdec2_configure_cache(struct rk_mpp_hw *hw);
bool
rk_mpp_rkvdec2_link_regs_ready(struct rk_mpp_hw *hw,
			       const struct rk_mpp_rkvdec2_link_info *info);
int rk_mpp_rkvdec2_ccu_core_mask(struct rk_mpp_service *srv,
				 struct rk_mpp_hw *ccu,
				 struct rk_mpp_hw *core,
				 u32 *mask);
int rk_mpp_rkvdec2_wait_bus_idle(struct rk_mpp_hw *hw, bool *checked);
void rk_mpp_rkvdec2_read_perf_sel(struct rk_mpp_job *job,
				  const struct rk_mpp_request *req);

/* The hooks that soft and hard CCU have in common. */
void rk_mpp_rkvdec2_prepare(struct rk_mpp_job *job);
int rk_mpp_rkvdec2_validate(struct rk_mpp_job *job);
int rk_mpp_rkvdec2_submit(struct rk_mpp_job *job);
void rk_mpp_rkvdec2_release(struct rk_mpp_job *job);
irqreturn_t rk_mpp_rkvdec2_irq(struct rk_mpp_hw *hw);

#if IS_ENABLED(CONFIG_KUNIT)
u32 rk_mpp_rkvdec2_read_ccu_mode(struct rk_mpp_hw *hw);
int rk_mpp_rkvdec2_init(struct rk_mpp_hw *hw);
int
rk_mpp_rkvdec2_stop(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
		    struct rk_mpp_cluster_recovery_result *result);
u32 rk_mpp_rkvdec2_ccu_timeout_threshold(u32 width, u32 height,
					 u32 bitdepth);
int rk_mpp_rkvdec2_soft_ccu_arm(struct rk_mpp_job *job);
int rk_mpp_rkvdec2_publish_and_start_core(struct rk_mpp_job *job,
					  u64 generation,
					  u32 start_value);
u32 rk_mpp_rkvdec2_decoded_length(u32 dec_get, u32 stream_addr);
#endif

#endif /* __MPP_RKVDEC2_H__ */
