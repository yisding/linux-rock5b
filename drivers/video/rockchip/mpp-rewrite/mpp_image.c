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
#include "mpp_debug.h"
#include "mpp_image.h"
#include "mpp_import.h"
#include "mpp_job.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_session.h"

/* What is particular to the client's kind of core; NULL for an unknown one. */
const struct rk_mpp_codec *rk_mpp_codec_for_type(u32 client_type)
{
	switch (client_type) {
	case RK_MPP_DEVICE_AV1DEC:
		return &rk_mpp_av1_codec;
	case RK_MPP_DEVICE_RKVDEC:
		return &rk_mpp_rkvdec2_codec;
	case RK_MPP_DEVICE_RKVENC:
		return &rk_mpp_rkvenc2_codec;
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

	if (!size || offset % sizeof(u32) || size % sizeof(u32))
		return -EINVAL;
	if (check_add_overflow(offset, size, &end))
		return -EOVERFLOW;

	for (i = 0; i < layout->region_count; i++) {
		const struct rk_mpp_reg_region_desc *region =
			&layout->regions[i];

		if (offset < region->abi_offset ||
		    end > region->abi_offset + region->size)
			continue;

		*region_index = i;
		*region_offset = offset - region->abi_offset;
		return 0;
	}

	return -ERANGE;
}

/*
 * Find the block with the @size bytes at @offset, as userspace counts them.
 * Without a known kind of core there is one block and its size is not known.
 * The job collects its messages all the same, and is refused when submitted.
 */
int rk_mpp_job_find_regs(const struct rk_mpp_job *job, u32 offset, u32 size,
			 u32 *region, u32 *region_offset)
{
	const struct rk_mpp_codec *codec = rk_mpp_codec_for_type(job->client_type);

	if (codec)
		return rk_mpp_reg_region_for_span(&codec->layout, offset, size,
						  region, region_offset);

	if (offset > RK_MPP_MAX_REG_IMAGE_BYTES ||
	    size > RK_MPP_MAX_REG_IMAGE_BYTES - offset)
		return -ENOMEM;
	*region = 0;
	*region_offset = offset;

	return 0;
}

static int rk_mpp_job_find_word(const struct rk_mpp_job *job, u32 index,
				u32 *region, u32 *region_offset)
{
	u32 offset;

	if (check_mul_overflow(index, (u32)sizeof(u32), &offset))
		return -EOVERFLOW;

	return rk_mpp_job_find_regs(job, offset, sizeof(u32), region,
				    region_offset);
}

VISIBLE_IF_KUNIT int
rk_mpp_request_check_rkvdec_perf_span(const struct rk_mpp_request *req)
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

/* Make a block of the image at least @reg_bytes long.  New words are zero. */
static int rk_mpp_job_ensure_region_bytes(struct rk_mpp_job *job,
					  u32 region_index, u32 reg_bytes)
{
	struct rk_mpp_reg_region *region =
		&job->reg_image.regions[region_index];
	u32 words = DIV_ROUND_UP(reg_bytes, sizeof(*region->regs));
	u32 *regs;

	if (reg_bytes <= region->reg_bytes)
		return 0;

	regs = krealloc_array(region->regs, words, sizeof(*regs),
			      GFP_KERNEL | __GFP_ZERO);
	if (!regs)
		return -ENOMEM;

	region->regs = regs;
	region->reg_words = words;
	region->reg_bytes = reg_bytes;

	return 0;
}

static int
rk_mpp_job_reg_word(struct rk_mpp_job *job, u32 index, bool create, u32 **word)
{
	u32 region;
	u32 offset;
	int ret;

	*word = NULL;
	ret = rk_mpp_job_find_word(job, index, &region, &offset);
	if (!ret && create)
		ret = rk_mpp_job_ensure_region_bytes(job, region,
						     offset + sizeof(u32));
	if (ret)
		return ret;
	*word = rk_mpp_region_word(&job->reg_image.regions[region], offset);

	return 0;
}

static int rk_mpp_job_fill_span(struct rk_mpp_job *job,
				const struct rk_mpp_request *req,
				struct rk_mpp_span *span)
{
	int ret;

	span->req = req;
	ret = rk_mpp_job_find_regs(job, req->offset, req->size, &span->region,
				   &span->offset);
	if (ret)
		return ret;

	return rk_mpp_job_ensure_region_bytes(job, span->region,
					      span->offset + req->size);
}

static int rk_mpp_job_store_reg_write(struct rk_mpp_job *job,
				      const struct rk_mpp_request *req,
				      const void *payload)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_span *span = &image->writes[image->write_count];
	int ret;

	ret = rk_mpp_job_fill_span(job, req, span);
	if (ret)
		return ret;
	memcpy((u8 *)image->regions[span->region].regs + span->offset, payload,
	       req->size);
	image->write_count++;

	return 0;
}

static int rk_mpp_job_store_reg_read(struct rk_mpp_job *job,
				     const struct rk_mpp_request *req)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_span *span = &image->reads[image->read_count];
	int ret;

	if (job->client_type == RK_MPP_DEVICE_RKVDEC &&
	    req->offset >= RK_MPP_RKVDEC_PERF_SEL_OFFSET) {
		ret = rk_mpp_request_check_rkvdec_perf_span(req);
		*span = (struct rk_mpp_span) {
			.req = req,
			.region = RK_MPP_PERF_REGION,
			.offset = req->offset - RK_MPP_RKVDEC_PERF_SEL_OFFSET,
		};
	} else {
		ret = rk_mpp_job_fill_span(job, req, span);
	}
	if (ret)
		return ret;
	image->read_count++;

	return 0;
}

static int rk_mpp_job_store_reg_offsets(struct rk_mpp_job *job,
					const struct rk_mpp_request *req,
					const void *payload)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	u32 count = req->size / sizeof(image->offsets[0]);

	if (req->size % sizeof(image->offsets[0]))
		return -EINVAL;
	if (count > ARRAY_SIZE(image->offsets) - image->offset_count)
		return -EINVAL;

	memcpy(&image->offsets[image->offset_count], payload, req->size);
	image->offset_count += count;

	return 0;
}

/* Later jobs of the session use the same row buffers until it names others. */
static int rk_mpp_job_store_rcb_info(struct rk_mpp_job *job,
				     const struct rk_mpp_request *req,
				     const void *payload)
{
	const struct rk_mpp_codec *codec = rk_mpp_codec_for_type(job->client_type);
	u32 limit = codec ? codec->rcb_limit : RK_MPP_MAX_RCB_ELEMS;
	struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_session *session = job->session;
	u32 count = req->size / sizeof(image->rcb_descs[0]);

	if (req->size % sizeof(image->rcb_descs[0]) || count > limit)
		return -EINVAL;

	memcpy(image->rcb_descs, payload, req->size);
	image->rcb_count = count;

	guard(mutex)(&session->lock);
	memcpy(session->rcb_descs, payload, req->size);
	session->rcb_count = count;

	return 0;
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

/* KUnit builds jobs without hardware, so the device may be NULL. */
static struct device *rk_mpp_job_dev(const struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);

	return hw ? hw->dev : NULL;
}

/*
 * Name the register a rejected job died on.  Userspace drives these paths, so
 * the log is ratelimited; the debug event and its counter are always recorded.
 */
static void rk_mpp_job_reject_reg(struct rk_mpp_job *job, u32 index, u32 offset,
				  const struct rk_mpp_import *import, int ret)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	size_t size = import && import->dmabuf ? import->dmabuf->size : 0;

	if (image->fail_index < 0)
		image->fail_index = index;

	dev_err_ratelimited(rk_mpp_job_dev(job),
			    "reject reg %u offset %#x: %d (dma-buf size %zu)\n",
			    index, offset, ret, size);
}

VISIBLE_IF_KUNIT int rk_mpp_job_hold_explicit_iova(struct rk_mpp_job *job, u32 index,
						   void *unused)
{
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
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

	if (!rk_mpp_job_hw(job))
		return -ENODEV;
	mutex_lock(&job->session->explicit_map_lock);
	import = rk_mpp_import_fd(job->session, fd, rk_mpp_job_hw(job),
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
			dev_notice_once(rk_mpp_job_dev(job),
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
	const struct rk_mpp_codec *codec = rk_mpp_codec_for_type(client_type);
	u32 bytes = codec ? codec->layout.regions[0].size :
			    RK_MPP_MAX_REG_IMAGE_BYTES;

	return bytes / sizeof(u32);
}

VISIBLE_IF_KUNIT bool rk_mpp_job_rkvdec_rcb_enabled(struct rk_mpp_job *job)
{
	u64 width;

	if (job->client_type != RK_MPP_DEVICE_RKVDEC ||
	    !rk_mpp_job_hw(job)->rcb.min_width)
		return true;

	width = job->codec_info[RK_MPP_DEC_INFO_WIDTH];

	return width >= rk_mpp_job_hw(job)->rcb.min_width;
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
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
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
		u32 *word;

		/*
		 * Bound against the client's own register region, not the
		 * generic image ceiling. The deeper check in
		 * rk_mpp_job_reg_word() uses the region size and returns
		 * -ERANGE, and session->rcb_descs is sticky, so a single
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

		ret = rk_mpp_job_reg_word(job, desc->index, true, &word);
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
		*word = lower_32_bits(rcb_iova);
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
	const struct rk_mpp_codec *codec = rk_mpp_codec_for_type(job->client_type);
	const struct rk_mpp_reg_image *image = &job->reg_image;
	bool has_format;
	u32 format = 0;
	u32 i;
	int ret;

	if (!codec)
		return -EINVAL;

	has_format = image->reg_words > codec->format_word;
	if (codec->table_per_format) {
		if (has_format)
			format = image->regs[codec->format_word] & 0x3ff;
		if (format >= codec->table_count)
			return -EINVAL;
		return rk_mpp_job_walk_table(job, &codec->tables[format],
					     fn, ctx);
	}

	if (codec->format_word && !has_format)
		return -EINVAL;
	for (i = 0; i < codec->table_count; i++) {
		ret = rk_mpp_job_walk_table(job, &codec->tables[i], fn, ctx);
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
	u32 i;

	for (i = 0; i < RK_MPP_MAX_REGIONS; i++) {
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

/* Put the registers that one message sends, or asks for, in the image. */
int rk_mpp_job_materialize_request(struct rk_mpp_job *job,
				   const struct rk_mpp_request *req,
				   const void *payload)
{
	if (!req->size)
		return 0;

	switch (req->cmd) {
	case MPP_CMD_SET_REG_WRITE:
		return rk_mpp_job_store_reg_write(job, req, payload);
	case MPP_CMD_SET_REG_READ:
		return rk_mpp_job_store_reg_read(job, req);
	case MPP_CMD_SET_REG_ADDR_OFFSET:
		return rk_mpp_job_store_reg_offsets(job, req, payload);
	case MPP_CMD_SET_RCB_INFO:
		return rk_mpp_job_store_rcb_info(job, req, payload);
	default:
		return 0;
	}
}

int rk_mpp_reg_image_word(const struct rk_mpp_job *job,
			  const struct rk_mpp_reg_image *image,
			  u32 index, const u32 **word)
{
	u32 region;
	u32 offset;
	int ret;

	*word = NULL;
	ret = rk_mpp_job_find_word(job, index, &region, &offset);
	if (ret)
		return ret;
	*word = rk_mpp_region_word(&image->regions[region], offset);

	return 0;
}
