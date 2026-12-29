// SPDX-License-Identifier: GPL-2.0-only
/*
 * What a mapped scatterlist must look like for an engine: within 32 bits, and
 * for an engine that takes one address, without a gap.
 *
 * Nothing is mapped or unmapped here: that is up to the caller when a check
 * fails.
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

/* Rate-limited: userspace can send the same bad buffer for ever. */
#define rga_sgt_err(log, fmt, ...)					\
do {									\
	if (log)							\
		pr_err_ratelimited("reject dma-buf remap DMA mapping: " fmt, \
				   ##__VA_ARGS__);			\
} while (0)

/*
 * Find in @iova the one address at which an engine finds all @size bytes of
 * @sgt.  -EOPNOTSUPP and -EOVERFLOW say that there is none, any other error
 * that the mapping is of no use at all.
 */
int rk_rga_check_dma_sgt(struct sg_table *sgt, size_t size, dma_addr_t *iova,
			 bool log)
{
	struct scatterlist *sg;
	u64 expected = 0;
	size_t mapped = 0;
	unsigned int i;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t addr = sg_dma_address(sg);
		size_t len = sg_dma_len(sg);

		if (!len) {
			rga_sgt_err(log, "segment %u has zero length, nents=%u, orig_nents=%u\n",
				    i, sgt->nents, sgt->orig_nents);
			return -EINVAL;
		}
		if (!i) {
			*iova = addr;
		} else if (addr != expected) {
			rga_sgt_err(log, "segment %u is not adjacent, expected %#llx, got %pad, nents=%u, orig_nents=%u\n",
				    i, expected, &addr, sgt->nents,
				    sgt->orig_nents);
			return -EOPNOTSUPP;
		}
		if (check_add_overflow(mapped, len, &mapped) ||
		    check_add_overflow((u64)addr, (u64)len, &expected)) {
			rga_sgt_err(log, "size or address overflow at segment %u, len=%zu, addr=%pad\n",
				    i, len, &addr);
			return -EOVERFLOW;
		}
	}
	if (mapped < size) {
		rga_sgt_err(log, "mapped view too small, len=%zu required=%zu\n",
			    mapped, size);
		return -EINVAL;
	}

	return rk_rga_check_iova_span(*iova, size, "dma-buf remap", log);
}

/* Is all of @size there, in whatever pieces? */
bool rk_rga_dma_sgt_covers(struct sg_table *sgt, size_t size)
{
	struct scatterlist *sg;
	size_t mapped = 0;
	unsigned int i;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		u64 end;

		if (!sg_dma_len(sg) ||
		    check_add_overflow((u64)sg_dma_address(sg),
				       (u64)sg_dma_len(sg), &end) ||
		    check_add_overflow(mapped, (size_t)sg_dma_len(sg), &mapped))
			return false;
	}

	return mapped >= size;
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
