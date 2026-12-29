// SPDX-License-Identifier: GPL-2.0-only
/*
 * Memory from userspace that outlives a request: DMA-BUFs and pinned pages.
 *
 * An import is counted and does not change after it is made.  Nothing is mapped
 * for a device here (rga_map.c).  Pages are pinned for as long as userspace
 * keeps the handle, so they count against a limit for the whole driver, the
 * module parameter userptr_pin_limit_mb.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

static unsigned int rk_rga_userptr_pin_limit_mb = 1024;

module_param_named(userptr_pin_limit_mb, rk_rga_userptr_pin_limit_mb,
		   uint, 0644);

MODULE_PARM_DESC(userptr_pin_limit_mb,
		 "service-wide USERPTR long-term pin limit in MiB");

VISIBLE_IF_KUNIT unsigned long rk_rga_userptr_pin_limit_pages(void)
{
	u64 bytes;

	if (check_mul_overflow((u64)READ_ONCE(rk_rga_userptr_pin_limit_mb),
			       (u64)SZ_1M, &bytes))
		return LONG_MAX;

	return min_t(u64, bytes >> PAGE_SHIFT, LONG_MAX);
}

VISIBLE_IF_KUNIT bool rk_rga_charge_userptr_pages(struct rk_rga_service *rga,
						  unsigned int pages)
{
	unsigned long limit = rk_rga_userptr_pin_limit_pages();
	long old;

	if (!pages || pages > limit)
		return false;

	old = atomic_long_read(&rga->pinned_userptr_pages);
	for (;;) {
		if (old < 0 || old > limit || pages > limit - old)
			return false;
		if (atomic_long_try_cmpxchg(&rga->pinned_userptr_pages,
					    &old, old + pages))
			return true;
	}
}

VISIBLE_IF_KUNIT void rk_rga_uncharge_userptr_pages(struct rk_rga_service *rga,
						    unsigned int pages)
{
	long left;

	left = atomic_long_sub_return(pages, &rga->pinned_userptr_pages);
	WARN_ON_ONCE(left < 0);
}

VISIBLE_IF_KUNIT void rk_rga_import_init(struct rk_rga_import *import,
					 struct rk_rga_service *rga,
					 enum rk_rga_import_type type)
{
	refcount_set(&import->refs, 1);
	import->rga = rga;
	import->type = type;
	atomic_inc(&rga->stats.import_count);
	/*
	 * Every caller zeroes the import first, but this field gates the
	 * mixed-provenance alias check, so make the conservative default
	 * structural rather than conventional.
	 */
	import->userptr_anon_backed = false;
}

static void rk_rga_import_destroy(struct rk_rga_import *import)
{
	struct rk_rga_service *rga = import->rga;

	if (import->type == RK_RGA_IMPORT_DMABUF) {
		if (import->dmabuf)
			dma_buf_put(import->dmabuf);
	} else if (import->type == RK_RGA_IMPORT_USERPTR) {
		if (import->pages) {
			unpin_user_pages_dirty_lock(import->pages,
						    import->page_count, true);
			kvfree(import->pages);
			rk_rga_uncharge_userptr_pages(rga, import->page_count);
		}
		kvfree(import->userptr_extents);
	}
	atomic_dec(&rga->stats.import_count);
	kfree(import);
}

void rk_rga_import_put(struct rk_rga_import *import)
{
	if (refcount_dec_and_test(&import->refs))
		rk_rga_import_destroy(import);
}

static void rk_rga_extent_append(struct rk_rga_extent *extents, u32 *count,
				 phys_addr_t start, size_t length)
{
	if (*count && extents[*count - 1].start +
		      extents[*count - 1].length == start)
		extents[*count - 1].length += length;
	else
		extents[(*count)++] = (struct rk_rga_extent) { start, length };
}

static int rk_rga_extent_cmp(const void *left, const void *right)
{
	const struct rk_rga_extent *a = left;
	const struct rk_rga_extent *b = right;

	return cmp_int(a->start, b->start);
}

/* Sort the extents of one buffer; refuse one that repeats some memory. */
VISIBLE_IF_KUNIT int rk_rga_extents_sort(struct rk_rga_extent *extents, u32 count)
{
	sort(extents, count, sizeof(*extents), rk_rga_extent_cmp, NULL);
	for (u32 i = 1; i < count; i++) {
		if (extents[i - 1].start + extents[i - 1].length >
		    extents[i].start)
			return -EOPNOTSUPP;
	}

	return 0;
}

bool rk_rga_extents_overlap(const struct rk_rga_extent *a, u32 a_count,
			    const struct rk_rga_extent *b, u32 b_count)
{
	while (a_count && b_count) {
		if (a->start + a->length <= b->start) {
			a++;
			a_count--;
		} else if (b->start + b->length <= a->start) {
			b++;
			b_count--;
		} else {
			return true;
		}
	}

	return false;
}

int
rk_rga_dmabuf_build_extents(struct device *dev, struct sg_table *sgt,
			    size_t size, struct rk_rga_extent **extents_out,
			    unsigned int *extent_count_out)
{
	/*
	 * Record the targets of the exact attachment used by this job. They
	 * remain stable until that attachment is unmapped, so they are sound
	 * for detecting hardware-visible aliases between this job's mappings.
	 * They are deliberately not retained as DMA-BUF object provenance:
	 * another attachment can use a different IOVA, bounce buffer, or
	 * exporter-specific staging allocation for the same logical object.
	 */
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);
	struct rk_rga_extent *extents;
	size_t remaining = size;
	struct scatterlist *sg;
	size_t capacity = 0;
	unsigned int i;
	u32 count = 0;
	int ret;

	if (size > U32_MAX)
		return -EOVERFLOW;
	for_each_sgtable_dma_sg(sgt, sg, i)
		capacity += DIV_ROUND_UP(offset_in_page(sg_dma_address(sg)) +
					 (size_t)sg_dma_len(sg), PAGE_SIZE);
	extents = kvmalloc_array(capacity, sizeof(*extents), GFP_KERNEL);
	if (!extents)
		return -ENOMEM;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		size_t sg_remaining = min_t(size_t, remaining, sg_dma_len(sg));
		dma_addr_t addr = sg_dma_address(sg);

		remaining -= sg_remaining;
		while (sg_remaining) {
			phys_addr_t phys = domain ?
				iommu_iova_to_phys(domain, addr) : addr;
			size_t length = min3(sg_remaining,
					     PAGE_SIZE - offset_in_page(addr),
					     PAGE_SIZE - offset_in_page(phys));

			/* Zero is the IOMMU API's unmapped result. */
			if (domain && !phys) {
				ret = -EOPNOTSUPP;
				goto err_free;
			}
			rk_rga_extent_append(extents, &count, phys, length);
			addr += length;
			sg_remaining -= length;
		}
	}
	ret = remaining ? -EINVAL : rk_rga_extents_sort(extents, count);
	if (ret)
		goto err_free;

	*extents_out = extents;
	*extent_count_out = count;

	return 0;

err_free:
	kvfree(extents);
	return ret;
}

VISIBLE_IF_KUNIT int rk_rga_userptr_build_extents(struct rk_rga_import *import)
{
	size_t offset = import->page_offset;
	size_t remaining = import->size;
	u32 count = 0;

	/*
	 * One extent per pinned page, from a page count the caller's u32
	 * buffer size chose. At 16 bytes per extent this passes MAX_PAGE_ORDER
	 * sooner than the pages[] array in rk_rga_import_userptr() does, and
	 * that one already documents why a contiguous allocation here would
	 * WARN rather than fail cleanly. Same reasoning, same fallback.
	 */
	import->userptr_extents = kvcalloc(import->page_count,
					   sizeof(*import->userptr_extents),
					   GFP_KERNEL);
	if (!import->userptr_extents)
		return -ENOMEM;

	for (u32 i = 0; i < import->page_count; i++) {
		size_t length = min(remaining, PAGE_SIZE - offset);

		rk_rga_extent_append(import->userptr_extents, &count,
				     page_to_phys(import->pages[i]) + offset,
				     length);
		remaining -= length;
		offset = 0;
	}
	import->userptr_extent_count = count;

	return rk_rga_extents_sort(import->userptr_extents, count);
}

VISIBLE_IF_KUNIT bool rk_rga_import_same_memory(const struct rk_rga_import *a,
						const struct rk_rga_import *b)
{
	if (a->type != b->type)
		return false;
	if (a->type == RK_RGA_IMPORT_DMABUF)
		return a->dmabuf == b->dmabuf;

	return a->size == b->size && a->page_offset == b->page_offset &&
	       a->page_count == b->page_count &&
	       !memcmp(a->pages, b->pages,
		       array_size(a->page_count, sizeof(*a->pages)));
}

/*
 * Record @import, whose reference is taken over on every path, as used by the
 * job.  An import already recorded for the same memory is used in its place,
 * so that one import pointer always stands for one buffer.
 */
struct rk_rga_import *
rk_rga_add_import(struct rk_rga_import **imports, u32 *import_count,
		  struct rk_rga_import *import)
{
	struct rk_rga_import *found = NULL;

	for (u32 i = 0; i < *import_count; i++) {
		/*
		 * DMA-BUF deliberately hides the attachment's struct pages from
		 * importers, so mixed DMA-BUF/USERPTR physical aliasing cannot be
		 * established through the public API. Fail closed for mixed
		 * provenance unless the USERPTR side is provably anonymous, which
		 * no DMA-BUF mapping can be: see rk_rga_userptr_pages_are_anon()
		 * for the exact scope of that claim. Same-type aliases are
		 * handled by exact per-job DMA targets or the explicitly pinned
		 * USERPTR page lists.
		 */
		if (imports[i]->type != import->type &&
		    !imports[i]->userptr_anon_backed &&
		    !import->userptr_anon_backed) {
			rk_rga_import_put(import);
			return ERR_PTR(-EOPNOTSUPP);
		}
		if (!found && rk_rga_import_same_memory(imports[i], import))
			found = imports[i];
	}
	if (found) {
		refcount_inc(&found->refs);
		rk_rga_import_put(import);
		import = found;
	}
	imports[(*import_count)++] = import;

	return import;
}

bool
rk_rga_userptr_backing_overlaps(const struct rk_rga_import *a,
				const struct rk_rga_import *b)
{
	return rk_rga_extents_overlap(a->userptr_extents,
				      a->userptr_extent_count,
				      b->userptr_extents,
				      b->userptr_extent_count);
}

void rk_rga_put_import_array(struct rk_rga_import **imports,
			     u32 import_count)
{
	for (u32 i = 0; i < import_count; i++)
		rk_rga_import_put(imports[i]);
	kfree(imports);
}

VISIBLE_IF_KUNIT int rk_rga_import_buffer_size(const struct rga_external_buffer *buffer,
					       size_t *size)
{
	struct rk_rga_img_layout layout;
	struct rga_img_info_t img = {};
	int ret;

	if (buffer->memory_parm.size) {
		*size = buffer->memory_parm.size;
		return 0;
	}

	/*
	 * The geometry fields are u32 in the import ABI but u16 everywhere the
	 * image is described, so anything wider cannot be represented.  Reject
	 * it: truncating instead would silently size the import from the low
	 * 16 bits and pin a fraction of the buffer the caller asked for.
	 */
	if (buffer->memory_parm.width > U16_MAX ||
	    buffer->memory_parm.height > U16_MAX)
		return -EINVAL;

	img.vir_w = buffer->memory_parm.width;
	img.vir_h = buffer->memory_parm.height;
	img.format = buffer->memory_parm.format;

	ret = rk_rga_img_layout(&img, &layout);
	if (ret)
		return ret;

	*size = layout.total_size;

	return 0;
}

int rk_rga_import_dmabuf(struct rk_rga_service *rga,
			 struct rga_external_buffer *buffer,
			 struct rk_rga_import **import_out)
{
	struct rk_rga_import *import;
	struct dma_buf *dmabuf;

	if (buffer->memory > INT_MAX)
		return -EINVAL;
	dmabuf = dma_buf_get((int)buffer->memory);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	if (!import) {
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}
	rk_rga_import_init(import, rga, RK_RGA_IMPORT_DMABUF);
	import->dmabuf = dmabuf;
	import->size = dmabuf->size;
	/*
	 * A persistent DMA_TO_DEVICE attachment disagrees with later destination
	 * CPU access, while a persistent bidirectional SWIOTLB mapping could copy
	 * an unused stale snapshot over output written through the selected job's
	 * attachment. So the import holds only the object until the job path knows
	 * the selected core and data direction.
	 */
	*import_out = import;

	return 0;
}

/*
 * Decide whether a pinned USERPTR range could share memory with a DMA-BUF.
 *
 * This asks the pages themselves, not the address range that produced them.
 * The pages are already pinned, so the answer cannot go stale, and it needs
 * no mmap_lock and no untagging of the user address -- a VMA scan would have
 * to re-derive both and would race the pin that follows it.
 *
 * The DMA-BUF exporters reachable on this platform allocate their own pages
 * (dma-heap, DRM/GEM) or wrap page-cache folios (udmabuf over memfd/shmem);
 * none of those is anonymous, so an all-anonymous pin cannot overlap one.
 * This is a platform property, not a Linux-wide guarantee: a driver that
 * pins the caller's anonymous pages and exports them as a DMA-BUF, such as
 * etnaviv's userptr GEM (amdgpu explicitly refuses that export), would
 * defeat it.  No such exporter probes on RK3588.  The residual is a
 * corrupted blit into the caller's own memory, not a kernel-safety problem,
 * and the vendor driver performs no aliasing check at all.
 */
static bool rk_rga_userptr_pages_are_anon(struct page **pages,
					  unsigned int page_count)
{
	unsigned int i;

	if (!pages || !page_count)
		return false;

	for (i = 0; i < page_count; i++) {
		if (!pages[i] || !PageAnon(pages[i]))
			return false;
	}

	return true;
}

int rk_rga_import_userptr(struct rk_rga_service *rga,
			  struct rga_external_buffer *buffer,
			  struct rk_rga_import **import_out)
{
	struct rk_rga_import *import;
	struct page **pages;
	unsigned long start;
	unsigned long addr;
	unsigned int page_count;
	unsigned int page_offset;
	size_t nr_pages;
	size_t span;
	size_t size;
	int pinned;
	bool anon_backed;
	int ret;

	if ((u64)(unsigned long)buffer->memory != buffer->memory)
		return -EINVAL;

	ret = rk_rga_import_buffer_size(buffer, &size);
	if (ret)
		return ret;
	if (!size)
		return -EINVAL;
	if (!access_ok(u64_to_user_ptr(buffer->memory), size))
		return -EFAULT;

	addr = (unsigned long)buffer->memory;
	start = addr & PAGE_MASK;
	page_offset = offset_in_page(addr);
	if (check_add_overflow(size, (size_t)page_offset, &span))
		return -EOVERFLOW;
	nr_pages = DIV_ROUND_UP(span, (size_t)PAGE_SIZE);
	if (!nr_pages || nr_pages > INT_MAX)
		return -EOVERFLOW;
	page_count = nr_pages;
	if (!rk_rga_charge_userptr_pages(rga, page_count))
		return -ENOMEM;

	/*
	 * The page count comes from an unbounded u32 buffer size and is sized
	 * before anything is pinned, so a bogus size costs the caller nothing
	 * and must not turn into a huge contiguous kernel allocation: a 4 GiB
	 * request alone asks for an 8 MiB array, past MAX_PAGE_ORDER, which
	 * would warn rather than fail cleanly.  Let it fall back to vmalloc.
	 */
	pages = kvcalloc(page_count, sizeof(*pages), GFP_KERNEL);
	if (!pages) {
		rk_rga_uncharge_userptr_pages(rga, page_count);
		return -ENOMEM;
	}

	pinned = pin_user_pages_fast(start, page_count,
				     FOLL_WRITE | FOLL_LONGTERM, pages);
	if (pinned != page_count) {
		if (pinned > 0)
			unpin_user_pages(pages, pinned);
		kvfree(pages);
		rk_rga_uncharge_userptr_pages(rga, page_count);
		return pinned < 0 ? pinned : -EFAULT;
	}
	anon_backed = rk_rga_userptr_pages_are_anon(pages, page_count);

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	if (!import) {
		unpin_user_pages(pages, page_count);
		kvfree(pages);
		rk_rga_uncharge_userptr_pages(rga, page_count);
		return -ENOMEM;
	}

	rk_rga_import_init(import, rga, RK_RGA_IMPORT_USERPTR);
	import->pages = pages;
	import->size = size;
	import->page_count = page_count;
	import->page_offset = page_offset;
	import->userptr_anon_backed = anon_backed;

	ret = rk_rga_userptr_build_extents(import);
	if (ret) {
		rk_rga_import_put(import);
		return ret;
	}

	/*
	 * Do not map against an arbitrary core here. Legacy requests synthesize
	 * these imports before scheduling, while Rockchip IOMMU invalidation is
	 * effective only with the selected core's power domain enabled. The job
	 * path maps the pinned pages after rk_rga_hw_power_on() and releases that
	 * mapping before the matching power-off.
	 */
	*import_out = import;

	return 0;
}
