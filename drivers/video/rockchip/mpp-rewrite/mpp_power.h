/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_POWER_H__
#define __MPP_POWER_H__

#include "mpp.h"

void rk_mpp_hw_invalidate_register_lease(struct rk_mpp_hw *hw,
					 u64 epoch);
int
rk_mpp_hw_publish_register_lease_locked(struct rk_mpp_hw *hw, u64 generation);
int
rk_mpp_hw_publish_register_lease(struct rk_mpp_hw *hw, u64 generation);
bool
rk_mpp_hw_irq_register_lease_snapshot_locked(struct rk_mpp_hw *hw,
					     struct rk_mpp_irq_register_lease *lease);
void rk_mpp_hw_clear_irq_record_locked(struct rk_mpp_hw *hw);
bool
rk_mpp_hw_irq_record_current_locked(const struct rk_mpp_hw *hw);
void
rk_mpp_hw_record_irq_status(struct rk_mpp_hw *hw,
			    const struct rk_mpp_irq_register_lease *lease,
			    u32 status);
bool rk_mpp_hw_take_irq_status(struct rk_mpp_hw *hw, u32 *irq_status);
void rk_mpp_hw_assert_powered(const struct rk_mpp_hw *hw);
int rk_mpp_hw_read_clk_rates(struct rk_mpp_hw *hw);
struct clk *rk_mpp_hw_find_clk(struct rk_mpp_hw *hw, const char *id);
int rk_mpp_hw_power_on(struct rk_mpp_hw *hw);
void rk_mpp_hw_power_off(struct rk_mpp_hw *hw);
bool rk_mpp_hw_terminal_drain_power(struct rk_mpp_hw *hw);

#endif /* __MPP_POWER_H__ */
