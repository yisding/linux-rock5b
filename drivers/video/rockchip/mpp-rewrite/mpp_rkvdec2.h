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
 * struct rk_mpp_cluster_power_lease - keeps all cores of a decoder powered
 * @refs: reference count.  One job at a time holds the lease; when that job
 *	  leaves the chain, the next one in it takes over.
 * @cluster: the cores and their coordinator
 * @core_count: how many cores
 * @cores: them.  The lease holds one power reference and one device reference
 *	   on each.
 *
 * The coordinator's own power is not part of it: every job holds that for
 * itself.
 */
struct rk_mpp_cluster_power_lease {
	refcount_t refs;
	struct rk_mpp_cluster *cluster;
	u32 core_count;
	struct rk_mpp_hw *cores[];
};

/**
 * struct rk_mpp_rkvdec2_job - what a decoder job needs besides its registers
 * @ccu: the coordinator, if the core has one; holds a reference
 * @ccu_powered: the job holds a power reference on @ccu
 * @power_lease: power for the other cores, or NULL
 * @stream_addr: address of the bitstream, to tell how much was decoded
 * @hard: only under hard CCU
 */
struct rk_mpp_rkvdec2_job {
	struct rk_mpp_hw *ccu;
	bool ccu_powered;
	struct rk_mpp_cluster_power_lease *power_lease;
	u32 stream_addr;
	struct rk_mpp_hard_ccu_job hard;
};

extern const struct rk_mpp_hw_match rk_mpp_rkvdec2_core;
extern const struct rk_mpp_hw_match rk_mpp_rkvdec2_ccu;
extern const struct rk_mpp_codec rk_mpp_rkvdec2_codec;
u32 rk_mpp_cluster_power_lease_core_count(const struct rk_mpp_job *job);
struct rk_mpp_hw *
rk_mpp_cluster_power_lease_core(const struct rk_mpp_job *job, u32 index);
int rk_mpp_rkvdec2_acquire_ccu_power(struct rk_mpp_job *job,
				     struct rk_mpp_hw *ccu,
				     bool *acquired_now);
void rk_mpp_rkvdec2_release_ccu_power(struct rk_mpp_job *job,
				      struct rk_mpp_hw *ccu);
void rk_mpp_cluster_power_lease_release(struct rk_mpp_job *job);
bool
rk_mpp_cluster_power_lease_move(struct rk_mpp_job *from,
				struct rk_mpp_job *to);
int rk_mpp_cluster_power_lease_acquire(struct rk_mpp_job *job,
				       u32 core_mask);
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
irqreturn_t
rk_mpp_rkvdec2_irq(struct rk_mpp_hw *hw,
		   const struct rk_mpp_irq_register_lease *lease);

#if IS_ENABLED(CONFIG_KUNIT)
u32 rk_mpp_rkvdec2_read_ccu_mode(struct rk_mpp_hw *hw);
int rk_mpp_rkvdec2_init(struct rk_mpp_hw *hw);
int
rk_mpp_rkvdec2_stop(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
		    struct rk_mpp_cluster_recovery_result *result);
u32 rk_mpp_rkvdec2_ccu_timeout_threshold(u32 width, u32 height,
					 u32 bitdepth);
int rk_mpp_cluster_arm_soft_ccu(struct rk_mpp_job *job);
int rk_mpp_rkvdec2_publish_and_start_core(struct rk_mpp_job *job,
					  u64 generation,
					  u32 start_value);
u32 rk_mpp_rkvdec2_decoded_length(u32 dec_get, u32 stream_addr);
#endif

#endif /* __MPP_RKVDEC2_H__ */
