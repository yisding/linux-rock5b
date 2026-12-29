// SPDX-License-Identifier: GPL-2.0-only
/*
 * Which imports a task's addresses mean.
 *
 * Userspace names memory by handle, by DMA-BUF fd or by pointer, in fields
 * whose meaning depends on the request.  This turns all of them into counted
 * imports of the job, once, at submit, and refuses requests that name the same
 * memory in a way that two mappings would corrupt.
 *
 * Resolving needs session->lock, which protects the handles.  The rest only
 * reads imports that the job already holds, and needs no lock.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

static void
rk_rga_img_use_import_identities(struct rga_img_info_t *img,
				 const struct rk_rga_img_imports *imports)
{
	img->yrgb_addr = (__u64)(unsigned long)imports->yrgb;
	img->uv_addr = (__u64)(unsigned long)imports->uv;
	img->v_addr = (__u64)(unsigned long)imports->v;
}

void
rk_rga_task_use_import_identities(struct rga_req *task,
				  const struct rk_rga_task_imports *imports)
{
	rk_rga_img_use_import_identities(&task->src, &imports->src);
	rk_rga_img_use_import_identities(&task->dst, &imports->dst);
	rk_rga_img_use_import_identities(&task->pat, &imports->pat);
}

static int rk_rga_preflight_direct_img(const struct rga_req *task,
				       const struct rga_img_info_t *img,
				       u32 mmu_flags)
{
	struct rga_img_info_t canvas = *img;
	struct rk_rga_img_layout layout;
	u32 right;
	u32 bottom;
	int ret;

	/* Without its MMU flag an address is physical, which is unsupported. */
	if (!(task->mmu_info.mmu_flag & mmu_flags))
		return img->yrgb_addr || img->uv_addr || img->v_addr ?
		       -EOPNOTSUPP : -EINVAL;
	if (!img->yrgb_addr && !img->uv_addr)
		return -EINVAL;

	/* The classification above needs the caller's pointer. */
	if (img == &task->dst)
		canvas = rk_rga_canvas_dst(task);
	img = &canvas;

	/*
	 * vir_w is a byte stride for 10-bit raster and tile images, so it has
	 * no pixel bound here: the row-stride check below applies the same
	 * byte limit that handle-imported images get.
	 */
	if (!img->act_w || !img->act_h || !img->vir_w || !img->vir_h ||
	    check_add_overflow((u32)img->x_offset, (u32)img->act_w,
			       &right) ||
	    check_add_overflow((u32)img->y_offset, (u32)img->act_h,
			       &bottom) ||
	    right > img->vir_w || bottom > img->vir_h ||
	    right > 8192 || bottom > 8192)
		return -EINVAL;
	ret = rk_rga_validate_virtual_row_strides(img);
	if (ret)
		return ret;

	return rk_rga_img_layout(img, &layout);
}

/*
 * The images @task uses, as a mask over src, dst and pat.  A pattern counts in
 * handle mode whenever it is named, in direct mode only when it is enabled.
 */
static u32 rk_rga_task_img_mask(const struct rga_req *task)
{
	switch (task->render_mode) {
	case RK_RGA_RENDER_BITBLT:
	case RK_RGA_RENDER_COLOR_PALETTE:
		if (task->bsfilter_flag ||
		    ((task->handle_flag & 1) && task->pat.yrgb_addr))
			return BIT(0) | BIT(1) | BIT(2);
		return BIT(0) | BIT(1);
	case RK_RGA_RENDER_COLOR_FILL:
		return BIT(1);
	case RK_RGA_RENDER_UPDATE_PALETTE:
	case RK_RGA_RENDER_UPDATE_PATTERN:
		return BIT(2);
	default:
		return 0;
	}
}

int rk_rga_preflight_direct_task(const struct rga_req *task)
{
	u32 mask = rk_rga_task_img_mask(task);
	int ret;

	ret = rk_rga_task_validate_ignored_semantics(task);
	if (!ret && !mask)
		ret = -EINVAL;
	if (!ret && (mask & BIT(0)))
		ret = rk_rga_preflight_direct_img(task, &task->src,
						  RK_RGA_MMU_SRC0);
	if (!ret && (mask & BIT(1)))
		ret = rk_rga_preflight_direct_img(task, &task->dst,
						  RK_RGA_MMU_DST);
	if (!ret && (mask & BIT(2)))
		ret = rk_rga_preflight_direct_img(task, &task->pat,
						  RK_RGA_MMU_SRC1 |
						  RK_RGA_MMU_ELSE);

	return ret;
}

/* All planes that the layout defines lie in one import. */
static void rk_rga_img_imports_set_single(struct rk_rga_img_imports *out,
					  const struct rga_img_info_t *img,
					  const struct rk_rga_img_layout *layout,
					  struct rk_rga_import *import)
{
	out->yrgb = import;
	if (rk_rga_img_single_buffer_compressed(img) || layout->uv_size)
		out->uv = import;
	if (layout->v_size)
		out->v = import;
}

/* rk_rga_preflight_direct_img() has accepted @img. */
static int rk_rga_resolve_direct_img(struct rk_rga_service *rga,
				     const struct rga_img_info_t *img,
				     struct rk_rga_import **imports,
				     u32 *import_count,
				     struct rk_rga_img_imports *out)
{
	struct rga_external_buffer buffer = {
		.memory = img->yrgb_addr ? img->yrgb_addr : img->uv_addr,
	};
	struct rk_rga_img_layout layout;
	struct rk_rga_import *import;
	int ret;

	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;
	buffer.memory_parm.size = layout.total_size;

	if (img->yrgb_addr && img->yrgb_addr <= INT_MAX)
		ret = rk_rga_import_dmabuf(rga, &buffer, &import);
	else
		ret = rk_rga_import_userptr(rga, &buffer, &import);
	if (ret)
		return ret;
	if (import->size < layout.total_size) {
		rk_rga_import_put(import);
		return -EINVAL;
	}
	import = rk_rga_add_import(imports, import_count, import);
	if (IS_ERR(import))
		return PTR_ERR(import);
	rk_rga_img_imports_set_single(out, img, &layout, import);

	return 0;
}

VISIBLE_IF_KUNIT int rk_rga_resolve_handle_locked(struct rk_rga_session *session,
						  __u64 handle, size_t required_size,
						  struct rk_rga_import **imports,
						  u32 *import_count,
						  struct rk_rga_import **out)
{
	struct rk_rga_import *import = NULL;

	if (handle && handle <= INT_MAX)
		import = idr_find(&session->imports, (int)handle);
	if (!import || import->size < required_size)
		return -EINVAL;

	refcount_inc(&import->refs);
	import = rk_rga_add_import(imports, import_count, import);
	if (IS_ERR(import))
		return PTR_ERR(import);
	*out = import;

	return 0;
}

VISIBLE_IF_KUNIT int rk_rga_resolve_img_handles_locked(struct rk_rga_session *session,
						       const struct rga_img_info_t *img,
						       struct rk_rga_import **imports,
						       u32 *import_count,
						       struct rk_rga_img_imports *out)
{
	struct rk_rga_img_layout layout;
	struct rk_rga_import *import;
	int ret;

	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;

	/*
	 * librga uses uv_addr as the separate-plane discriminator.  In handle
	 * mode its legacy request builder still leaves v_addr at
	 * base + vir_w * vir_h even when base is zero, including for RGB and
	 * compressed images.  Match the vendor driver's ABI: v_addr is a plane
	 * handle only when uv_addr is one too.
	 */
	if (!img->uv_addr) {
		ret = rk_rga_resolve_handle_locked(session, img->yrgb_addr,
						   layout.total_size, imports,
						   import_count, &import);
		if (!ret)
			rk_rga_img_imports_set_single(out, img, &layout, import);
		return ret;
	}
	if (rk_rga_img_single_buffer_compressed(img))
		return -EOPNOTSUPP;
	if (!layout.uv_size || !img->v_addr != !layout.v_size)
		return -EINVAL;

	ret = rk_rga_resolve_handle_locked(session, img->yrgb_addr,
					   layout.yrgb_size, imports,
					   import_count, &out->yrgb);
	if (!ret)
		ret = rk_rga_resolve_handle_locked(session, img->uv_addr,
						   layout.uv_size, imports,
						   import_count, &out->uv);
	if (!ret && layout.v_size)
		ret = rk_rga_resolve_handle_locked(session, img->v_addr,
						   layout.v_size, imports,
						   import_count, &out->v);
	if (ret)
		return ret;
	if (out->uv == out->yrgb || out->v == out->yrgb || out->v == out->uv)
		return -EOPNOTSUPP;

	return 0;
}

static bool
rk_rga_img_imports_intersect(const struct rk_rga_img_imports *a,
			     const struct rk_rga_img_imports *b)
{
	struct rk_rga_import *a_planes[] = { a->yrgb, a->uv, a->v };
	struct rk_rga_import *b_planes[] = { b->yrgb, b->uv, b->v };

	for (u32 i = 0; i < ARRAY_SIZE(a_planes); i++) {
		if (!a_planes[i])
			continue;
		for (u32 j = 0; j < ARRAY_SIZE(b_planes); j++) {
			if (a_planes[i] == b_planes[j])
				return true;
		}
	}

	return false;
}

static bool
rk_rga_img_imports_equal(const struct rk_rga_img_imports *a,
			 const struct rk_rga_img_imports *b)
{
	return a->yrgb == b->yrgb && a->uv == b->uv && a->v == b->v;
}

static bool
rk_rga_dmabuf_destination_copyback_safe(
	const struct rk_rga_img_imports *dst)
{
	struct rk_rga_import *planes[] = { dst->yrgb, dst->uv, dst->v };
	struct rk_rga_import *first = NULL;

	for (u32 i = 0; i < ARRAY_SIZE(planes); i++) {
		struct rk_rga_import *import = planes[i];

		if (!import || import->type != RK_RGA_IMPORT_DMABUF)
			continue;
		if (!first) {
			first = import;
			continue;
		}
		if (import != first)
			return false;
	}

	return true;
}

/*
 * Two USERPTR imports with equal backing are one import by now.  Any other
 * overlap means two mappings, with their own bounce and shadow copies, of the
 * same bytes.  Tasks map and unmap in turn and readers write nothing back, so
 * that is only unsafe between a destination plane and another plane of the
 * same task.
 */
static bool
rk_rga_task_writes_overlapping_userptr(const struct rk_rga_task_imports *imports)
{
	const struct rk_rga_import *planes[] = {
		imports->dst.yrgb, imports->dst.uv, imports->dst.v,
		imports->src.yrgb, imports->src.uv, imports->src.v,
		imports->pat.yrgb, imports->pat.uv, imports->pat.v,
	};

	for (u32 i = 0; i < 3; i++) {
		if (!planes[i] || planes[i]->type != RK_RGA_IMPORT_USERPTR)
			continue;
		for (u32 j = i + 1; j < ARRAY_SIZE(planes); j++) {
			if (planes[j] && planes[j] != planes[i] &&
			    planes[j]->type == RK_RGA_IMPORT_USERPTR &&
			    rk_rga_userptr_backing_overlaps(planes[i],
							    planes[j]))
				return true;
		}
	}

	return false;
}

int
rk_rga_validate_task_import_aliases(const struct rga_req *task,
				    const struct rk_rga_task_imports *imports)
{
	/*
	 * Distinct DMA-BUF objects have no generic backing identity. Even when
	 * their device targets are disjoint bounce/staging buffers, unmapping
	 * multiple writable destination planes can copy stale full-buffer data
	 * back onto overlapping logical backing. A single object (including
	 * duplicated fds canonicalized to it) has one mapping and copyback.
	 */
	if (!rk_rga_dmabuf_destination_copyback_safe(&imports->dst))
		return -EOPNOTSUPP;
	if (rk_rga_task_writes_overlapping_userptr(imports))
		return -EOPNOTSUPP;

	if (task->render_mode != RK_RGA_RENDER_BITBLT &&
	    task->render_mode != RK_RGA_RENDER_COLOR_PALETTE)
		return 0;

	/*
	 * A supported in-place operation must use the same backing for every
	 * plane. Partial or cross-plane read/write aliases are not represented
	 * by the backends' Y-base overlap controls and could silently corrupt
	 * chroma or packed data.
	 */
	if (rk_rga_img_imports_intersect(&imports->src, &imports->dst) &&
	    !rk_rga_img_imports_equal(&imports->src, &imports->dst))
		return -EOPNOTSUPP;

	/* Pattern data is read while the destination is written. */
	if (imports->pat.yrgb &&
	    rk_rga_img_imports_intersect(&imports->pat, &imports->dst))
		return -EOPNOTSUPP;

	return 0;
}

int rk_rga_resolve_task_locked(struct rk_rga_session *session,
			       const struct rga_req *task,
			       struct rk_rga_import **imports,
			       u32 *import_count,
			       struct rk_rga_task_imports *out)
{
	const struct rga_img_info_t *img[] = { &task->src, &task->dst, &task->pat };
	struct rk_rga_img_imports *img_out[] = { &out->src, &out->dst, &out->pat };
	u32 mask = rk_rga_task_img_mask(task);
	int ret = mask ? 0 : -EINVAL;

	for (u32 i = 0; !ret && i < ARRAY_SIZE(img); i++) {
		if (!(mask & BIT(i)))
			continue;
		if (task->handle_flag & 1)
			ret = rk_rga_resolve_img_handles_locked(
				session, img[i], imports, import_count,
				img_out[i]);
		else
			ret = rk_rga_resolve_direct_img(
				session->rga, img[i], imports, import_count,
				img_out[i]);
	}

	return ret;
}

/*
 * A USERPTR import's IOVA is a page-aligned mapping plus its page_offset, so
 * whether RGA3 can fetch a plane is known before a core is chosen. RGA2 maps
 * the same pages through its own byte-granular MMU.
 */
static bool rk_rga_img_imports_rga3_misaligned(
	const struct rk_rga_img_imports *imports)
{
	const struct rk_rga_import *planes[] = {
		imports->yrgb, imports->uv, imports->v,
	};

	for (u32 i = 0; i < ARRAY_SIZE(planes); i++) {
		if (planes[i] && planes[i]->type == RK_RGA_IMPORT_USERPTR &&
		    !IS_ALIGNED(planes[i]->page_offset, RK_RGA3_BASE_ALIGN))
			return true;
	}

	return false;
}

/* The sub-page offset an import's first byte lands at on either engine. */
static u64 rk_rga_import_base_offset(const struct rk_rga_import *import)
{
	return import->type == RK_RGA_IMPORT_USERPTR ? import->page_offset : 0;
}

/*
 * Predict rk_rga2_check_img_base_align() before a core is chosen. An RGA2
 * plane address is a page-aligned MMU address plus the import's sub-page
 * offset, and a plane carried in the same import follows the previous one,
 * as rk_rga2_mmu_fill_img() lays them out.
 */
static bool rk_rga2_img_imports_base_aligned(
	const struct rga_img_info_t *img,
	const struct rk_rga_img_imports *imports, bool write)
{
	struct rga_img_info_t probe;
	struct rk_rga_img_layout layout;

	if (!imports->yrgb)
		return true;
	if (rk_rga_img_layout(img, &layout))
		return false;

	probe = *img;
	probe.yrgb_addr = rk_rga_import_base_offset(imports->yrgb);
	if (!imports->uv || imports->uv == imports->yrgb) {
		if (rk_rga_addr_add_size(probe.yrgb_addr, layout.yrgb_size,
					 &probe.uv_addr))
			return false;
	} else {
		probe.uv_addr = rk_rga_import_base_offset(imports->uv);
	}

	return !rk_rga2_check_img_base_align(&probe, write);
}

/*
 * A task RGA3 cannot fetch moves to RGA2 only if RGA2 will accept every one
 * of its plane bases; otherwise both engines refuse it and RGA3 keeps it.
 */
bool rk_rga2_task_bases_aligned(const struct rk_rga_job *job,
				const struct rga_req *task,
				u32 task_index)
{
	const struct rk_rga_task_imports *imports;

	if (!job->task_imports || task_index >= job->task_count)
		return true;
	imports = &job->task_imports[task_index];

	return rk_rga2_img_imports_base_aligned(&task->src, &imports->src,
						false) &&
	       rk_rga2_img_imports_base_aligned(&task->dst, &imports->dst,
						true) &&
	       rk_rga2_img_imports_base_aligned(&task->pat, &imports->pat,
						false);
}

bool rk_rga_task_rga3_misaligned(const struct rk_rga_job *job,
				 u32 task_index)
{
	const struct rk_rga_task_imports *imports;

	if (!job->task_imports || task_index >= job->task_count)
		return false;
	imports = &job->task_imports[task_index];

	return rk_rga_img_imports_rga3_misaligned(&imports->src) ||
	       rk_rga_img_imports_rga3_misaligned(&imports->dst) ||
	       rk_rga_img_imports_rga3_misaligned(&imports->pat);
}
