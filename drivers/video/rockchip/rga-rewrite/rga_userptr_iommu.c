// SPDX-License-Identifier: GPL-2.0-only
/*
 * "Route B": user pages behind an IOVA that this driver allocates itself.
 *
 * The DMA API may map a scattered buffer in pieces, but RGA3 needs one piece.
 * When that happens the pages go into the device's IOMMU domain directly, in a
 * range taken from the DMA API's own IOVA allocator, so the two cannot collide.
 *
 * debugfs route_b/ counts it, and force_remap there makes every mapping take
 * this way.
 */

#include "rga_drv.h"

static int rk_rga_iommu_prot(struct device *dev, enum dma_data_direction dir)
{
	int prot = dev_is_dma_coherent(dev) ? IOMMU_CACHE : 0;

	switch (dir) {
	case DMA_BIDIRECTIONAL:
		return prot | IOMMU_READ | IOMMU_WRITE;
	case DMA_TO_DEVICE:
		return prot | IOMMU_READ;
	case DMA_FROM_DEVICE:
		return prot | IOMMU_WRITE;
	default:
		return 0;
	}
}

static struct iova_domain *rk_rga_iommu_iovad(struct iommu_domain *domain)
{
	return iommu_dma_get_iova_domain(domain);
}

static int rk_rga_alloc_iommu_iova(struct iommu_domain *domain,
				   struct device *dev, size_t size,
				   dma_addr_t *iova_out)
{
	struct iova_domain *iovad;
	unsigned long shift;
	unsigned long iova_len;
	unsigned long iova;
	u64 dma_limit;

	iovad = rk_rga_iommu_iovad(domain);
	if (!iovad)
		return -EOPNOTSUPP;

	/*
	 * Route B exposes one byte-contiguous RGA span. Larger IOVA granules can
	 * force padding between non-contiguous user pages, so fail closed.
	 */
	if (iovad->granule > PAGE_SIZE)
		return -EOPNOTSUPP;

	if (iova_align(iovad, size) != size)
		return -EINVAL;

	shift = iova_shift(iovad);
	iova_len = size >> shift;
	if (!iova_len)
		return -EINVAL;

	dma_limit = dma_get_mask(dev);
	if (dev->bus_dma_limit)
		dma_limit = min_t(u64, dma_limit, dev->bus_dma_limit);
	dma_limit = min_t(u64, dma_limit, RK_RGA_IOMMU_DMA_LIMIT);
	if (domain->geometry.force_aperture)
		dma_limit = min_t(u64, dma_limit,
				  domain->geometry.aperture_end);

	iova = alloc_iova_fast(iovad, iova_len, dma_limit >> shift, true);
	if (!iova)
		return -ENOMEM;

	*iova_out = (dma_addr_t)iova << shift;

	return 0;
}

static void rk_rga_free_iommu_iova(struct iommu_domain *domain,
				   dma_addr_t iova, size_t size)
{
	struct iova_domain *iovad = rk_rga_iommu_iovad(domain);

	if (!iovad)
		return;

	free_iova_fast(iovad, iova_pfn(iovad, iova),
		       size >> iova_shift(iovad));
}

static int rk_rga_alloc_aligned_sgt(struct sg_table *sgt,
				    struct sg_table *aligned_sgt,
				    size_t *data_size, size_t *map_size)
{
	struct scatterlist *src;
	struct scatterlist *dst;
	size_t data = 0;
	size_t map = 0;
	int ret;
	int i;

	if (!sgt || !sgt->sgl || !sgt->orig_nents)
		return -EINVAL;

	ret = sg_alloc_table(aligned_sgt, sgt->orig_nents, GFP_KERNEL);
	if (ret)
		return ret;

	dst = aligned_sgt->sgl;
	for_each_sg(sgt->sgl, src, sgt->orig_nents, i) {
		phys_addr_t phys = sg_phys(src);
		phys_addr_t start = ALIGN_DOWN(phys, PAGE_SIZE);
		u64 end = (u64)phys + src->length;
		u64 aligned_end = ALIGN(end, PAGE_SIZE);
		size_t len;

		if (!src->length || end < phys || aligned_end < end) {
			ret = -EINVAL;
			goto err_free_table;
		}

		len = aligned_end - start;
		if (len > UINT_MAX ||
		    check_add_overflow(data, (size_t)src->length, &data) ||
		    check_add_overflow(map, len, &map)) {
			ret = -EOVERFLOW;
			goto err_free_table;
		}

		sg_set_page(dst, phys_to_page(start), len, 0);
		dst = sg_next(dst);
	}

	if (!data || !map) {
		ret = -EINVAL;
		goto err_free_table;
	}

	*data_size = data;
	*map_size = map;

	return 0;

err_free_table:
	sg_free_table(aligned_sgt);
	return ret;
}

void rk_rga_unmap_userptr_iommu(struct rk_rga_service *rga,
				struct iommu_domain *domain,
				dma_addr_t iova, size_t iova_size,
				unsigned int page_offset)
{
	dma_addr_t base = iova - page_offset;
	size_t unmapped;

	if (!domain || !iova_size)
		return;

	unmapped = iommu_unmap(domain, base, iova_size);
	if (unmapped != iova_size)
		pr_err("driver-owned IOMMU unmap short: iova=%pad size=%zu unmapped=%zu\n",
		       &base, iova_size, unmapped);

	rk_rga_free_iommu_iova(domain, base, iova_size);
	atomic_dec(&rga->stats.route_b_active_count);
}

int rk_rga_map_userptr_sgt_iommu(struct rk_rga_import *import,
				 struct device *dev,
				 enum dma_data_direction dma_dir,
				 struct sg_table *sgt,
				 dma_addr_t *iova_out,
				 struct iommu_domain **domain_out,
				 size_t *iova_size_out)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);
	struct sg_table aligned_sgt;
	size_t data_size;
	size_t map_size;
	dma_addr_t iova;
	ssize_t mapped;
	int prot;
	int ret;

	if (!domain || !(domain->type & __IOMMU_DOMAIN_PAGING))
		return -EOPNOTSUPP;

	memset(&aligned_sgt, 0, sizeof(aligned_sgt));
	ret = rk_rga_alloc_aligned_sgt(sgt, &aligned_sgt, &data_size,
				       &map_size);
	if (ret)
		return ret;

	ret = rk_rga_alloc_iommu_iova(domain, dev, map_size, &iova);
	if (ret)
		goto err_free_aligned_sgt;

	prot = rk_rga_iommu_prot(dev, dma_dir);
	if (!prot) {
		ret = -EINVAL;
		goto err_free_iova;
	}

	mapped = iommu_map_sg(domain, iova, aligned_sgt.sgl,
			      aligned_sgt.orig_nents, prot, GFP_KERNEL);
	if (mapped < 0) {
		ret = mapped;
		goto err_free_iova;
	}
	if ((size_t)mapped < map_size) {
		if (mapped)
			iommu_unmap(domain, iova, mapped);
		ret = -EIO;
		goto err_free_iova;
	}

	*iova_out = iova + import->page_offset;
	ret = rk_rga_check_iova_span(*iova_out, data_size,
				     "driver-owned userptr IOMMU", true);
	if (ret)
		goto err_unmap_iova;

	sg_free_table(&aligned_sgt);
	*domain_out = domain;
	*iova_size_out = map_size;

	return 0;

err_unmap_iova:
	iommu_unmap(domain, iova, map_size);
err_free_iova:
	rk_rga_free_iommu_iova(domain, iova, map_size);
err_free_aligned_sgt:
	sg_free_table(&aligned_sgt);
	return ret;
}
