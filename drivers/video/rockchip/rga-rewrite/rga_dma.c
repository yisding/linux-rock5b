// SPDX-License-Identifier: GPL-2.0-only
/*
 * What a mapped scatterlist must look like for an engine: within 32 bits, and
 * for an engine that takes one address, without a gap.
 *
 * Pure checks.  Whoever mapped the list unmaps it when they fail.
 */

#include "rga_drv.h"

int rk_rga_check_iova_span(dma_addr_t iova, size_t size,
			   const char *source, bool log_errors)
{
	u64 end;

	if (!size)
		return -EINVAL;

	if (check_add_overflow((u64)iova, (u64)size - 1, &end) ||
	    iova > U32_MAX || end > U32_MAX) {
		if (log_errors)
			pr_err("reject %s DMA mapping: 32-bit IOVA span overflow, iova=%pad size=%zu end=%#llx\n",
			       source, &iova, size, end);
		return -EOVERFLOW;
	}

	return 0;
}

int rk_rga_check_dma_sgt(struct sg_table *sgt, const char *source,
			 size_t required_size, dma_addr_t *iova_out,
			 bool log_errors)
{
	struct scatterlist *sg;
	dma_addr_t base = 0;
	u64 expected = 0;
	size_t size = 0;
	unsigned int i;

	/*
	 * Every rejection below is logged under log_errors, because the only
	 * caller that expects a failure -- the RGA2 multi-SG fallback in
	 * rk_rga_job_map_import() -- passes false, and a submit that fails
	 * without saying why costs a full conformance run to notice.  The
	 * errno matters as much as the message: that fallback re-checks only
	 * -EOPNOTSUPP and -EOVERFLOW, so an -EINVAL from here skips it and
	 * fails the job outright.
	 *
	 * Rate-limited because this is per-job on the submit path, and a
	 * userspace loop submitting a permanently invalid mapping would
	 * otherwise flood the kernel log.
	 */
	if (!sgt || !sgt->sgl) {
		if (log_errors)
			pr_err_ratelimited("reject %s DMA mapping: no scatter-gather table\n",
					   source);
		return -EINVAL;
	}
	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t addr = sg_dma_address(sg);
		size_t len = sg_dma_len(sg);

		if (!len) {
			if (log_errors)
				pr_err_ratelimited("reject %s DMA mapping: segment %u has zero length, nents=%u, orig_nents=%u\n",
						   source, i, sgt->nents,
						   sgt->orig_nents);
			return -EINVAL;
		}
		if (!i)
			base = addr;
		else if ((u64)addr != expected) {
			if (log_errors)
				pr_err_ratelimited("reject %s DMA mapping: segment %u is not adjacent, expected %#llx, got %pad, nents=%u, orig_nents=%u\n",
						   source, i, expected, &addr,
						   sgt->nents, sgt->orig_nents);
			return -EOPNOTSUPP;
		}
		if (check_add_overflow(size, len, &size) ||
		    check_add_overflow((u64)addr, (u64)len, &expected)) {
			if (log_errors)
				pr_err_ratelimited("reject %s DMA mapping: size or address overflow at segment %u, len=%zu, addr=%pad\n",
						   source, i, len, &addr);
			return -EOVERFLOW;
		}
	}

	if (!required_size)
		required_size = size;
	if (size < required_size) {
		if (log_errors)
			pr_err_ratelimited("reject %s DMA mapping: mapped view too small, len=%zu required=%zu\n",
					   source, size, required_size);
		return -EINVAL;
	}

	*iova_out = base;
	return rk_rga_check_iova_span(base, required_size, source,
				      log_errors);
}

/*
 * Deliberately silent, unlike rk_rga_check_dma_sgt() above: this is a
 * predicate asking "can RGA2's internal MMU consume this mapping?", and a
 * negative answer is a normal routing decision rather than a rejection.  When
 * the job does then fail, the reason is already in the log: it was recorded by
 * the caller emits it only if this fallback also fails, so successful RGA2
 * internal-MMU routing remains quiet.
 */
int rk_rga_check_dma_sgt_coverage(struct sg_table *sgt,
				  size_t required_size,
				  dma_addr_t *first_out)
{
	struct scatterlist *sg;
	size_t size = 0;
	unsigned int i;

	if (!sgt || !sgt->sgl || !sgt->nents || !required_size || !first_out)
		return -EINVAL;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t addr = sg_dma_address(sg);
		size_t len = sg_dma_len(sg);
		u64 end;

		if (!len || check_add_overflow((u64)addr, (u64)len, &end) ||
		    check_add_overflow(size, len, &size))
			return -EOVERFLOW;
		if (!i)
			*first_out = addr;
	}

	return size < required_size ? -EINVAL : 0;
}

/*
 * Clear the bookkeeping left behind by an abandoned dma_map_sgtable().  Route B
 * programs its own IOVA over the same pages, so any residual SG_DMA_SWIOTLB
 * marking would send later dma_sync_sgtable_*() calls -- and the copy-back in
 * dma_unmap_sgtable() -- at a bounce buffer the hardware never touches.
 */
void rk_rga_reset_sgt_dma_state(struct sg_table *sgt)
{
	struct scatterlist *sg;
	unsigned int i;

	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i) {
		sg_dma_address(sg) = DMA_MAPPING_ERROR;
#ifdef CONFIG_NEED_SG_DMA_LENGTH
		sg_dma_len(sg) = 0;
#endif
#ifdef CONFIG_NEED_SG_DMA_FLAGS
		sg->dma_flags &= ~(SG_DMA_BUS_ADDRESS | SG_DMA_SWIOTLB);
#endif
	}

	sgt->nents = sgt->orig_nents;
}

unsigned int rk_rga_dma_max_segment_size(struct device *dev)
{
	size_t max_segment = dma_max_mapping_size(dev);

	/*
	 * A zero limit means the DMA backend did not publish one.  Keep the
	 * scatterlist helper's historical unlimited behavior in that case, and
	 * clamp the size_t API to the unsigned-int segment limit it accepts.
	 */
	if (!max_segment || max_segment > UINT_MAX)
		return UINT_MAX;

	return max_segment;
}
