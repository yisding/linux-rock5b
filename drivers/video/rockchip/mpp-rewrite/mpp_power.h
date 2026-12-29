/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_POWER_H__
#define __MPP_POWER_H__

/*
 * Part of mpp.h: struct rk_mpp_hw and struct rk_mpp_service contain structures
 * from here by value.
 */
#ifndef __MPP_H__
#error "include mpp.h instead"
#endif

/* The register window that an interrupt found open; hw->io.lock. */
struct rk_mpp_irq_register_lease {
	u64 register_epoch;
	u64 register_generation;
};

/**
 * struct rk_mpp_hw_io - when an interrupt handler may touch registers
 * @lock: held by the hard interrupt around the whole backend handler
 * @count: how many holders keep the clocks on
 * @window_open: a job is started, so an interrupt can be its own
 * @reset_epoch: number of the last reset
 * @window_epoch: @reset_epoch when the window was opened
 * @window_generation: the job it was opened for, 0 for a chain
 * @irq_recorded: @irq_status holds something, for the two numbers below
 * @irq_epoch: @window_epoch of the interrupt
 * @irq_generation: @window_generation of the interrupt
 * @irq_status: what the hard interrupt read, for the interrupt thread
 *
 * power_off() takes @lock before it gates the clocks, so a handler can never be
 * in the middle of a register access when they stop.  hw->power.count could not
 * do that: it says whether the core is powered, but not for how long.
 *
 * The four @irq members are not covered by @lock but by slot->lock, because
 * they are forgotten together with the job they belong to.
 */
struct rk_mpp_hw_io {
	raw_spinlock_t lock;
	unsigned int count;
	bool window_open;
	u64 reset_epoch;
	u64 window_epoch;
	u64 window_generation;
	bool irq_recorded;
	u64 irq_epoch;
	u64 irq_generation;
	u32 irq_status;
};

/**
 * struct rk_mpp_hw_power - clocks, reset lines and power domain of one core
 * @count: how many holders keep the core powered
 * @clks: all clocks of the device
 * @num_clks: how many there are
 * @normal_rates: the rate for each clock, 0 to leave it alone; or NULL
 * @resets: all reset lines of the device, or NULL
 * @reset_pulse_active: this core's reset is being pulsed.  Set and cleared
 *	under the lock of @reset_domain.  rk_mpp_hw_power_on() reads it under
 *	the same lock and must never find it set: if
 *	reset_deassert_contended_count does not stay zero, that rule broke
 * @reset_domain: orders the resets of all devices with one coordinator.  Set
 *	before the first power-on, cleared after remove has drained everything
 * @reset_domain_link: in @reset_domain->members
 * @genpd_attached: the device has a real power domain, so "off" can be proved
 * @terminally_stopped: the core lost its memory access for good
 * @terminally_drained: every power reference was dropped for good
 */
struct rk_mpp_hw_power {
	atomic_t count;
	struct clk_bulk_data *clks;
	int num_clks;
	u32 *normal_rates;
	struct reset_control *resets;
	atomic_t reset_pulse_active;
	struct rk_mpp_reset_domain *reset_domain;
	struct list_head reset_domain_link;
	bool genpd_attached;
	bool terminally_stopped;
	bool terminally_drained;
};

void rk_mpp_hw_close_window(struct rk_mpp_hw *hw, u64 epoch);
int
rk_mpp_hw_open_window_locked(struct rk_mpp_hw *hw, u64 generation);
int
rk_mpp_hw_open_window(struct rk_mpp_hw *hw, u64 generation);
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
