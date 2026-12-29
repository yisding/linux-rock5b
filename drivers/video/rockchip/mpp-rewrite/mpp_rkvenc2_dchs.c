// SPDX-License-Identifier: GPL-2.0-only
/*
 * The handshake of the two encoder cores (DCHS).  A frame that needs rows of the
 * frame before it waits for them on a channel, while the other core encodes that one.
 *
 * Locking: srv->rkvenc_dchs_lock, which the start and the end of an encoder job take.
 * Does not: start the encoder.
 */

#include <linux/bitfield.h>

#include "mpp.h"
#include "mpp_image.h"
#include "mpp_job.h"
#include "mpp_rkvenc2_dchs.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_session.h"

#define RK_MPP_RKVENC_DCHS_IDS	4

/*
 * The job whose rows @job asks for with @rxid.  Userspace numbers the frames of a
 * session, so compare with the number that the other frame had there.
 *
 * Return: the job, or NULL if it is not running any more
 */
static const struct rk_mpp_job *
rk_mpp_rkvenc2_dchs_find_producer(const struct rk_mpp_job *job, u32 rxid)
{
	struct rk_mpp_service *srv = job->session->srv;
	const struct rk_mpp_job *peer;
	u32 word;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(srv->rkvenc_dchs); i++) {
		peer = srv->rkvenc_dchs[i];
		if (!peer || peer->session != job->session)
			continue;
		word = peer->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD];
		if (FIELD_GET(RK_MPP_RKVENC_DCHS_TXID_MASK, word) == rxid)
			return peer;
	}

	return NULL;
}

/* A number that no running job sends or waits on, or -ENOSPC. */
static int rk_mpp_rkvenc2_dchs_free_id(struct rk_mpp_service *srv)
{
	const struct rk_mpp_job *job;
	u32 used = 0;
	u32 value;
	int id;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(srv->rkvenc_dchs); i++) {
		job = srv->rkvenc_dchs[i];
		if (!job)
			continue;
		value = job->rkvenc2.dchs_value;
		used |= BIT(FIELD_GET(RK_MPP_RKVENC_DCHS_TXID_MASK, value));
		if (value & RK_MPP_RKVENC_DCHS_RXE)
			used |= BIT(FIELD_GET(RK_MPP_RKVENC_DCHS_RXID_MASK, value));
	}

	id = ffz(used);

	return id < RK_MPP_RKVENC_DCHS_IDS ? id : -ENOSPC;
}

/**
 * rk_mpp_rkvenc2_dchs_patch - work out the handshake register of a job
 * @job: an encoder job that is about to start on its core
 *
 * Frames of several sessions may be on the cores, and all of them number theirs
 * from 0.  So the job gets a number that is free, and waits for the one that its
 * producer got.  If that has finished, there is nothing to wait for.
 *
 * Return: 0, or a negative error; then the job has no channel
 */
int rk_mpp_rkvenc2_dchs_patch(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_service *srv = job->session->srv;
	const struct rk_mpp_job *producer = NULL;
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	const struct rk_mpp_job *owner;
	u32 value;
	int id;

	if (image->reg_words <= RK_MPP_RKVENC_DCHS_WORD)
		return 0;

	value = image->regs[RK_MPP_RKVENC_DCHS_WORD] | RK_MPP_RKVENC_DCHS_TXE;
	job->rkvenc2.dchs_value = value;
	job->rkvenc2.dchs_override_valid = true;
	if (!hw->ccu_node)
		return 0;

	lockdep_assert_held(&srv->rkvenc_dchs_lock);
	owner = srv->rkvenc_dchs[hw->core_id];
	if (owner) {
		dev_err_ratelimited(hw->dev,
				    "reject DCHS core %u: %d (held by job %u session %u)\n",
				    hw->core_id, -EBUSY, owner->id,
				    owner->session->id);
		return -EBUSY;
	}
	id = rk_mpp_rkvenc2_dchs_free_id(srv);
	if (id < 0) {
		dev_err_ratelimited(hw->dev,
				    "reject DCHS tx id for job %u session %u: %d\n",
				    job->id, job->session->id, id);
		return id;
	}

	if (value & RK_MPP_RKVENC_DCHS_RXE)
		producer = rk_mpp_rkvenc2_dchs_find_producer(job,
				FIELD_GET(RK_MPP_RKVENC_DCHS_RXID_MASK, value));
	value &= ~(RK_MPP_RKVENC_DCHS_TXID_MASK | RK_MPP_RKVENC_DCHS_RXID_MASK |
		   RK_MPP_RKVENC_DCHS_RXE);
	value |= FIELD_PREP(RK_MPP_RKVENC_DCHS_TXID_MASK, id);
	if (producer) {
		id = FIELD_GET(RK_MPP_RKVENC_DCHS_TXID_MASK,
			       producer->rkvenc2.dchs_value);
		value |= RK_MPP_RKVENC_DCHS_RXE |
			 FIELD_PREP(RK_MPP_RKVENC_DCHS_RXID_MASK, id);
	}

	job->rkvenc2.dchs_value = value;
	job->rkvenc2.dchs_active = true;
	srv->rkvenc_dchs[hw->core_id] = job;

	return 0;
}

/* Give back what the function above gave to @job, if it did. */
void rk_mpp_rkvenc2_dchs_release(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;

	if (job->rkvenc2.dchs_active) {
		lockdep_assert_held(&srv->rkvenc_dchs_lock);
		srv->rkvenc_dchs[rk_mpp_job_hw(job)->core_id] = NULL;
	}
	job->rkvenc2.dchs_active = false;
	job->rkvenc2.dchs_override_valid = false;
	job->rkvenc2.dchs_value = 0;
}
