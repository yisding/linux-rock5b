// SPDX-License-Identifier: GPL-2.0-only
/*
 * The dual-core encoder handshake: which channel a frame waits on.
 *
 * Locking: rkvenc_dchs_lifecycle_lock covers patch-to-START against the peer's end.
 * Does not: start the encoder.
 */

#include "mpp.h"
#include "mpp_image.h"
#include "mpp_job.h"
#include "mpp_rkvenc2_dchs.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_session.h"

#define RK_MPP_RKVENC_MAX_DCHS_ID	4

static u32 rk_mpp_rkvenc_dchs_txid(u32 val)
{
	return (val & RK_MPP_RKVENC_DCHS_TXID_MASK) >>
	       RK_MPP_RKVENC_DCHS_TXID_SHIFT;
}

static u32 rk_mpp_rkvenc_dchs_rxid(u32 val)
{
	return (val & RK_MPP_RKVENC_DCHS_RXID_MASK) >>
	       RK_MPP_RKVENC_DCHS_RXID_SHIFT;
}

static u32 rk_mpp_rkvenc_dchs_set_txid(u32 val, u32 id)
{
	val &= ~RK_MPP_RKVENC_DCHS_TXID_MASK;
	val |= (id << RK_MPP_RKVENC_DCHS_TXID_SHIFT) &
	       RK_MPP_RKVENC_DCHS_TXID_MASK;

	return val;
}

static u32 rk_mpp_rkvenc_dchs_set_rxid(u32 val, u32 id)
{
	val &= ~RK_MPP_RKVENC_DCHS_RXID_MASK;
	val |= (id << RK_MPP_RKVENC_DCHS_RXID_SHIFT) &
	       RK_MPP_RKVENC_DCHS_RXID_MASK;

	return val;
}

static int rk_mpp_rkvenc_dchs_find_id(u32 valid)
{
	u32 id;

	for (id = 0; id < RK_MPP_RKVENC_MAX_DCHS_ID; id++) {
		if (valid & BIT(id))
			return id;
	}

	return -ENOSPC;
}

/*
 * Returns the mutex it took, or NULL when @job needs no DCHS serialization.
 * Most holders complete the job before unlocking, and completion can drop
 * the last job reference: once RK_MPP_JOB_DONE is published a poll, session
 * reset or close releases the session-list reference without taking any lock
 * held here, leaving the completing claim's put as the final one.  Unlock
 * through the returned pointer, which lives in the service, never through
 * @job.
 */
struct mutex *rk_mpp_rkvenc2_dchs_lifecycle_lock(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv;

	if (job->client_type != RK_MPP_DEVICE_RKVENC || !rk_mpp_job_hw(job) ||
	    !rk_mpp_job_hw(job)->ccu_node)
		return NULL;

	srv = job->session->srv;
	mutex_lock(&srv->rkvenc_dchs_lifecycle_lock);

	return &srv->rkvenc_dchs_lifecycle_lock;
}

void rk_mpp_rkvenc2_dchs_lifecycle_unlock(struct mutex *lock)
{
	if (lock)
		mutex_unlock(lock);
}

int rk_mpp_rkvenc2_dchs_patch(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_service *srv = job->session->srv;
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	struct rk_mpp_rkvenc_dchs_entry *entry;
	unsigned long flags;
	u32 id_valid = GENMASK(RK_MPP_RKVENC_MAX_DCHS_ID - 1, 0);
	u32 low;
	u32 patched;
	u32 core_id;
	u32 txid_orig;
	u32 rxid_orig;
	int txid_map;
	int rxid_map = -1;
	bool rxe_map;
	u32 i;

	if (job->client_type != RK_MPP_DEVICE_RKVENC || !hw)
		return 0;
	if (image->reg_words <= RK_MPP_RKVENC_DCHS_WORD)
		return 0;

	low = image->regs[RK_MPP_RKVENC_DCHS_WORD] | RK_MPP_RKVENC_DCHS_TXE;
	rk_mpp_job_resources(job)->rkvenc_dchs_value = low;
	rk_mpp_job_resources(job)->rkvenc_dchs_override_valid = true;

	if (!hw->ccu_node)
		return 0;

	lockdep_assert_held(&srv->rkvenc_dchs_lifecycle_lock);

	core_id = hw->core_id;
	if (core_id >= RK_MPP_RKVENC_MAX_DCHS_CORES) {
		dev_err_ratelimited(hw->dev,
				    "reject DCHS core %u: %d (max %u)\n",
				    core_id, -EINVAL,
				    RK_MPP_RKVENC_MAX_DCHS_CORES);
		return -EINVAL;
	}

	txid_orig = rk_mpp_rkvenc_dchs_txid(low);
	rxid_orig = rk_mpp_rkvenc_dchs_rxid(low);
	rxe_map = low & RK_MPP_RKVENC_DCHS_RXE;

	spin_lock_irqsave(&srv->rkvenc_dchs_lock, flags);

	entry = &srv->rkvenc_dchs[core_id];
	if (entry->job) {
		u32 owner_job = entry->job->id;
		u32 owner_session = upper_32_bits(entry->val);

		spin_unlock_irqrestore(&srv->rkvenc_dchs_lock, flags);
		dev_err_ratelimited(hw->dev,
				    "reject DCHS core %u: %d (held by job %u session %u)\n",
				    core_id, -EBUSY, owner_job, owner_session);
		return -EBUSY;
	}

	for (i = 0; i < RK_MPP_RKVENC_MAX_DCHS_CORES; i++) {
		u32 busy = lower_32_bits(srv->rkvenc_dchs[i].val);

		if (!srv->rkvenc_dchs[i].job)
			continue;

		id_valid &= ~BIT(rk_mpp_rkvenc_dchs_txid(busy));
		if (busy & RK_MPP_RKVENC_DCHS_RXE)
			id_valid &= ~BIT(rk_mpp_rkvenc_dchs_rxid(busy));
	}

	if (low & RK_MPP_RKVENC_DCHS_RXE) {
		for (i = 0; i < RK_MPP_RKVENC_MAX_DCHS_CORES; i++) {
			struct rk_mpp_rkvenc_dchs_entry *busy_entry =
				&srv->rkvenc_dchs[i];
			u32 busy = lower_32_bits(busy_entry->val);

			if (!busy_entry->job || i == core_id)
				continue;
			if ((u32)(busy_entry->val >> 32) != job->session->id)
				continue;
			if (rxid_orig != busy_entry->txid_orig)
				continue;

			rxid_map = rk_mpp_rkvenc_dchs_txid(busy);
			break;
		}
	}

	txid_map = rk_mpp_rkvenc_dchs_find_id(id_valid);
	if (txid_map < 0) {
		spin_unlock_irqrestore(&srv->rkvenc_dchs_lock, flags);
		dev_err_ratelimited(hw->dev,
				    "reject DCHS tx id for job %u session %u: %d (free id mask %#x)\n",
				    job->id, job->session->id, txid_map,
				    id_valid);
		return txid_map;
	}

	id_valid &= ~BIT(txid_map);

	if (rxid_map < 0)
		rxe_map = false;

	patched = rk_mpp_rkvenc_dchs_set_txid(low, txid_map);
	patched = rk_mpp_rkvenc_dchs_set_rxid(patched,
					       rxid_map >= 0 ? rxid_map : 0);
	if (rxe_map)
		patched |= RK_MPP_RKVENC_DCHS_RXE;
	else
		patched &= ~RK_MPP_RKVENC_DCHS_RXE;

	entry->job = job;
	entry->val = ((u64)job->session->id << 32) | patched;
	entry->txid_orig = txid_orig;
	rk_mpp_job_resources(job)->rkvenc_dchs_core_id = core_id;
	rk_mpp_job_resources(job)->rkvenc_dchs_active = true;
	rk_mpp_job_resources(job)->rkvenc_dchs_value = patched;

	spin_unlock_irqrestore(&srv->rkvenc_dchs_lock, flags);

	return 0;
}

void rk_mpp_rkvenc2_dchs_release(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	unsigned long flags;
	u32 core_id = rk_mpp_job_resources(job)->rkvenc_dchs_core_id;

	if (rk_mpp_job_resources(job)->rkvenc_dchs_active)
		lockdep_assert_held(&srv->rkvenc_dchs_lifecycle_lock);

	spin_lock_irqsave(&srv->rkvenc_dchs_lock, flags);
	if (rk_mpp_job_resources(job)->rkvenc_dchs_active) {
		if (core_id < RK_MPP_RKVENC_MAX_DCHS_CORES &&
		    srv->rkvenc_dchs[core_id].job == job)
			memset(&srv->rkvenc_dchs[core_id], 0,
			       sizeof(srv->rkvenc_dchs[core_id]));
		rk_mpp_job_resources(job)->rkvenc_dchs_active = false;
	}
	rk_mpp_job_resources(job)->rkvenc_dchs_override_valid = false;
	rk_mpp_job_resources(job)->rkvenc_dchs_value = 0;
	spin_unlock_irqrestore(&srv->rkvenc_dchs_lock, flags);
}
