/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_SLOT_H__
#define __MPP_SLOT_H__

#include "mpp.h"

/**
 * struct rk_mpp_slot - the one job that a core can run, and its watchers
 * @hw: the core
 * @lock: guards everything but the two works.  Hard interrupt handlers take it,
 *	  inside io.lock, so it is raw as well.
 * @job: the job on the core, or NULL.  Holds a reference.  It stays until the
 *	 hardware has provably stopped working on it.
 * @generation: number of the run.  Every run gets a new one, so that an event
 *		that comes late cannot hit the next one.
 * @ending: somebody is ending @job, so no other event may act on it
 * @deadline: when @job is overdue
 * @fault_pending: an IOMMU fault waits for @fault_work; nothing may start
 * @fault_generation: the run it hit, or 0 if the core was idle
 * @timeout_work: the watchdog
 * @fault_work: deals with an IOMMU fault
 *
 * This belongs to mpp_run.c; other files use the functions in mpp_run.h.
 */
struct rk_mpp_slot {
	struct rk_mpp_hw *hw;
	raw_spinlock_t lock; /* everything but the works */
	struct rk_mpp_job *job;
	u64 generation;
	bool ending;
	unsigned long deadline;
	bool fault_pending;
	u64 fault_generation;
	struct delayed_work timeout_work;
	struct work_struct fault_work;
};

#endif /* __MPP_SLOT_H__ */
