/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA_MEM_H__
#define __RGA_MEM_H__

#include <linux/dma-mapping.h>
#include <linux/scatterlist.h>
#include <linux/types.h>

#include "rga_uapi.h"
#include "rga_image.h"

struct device;
struct dma_buf;
struct dma_buf_attachment;
struct page;
struct rk_rga2_mmu;
struct rk_rga_hw;
struct rk_rga_job;
struct rk_rga_service;
struct rk_rga_run;
struct rk_rga_stage;
struct rk_rga_task;

/*
 * The highest address that RGA3's IOMMU may be asked to translate.  The engine
 * can write to 40 bits, but its commands hold 32, and it adds offsets of planes
 * and lines to them without noticing a wrap: with a buffer right below 4 GiB it
 * once went on at address 0.  How much room that needs is not known; 512 MiB is
 * plenty.
 */
#define RK_RGA_IOMMU_DMA_LIMIT		(DMA_BIT_MASK(32) - SZ_512M)

/* Which ends of a user buffer need a shadow page, see rga_userptr.c. */
struct rk_rga_userptr_shadow_layout {
	bool head;
	bool tail;
	u32 tail_page;		/* the last one; 0: it is the first one, too */
	size_t tail_length;	/* of the buffer in that page */
};

struct rk_rga_userptr_shadow_page {
	struct page *original;
	struct page *shadow;
	/* The shadow's content when the engine got it; writable views only. */
	struct page *before;
	size_t offset;
	size_t length;
};

/* The pages of a user buffer as one run sees them. */
struct rk_rga_userptr_view {
	struct page **pages;	/* those of the import, but for the shadows */
	struct sg_table sgt;	/* of these pages */
	struct rk_rga_userptr_shadow_page shadows[2];
	u32 shadow_count;
	bool shadow_head;
	bool shadow_tail;
};

/* One run of physically contiguous memory. */
struct rk_rga_extent {
	phys_addr_t start;
	size_t length;
};

enum rk_rga_import_type {
	RK_RGA_IMPORT_DMABUF,
	RK_RGA_IMPORT_USERPTR,
};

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

/**
 * struct rk_rga_mapping - one import mapped for the core of a run
 * @import: held by the job
 * @dir: what the engine does with it
 * @sgt: as the DMA API has mapped it; NULL if it has not
 * @iova: where the engine finds it, 0 if @scattered
 * @scattered: it has gaps, so only an engine with its own MMU can use it
 * @attach: DMA-BUF: the attachment of the core
 * @stage: DMA-BUF: a copy of it in place of the attachment, see rga_stage.c
 * @extents: DMA-BUF: the physical memory behind @sgt, in order
 * @extent_count: how many
 * @view: user memory: its pages, and copies of some
 * @iova_state: user memory: addresses reserved instead of @sgt, see "Route B"
 *	in rga_userptr.c
 * @on_device: user memory or a copy: its pages are not the CPU's now
 *
 * Every field but the first two is set when that step has been done, which is
 * how rk_rga_mapping_release() can also end a setup that has failed half way.
 */
struct rk_rga_mapping {
	const struct rk_rga_import *import;
	enum dma_data_direction dir;
	struct sg_table *sgt;
	dma_addr_t iova;
	bool scattered;

	struct dma_buf_attachment *attach;
	struct rk_rga_stage *stage;
	struct rk_rga_extent *extents;
	u32 extent_count;

	struct rk_rga_userptr_view *view;
	struct dma_iova_state iova_state;
	bool on_device;
};

/* The memory of a run while it has a core. */
struct rk_rga_run_mem {
	struct rk_rga_mapping maps[RK_RGA_IMAGES * RK_RGA_PLANES];
	u32 count;
	struct rk_rga2_mmu *rga2_mmu;	/* RGA2: page tables, if it needs any */
};

/* rga_map.c */
int rk_rga_run_to_device(struct rk_rga_hw *hw, struct rk_rga_run *run);
int rk_rga_run_unmap(struct rk_rga_hw *hw, struct rk_rga_run *run);
int rk_rga_run_map(struct rk_rga_hw *hw, struct rk_rga_run *run);

/* rga_stage.c */
int rk_rga_stage_map(struct rk_rga_hw *hw, const struct rk_rga_run_mem *mem,
		     struct rk_rga_mapping *map);
void rk_rga_stage_unmap(struct rk_rga_hw *hw, struct rk_rga_mapping *map);
int rk_rga_stage_to_device(struct rk_rga_hw *hw, struct rk_rga_mapping *map);
int rk_rga_stage_to_cpu(struct rk_rga_hw *hw, struct rk_rga_mapping *map);

/* rga_userptr.c */
int rk_rga_userptr_map(struct rk_rga_hw *hw, struct rk_rga_mapping *map);
void rk_rga_userptr_unmap(struct rk_rga_hw *hw, struct rk_rga_mapping *map);
int rk_rga_userptr_to_device(struct rk_rga_hw *hw, struct rk_rga_mapping *map);
void rk_rga_userptr_to_cpu(struct rk_rga_hw *hw, struct rk_rga_mapping *map);

/* rga_import.c */
void rk_rga_import_put(struct rk_rga_import *import);
void rk_rga_dmabuf_lock(struct dma_buf *dmabuf);
bool rk_rga_extents_overlap(const struct rk_rga_extent *a, u32 a_count,
			    const struct rk_rga_extent *b, u32 b_count);
int rk_rga_dmabuf_build_extents(struct rk_rga_hw *hw,
				struct rk_rga_mapping *map);
struct rk_rga_import *
rk_rga_job_add_import(struct rk_rga_job *job, struct rk_rga_import *import);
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
int rk_rga_check_dma_sgt(struct sg_table *sgt, size_t size, dma_addr_t *iova,
			 bool log);
int rk_rga_mapping_find_iova(struct rk_rga_hw *hw, struct rk_rga_mapping *map,
			     struct sg_table *sgt);
unsigned int rk_rga_dma_max_segment_size(struct device *dev);

#if IS_ENABLED(CONFIG_KUNIT)
/* rga_map.c */
enum dma_data_direction
rk_rga_task_dma_dir(const struct rk_rga_task *task,
		    const struct rk_rga_import *import);
void rk_rga_run_exclude_rga2(struct rk_rga_run *run);

/* rga_userptr.c */
int rk_rga_userptr_shadow_layout(unsigned int page_offset, size_t size,
				 unsigned int page_count, size_t cache_align,
				 size_t min_dma_align,
				 struct rk_rga_userptr_shadow_layout *layout);
int rk_rga_userptr_add_shadow(struct rk_rga_mapping *map, u32 page,
			      size_t offset, size_t length, gfp_t gfp);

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
