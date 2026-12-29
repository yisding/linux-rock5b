// SPDX-License-Identifier: GPL-2.0-only
/*
 * Moving a validated register image to the core, and results back.
 *
 * Locking: the caller holds run_lock and the core is powered.
 * Does not: change the image, or start the core.
 */

#include "mpp.h"
#include "mpp_av1_regs.h"
#include "mpp_image.h"
#include "mpp_power.h"
#include "mpp_regio.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2_regs.h"

int rk_mpp_job_copy_readback(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	u32 i;

	for (i = 0; i < image->read_req_count; i++) {
		const struct rk_mpp_request *req = &image->read_reqs[i];
		const struct rk_mpp_reg_region *region;
		u32 region_index;
		u32 region_offset;
		int ret;

		if (rk_mpp_job_is_rkvdec_perf_read(job, req)) {
			u32 offset = req->offset - RK_MPP_RKVDEC_PERF_SEL_OFFSET;

			if (rk_mpp_request_check_rkvdec_perf_span(req))
				return -EINVAL;
			if (copy_to_user(req->data,
					 (u8 *)job->reg_result.rkvdec_perf_sel +
					 offset,
					 req->size))
				return -EFAULT;
			continue;
		}

		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		region = &job->reg_result.regions[region_index];
		if (region_offset > region->reg_bytes ||
		    req->size > region->reg_bytes - region_offset)
			return -EINVAL;
		if (copy_to_user(req->data, (u8 *)region->regs + region_offset,
				 req->size))
			return -EFAULT;
	}

	return 0;
}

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

int rk_mpp_job_store_result_word(struct rk_mpp_job *job, u32 offset,
				 u32 value)
{
	const struct rk_mpp_request req = {
		.offset = offset,
		.size = sizeof(value),
	};
	struct rk_mpp_reg_region *region;
	u32 region_index;
	u32 region_offset;

	if (offset % sizeof(u32))
		return -EINVAL;
	if (rk_mpp_job_request_reg_region(job, &req, &region_index,
					  &region_offset))
		return -EINVAL;

	region = &job->reg_result.regions[region_index];
	if (!region->regs || region_offset >= region->reg_bytes)
		return -EINVAL;

	region->regs[region_offset / sizeof(u32)] = value;
	return 0;
}

int rk_mpp_job_validate_readbacks(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image,
	struct rk_mpp_hw *hw)
{
	int ret;
	u32 i;

	for (i = 0; i < image->read_req_count; i++) {
		const struct rk_mpp_request *req = &image->read_reqs[i];
		u32 region_index;
		u32 region_offset;

		if (rk_mpp_job_is_rkvdec_perf_read(job, req)) {
			ret = rk_mpp_request_check_rkvdec_perf_span(req);
			if (ret)
				return ret;
			if (!rk_mpp_hw_reg_range_valid(hw, 0,
						       RK_MPP_RKVDEC_PERF_SEL_BASE,
						       4 * sizeof(u32)))
				return -EOPNOTSUPP;
			continue;
		}

		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		if (!rk_mpp_hw_reg_range_valid(hw, region_index,
					       region_offset, req->size))
			return -EOPNOTSUPP;
	}

	return 0;
}

static bool rk_mpp_job_write_span_covers(const struct rk_mpp_job *job,
					 u32 offset)
{
	u32 i;

	for (i = 0; i < job->req_cnt; i++) {
		const struct rk_mpp_request *req = &job->reqs[i].req;

		if (req->cmd != MPP_CMD_SET_REG_WRITE)
			continue;
		if (offset >= req->offset && offset - req->offset < req->size)
			return true;
	}

	return false;
}

int rk_mpp_job_validate_write_regs(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image,
	u32 start_offset)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	u32 i;

	for (i = 0; i < job->req_cnt; i++) {
		const struct rk_mpp_request *req = &job->reqs[i].req;
		const struct rk_mpp_reg_region *region;
		u32 region_index;
		u32 region_offset;
		int ret;

		if (req->cmd != MPP_CMD_SET_REG_WRITE || !req->size)
			continue;
		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		region = &image->regions[region_index];
		if (region_offset > region->reg_bytes ||
		    req->size > region->reg_bytes - region_offset)
			return -EINVAL;
		if (!rk_mpp_hw_reg_range_valid(hw, region_index,
					       region_offset, req->size))
			return -EINVAL;
	}

	return rk_mpp_job_write_span_covers(job, start_offset) ? 0 : -EINVAL;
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
	const struct rk_mpp_owned_write *owned = ctx;
	struct rk_mpp_activation_resources *resources =
		rk_mpp_job_resources(job);
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	const struct rk_mpp_request req = {
		.offset = index * sizeof(u32),
		.size = sizeof(u32),
	};
	const struct rk_mpp_reg_region *region;
	u32 region_index;
	u32 region_offset;
	u32 value = 0;

	/* The span loop wrote it, or holds it back as the start value. */
	if (req.offset == owned->start_offset ||
	    rk_mpp_job_write_span_covers(job, req.offset))
		return 0;
	if (rk_mpp_job_request_reg_region(job, &req, &region_index,
					  &region_offset))
		return 0;
	if (!(owned->written & BIT(region_index)))
		return 0;
	/* The AV1 AFBC block is programmed from the kernel's own config. */
	if (job->client_type == RK_MPP_DEVICE_AV1DEC &&
	    region_index == RK_MPP_AV1_AFBC_REGION)
		return 0;
	if (!rk_mpp_hw_reg_range_valid(hw, region_index, region_offset,
				       sizeof(u32)))
		return 0;

	region = &job->reg_image.regions[region_index];
	if (region_offset + sizeof(u32) <= region->reg_bytes)
		value = region->regs[region_offset / sizeof(u32)];
	if (job->client_type == RK_MPP_DEVICE_RKVENC &&
	    index == RK_MPP_RKVENC_DCHS_WORD &&
	    resources->rkvenc_dchs_override_valid)
		value = resources->rkvenc_dchs_value;

	writel_relaxed(value, hw->regs[region_index] + region_offset);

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
	const struct rk_mpp_reg_image *image = &job->reg_image;
	u32 pp_config = 0;
	int ret;

	ret = rk_mpp_job_walk_custom_addresses(job, rk_mpp_job_write_owned_word,
					       owned);
	if (ret)
		return ret;

	if (job->client_type == RK_MPP_DEVICE_RKVDEC) {
		rk_mpp_job_write_owned_word(job, RK_MPP_RKVDEC_REG_FMT, owned);
	} else if (job->client_type == RK_MPP_DEVICE_RKVENC) {
		rk_mpp_job_write_owned_word(job, RK_MPP_RKVENC_FMT_WORD, owned);
		rk_mpp_job_write_owned_word(job, RK_MPP_RKVENC_DCHS_WORD, owned);
	}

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

int rk_mpp_job_write_regs(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image,
	u32 start_offset, u32 *start_value)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_owned_write owned = { .start_offset = start_offset };
	u32 i;

	/* Task-register writes land in the core's own register file. */
	rk_mpp_hw_assert_powered(hw);
	for (i = 0; i < job->req_cnt; i++) {
		const struct rk_mpp_request *req = &job->reqs[i].req;
		const struct rk_mpp_reg_region *region;
		u32 region_index;
		u32 region_offset;
		u32 offset;
		u32 end;
		int ret;

		if (req->cmd != MPP_CMD_SET_REG_WRITE || !req->size)
			continue;
		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		region = &image->regions[region_index];
		if (region_offset > region->reg_bytes ||
		    req->size > region->reg_bytes - region_offset)
			return -EINVAL;
		if (!rk_mpp_hw_reg_range_valid(hw, region_index,
					       region_offset, req->size))
			return -EINVAL;
		owned.written |= BIT(region_index);

		end = req->offset + req->size;
		for (offset = req->offset; offset < end; offset += sizeof(u32)) {
			u32 local = region_offset + offset - req->offset;
			u32 value = region->regs[local / sizeof(u32)];
			struct rk_mpp_activation_resources *resources =
				rk_mpp_job_resources(job);

			/*
			 * AV1 AFBC control is derived from the validated VCD
			 * image below.  Never let a raw sparse-class request
			 * overwrite those kernel-owned addresses afterward.
			 */
			if (job->client_type == RK_MPP_DEVICE_AV1DEC &&
			    region_index == RK_MPP_AV1_AFBC_REGION)
				continue;
			if (job->client_type == RK_MPP_DEVICE_RKVENC &&
			    region_index == 0 &&
			    local / sizeof(u32) == RK_MPP_RKVENC_DCHS_WORD &&
			    resources->rkvenc_dchs_override_valid)
				value = resources->rkvenc_dchs_value;
			if (offset == start_offset) {
				*start_value = value;
				continue;
			}

			writel_relaxed(value, hw->regs[region_index] + local);
		}
	}

	return rk_mpp_job_write_owned_regs(job, &owned);
}

int rk_mpp_job_read_regs(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	u32 i;
	int ret;

	for (i = 0; i < image->read_req_count; i++) {
		const struct rk_mpp_request *req = &image->read_reqs[i];
		struct rk_mpp_reg_region *region;
		u32 region_index;
		u32 region_offset;
		u32 offset;
		u32 end;

		if (rk_mpp_job_is_rkvdec_perf_read(job, req)) {
			ret = rk_mpp_request_check_rkvdec_perf_span(req);
			if (ret)
				return ret;
			if (!rk_mpp_hw_reg_range_valid(hw, 0,
						       RK_MPP_RKVDEC_PERF_SEL_BASE,
						       4 * sizeof(u32)))
				return -EOPNOTSUPP;
			rk_mpp_rkvdec2_read_perf_sel(job, req);
			continue;
		}

		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		region = &job->reg_result.regions[region_index];
		if (region_offset > region->reg_bytes ||
		    req->size > region->reg_bytes - region_offset)
			return -EINVAL;
		if (!rk_mpp_hw_reg_range_valid(hw, region_index,
					       region_offset, req->size))
			return -EOPNOTSUPP;

		end = req->offset + req->size;
		for (offset = req->offset; offset < end; offset += sizeof(u32)) {
			u32 local = region_offset + offset - req->offset;

			region->regs[local / sizeof(u32)] =
				readl_relaxed(hw->regs[region_index] + local);
		}
	}

	return 0;
}
