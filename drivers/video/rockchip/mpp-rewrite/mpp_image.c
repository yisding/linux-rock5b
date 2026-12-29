// SPDX-License-Identifier: GPL-2.0-only
/*
 * A job's private register image: copying it in, replacing file descriptors with
 * addresses, offsets and row buffers. Memory only.
 *
 * Locking: none; one task owns the image until the job is queued, then it is read-only.
 * Does not: touch registers (mpp_regio.c).
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_av1_regs.h"
#include "mpp_debug.h"
#include "mpp_image.h"
#include "mpp_import.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2_regs.h"

#define RK_MPP_RKVENC_MAX_RCB_ELEMS	4

const struct rk_mpp_reg_layout rk_mpp_rkvenc2_reg_layout = {
	.region_count = 1,
	.regions = {
		{
			.abi_offset = 0,
			.size = RK_MPP_RKVENC2_MIN_REG_SIZE,
		},
	},
};

const struct rk_mpp_reg_layout rk_mpp_rkvdec2_reg_layout = {
	.region_count = 1,
	.regions = {
		{
			.abi_offset = 0,
			.size = RK_MPP_RKVDEC2_MIN_REG_SIZE,
		},
	},
};

const struct rk_mpp_reg_layout rk_mpp_av1_reg_layout = {
	.region_count = 3,
	.regions = {
		{
			.abi_offset = RK_MPP_AV1_VCD_ABI_OFFSET,
			.size = RK_MPP_AV1_VCD_MIN_REG_SIZE,
		},
		{
			.abi_offset = RK_MPP_AV1_CACHE_ABI_OFFSET,
			.size = RK_MPP_AV1_CACHE_MIN_REG_SIZE,
		},
		{
			.abi_offset = RK_MPP_AV1_AFBC_ABI_OFFSET,
			.size = RK_MPP_AV1_AFBC_MIN_REG_SIZE,
		},
	},
};

static const struct rk_mpp_reg_layout *
rk_mpp_reg_layout_for_type(u32 client_type)
{
	switch (client_type) {
	case RK_MPP_DEVICE_AV1DEC:
		return &rk_mpp_av1_reg_layout;
	case RK_MPP_DEVICE_RKVDEC:
		return &rk_mpp_rkvdec2_reg_layout;
	case RK_MPP_DEVICE_RKVENC:
		return &rk_mpp_rkvenc2_reg_layout;
	default:
		return NULL;
	}
}

VISIBLE_IF_KUNIT int
rk_mpp_reg_region_for_span(const struct rk_mpp_reg_layout *layout,
			   u32 offset, u32 size, u32 *region_index,
			   u32 *region_offset)
{
	u32 end;
	u32 i;

	if (!layout || !size || offset % sizeof(u32) ||
	    size % sizeof(u32))
		return -EINVAL;
	if (check_add_overflow(offset, size, &end))
		return -EOVERFLOW;

	for (i = 0; i < layout->region_count; i++) {
		const struct rk_mpp_reg_region_desc *region =
			&layout->regions[i];
		u32 region_end;

		if (check_add_overflow(region->abi_offset, region->size,
				       &region_end))
			return -EOVERFLOW;
		if (offset < region->abi_offset || end > region_end)
			continue;

		if (region_index)
			*region_index = i;
		if (region_offset)
			*region_offset = offset - region->abi_offset;
		return 0;
	}

	return -ERANGE;
}

/*
 * Per-codec register indices that carry a buffer address and therefore need fd
 * to IOVA translation. These are a property of the VDPU381 register file, not
 * a design choice: the sets match the vendor driver's trans_tbl_* tables in
 * mpp_rkvdec2.c element for element, because any driver that translated a
 * different set would program the hardware wrongly. Its H.264, H.265 and AVS2
 * tables hold the same registers, so they are one table here. The format
 * selector that chooses between them is RK_MPP_RKVDEC_REG_FMT.
 */
static const u16 rk_mpp_rkvdec_h26x_regs[] = {
	128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140,
	141, 142, 161, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172,
	173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184, 185,
	186, 187, 188, 189, 190, 191, 192, 193, 194, 195, 196, 197, 198,
	199,
};

static const u16 rk_mpp_rkvdec_vp9d_regs[] = {
	128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140,
	141, 142, 160, 162, 164, 165, 166, 167, 168, 169, 170, 171, 172,
	180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192,
	193, 194, 195, 196, 197, 198, 199,
};

#define RK_MPP_TRANS_TABLE(_regs, _base_words)				\
	{ .regs = _regs, .count = ARRAY_SIZE(_regs), .base_words = _base_words }

VISIBLE_IF_KUNIT const struct rk_mpp_trans_table rk_mpp_rkvdec_tables[] = {
	[RK_MPP_RKVDEC_FMT_H265D] = RK_MPP_TRANS_TABLE(rk_mpp_rkvdec_h26x_regs, 0),
	[RK_MPP_RKVDEC_FMT_H264D] = RK_MPP_TRANS_TABLE(rk_mpp_rkvdec_h26x_regs, 0),
	[RK_MPP_RKVDEC_FMT_VP9D] = RK_MPP_TRANS_TABLE(rk_mpp_rkvdec_vp9d_regs, 0),
	[RK_MPP_RKVDEC_FMT_AVS2] = RK_MPP_TRANS_TABLE(rk_mpp_rkvdec_h26x_regs, 0),
};

VISIBLE_IF_KUNIT const u16 rk_mpp_av1_vcd_regs[] = {
	65, 67, 69, 71, 73, 75, 77, 79, 81, 83, 85, 87, 89, 91,
	93, 95, 97, 99, 101, 103, 105, 107, 109, 111, 113, 115,
	117, 133, 135, 137, 139, 141, 143, 145, 147, 167, 169, 171,
	173, 175, 177, 179, 183, 190, 192, 194, 196, 198, 200, 202,
	204, 224, 226, 228, 230, 232, 234, 236, 238, 326, 328, 339,
	341, 348, 350, 505, 507,
};

VISIBLE_IF_KUNIT const u16 rk_mpp_av1_cache_regs[] = {
	13, 18, 23, 28, 33, 38, 43, 48, 53, 58, 63, 68, 73, 78, 83,
	88, 134, 135, 138, 139, 142, 143, 146, 147,
};

VISIBLE_IF_KUNIT const u16 rk_mpp_av1_afbc_regs[] = {
	32, 33, 34, 35, 48, 49, 50, 51, 96, 97, 98, 99,
};

/* VCD words, besides the output address, that size the AFBC output. */
static const u16 rk_mpp_av1_afbc_geometry_regs[] = {
	RK_MPP_AV1_DIMENSIONS_WORD,
	RK_MPP_AV1_BIT_DEPTH_WORD,
	RK_MPP_AV1_PADDING_WORD,
};

const struct rk_mpp_trans_table rk_mpp_av1_afbc_geometry =
	RK_MPP_TRANS_TABLE(rk_mpp_av1_afbc_geometry_regs, 0);

/* One table for each register region of rk_mpp_av1_reg_layout. */
VISIBLE_IF_KUNIT const struct rk_mpp_trans_table rk_mpp_av1_tables[] = {
	RK_MPP_TRANS_TABLE(rk_mpp_av1_vcd_regs,
			   RK_MPP_AV1_VCD_ABI_OFFSET / sizeof(u32)),
	RK_MPP_TRANS_TABLE(rk_mpp_av1_cache_regs,
			   RK_MPP_AV1_CACHE_ABI_OFFSET / sizeof(u32)),
	RK_MPP_TRANS_TABLE(rk_mpp_av1_afbc_regs,
			   RK_MPP_AV1_AFBC_ABI_OFFSET / sizeof(u32)),
};

static const u16 rk_mpp_rkvenc_pic_regs[] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
	12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
};

static const u16 rk_mpp_rkvenc_osd_regs[] = {
	20, 21, 22, 23, 24, 25, 26, 27,
};

/* H.264 and H.265 encoding use the same address registers. */
static const struct rk_mpp_trans_table rk_mpp_rkvenc_tables[] = {
	RK_MPP_TRANS_TABLE(rk_mpp_rkvenc_pic_regs, RK_MPP_RKVENC_PIC_BASE_WORDS),
	RK_MPP_TRANS_TABLE(rk_mpp_rkvenc_osd_regs, RK_MPP_RKVENC_OSD_BASE_WORDS),
};

static u32 rk_mpp_session_rcb_limit(const struct rk_mpp_session *session)
{
	if (session->client_type == RK_MPP_DEVICE_RKVENC)
		return RK_MPP_RKVENC_MAX_RCB_ELEMS;

	return RK_MPP_MAX_RCB_ELEMS;
}

VISIBLE_IF_KUNIT int rk_mpp_request_check_reg_span(const struct rk_mpp_request *req)
{
	if (!req->size)
		return 0;
	if (req->offset > RK_MPP_MAX_REG_IMAGE_BYTES ||
	    req->size > RK_MPP_MAX_REG_IMAGE_BYTES - req->offset)
		return -ENOMEM;

	return 0;
}

int rk_mpp_job_request_reg_region(struct rk_mpp_job *job,
				  const struct rk_mpp_request *req,
				  u32 *region_index, u32 *region_offset)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);

	if (!layout) {
		int ret = rk_mpp_request_check_reg_span(req);

		if (ret)
			return ret;
		*region_index = 0;
		*region_offset = req->offset;
		return 0;
	}

	return rk_mpp_reg_region_for_span(layout, req->offset, req->size,
					  region_index, region_offset);
}

bool rk_mpp_job_is_rkvdec_perf_read(struct rk_mpp_job *job,
				    const struct rk_mpp_request *req)
{
	return job->client_type == RK_MPP_DEVICE_RKVDEC &&
	       req->offset >= RK_MPP_RKVDEC_PERF_SEL_OFFSET;
}

int rk_mpp_request_check_rkvdec_perf_span(const struct rk_mpp_request *req)
{
	u32 max_size = RK_MPP_RKVDEC_PERF_SEL_NUM * sizeof(u32);
	u32 offset;

	if (!req->size)
		return 0;
	if (req->offset < RK_MPP_RKVDEC_PERF_SEL_OFFSET)
		return -EINVAL;
	if (req->offset % sizeof(u32) || req->size % sizeof(u32))
		return -EINVAL;

	offset = req->offset - RK_MPP_RKVDEC_PERF_SEL_OFFSET;
	if (offset > max_size || req->size > max_size - offset)
		return -ENOMEM;

	return 0;
}

static int rk_mpp_job_ensure_region_bytes(struct rk_mpp_job *job,
					  u32 region_index, u32 reg_bytes)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);
	struct rk_mpp_reg_region *region;
	u32 max_bytes = RK_MPP_MAX_REG_IMAGE_BYTES;
	u32 old_words;
	u32 new_words;
	size_t old_bytes;
	size_t new_bytes;
	u32 *regs;

	if (region_index >= RK_MPP_MAX_REGIONS)
		return -EINVAL;
	if (layout) {
		if (region_index >= layout->region_count)
			return -EINVAL;
		max_bytes = layout->regions[region_index].size;
	} else if (region_index) {
		return -EINVAL;
	}
	if (reg_bytes > max_bytes)
		return -ENOMEM;

	region = &image->regions[region_index];
	if (reg_bytes <= region->reg_bytes)
		return 0;

	old_words = region->reg_words;
	new_words = DIV_ROUND_UP(reg_bytes, sizeof(*region->regs));
	if (new_words > max_bytes / sizeof(*region->regs))
		return -ENOMEM;

	new_bytes = (size_t)new_words * sizeof(*region->regs);
	old_bytes = (size_t)old_words * sizeof(*region->regs);

	regs = krealloc(region->regs, new_bytes, GFP_KERNEL);
	if (!regs)
		return -ENOMEM;

	if (new_bytes > old_bytes)
		memset((u8 *)regs + old_bytes, 0, new_bytes - old_bytes);

	region->regs = regs;
	region->reg_words = new_words;
	region->reg_bytes = reg_bytes;

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_job_ensure_reg_bytes(struct rk_mpp_job *job, u32 reg_bytes)
{
	return rk_mpp_job_ensure_region_bytes(job, 0, reg_bytes);
}

static int
rk_mpp_job_reg_word(struct rk_mpp_job *job, u32 index, bool create, u32 **word)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);
	struct rk_mpp_reg_region *region;
	u32 absolute_offset;
	u32 region_offset;
	u32 region_index;
	int ret;

	*word = NULL;
	if (check_mul_overflow(index, (u32)sizeof(u32), &absolute_offset))
		return -EOVERFLOW;

	if (layout) {
		ret = rk_mpp_reg_region_for_span(layout, absolute_offset,
						 sizeof(u32), &region_index,
						 &region_offset);
		if (ret)
			return ret;
	} else {
		if (absolute_offset >= RK_MPP_MAX_REG_IMAGE_BYTES)
			return -ENOMEM;
		region_index = 0;
		region_offset = absolute_offset;
	}

	region = &job->reg_image.regions[region_index];
	if (create) {
		ret = rk_mpp_job_ensure_region_bytes(job, region_index,
						     region_offset + sizeof(u32));
		if (ret)
			return ret;
	} else if (region_offset >= region->reg_bytes) {
		return 0;
	}

	*word = &region->regs[region_offset / sizeof(u32)];
	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_job_store_reg_write(struct rk_mpp_job *job,
						const struct rk_mpp_job_req *job_req)
{
	const struct rk_mpp_request *req = &job_req->req;
	struct rk_mpp_reg_region *region;
	u32 region_index;
	u32 region_offset;
	u32 reg_end;
	int ret;

	if (!req->size)
		return 0;
	if (!job_req->payload)
		return -EINVAL;

	ret = rk_mpp_job_request_reg_region(job, req, &region_index,
					    &region_offset);
	if (ret)
		return ret;

	reg_end = region_offset + req->size;
	ret = rk_mpp_job_ensure_region_bytes(job, region_index, reg_end);
	if (ret)
		return ret;

	region = &job->reg_image.regions[region_index];
	memcpy((u8 *)region->regs + region_offset, job_req->payload,
	       req->size);

	return 0;
}

static int rk_mpp_job_store_reg_read(struct rk_mpp_job *job,
				     const struct rk_mpp_request *req)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	u32 region_index;
	u32 region_offset;
	u32 reg_end;
	int ret;

	if (!req->size)
		return 0;

	if (image->read_req_count >= ARRAY_SIZE(image->read_reqs))
		return -EINVAL;

	if (rk_mpp_job_is_rkvdec_perf_read(job, req)) {
		ret = rk_mpp_request_check_rkvdec_perf_span(req);
		if (ret)
			return ret;
		image->read_reqs[image->read_req_count++] = *req;
		return 0;
	}

	ret = rk_mpp_job_request_reg_region(job, req, &region_index,
					    &region_offset);
	if (ret)
		return ret;

	reg_end = region_offset + req->size;
	ret = rk_mpp_job_ensure_region_bytes(job, region_index, reg_end);
	if (ret)
		return ret;

	image->read_reqs[image->read_req_count++] = *req;

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_job_store_reg_offsets(struct rk_mpp_job *job,
						  const struct rk_mpp_job_req *job_req)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	const struct rk_mpp_request *req = &job_req->req;
	u32 count;

	if (!req->size)
		return 0;
	if (!job_req->payload)
		return -EINVAL;
	if (req->size % sizeof(image->offsets[0]))
		return -EINVAL;

	count = req->size / sizeof(image->offsets[0]);
	if (count > ARRAY_SIZE(image->offsets) - image->offset_count)
		return -EINVAL;

	memcpy(&image->offsets[image->offset_count], job_req->payload,
	       req->size);
	image->offset_count += count;

	return 0;
}

static int rk_mpp_job_store_rcb_info(struct rk_mpp_job *job,
				     const struct rk_mpp_job_req *job_req)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_session *session = job->session;
	const struct rk_mpp_request *req = &job_req->req;
	u32 count;
	u32 limit;

	if (!req->size)
		return 0;
	if (!job_req->payload)
		return -EINVAL;
	if (req->size % sizeof(image->rcb_descs[0]))
		return -EINVAL;

	limit = rk_mpp_session_rcb_limit(session);
	count = req->size / sizeof(image->rcb_descs[0]);
	if (count > limit)
		return -EINVAL;

	memcpy(image->rcb_descs, job_req->payload, req->size);
	image->rcb_count = count;

	mutex_lock(&session->lock);
	memcpy(session->rcb_descs, image->rcb_descs, req->size);
	session->rcb_count = count;
	mutex_unlock(&session->lock);

	return 0;
}

static int rk_mpp_job_ensure_reg_word(struct rk_mpp_job *job, u32 index)
{
	if (index >= RK_MPP_MAX_REG_IMAGE_BYTES / sizeof(u32))
		return -ENOMEM;

	return rk_mpp_job_ensure_reg_bytes(job, (index + 1) * sizeof(u32));
}

VISIBLE_IF_KUNIT struct rk_mpp_reg_binding *
rk_mpp_job_find_reg_binding(struct rk_mpp_job *job, u32 index)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	u32 i;

	for (i = 0; i < image->binding_count; i++) {
		if (image->bindings[i].index == index)
			return &image->bindings[i];
	}

	return NULL;
}

/*
 * Record the address the kernel put in register @index.  The binding takes over
 * the caller's reference to @import, which is dropped here on failure.
 */
VISIBLE_IF_KUNIT int rk_mpp_job_bind_reg(struct rk_mpp_job *job, u32 index,
					 struct rk_mpp_import *import, u32 offset,
					 dma_addr_t iova)
{
	struct rk_mpp_reg_image *image = &job->reg_image;

	if (image->binding_count == image->binding_capacity) {
		u32 capacity = max(16U, image->binding_capacity * 2);
		struct rk_mpp_reg_binding *bindings;

		bindings = krealloc_array(image->bindings, capacity,
					  sizeof(*image->bindings), GFP_KERNEL);
		if (!bindings) {
			rk_mpp_import_put(import);
			return -ENOMEM;
		}
		image->bindings = bindings;
		image->binding_capacity = capacity;
	}

	image->bindings[image->binding_count++] = (struct rk_mpp_reg_binding) {
		.index = index,
		.offset = offset,
		.import = import,
		.iova = iova,
	};

	return 0;
}

/*
 * Name the register a rejected job died on.  Userspace drives these paths, so
 * the log is ratelimited; the debug event and its counter are always recorded.
 * KUnit builds jobs without hardware, so the device pointer may be NULL.
 */
static void rk_mpp_job_reject_reg(struct rk_mpp_job *job, u32 index, u32 offset,
				  const struct rk_mpp_import *import, int ret)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	size_t size = import && import->dmabuf ? import->dmabuf->size : 0;

	if (image->fail_index < 0)
		image->fail_index = index;

	dev_err_ratelimited(job->current_activation->selected_hw ?
				job->current_activation->selected_hw->dev : NULL,
			    "reject reg %u offset %#x: %d (dma-buf size %zu)\n",
			    index, offset, ret, size);
}

VISIBLE_IF_KUNIT int rk_mpp_job_hold_explicit_iova(struct rk_mpp_job *job, u32 index,
						   void *unused)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_reg_binding *binding;
	struct rk_mpp_import *import;
	dma_addr_t iova;
	u32 *word;
	int ret;

	ret = rk_mpp_job_reg_word(job, index, false, &word);
	if (ret)
		return ret;
	if (!word)
		return 0;
	binding = rk_mpp_job_find_reg_binding(job, index);
	if (binding) {
		if (*word == lower_32_bits(binding->iova))
			return 0;
		rk_mpp_job_reject_reg(job, index, binding->offset,
				      binding->import, -ERANGE);
		return -ERANGE;
	}
	if (!hw)
		return -ENODEV;

	iova = *word;
	mutex_lock(&job->session->explicit_map_lock);
	mutex_lock(&job->session->lock);
	import = rk_mpp_find_iova_import_locked(job->session, hw, iova);
	if (import)
		refcount_inc(&import->refs);
	mutex_unlock(&job->session->lock);
	mutex_unlock(&job->session->explicit_map_lock);

	/* Zero is the hardware's conventional empty optional-address value. */
	if (!import) {
		if (!iova)
			return 0;
		rk_mpp_job_reject_reg(job, index, 0, NULL, -ERANGE);
		return -ERANGE;
	}

	return rk_mpp_job_bind_reg(job, index, import, iova - import->iova,
				   iova);
}

static void rk_mpp_job_drop_reg_offsets(struct rk_mpp_job *job, u32 index)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	u32 i;

	for (i = 0; i < image->offset_count; i++) {
		if (image->offsets[i].index == index)
			image->offsets[i].offset = 0;
	}
}

static int rk_mpp_job_translate_reg(struct rk_mpp_job *job, u32 index,
				    void *unused)
{
	struct rk_mpp_import *import;
	u32 *word;
	u32 embedded_offset;
	dma_addr_t iova;
	u32 raw;
	int fd;
	int ret;

	ret = rk_mpp_job_reg_word(job, index, false, &word);
	if (ret)
		return ret;
	if (!word)
		return 0;
	/* A userspace translation table may repeat an index. */
	if (rk_mpp_job_find_reg_binding(job, index))
		return 0;

	raw = *word;
	/*
	 * An empty address stays empty.  libmpp sends the reconstruction body's
	 * offset for every H.265 tile, also for a frame that writes no
	 * reconstruction and so has no buffer in that register.
	 */
	if (!raw) {
		rk_mpp_job_drop_reg_offsets(job, index);
		return 0;
	}
	if (job->flags & MPP_FLAGS_REG_NO_OFFSET) {
		if (raw > INT_MAX)
			return -EINVAL;
		fd = raw;
		embedded_offset = 0;
	} else {
		fd = raw & 0x3ff;
		embedded_offset = raw >> 10;
	}

	if (!fd)
		return 0;

	if (!job->current_activation->selected_hw)
		return -ENODEV;
	mutex_lock(&job->session->explicit_map_lock);
	import = rk_mpp_import_fd(job->session, fd,
				  job->current_activation->selected_hw,
				  job->session_seq);
	mutex_unlock(&job->session->explicit_map_lock);
	if (IS_ERR(import))
		return PTR_ERR(import);

	ret = rk_mpp_job_iova_at_offset(job, index, import, embedded_offset,
					&iova);
	if (ret) {
		rk_mpp_job_reject_reg(job, index, embedded_offset, import, ret);
		rk_mpp_import_put(import);
		return ret;
	}
	ret = rk_mpp_job_bind_reg(job, index, import, embedded_offset, iova);
	if (ret)
		return ret;
	*word = lower_32_bits(iova);

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_job_apply_reg_offsets(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	int ret;
	u32 i;

	for (i = 0; i < image->offset_count; i++) {
		struct rk_mpp_reg_binding *binding;
		dma_addr_t iova;
		u32 index = image->offsets[i].index;
		u32 *word;
		u32 offset;

		ret = rk_mpp_job_reg_word(job, index, true, &word);
		if (ret)
			return ret;

		binding = rk_mpp_job_find_reg_binding(job, index);
		if (!binding) {
			if (check_add_overflow(*word,
					       image->offsets[i].offset, &offset)) {
				rk_mpp_job_reject_reg(job, index,
						      image->offsets[i].offset,
						      NULL, -EOVERFLOW);
				return -EOVERFLOW;
			}
			*word = offset;
			continue;
		}

		if (check_add_overflow(binding->offset,
				       image->offsets[i].offset, &offset)) {
			rk_mpp_job_reject_reg(job, index,
					      image->offsets[i].offset,
					      binding->import, -EOVERFLOW);
			return -EOVERFLOW;
		}
		ret = rk_mpp_job_iova_at_offset(job, index, binding->import,
						offset, &iova);
		if (ret) {
			rk_mpp_job_reject_reg(job, index, offset,
					      binding->import, ret);
			return ret;
		}
		if (binding->import->dmabuf &&
		    offset == binding->import->dmabuf->size)
			dev_notice_once(job->current_activation->selected_hw ?
					 job->current_activation->selected_hw->dev : NULL,
					"reg %u points one past its mapping (offset %#x): libmpp before the 2026-04 bitstream-top fix does this, and it faults only if the hardware wraps\n",
					index, offset);

		binding->offset = offset;
		binding->iova = iova;
		*word = lower_32_bits(iova);
	}

	return 0;
}

/*
 * Words addressable in a client's primary register region, or the generic
 * image ceiling when the client has no declared layout.
 */
static u32 rk_mpp_client_reg_words(u32 client_type)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(client_type);

	if (!layout || !layout->region_count)
		return RK_MPP_MAX_REG_IMAGE_BYTES / sizeof(u32);

	return layout->regions[0].size / sizeof(u32);
}

VISIBLE_IF_KUNIT bool rk_mpp_job_rkvdec_rcb_enabled(struct rk_mpp_job *job)
{
	u64 width;

	if (job->client_type != RK_MPP_DEVICE_RKVDEC ||
	    !job->current_activation->selected_hw->rcb.min_width)
		return true;

	width = job->codec_info[RK_MPP_DEC_INFO_WIDTH];

	return width >= job->current_activation->selected_hw->rcb.min_width;
}

static const struct rk_mpp_rcb_desc *
rk_mpp_hw_find_rcb_desc(const struct rk_mpp_hw *hw, u32 index)
{
	u32 i;

	for (i = 0; i < hw->rcb.count; i++) {
		if (hw->rcb.descs[i].index == index)
			return &hw->rcb.descs[i];
	}

	return NULL;
}

VISIBLE_IF_KUNIT int rk_mpp_job_apply_rcb_info(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	DECLARE_BITMAP(used, RK_MPP_MAX_RCB_ELEMS) = {};
	dma_addr_t rcb_iova;
	u32 rcb_offset = 0;
	u32 i;
	int ret;

	if (!hw || !hw->rcb.size)
		return 0;

	if (!image->rcb_count)
		return 0;
	if (!rk_mpp_job_rkvdec_rcb_enabled(job))
		return 0;

	for (i = 0; i < image->rcb_count; i++) {
		const struct rk_mpp_rcb_desc *desc = &image->rcb_descs[i];
		const struct rk_mpp_rcb_desc *trusted;
		struct rk_mpp_reg_binding *binding;
		u32 max_words = rk_mpp_client_reg_words(job->client_type);
		u32 trusted_index;
		u32 next_offset;

		/*
		 * Bound against the client's own register region, not the
		 * generic image ceiling. The deeper check in
		 * rk_mpp_job_ensure_reg_word() uses the region size and returns
		 * -ENOMEM, and session->rcb_descs is sticky, so a single
		 * out-of-range descriptor otherwise killed every later job on
		 * that session. The BSP skips these (mpp_rkvdec2.c).
		 */
		trusted = rk_mpp_hw_find_rcb_desc(hw, desc->index);
		if (desc->index >= max_words || !trusted || !desc->size ||
		    desc->size > trusted->size)
			continue;
		trusted_index = trusted - hw->rcb.descs;
		if (test_bit(trusted_index, used))
			continue;
		/*
		 * The size supplied by userspace describes its expected workload, not
		 * a hardware access limit. Reserve the DT-trusted maximum so a short
		 * request cannot place the register at the end of the allocation and
		 * leave the engine free to run beyond it. Duplicate register entries
		 * are ignored rather than consuming another trusted extent.
		 */
		if (check_add_overflow(rcb_offset, trusted->size,
				       &next_offset) ||
		    next_offset > hw->rcb.size)
			continue;
		if (check_add_overflow(hw->rcb.iova,
				       (dma_addr_t)rcb_offset, &rcb_iova))
			return -EOVERFLOW;

		ret = rk_mpp_job_ensure_reg_word(job, desc->index);
		if (ret) {
			/*
			 * Recorded here rather than at the call site: this now
			 * runs inside rk_mpp_job_translate_reg_image(), whose
			 * own failure event would otherwise absorb it.
			 */
			rk_mpp_debug_record_job(job, RK_MPP_DEBUG_RCB_FAIL, ret,
						0, image->rcb_count);
			return ret;
		}

		binding = rk_mpp_job_find_reg_binding(job, desc->index);
		if (binding) {
			/* The client's buffer stays held until release. */
			binding->iova = rcb_iova;
		} else {
			ret = rk_mpp_job_bind_reg(job, desc->index, NULL, 0,
						  rcb_iova);
			if (ret)
				return ret;
		}
		image->regs[desc->index] = lower_32_bits(rcb_iova);
		__set_bit(trusted_index, used);
		rcb_offset = next_offset;
	}

	return 0;
}

int rk_mpp_job_walk_table(struct rk_mpp_job *job,
			  const struct rk_mpp_trans_table *table,
			  rk_mpp_reg_fn fn, void *ctx)
{
	u32 i;
	int ret;

	for (i = 0; i < table->count; i++) {
		ret = fn(job, table->base_words + table->regs[i], ctx);
		if (ret)
			return ret;
	}

	return 0;
}

/* The address registers the client declared with MPP_CMD_INIT_TRANS_TABLE. */
int rk_mpp_job_walk_custom_addresses(struct rk_mpp_job *job,
				     rk_mpp_reg_fn fn, void *ctx)
{
	const struct rk_mpp_trans_table table = {
		.regs = job->trans_table,
		.count = job->trans_count,
	};

	return rk_mpp_job_walk_table(job, &table, fn, ctx);
}

/* The address registers of the codec the image selects. */
int rk_mpp_job_walk_codec_addresses(struct rk_mpp_job *job,
				    rk_mpp_reg_fn fn, void *ctx)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	const struct rk_mpp_trans_table *table;
	u32 table_count = 1;
	u32 fmt = 0;
	int ret;

	switch (job->client_type) {
	case RK_MPP_DEVICE_AV1DEC:
		table = rk_mpp_av1_tables;
		table_count = ARRAY_SIZE(rk_mpp_av1_tables);
		break;
	case RK_MPP_DEVICE_RKVDEC:
		if (image->reg_words > RK_MPP_RKVDEC_REG_FMT)
			fmt = image->regs[RK_MPP_RKVDEC_REG_FMT] & 0x3ff;
		if (fmt >= ARRAY_SIZE(rk_mpp_rkvdec_tables))
			return -EINVAL;
		table = &rk_mpp_rkvdec_tables[fmt];
		break;
	case RK_MPP_DEVICE_RKVENC:
		if (image->reg_words <= RK_MPP_RKVENC_FMT_WORD)
			return -EINVAL;
		table = rk_mpp_rkvenc_tables;
		table_count = ARRAY_SIZE(rk_mpp_rkvenc_tables);
		break;
	default:
		return -EINVAL;
	}

	for (; table_count; table_count--, table++) {
		ret = rk_mpp_job_walk_table(job, table, fn, ctx);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * Run @fn on every register that carries a buffer address.  Translation,
 * validation and register programming use the same walk, so a register cannot
 * be known to one of them and missed by another.
 */
static int rk_mpp_job_walk_addresses(struct rk_mpp_job *job, rk_mpp_reg_fn fn,
				     void *ctx)
{
	int ret;

	ret = rk_mpp_job_walk_custom_addresses(job, fn, ctx);
	if (ret)
		return ret;

	return rk_mpp_job_walk_codec_addresses(job, fn, ctx);
}

static void rk_mpp_import_sync_for_device(const struct rk_mpp_import *import)
{
	size_t offset;

	/* One IOVA span over scattered pages, so clean them one by one. */
	for (offset = 0; offset < import->dmabuf->size; offset += PAGE_SIZE)
		dma_sync_single_for_device(import->dev, import->iova + offset,
					   PAGE_SIZE, DMA_TO_DEVICE);
}

/*
 * Write the CPU's view of the source frame and of the OSD bitmaps drawn over it
 * back to memory for the encoder.
 *
 * An import is mapped, and so cleaned, only when its fd is first seen, but a
 * frame pool rewrites the same few buffers for every frame.  Mainline heaps
 * are cached, and a caller that never asked for a cacheable buffer has no
 * reason to issue DMA_BUF_IOCTL_SYNC.
 */
void rk_mpp_job_sync_rkvenc_inputs(const struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	const struct rk_mpp_import *synced = NULL;
	u32 i;

	if (job->client_type != RK_MPP_DEVICE_RKVENC)
		return;

	for (i = 0; i < image->binding_count; i++) {
		const struct rk_mpp_reg_binding *binding = &image->bindings[i];

		if ((binding->index < RK_MPP_RKVENC_SRC0_WORD ||
		     binding->index > RK_MPP_RKVENC_SRC2_WORD) &&
		    binding->index < RK_MPP_RKVENC_OSD_BASE_WORDS)
			continue;
		/* Planes, and regions, are normally offsets into one buffer. */
		if (!binding->import || binding->import == synced)
			continue;
		synced = binding->import;
		rk_mpp_import_sync_for_device(synced);
	}
}

VISIBLE_IF_KUNIT int rk_mpp_job_validate_explicit_iovas(struct rk_mpp_job *job)
{
	return rk_mpp_job_walk_addresses(job, rk_mpp_job_hold_explicit_iova,
					 NULL);
}

static bool rk_mpp_job_has_reg_image(const struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);
	u32 region_count = layout ? layout->region_count : 1;
	u32 i;

	for (i = 0; i < region_count; i++) {
		if (job->reg_image.regions[i].reg_words)
			return true;
	}

	return false;
}

int rk_mpp_job_translate_reg_image(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	bool no_trans = job->flags & MPP_FLAGS_REG_FD_NO_TRANS;
	int ret;

	if (image->translated)
		return 0;
	if (!rk_mpp_job_has_reg_image(job) && !image->offset_count &&
	    !image->rcb_count)
		return 0;

	image->fail_index = -1;

	if (!no_trans && rk_mpp_job_has_reg_image(job)) {
		ret = rk_mpp_job_walk_addresses(job, rk_mpp_job_translate_reg,
						NULL);
		if (ret)
			return ret;
	}

	/*
	 * SET_REG_ADDR_OFFSET is part of the register-image contract, not an
	 * fd-translation side effect, so it applies to caller-supplied IOVAs
	 * too. The forward port silently skipped it in NO_TRANS mode.
	 */
	ret = rk_mpp_job_apply_reg_offsets(job);
	if (ret)
		return ret;

	/*
	 * RCB has to land before the revalidation below, not after this whole
	 * function. It is the only writer of image->regs[] whose index comes
	 * from userspace, so running it afterwards left it able to rewrite any
	 * word the revalidation had just approved -- including the format
	 * selector that chooses which address table gets validated.
	 */
	ret = rk_mpp_job_apply_rcb_info(job);
	if (ret)
		return ret;

	/*
	 * Offsets are applied after fd translation for BSP ABI compatibility.
	 * Validate the final address-table values against retained imports, so
	 * neither a caller-supplied IOVA nor an optional zero fd plus a later
	 * offset can become an unretained literal DMA address.
	 */
	if (no_trans || rk_mpp_job_has_reg_image(job)) {
		ret = rk_mpp_job_validate_explicit_iovas(job);
		if (ret)
			return ret;
	}

	image->translated = true;

	return 0;
}

int rk_mpp_job_materialize_request(struct rk_mpp_job *job,
				   const struct rk_mpp_job_req *job_req)
{
	switch (job_req->req.cmd) {
	case MPP_CMD_SET_REG_WRITE:
		return rk_mpp_job_store_reg_write(job, job_req);
	case MPP_CMD_SET_REG_READ:
		return rk_mpp_job_store_reg_read(job, &job_req->req);
	case MPP_CMD_SET_REG_ADDR_OFFSET:
		return rk_mpp_job_store_reg_offsets(job, job_req);
	case MPP_CMD_SET_RCB_INFO:
		return rk_mpp_job_store_rcb_info(job, job_req);
	default:
		return 0;
	}
}

int rk_mpp_reg_image_word(const struct rk_mpp_job *job,
			  const struct rk_mpp_reg_image *image,
			  u32 index, const u32 **word)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);
	u32 absolute_offset;
	u32 region_offset;
	u32 region_index;
	int ret;

	*word = NULL;
	if (check_mul_overflow(index, (u32)sizeof(u32), &absolute_offset))
		return -EOVERFLOW;
	if (layout) {
		ret = rk_mpp_reg_region_for_span(layout, absolute_offset,
						 sizeof(u32), &region_index,
						 &region_offset);
		if (ret)
			return ret;
	} else {
		region_index = 0;
		region_offset = absolute_offset;
	}
	if (region_index >= RK_MPP_MAX_REGIONS ||
	    region_offset >= image->regions[region_index].reg_bytes)
		return 0;
	*word = &image->regions[region_index]
			.regs[region_offset / sizeof(u32)];

	return 0;
}
