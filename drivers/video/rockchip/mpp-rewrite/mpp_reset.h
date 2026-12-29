/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RESET_H__
#define __MPP_RESET_H__

/*
 * Part of mpp.h: struct rk_mpp_hw and struct rk_mpp_service contain structures
 * from here by value.
 */
#ifndef __MPP_H__
#error "include mpp.h instead"
#endif

enum rk_mpp_reset_effect {
	RK_MPP_RESET_NONE,
	RK_MPP_RESET_TRANSLATIONS_LOST,
	RK_MPP_RESET_TERMINALLY_ISOLATED,
};

/*
 * One reset/translation outcome. A zero function return means hardware is
 * quiesced enough for the caller to retire its current job; only reusable
 * permits another activation. Terminal isolation is therefore a successful
 * retirement proof, never a reusable recovery.
 */
struct rk_mpp_cluster_recovery_result {
	enum rk_mpp_reset_effect reset_effect;
	int reset_error;
	int refresh_error;
	int isolation_error;
	u32 dma_group_count;
	u32 dma_group_refresh_count;
	u32 dma_group_isolation_count;
	bool quiesced;
	bool reusable;
};

/**
 * struct rk_mpp_reset_line - one device in a reset pulse
 * @hw: the device
 * @assert_ret: why its reset did not start; -ENODEV if it has no reset line
 * @deassert_ret: why its reset did not end
 */
struct rk_mpp_reset_line {
	struct rk_mpp_hw *hw;
	int assert_ret;
	int deassert_ret;
};

void rk_mpp_reset_pulse(struct rk_mpp_service *srv,
			struct rk_mpp_reset_line *lines, u32 count);
int rk_mpp_hw_leave_reset(struct rk_mpp_hw *hw);
void
rk_mpp_recovery_result_init(struct rk_mpp_cluster_recovery_result *result);
void
rk_mpp_recovery_result_terminal(struct rk_mpp_cluster_recovery_result *result);
int
rk_mpp_hw_stop_and_recover(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			   struct rk_mpp_cluster_recovery_result *result);
int
rk_mpp_hw_recover_iommu_fault(struct rk_mpp_hw *hw,
			      struct rk_mpp_cluster_recovery_result *result);

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_reset_line_assert(struct rk_mpp_hw *hw);
int rk_mpp_reset_line_deassert(struct rk_mpp_hw *hw);
#endif

#endif /* __MPP_RESET_H__ */
