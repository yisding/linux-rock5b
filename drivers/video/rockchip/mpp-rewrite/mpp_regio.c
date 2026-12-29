// SPDX-License-Identifier: GPL-2.0-only
/*
 * Moving a validated register image to the core, and results back.
 *
 * Locking: to reach registers the caller holds run_lock and the core is powered.
 * The functions that only check a job or move its results need neither.
 * Does not: change the image, or start the core.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_av1_regs.h"
#include "mpp_image.h"
#include "mpp_job.h"
#include "mpp_power.h"
#include "mpp_regio.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2_regs.h"

bool rk_mpp_hw_reg_range_valid(struct rk_mpp_hw *hw, u32 region,
			       u32 offset, u32 size)
{
	if (region >= RK_MPP_MAX_HW_REGS || !hw->regs[region])
		return false;
	if (offset > hw->reg_size[region] ||
	    size > hw->reg_size[region] - offset)
		return false;

	return true;
}

static bool rk_mpp_hw_has_span(struct rk_mpp_hw *hw,
			       const struct rk_mpp_span *span)
{
	/* One register selects the counters, three more show them. */
	if (span->region == RK_MPP_PERF_REGION)
		return rk_mpp_hw_reg_range_valid(hw, 0,
						 RK_MPP_RKVDEC_PERF_SEL_BASE,
						 4 * sizeof(u32));

	return rk_mpp_hw_reg_range_valid(hw, span->region, span->offset,
					 span->req->size);
}

static bool rk_mpp_image_write_covers(const struct rk_mpp_reg_image *image,
				      u32 offset)
{
	u32 i;

	for (i = 0; i < image->write_count; i++) {
		const struct rk_mpp_request *req = image->writes[i].req;

		if (offset >= req->offset && offset - req->offset < req->size)
			return true;
	}

	return false;
}

/**
 * rk_mpp_job_validate_regs - does the core have the registers that a job names?
 * @job: a job that has a core
 * @start_offset: the register that starts this kind of core
 *
 * Return: 0; -EOPNOTSUPP if there is nothing to read back where userspace wants
 * it; -EINVAL if there is nothing to write, or if nothing would start the core
 */
int rk_mpp_job_validate_regs(struct rk_mpp_job *job, u32 start_offset)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	u32 i;

	for (i = 0; i < image->read_count; i++) {
		if (!rk_mpp_hw_has_span(hw, &image->reads[i]))
			return -EOPNOTSUPP;
	}
	for (i = 0; i < image->write_count; i++) {
		if (!rk_mpp_hw_has_span(hw, &image->writes[i]))
			return -EINVAL;
	}

	return rk_mpp_image_write_covers(image, start_offset) ? 0 : -EINVAL;
}

/* Where the values of a span that is read are kept until userspace asks. */
static u32 *rk_mpp_job_span_result(struct rk_mpp_job *job,
				   const struct rk_mpp_span *span)
{
	const struct rk_mpp_reg_region *region;

	if (span->region == RK_MPP_PERF_REGION)
		return &job->reg_result.rkvdec_perf_sel[span->offset / sizeof(u32)];

	/* rk_mpp_job_alloc_result() made it as long as the image. */
	region = &job->reg_result.regions[span->region];
	if (WARN_ON_ONCE(span->offset + span->req->size > region->reg_bytes))
		return NULL;

	return rk_mpp_region_word(region, span->offset);
}

int rk_mpp_job_copy_readback(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	u32 i;

	for (i = 0; i < image->read_count; i++) {
		const struct rk_mpp_span *span = &image->reads[i];
		const u32 *values = rk_mpp_job_span_result(job, span);

		if (!values)
			return -EINVAL;
		if (copy_to_user(span->req->data, values, span->req->size))
			return -EFAULT;
	}

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_job_store_result_word(struct rk_mpp_job *job,
						  u32 offset, u32 value)
{
	u32 region;
	u32 region_offset;
	u32 *word;

	if (rk_mpp_job_find_regs(job, offset, sizeof(value), &region,
				 &region_offset))
		return -EINVAL;
	word = rk_mpp_region_word(&job->reg_result.regions[region],
				  region_offset);
	if (!word)
		return -EINVAL;
	*word = value;

	return 0;
}

/* Write one word of the image, unless the kernel has its own idea of it. */
static void rk_mpp_job_write_word(struct rk_mpp_job *job, u32 region,
				  u32 offset, u32 value)
{
	/*
	 * mpp_av1_afbc.c derives this block from the validated VCD image.
	 * Never let a raw sparse-class request overwrite those kernel-owned
	 * addresses afterward.
	 */
	if (job->client_type == RK_MPP_DEVICE_AV1DEC &&
	    region == RK_MPP_AV1_AFBC_REGION)
		return;
	if (job->client_type == RK_MPP_DEVICE_RKVENC &&
	    offset == RK_MPP_RKVENC_DCHS_WORD * sizeof(u32) &&
	    job->rkvenc2.dchs_override_valid)
		value = job->rkvenc2.dchs_value;

	writel_relaxed(value, rk_mpp_job_hw(job)->regs[region] + offset);
}

/* What the span loop did: the word it held back and the blocks it wrote. */
struct rk_mpp_owned_write {
	u32 start_offset;
	u32 written;	/* one bit per register block */
};

/*
 * Program one kernel-answered word from the validated image when no
 * SET_REG_WRITE span carries it.  A word the image does not reach is the
 * validated empty value, zero.  A block the job leaves alone altogether (only
 * the AV1 L2 cache can be, the start word pins the others) is not touched here
 * either.
 */
static int rk_mpp_job_write_owned_word(struct rk_mpp_job *job, u32 index,
				       void *ctx)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	const struct rk_mpp_owned_write *owned = ctx;
	u32 abi_offset = index * sizeof(u32);
	const u32 *word;
	u32 region;
	u32 offset;

	/* The span loop wrote it, or holds it back as the start value. */
	if (abi_offset == owned->start_offset ||
	    rk_mpp_image_write_covers(image, abi_offset))
		return 0;
	if (rk_mpp_job_find_regs(job, abi_offset, sizeof(u32), &region,
				 &offset))
		return 0;
	if (!(owned->written & BIT(region)) ||
	    !rk_mpp_hw_reg_range_valid(rk_mpp_job_hw(job), region, offset,
				       sizeof(u32)))
		return 0;

	word = rk_mpp_region_word(&image->regions[region], offset);
	rk_mpp_job_write_word(job, region, offset, word ? *word : 0);

	return 0;
}

/*
 * Translation and provenance checks run on the job-private image, while the
 * span loop in rk_mpp_job_write_regs() programs only the words userspace
 * chose to send, and nothing scrubs a core's register file between jobs.  A
 * word left out of every span would therefore keep what the previous job on
 * this core programmed: an IOVA this job neither validated nor retains,
 * possibly of another session's still-mapped buffer.
 *
 * Close that by making the words the kernel answers for a function of the
 * image alone: the format selector that chose the address table (a stale
 * selector would make the hardware consult a table that was never checked),
 * every register of that table and of the custom table, the encoder's
 * dual-core handshake word, and the AV1 words the AFBC decision is taken
 * from.  Other registers a job omits keep their previous value, as in the
 * BSP; they carry no address.
 */
static int rk_mpp_job_write_owned_regs(struct rk_mpp_job *job,
				       struct rk_mpp_owned_write *owned)
{
	const struct rk_mpp_codec *codec = rk_mpp_codec_for_type(job->client_type);
	const struct rk_mpp_reg_image *image = &job->reg_image;
	u32 pp_config = 0;
	int ret;

	if (!codec)
		return -EINVAL;

	ret = rk_mpp_job_walk_custom_addresses(job, rk_mpp_job_write_owned_word,
					       owned);
	if (ret)
		return ret;

	ret = rk_mpp_job_walk_table(job, &codec->owned,
				    rk_mpp_job_write_owned_word, owned);
	if (ret)
		return ret;

	ret = rk_mpp_job_walk_codec_addresses(job, rk_mpp_job_write_owned_word,
					      owned);
	if (ret || job->client_type != RK_MPP_DEVICE_AV1DEC)
		return ret;

	/*
	 * The post-processor word decides whether the kernel programs the AFBC
	 * block, and the geometry words size the output that block is then
	 * given.  A stale tile mode could run the block on an earlier job's
	 * addresses; stale geometry could outgrow the span the output buffer
	 * was checked against.
	 */
	rk_mpp_job_write_owned_word(job, RK_MPP_AV1_PP_CONFIG_WORD, owned);
	if (image->reg_words > RK_MPP_AV1_PP_CONFIG_WORD)
		pp_config = image->regs[RK_MPP_AV1_PP_CONFIG_WORD];
	if ((pp_config & RK_MPP_AV1_PP_TILE_MASK) != RK_MPP_AV1_PP_TILE_16X16)
		return 0;

	return rk_mpp_job_walk_table(job, &rk_mpp_av1_afbc_geometry,
				     rk_mpp_job_write_owned_word, owned);
}

/*
 * Program the core with the image of @job, except for the register that would
 * start it, at @start_offset: its value goes to @start_value.
 */
int rk_mpp_job_write_regs(struct rk_mpp_job *job, u32 start_offset,
			  u32 *start_value)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	struct rk_mpp_owned_write owned = { .start_offset = start_offset };
	u32 i;

	/* Task-register writes land in the core's own register file. */
	rk_mpp_hw_assert_powered(hw);
	for (i = 0; i < image->write_count; i++) {
		const struct rk_mpp_span *span = &image->writes[i];
		const u32 *values = rk_mpp_region_word(&image->regions[span->region],
						       span->offset);
		u32 pos;

		/* The job was validated for this core. */
		if (WARN_ON_ONCE(!values || !rk_mpp_hw_has_span(hw, span)))
			return -EINVAL;
		owned.written |= BIT(span->region);

		for (pos = 0; pos < span->req->size; pos += sizeof(u32)) {
			u32 value = values[pos / sizeof(u32)];

			if (span->req->offset + pos == start_offset)
				*start_value = value;
			else
				rk_mpp_job_write_word(job, span->region,
						      span->offset + pos,
						      value);
		}
	}

	return rk_mpp_job_write_owned_regs(job, &owned);
}

/* The decoder shows three of its performance counters at a time. */
static void rk_mpp_job_read_perf_sel(struct rk_mpp_job *job,
				     const struct rk_mpp_span *span)
{
	void __iomem *regs = rk_mpp_job_hw(job)->regs[0];
	u32 *values = job->reg_result.rkvdec_perf_sel;
	u32 start = span->offset / sizeof(u32);
	u32 end = start + span->req->size / sizeof(u32);
	u32 i;

	for (i = start; i < end; i += 3) {
		u32 sel0 = i;
		u32 sel1 = i + 1 < end ? i + 1 : 0;
		u32 sel2 = i + 2 < end ? i + 2 : 0;

		writel_relaxed(RK_MPP_RKVDEC_SET_PERF_SEL(sel0, sel1, sel2),
			       regs + RK_MPP_RKVDEC_PERF_SEL_BASE);
		values[sel0] = readl_relaxed(regs + RK_MPP_RKVDEC_SEL_VAL0_BASE);
		if (sel1)
			values[sel1] = readl_relaxed(regs +
						     RK_MPP_RKVDEC_SEL_VAL1_BASE);
		if (sel2)
			values[sel2] = readl_relaxed(regs +
						     RK_MPP_RKVDEC_SEL_VAL2_BASE);
	}
}

/*
 * Keep what the core has for userspace.  Its status register is clear by now, so
 * the word at @status_offset becomes the @status that the interrupt handler read.
 */
int rk_mpp_job_read_regs(struct rk_mpp_job *job, u32 status_offset, u32 status)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	u32 i;

	for (i = 0; i < image->read_count; i++) {
		const struct rk_mpp_span *span = &image->reads[i];
		u32 *values = rk_mpp_job_span_result(job, span);
		u32 pos;

		/* The job was validated for this core. */
		if (!values || WARN_ON_ONCE(!rk_mpp_hw_has_span(hw, span)))
			return -EINVAL;
		if (span->region == RK_MPP_PERF_REGION) {
			rk_mpp_job_read_perf_sel(job, span);
			continue;
		}

		for (pos = 0; pos < span->req->size; pos += sizeof(u32))
			values[pos / sizeof(u32)] =
				readl_relaxed(hw->regs[span->region] +
					      span->offset + pos);
	}

	return rk_mpp_job_store_result_word(job, status_offset, status);
}
