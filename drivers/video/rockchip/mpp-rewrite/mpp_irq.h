/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_IRQ_H__
#define __MPP_IRQ_H__

/*
 * Part of mpp.h: struct rk_mpp_hw and struct rk_mpp_service contain structures
 * from here by value.
 */
#ifndef __MPP_H__
#error "include mpp.h instead"
#endif

/**
 * struct rk_mpp_hw_irq - the interrupt lines of one core
 * @line: the main interrupt, or -1
 * @registered: @line has a handler
 * @disable_depth: how often the driver has disabled @line and not enabled it
 * @aux_line: the second interrupt, if the core has one
 * @aux_registered: @aux_line has a handler
 * @aux_active: that handler may touch the hardware
 * @aux_lock: registers and state behind @aux_line; hard interrupt
 */
struct rk_mpp_hw_irq {
	int line;
	bool registered;
	atomic_t disable_depth;
	int aux_line;
	bool aux_registered;
	bool aux_active;
	raw_spinlock_t aux_lock;
};

void rk_mpp_hw_disable_irq(struct rk_mpp_hw *hw);
bool rk_mpp_hw_pause_irq(struct rk_mpp_hw *hw);
bool rk_mpp_hw_pause_irq_nosync(struct rk_mpp_hw *hw);
void rk_mpp_hw_resume_irq(struct rk_mpp_hw *hw, bool paused);
void rk_mpp_hw_restore_irq_depth(struct rk_mpp_hw *hw);
void rk_mpp_hw_deactivate_aux_irq(struct rk_mpp_hw *hw);
irqreturn_t rk_mpp_hw_aux_irq(int irq, void *data);
irqreturn_t rk_mpp_hw_irq(int irq, void *data);
irqreturn_t rk_mpp_hw_irq_thread(int irq, void *data);

#endif /* __MPP_IRQ_H__ */
