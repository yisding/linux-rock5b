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
static bool rk_rga_dma_sgt_covers(struct sg_table *sgt, size_t size)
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
 * Find out how the engine of @hw gets at @map, which the DMA API has mapped as
 * @sgt: by one address, or, through an MMU of its own, by those of all pieces.
 * Quiet, because the caller may have another way to map the buffer.
 */
int rk_rga_mapping_find_iova(struct rk_rga_hw *hw, struct rk_rga_mapping *map,
			     struct sg_table *sgt)
{
	size_t size = map->import->size;
	int ret = rk_rga_check_dma_sgt(sgt, size, &map->iova, false);

	if ((ret == -EOPNOTSUPP || ret == -EOVERFLOW) &&
	    hw->engine->scattered && rk_rga_dma_sgt_covers(sgt, size)) {
		map->iova = 0;
		map->scattered = true;
		return 0;
	}

	return ret;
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
