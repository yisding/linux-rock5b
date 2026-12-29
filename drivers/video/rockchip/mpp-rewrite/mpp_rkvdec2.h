/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RKVDEC2_H__
#define __MPP_RKVDEC2_H__

#include "mpp.h"
#include "mpp_rkvdec2_link.h"

#define RK_MPP_RKVDEC_CCU_MODE_SOFT	1
#define RK_MPP_RKVDEC_CCU_MODE_HARD	2
#define RK_MPP_CCU_STOP_TIMEOUT_US	1000

extern const struct rk_mpp_hw_match rk_mpp_rkvdec2_core;
extern const struct rk_mpp_hw_match rk_mpp_rkvdec2_ccu;
bool rk_mpp_rkvdec2_soft_ccu_enabled(const struct rk_mpp_hw *hw);
bool rk_mpp_rkvdec2_hard_ccu_enabled(const struct rk_mpp_hw *hw);
u32 rk_mpp_cluster_power_lease_core_count(const struct rk_mpp_job *job);
bool
rk_mpp_rkvdec2_job_has_live_leases(const struct rk_mpp_job *job);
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
int
rk_mpp_rkvdec2_reset_soft_ccu_job(struct rk_mpp_job *job,
				  struct rk_mpp_cluster_recovery_result *result);
int rk_mpp_rkvdec2_wait_bus_idle(struct rk_mpp_hw *hw, bool *checked);
void rk_mpp_rkvdec2_read_perf_sel(struct rk_mpp_job *job,
				  const struct rk_mpp_request *req);
void rk_mpp_rkvdec2_prepare_ccu_regs(struct rk_mpp_job *job);
void rk_mpp_hw_read_rkvdec_ccu_mode(struct rk_mpp_hw *hw);

#if IS_ENABLED(CONFIG_KUNIT)
u32 rk_mpp_rkvdec2_normalize_ccu_mode(u32 mode);
u32 rk_mpp_rkvdec2_ccu_timeout_threshold(u32 width, u32 height,
					 u32 bitdepth);
int rk_mpp_cluster_arm_soft_ccu(struct rk_mpp_job *job);
int rk_mpp_rkvdec2_publish_and_start_core(struct rk_mpp_job *job,
					  u64 generation,
					  u32 start_value);
u32 rk_mpp_rkvdec2_decoded_length(u32 dec_get, u32 stream_addr);
int rk_mpp_rkvdec2_validate(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image);
#endif

#endif /* __MPP_RKVDEC2_H__ */
