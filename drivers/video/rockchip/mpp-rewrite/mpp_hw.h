/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_HW_H__
#define __MPP_HW_H__

#include "mpp.h"

extern const struct of_device_id rk_mpp_hw_of_match[];
extern struct platform_driver rk_mpp_hw_driver;

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_hw_state_init(struct rk_mpp_hw *hw, bool coordinator);
int rk_mpp_validate_clock_count(bool required, int count);
int rk_mpp_validate_mmio_size(resource_size_t minimum, int count,
			      resource_size_t size);
int
rk_mpp_validate_mmio_layout(const struct rk_mpp_reg_layout *layout, int count,
			    const resource_size_t sizes[RK_MPP_MAX_HW_REGS]);
int rk_mpp_validate_hw_id(u32 expected, u32 actual);
int rk_mpp_validate_core_topology(bool ccu_required, bool ccu_present,
				  bool core_mask_required, u32 core_mask);
#endif

#endif /* __MPP_HW_H__ */
