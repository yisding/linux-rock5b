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
void rk_mpp_hw_refresh_iommu(struct rk_mpp_hw *hw, bool core_reset);
int rk_mpp_hw_stop_and_recover(struct rk_mpp_hw *hw);

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_reset_line_assert(struct rk_mpp_hw *hw);
int rk_mpp_reset_line_deassert(struct rk_mpp_hw *hw);
#endif

#endif /* __MPP_RESET_H__ */
