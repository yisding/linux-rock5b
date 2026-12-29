/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA_MEM_H__
#define __RGA_MEM_H__

#include <linux/types.h>

#include "rga_uapi.h"

struct device;
struct dma_buf;
struct dma_buf_attachment;
struct iommu_domain;
struct page;
struct rk_rga2_mmu_table;
struct rk_rga_hw;
struct rk_rga_img_imports;
struct rk_rga_job;
struct rk_rga_service;
struct rk_rga_run;
struct sg_table;

#define RK_RGA_IOMMU_DMA_LIMIT		(DMA_BIT_MASK(32) - SZ_512M)

struct rk_rga_userptr_shadow_page {
	struct page *original;
	struct page *shadow;
	/* The shadow's content when the engine got it; writable views only. */
	struct page *before;
	u32 page_index;
	size_t offset;
	size_t length;
};

struct rk_rga_userptr_shadow_layout {
	u32 head_index;
	u32 tail_index;
	size_t head_offset;
	size_t head_length;
	size_t tail_offset;
	size_t tail_length;
	bool head;
	bool tail;
	bool collapsed;
};

struct rk_rga_userptr_view {
	struct rk_rga_service *rga;
	struct page **pages;
	struct rk_rga_userptr_shadow_page shadows[2];
	enum dma_data_direction dma_dir;
	u32 page_count;
	u8 shadow_count;
	bool shadow_head;
	bool shadow_tail;
	bool cpu_owned;
};

/* One run of physically contiguous memory. */
struct rk_rga_extent {
	phys_addr_t start;
	size_t length;
};

struct rk_rga_service;

struct rk_rga_import {
	refcount_t refs;
	struct rk_rga_service *rga;
	enum rk_rga_import_type type;
	struct dma_buf *dmabuf;
	struct page **pages;
	struct rk_rga_extent *userptr_extents;
	size_t size;
	unsigned int page_count;
	unsigned int userptr_extent_count;
	unsigned int page_offset;
	bool userptr_anon_backed;
};

/* One import mapped for one core. */
struct rk_rga_mapping {
	struct rk_rga_import *import;
	struct rk_rga_hw *hw;
	struct device *dev;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct rk_rga_userptr_view *userptr_view;
	struct rk_rga_extent *dmabuf_extents;
	struct iommu_domain *domain;
	dma_addr_t iova;
	size_t iova_size;
	unsigned int dmabuf_extent_count;
	unsigned int page_offset;
	enum dma_data_direction dma_dir;
	bool userptr;
	bool iommu_mapped;
	bool rga2_mmu_required;
};

/* The memory of a run while it has a core. */
struct rk_rga_run_mem {
	struct rk_rga_mapping *maps;
	u32 count;
	bool on_device;			/* the engine owns the pages now */
	struct rk_rga2_mmu_table *rga2_mmu;	/* RGA2: one per channel */
};

/* rga_map.c */
void rk_rga_run_to_device(struct rk_rga_hw *hw, struct rk_rga_run *run);
void rk_rga_run_unmap(struct rk_rga_hw *hw, struct rk_rga_run *run);
struct rk_rga_mapping *rk_rga_job_find_mapping(struct rk_rga_job *job,
					       struct rk_rga_import *import,
					       struct rk_rga_hw *hw);
int rk_rga_run_map(struct rk_rga_hw *hw, struct rk_rga_run *run);

/* rga_userptr.c */
int
rk_rga_userptr_shadow_layout(unsigned int page_offset, size_t size,
			     unsigned int page_count, size_t cache_align,
			     size_t min_dma_align,
			     struct rk_rga_userptr_shadow_layout *layout);
void rk_rga_unmap_userptr_sgt(struct rk_rga_service *rga,
			      struct device *dev, struct sg_table *sgt,
			      struct rk_rga_userptr_view *view,
			      struct iommu_domain *domain,
			      dma_addr_t iova, size_t iova_size,
			      unsigned int page_offset,
			      bool iommu_mapped);
void rk_rga_sync_userptr_sgt(struct device *dev, struct sg_table *sgt,
			     struct rk_rga_userptr_view *view,
			     bool iommu_mapped, bool for_device);
int rk_rga_map_userptr_sgt(struct rk_rga_import *import,
			   struct device *dev,
			   enum dma_data_direction dma_dir,
			   struct sg_table **sgt_out,
			   struct rk_rga_userptr_view **view_out,
			   dma_addr_t *iova_out,
			   struct iommu_domain **domain_out,
			   size_t *iova_size_out,
			   bool *iommu_mapped_out,
			   bool allow_rga2_mmu,
			   bool *rga2_mmu_out);

/* rga_userptr_iommu.c */
void rk_rga_unmap_userptr_iommu(struct rk_rga_service *rga,
				struct iommu_domain *domain,
				dma_addr_t iova, size_t iova_size,
				unsigned int page_offset);
int rk_rga_map_userptr_sgt_iommu(struct rk_rga_import *import,
				 struct device *dev,
				 enum dma_data_direction dma_dir,
				 struct sg_table *sgt,
				 dma_addr_t *iova_out,
				 struct iommu_domain **domain_out,
				 size_t *iova_size_out);

/* rga_import.c */
void rk_rga_import_put(struct rk_rga_import *import);
bool rk_rga_extents_overlap(const struct rk_rga_extent *a, u32 a_count,
			    const struct rk_rga_extent *b, u32 b_count);
int
rk_rga_dmabuf_build_extents(struct device *dev, struct sg_table *sgt,
			    size_t size, struct rk_rga_extent **extents_out,
			    unsigned int *extent_count_out);
struct rk_rga_import *
rk_rga_add_import(struct rk_rga_import **imports, u32 *import_count,
		  struct rk_rga_import *import);
bool
rk_rga_userptr_backing_overlaps(const struct rk_rga_import *a,
				const struct rk_rga_import *b);
void rk_rga_put_import_array(struct rk_rga_import **imports,
			     u32 import_count);
int rk_rga_import_dmabuf(struct rk_rga_service *rga,
			 struct rga_external_buffer *buffer,
			 struct rk_rga_import **import_out);
int rk_rga_import_userptr(struct rk_rga_service *rga,
			  struct rga_external_buffer *buffer,
			  struct rk_rga_import **import_out);

/* rga_dma.c */
int rk_rga_check_iova_span(dma_addr_t iova, size_t size,
			   const char *source, bool log_errors);
int rk_rga_check_dma_sgt(struct sg_table *sgt, const char *source,
			 size_t required_size, dma_addr_t *iova_out,
			 bool log_errors);
int rk_rga_check_dma_sgt_coverage(struct sg_table *sgt,
				  size_t required_size,
				  dma_addr_t *first_out);
void rk_rga_reset_sgt_dma_state(struct sg_table *sgt);
unsigned int rk_rga_dma_max_segment_size(struct device *dev);

#if IS_ENABLED(CONFIG_KUNIT)
/* rga_map.c */
enum dma_data_direction
rk_rga_job_import_dma_dir(const struct rk_rga_job *job,
			  const struct rk_rga_import *import);
void rk_rga_job_exclude_rga2(struct rk_rga_job *job);
int rk_rga_job_rebase_img_to_hw(struct rk_rga_job *job,
				struct rga_img_info_t *img,
				const struct rk_rga_img_imports *img_imports,
				struct rk_rga_hw *hw,
				enum rk_rga2_mmu_channel channel);

/* rga_userptr.c */
int rk_rga_add_userptr_shadow(struct rk_rga_userptr_view *view,
			      u32 page_index, size_t offset,
			      size_t length, gfp_t gfp);
void rk_rga_userptr_shadow_fill(struct rk_rga_userptr_view *view);
void rk_rga_userptr_shadow_drain(struct rk_rga_userptr_view *view);
unsigned long
rk_rga_userptr_unmap_attrs(const struct rk_rga_userptr_view *view);
bool
rk_rga_userptr_sync_needed(const struct rk_rga_userptr_view *view,
			   bool for_device);

/* rga_import.c */
unsigned long rk_rga_userptr_pin_limit_pages(void);
bool rk_rga_charge_userptr_pages(struct rk_rga_service *rga,
				 unsigned int pages);
void rk_rga_uncharge_userptr_pages(struct rk_rga_service *rga,
				   unsigned int pages);
void rk_rga_import_init(struct rk_rga_import *import,
			struct rk_rga_service *rga,
			enum rk_rga_import_type type);
int rk_rga_extents_sort(struct rk_rga_extent *extents, u32 count);
int rk_rga_userptr_build_extents(struct rk_rga_import *import);
bool rk_rga_import_same_memory(const struct rk_rga_import *a,
			       const struct rk_rga_import *b);
int rk_rga_import_buffer_size(const struct rga_external_buffer *buffer,
			      size_t *size);
#endif

#endif /* __RGA_MEM_H__ */
