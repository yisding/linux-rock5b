// SPDX-License-Identifier: GPL-2.0-only
/*
 * Interrupt entry, and masking the lines around recovery.
 *
 * Locking: holds regs_lock across a backend's hard interrupt handler.
 * Does not: decide what a status means.
 */

#include "mpp.h"
#include "mpp_irq.h"
#include "mpp_power.h"

void rk_mpp_hw_quarantine_irq(struct rk_mpp_hw *hw)
{
	if (!hw->irq_registered)
		return;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq_nosync(hw->irq);
}

bool rk_mpp_hw_disable_irq(struct rk_mpp_hw *hw)
{
	if (!hw->irq_registered || READ_ONCE(hw->recovery_failed))
		return false;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq(hw->irq);
	return true;
}

bool rk_mpp_hw_disable_irq_nosync(struct rk_mpp_hw *hw)
{
	if (!hw->irq_registered || READ_ONCE(hw->recovery_failed))
		return false;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq_nosync(hw->irq);
	return true;
}

void rk_mpp_hw_enable_irq(struct rk_mpp_hw *hw, bool disabled)
{
	if (!disabled || READ_ONCE(hw->recovery_failed))
		return;

	atomic_dec(&hw->irq_disable_depth);
	enable_irq(hw->irq);
}

void rk_mpp_hw_synchronize_hardirq(struct rk_mpp_hw *hw)
{
	if (hw->irq_registered)
		synchronize_hardirq(hw->irq);
}

void rk_mpp_hw_restore_irq_depth(struct rk_mpp_hw *hw)
{
	while (atomic_read(&hw->irq_disable_depth) > 0) {
		atomic_dec(&hw->irq_disable_depth);
		enable_irq(hw->irq);
	}
}

void rk_mpp_hw_deactivate_aux_irqs(struct rk_mpp_hw *hw)
{
	u32 i;

	if (!hw->aux_irq_count)
		return;

	if (atomic_read(&hw->power_count) > 0 && hw->match->ops &&
	    hw->match->ops->quiesce_aux_irqs)
		hw->match->ops->quiesce_aux_irqs(hw);
	WRITE_ONCE(hw->aux_irqs_active, false);
	for (i = 0; i < hw->aux_irq_count; i++) {
		if (hw->aux_irqs[i].registered)
			synchronize_irq(hw->aux_irqs[i].irq);
	}
}

irqreturn_t rk_mpp_hw_aux_irq(int irq, void *data)
{
	struct rk_mpp_aux_irq *aux = data;
	struct rk_mpp_hw *hw = aux->hw;
	struct rk_mpp_irq_register_lease lease;
	unsigned long flags;
	irqreturn_t ret;

	if (!READ_ONCE(hw->aux_irqs_active) ||
	    unlikely(READ_ONCE(hw->recovery_failed)))
		return IRQ_HANDLED;
	if (!aux->desc || !aux->desc->handler)
		return IRQ_NONE;

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	if (!rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease)) {
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		return IRQ_HANDLED;
	}
	ret = aux->desc->handler(hw);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	return ret;
}

irqreturn_t rk_mpp_hw_irq(int irq, void *data)
{
	struct rk_mpp_hw *hw = data;
	struct rk_mpp_irq_register_lease lease;
	unsigned long flags;
	irqreturn_t ret;

	/* Teardown may briefly balance a quarantined IRQ before freeing it. */
	if (unlikely(READ_ONCE(hw->recovery_failed)))
		return IRQ_HANDLED;
	if (!hw->match->ops || !hw->match->ops->irq)
		return IRQ_NONE;

	/*
	 * An unpowered core cannot own the interrupt, and reading its
	 * registers with the clocks gated stalls the bus. Two paths deliver
	 * one here anyway: the threaded handler calls rk_mpp_hw_power_off()
	 * before it returns, so IRQF_ONESHOT unmasks a still-asserted line
	 * afterwards; and every recovery path disables, resets, powers off and
	 * only then re-enables, where __enable_irq()'s IRQ_RESEND replays
	 * whatever was latched while the line was lazily disabled.
	 *
	 * One gate at the dispatcher covers all three backends. Doing it per
	 * enable site would mean repeating it at each of the seven, which is
	 * how the sibling RGA driver's version of this fix came to exist in
	 * only one of the two drivers.
	 */
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	if (unlikely(!rk_mpp_hw_irq_register_lease_snapshot_locked(hw,
								   &lease))) {
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		return IRQ_NONE;
	}
	ret = hw->match->ops->irq(hw, &lease);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	return ret;
}

irqreturn_t rk_mpp_hw_irq_thread(int irq, void *data)
{
	struct rk_mpp_hw *hw = data;

	if (unlikely(READ_ONCE(hw->recovery_failed)))
		return IRQ_HANDLED;
	if (!hw->match->ops || !hw->match->ops->thread)
		return IRQ_HANDLED;

	return hw->match->ops->thread(hw);
}
