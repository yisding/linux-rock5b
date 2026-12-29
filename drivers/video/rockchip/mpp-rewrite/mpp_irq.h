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

#define RK_MPP_MAX_AUX_IRQS		3

/* An interrupt line besides the main one, as a backend describes it. */
struct rk_mpp_aux_irq_desc {
	const char *name;
	u8 index;
	irqreturn_t (*handler)(struct rk_mpp_hw *hw);
};

struct rk_mpp_aux_irq {
	struct rk_mpp_hw *hw;
	const struct rk_mpp_aux_irq_desc *desc;
	int irq;
	bool registered;
};

/**
 * struct rk_mpp_hw_irq - the interrupt lines of one core
 * @line: the main interrupt, or -1
 * @registered: @line has a handler
 * @disable_depth: how often the driver has disabled @line and not enabled it
 * @aux_lock: registers and state behind the additional lines; hard interrupt
 * @aux: the additional lines
 * @aux_count: how many of them this core has
 * @aux_active: their handlers may touch the hardware
 */
struct rk_mpp_hw_irq {
	int line;
	bool registered;
	atomic_t disable_depth;
	raw_spinlock_t aux_lock;
	struct rk_mpp_aux_irq aux[RK_MPP_MAX_AUX_IRQS];
	u8 aux_count;
	bool aux_active;
};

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
