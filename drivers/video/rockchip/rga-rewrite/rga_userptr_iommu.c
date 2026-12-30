// SPDX-License-Identifier: GPL-2.0-only
/*
 * "Route B": user pages behind an IOVA that this driver allocates itself.
 *
 * The DMA API may map a scattered buffer in pieces, but RGA3 needs one piece.
 * When that happens the pages go into the device's IOMMU domain directly, in a
 * range taken from the DMA API's own IOVA allocator, so the two cannot collide.
 *
 * Such a mapping has map->iova_size and no map->sgt: the DMA API knows nothing
 * of it, so its cache maintenance is done here, too.  view->sgt still lists the
 * pages, but its DMA fields are void.
 *
 * debugfs route_b/ counts it, and force_remap there makes all user memory take
 * this way.
 */

#include "rga_drv.h"

static int rk_rga_iommu_prot(struct device *dev, enum dma_data_direction dir)
{
	int prot = IOMMU_READ;

	if (dir != DMA_TO_DEVICE)
		prot |= IOMMU_WRITE;
	if (dev_is_dma_coherent(dev))
		prot |= IOMMU_CACHE;

	return prot;
}

static int rk_rga_alloc_iova(struct iommu_domain *domain, struct device *dev,
			     size_t size, dma_addr_t *iova)
{
	struct iova_domain *iovad = iommu_dma_get_iova_domain(domain);
	u64 limit = min_not_zero(dma_get_mask(dev), dev->bus_dma_limit);
	unsigned long pfn;

	/* A larger granule would force gaps between the pages. */
	if (!iovad || iovad->granule > PAGE_SIZE)
		return -EOPNOTSUPP;

	limit = min_t(u64, limit, RK_RGA_IOMMU_DMA_LIMIT);
	if (domain->geometry.force_aperture)
		limit = min_t(u64, limit, domain->geometry.aperture_end);

	pfn = alloc_iova_fast(iovad, size >> iova_shift(iovad),
			      limit >> iova_shift(iovad), true);
	if (!pfn)
		return -ENOMEM;
	*iova = (dma_addr_t)pfn << iova_shift(iovad);

	return 0;
}

static void rk_rga_free_iova(struct iommu_domain *domain, dma_addr_t iova,
			     size_t size)
{
	struct iova_domain *iovad = iommu_dma_get_iova_domain(domain);

	free_iova_fast(iovad, iova_pfn(iovad, iova), size >> iova_shift(iovad));
}

/* Map the pages of @map->view.  After an error nothing is left to undo. */
int rk_rga_userptr_iommu_map(struct rk_rga_hw *hw, struct rk_rga_mapping *map)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(hw->dev);
	const struct rk_rga_import *import = map->import;
	size_t size = (size_t)import->page_count << PAGE_SHIFT;
	struct rk_rga_stats *stats = &hw->rga->stats;
	struct sg_table pages;
	dma_addr_t iova;
	ssize_t mapped;
	int ret;

	atomic_inc(&stats->route_b_attempt_count);
	ret = rk_rga_alloc_iova(domain, hw->dev, size, &iova);
	if (ret)
		return ret;

	/* An IOMMU maps whole pages, wherever the buffer begins and ends. */
	ret = sg_alloc_table_from_pages_segment(&pages, map->view->pages,
						import->page_count, 0, size,
						rk_rga_dma_max_segment_size(hw->dev),
						GFP_KERNEL);
	if (ret)
		goto free_iova;
	mapped = iommu_map_sg(domain, iova, pages.sgl, pages.orig_nents,
			      rk_rga_iommu_prot(hw->dev, map->dir), GFP_KERNEL);
	sg_free_table(&pages);
	if (mapped != size) {
		if (mapped > 0)
			iommu_unmap(domain, iova, mapped);
		ret = mapped < 0 ? mapped : -EIO;
		goto free_iova;
	}

	map->iova = iova + import->page_offset;
	map->iova_size = size;
	atomic_inc(&stats->route_b_ok_count);
	atomic_inc(&stats->route_b_active_count);

	return 0;

free_iova:
	rk_rga_free_iova(domain, iova, size);
	return ret;
}

void rk_rga_userptr_iommu_unmap(struct rk_rga_hw *hw,
				struct rk_rga_mapping *map)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(hw->dev);
	dma_addr_t iova = map->iova - map->import->page_offset;
	size_t unmapped = iommu_unmap(domain, iova, map->iova_size);

	if (unmapped != map->iova_size)
		pr_err("driver-owned IOMMU unmap short: iova=%pad size=%zu unmapped=%zu\n",
		       &iova, map->iova_size, unmapped);
	rk_rga_free_iova(domain, iova, map->iova_size);
	atomic_dec(&hw->rga->stats.route_b_active_count);
}

/* What dma_sync_sgtable_for_device() or _for_cpu() would do. */
void rk_rga_userptr_iommu_sync(struct rk_rga_hw *hw, struct rk_rga_mapping *map,
			       bool for_device)
{
	struct scatterlist *sg;
	unsigned int i;

	if (dev_is_dma_coherent(hw->dev))
		return;

	for_each_sgtable_sg(&map->view->sgt, sg, i) {
		if (for_device)
			arch_sync_dma_for_device(sg_phys(sg), sg->length,
						 map->dir);
		else
			arch_sync_dma_for_cpu(sg_phys(sg), sg->length, map->dir);
	}

	/*
	 * Since Linux 7.1 the two calls above only start the work on the caches
	 * and leave the waiting to the caller.  The doorbell does not wait.
	 */
	mb();
}
