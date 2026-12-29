/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_IRQ_H__
#define __MPP_IRQ_H__

#include "mpp.h"

void rk_mpp_hw_quarantine_irq(struct rk_mpp_hw *hw);
bool rk_mpp_hw_disable_irq(struct rk_mpp_hw *hw);
bool rk_mpp_hw_disable_irq_nosync(struct rk_mpp_hw *hw);
void rk_mpp_hw_enable_irq(struct rk_mpp_hw *hw, bool disabled);
void rk_mpp_hw_synchronize_hardirq(struct rk_mpp_hw *hw);
void rk_mpp_hw_restore_irq_depth(struct rk_mpp_hw *hw);
void rk_mpp_hw_deactivate_aux_irqs(struct rk_mpp_hw *hw);
irqreturn_t rk_mpp_hw_aux_irq(int irq, void *data);
irqreturn_t rk_mpp_hw_irq(int irq, void *data);
irqreturn_t rk_mpp_hw_irq_thread(int irq, void *data);

#endif /* __MPP_IRQ_H__ */
