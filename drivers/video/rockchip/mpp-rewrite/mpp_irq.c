// SPDX-License-Identifier: GPL-2.0-only
/*
 * Interrupt entry, and masking the lines around recovery.
 *
 * Locking: holds io.lock across a backend's hard interrupt handler.
 * Does not: decide what a status means.
 */

#include "mpp.h"
#include "mpp_irq.h"
#include "mpp_power.h"
#include "mpp_run.h"

/* For a core that has failed.  Remove enables the line again, to free it. */
void rk_mpp_hw_disable_irq(struct rk_mpp_hw *hw)
{
	if (!hw->irq.registered)
		return;

	atomic_inc(&hw->irq.disable_depth);
	disable_irq_nosync(hw->irq.line);
}

static bool rk_mpp_hw_mask_irq(struct rk_mpp_hw *hw, bool wait_for_thread)
{
	bool masked = hw->irq.registered && !READ_ONCE(hw->admit.failed);

	if (masked) {
		atomic_inc(&hw->irq.disable_depth);
		if (wait_for_thread)
			disable_irq(hw->irq.line);
		else
			disable_irq_nosync(hw->irq.line);
	}
	/* The line of a failed core is masked already, but not waited for. */
	if (hw->irq.registered)
		synchronize_hardirq(hw->irq.line);

	return masked;
}

/**
 * rk_mpp_hw_pause_irq - keep the interrupt of a core from being handled
 * @hw: the core
 *
 * Waits until its handlers have returned, the threaded one as well.  So the caller
 * must not hold a lock that they take.
 *
 * Return: what rk_mpp_hw_resume_irq() has to know
 */
bool rk_mpp_hw_pause_irq(struct rk_mpp_hw *hw)
{
	return rk_mpp_hw_mask_irq(hw, true);
}

/* The same without waiting for the threaded handler. */
bool rk_mpp_hw_pause_irq_nosync(struct rk_mpp_hw *hw)
{
	return rk_mpp_hw_mask_irq(hw, false);
}

/* A core that has failed since then keeps its interrupt masked. */
void rk_mpp_hw_resume_irq(struct rk_mpp_hw *hw, bool paused)
{
	if (!paused || READ_ONCE(hw->admit.failed))
		return;

	atomic_dec(&hw->irq.disable_depth);
	enable_irq(hw->irq.line);
}

void rk_mpp_hw_restore_irq_depth(struct rk_mpp_hw *hw)
{
	while (atomic_read(&hw->irq.disable_depth) > 0) {
		atomic_dec(&hw->irq.disable_depth);
		enable_irq(hw->irq.line);
	}
}

void rk_mpp_hw_deactivate_aux_irqs(struct rk_mpp_hw *hw)
{
	u32 i;

	if (!hw->irq.aux_count)
		return;

	if (rk_mpp_hw_powered(hw) && hw->ops->quiesce_aux_irqs)
		hw->ops->quiesce_aux_irqs(hw);
	WRITE_ONCE(hw->irq.aux_active, false);
	for (i = 0; i < hw->irq.aux_count; i++) {
		if (hw->irq.aux[i].registered)
			synchronize_irq(hw->irq.aux[i].irq);
	}
}

irqreturn_t rk_mpp_hw_aux_irq(int irq, void *data)
{
	struct rk_mpp_aux_irq *aux = data;
	struct rk_mpp_hw *hw = aux->hw;

	if (!READ_ONCE(hw->irq.aux_active) ||
	    unlikely(READ_ONCE(hw->admit.failed)))
		return IRQ_HANDLED;

	/*
	 * Also while the job is being ended: the line stays up until somebody
	 * acknowledges it, and the thread that ends the job may need this CPU.
	 */
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	if (!hw->io.window_open)
		return IRQ_HANDLED;

	return aux->desc->handler(hw);
}

irqreturn_t rk_mpp_hw_irq(int irq, void *data)
{
	struct rk_mpp_hw *hw = data;

	/* Remove enables the line of a failed core before it frees it. */
	if (unlikely(READ_ONCE(hw->admit.failed)))
		return IRQ_HANDLED;
	if (!hw->ops->irq)
		return IRQ_NONE;

	/*
	 * A core without power cannot own the interrupt, and reading a register
	 * without a clock stalls the bus.  It can still get here: the line is
	 * unmasked after the threaded handler has turned the power off, and
	 * enable_irq() replays what came while the line was disabled.
	 */
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	if (unlikely(!rk_mpp_hw_window_current_locked(hw)))
		return IRQ_NONE;

	return hw->ops->irq(hw);
}

irqreturn_t rk_mpp_hw_irq_thread(int irq, void *data)
{
	struct rk_mpp_hw *hw = data;

	if (unlikely(READ_ONCE(hw->admit.failed)))
		return IRQ_HANDLED;
	if (hw->group_ops)
		hw->group_ops->handle_irq(hw);
	else
		rk_mpp_hw_handle_irq(hw);

	return IRQ_HANDLED;
}
