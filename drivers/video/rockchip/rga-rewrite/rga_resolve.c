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

/*
 * Write into @req, which @task was resolved from, which imports its addresses
 * mean.  See struct rk_rga_task.
 */
void rk_rga_task_use_import_identities(struct rga_req *req,
				       const struct rk_rga_task *task)
{
	struct rga_img_info_t *img[] = { &req->src, &req->dst, &req->pat };

	for (u32 i = 0; i < ARRAY_SIZE(img); i++) {
		img[i]->yrgb_addr = (uintptr_t)task->planes[i][0];
		img[i]->uv_addr = (uintptr_t)task->planes[i][1];
		img[i]->v_addr = (uintptr_t)task->planes[i][2];
	}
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
 * The images @task uses, one bit per enum rk_rga_image.  A pattern counts in
 * handle mode whenever it is named, in direct mode only when it is enabled.
 */
static u32 rk_rga_task_img_mask(const struct rga_req *task)
{
	switch (task->render_mode) {
	case RK_RGA_RENDER_BITBLT:
	case RK_RGA_RENDER_COLOR_PALETTE:
		if (task->bsfilter_flag ||
		    ((task->handle_flag & 1) && task->pat.yrgb_addr))
			return BIT(RK_RGA_IMAGE_SRC) | BIT(RK_RGA_IMAGE_DST) |
			       BIT(RK_RGA_IMAGE_PAT);
		return BIT(RK_RGA_IMAGE_SRC) | BIT(RK_RGA_IMAGE_DST);
	case RK_RGA_RENDER_COLOR_FILL:
		return BIT(RK_RGA_IMAGE_DST);
	case RK_RGA_RENDER_UPDATE_PALETTE:
	case RK_RGA_RENDER_UPDATE_PATTERN:
		return BIT(RK_RGA_IMAGE_PAT);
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
	if (!ret && (mask & BIT(RK_RGA_IMAGE_SRC)))
		ret = rk_rga_preflight_direct_img(task, &task->src,
						  RK_RGA_MMU_SRC0);
	if (!ret && (mask & BIT(RK_RGA_IMAGE_DST)))
		ret = rk_rga_preflight_direct_img(task, &task->dst,
						  RK_RGA_MMU_DST);
	if (!ret && (mask & BIT(RK_RGA_IMAGE_PAT)))
		ret = rk_rga_preflight_direct_img(task, &task->pat,
						  RK_RGA_MMU_SRC1 |
						  RK_RGA_MMU_ELSE);

	return ret;
}

/* All planes that the layout defines lie in one import. */
static void rk_rga_img_set_one_import(const struct rga_img_info_t *img,
				      const struct rk_rga_img_layout *layout,
				      struct rk_rga_import *import,
				      struct rk_rga_import *planes[RK_RGA_PLANES])
{
	planes[0] = import;
	if (rk_rga_img_single_buffer_compressed(img) || layout->uv_size)
		planes[1] = import;
	if (layout->v_size)
		planes[2] = import;
}

/* rk_rga_preflight_direct_img() has accepted @img. */
static int rk_rga_resolve_direct_img(struct rk_rga_service *rga,
				     const struct rga_img_info_t *img,
				     struct rk_rga_import **imports,
				     u32 *import_count,
				     struct rk_rga_import *planes[RK_RGA_PLANES])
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
	rk_rga_img_set_one_import(img, &layout, import, planes);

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
						       struct rk_rga_import *planes[RK_RGA_PLANES])
{
	const u64 handle[] = { img->yrgb_addr, img->uv_addr, img->v_addr };
	size_t size[RK_RGA_PLANES];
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
			rk_rga_img_set_one_import(img, &layout, import, planes);
		return ret;
	}
	if (rk_rga_img_single_buffer_compressed(img))
		return -EOPNOTSUPP;
	if (!layout.uv_size || !img->v_addr != !layout.v_size)
		return -EINVAL;

	size[0] = layout.yrgb_size;
	size[1] = layout.uv_size;
	size[2] = layout.v_size;
	for (u32 p = 0; p < RK_RGA_PLANES && size[p]; p++) {
		ret = rk_rga_resolve_handle_locked(session, handle[p], size[p],
						   imports, import_count,
						   &planes[p]);
		if (ret)
			return ret;
	}
	/* Each starts at the first byte of its import, so two cannot share. */
	if (planes[1] == planes[0] || planes[2] == planes[0] ||
	    planes[2] == planes[1])
		return -EOPNOTSUPP;

	return 0;
}

static bool rk_rga_planes_intersect(struct rk_rga_import *const a[RK_RGA_PLANES],
				    struct rk_rga_import *const b[RK_RGA_PLANES])
{
	for (u32 i = 0; i < RK_RGA_PLANES; i++)
		for (u32 j = 0; j < RK_RGA_PLANES; j++)
			if (a[i] && a[i] == b[j])
				return true;

	return false;
}

/* At most one DMA-BUF is written. */
static bool
rk_rga_dmabuf_destination_copyback_safe(const struct rk_rga_task *task)
{
	const struct rk_rga_import *first = NULL;

	for (u32 p = 0; p < RK_RGA_PLANES; p++) {
		const struct rk_rga_import *import =
			task->planes[RK_RGA_IMAGE_DST][p];

		if (!import || import->type != RK_RGA_IMPORT_DMABUF)
			continue;
		if (first && import != first)
			return false;
		first = import;
	}

	return true;
}

/* Does another USERPTR import of @task lie over the pages of @import? */
static bool rk_rga_task_overlaps_userptr(const struct rk_rga_task *task,
					 const struct rk_rga_import *import)
{
	for (u32 i = 0; i < RK_RGA_IMAGES; i++) {
		for (u32 p = 0; p < RK_RGA_PLANES; p++) {
			const struct rk_rga_import *other = task->planes[i][p];

			if (other && other != import &&
			    other->type == RK_RGA_IMPORT_USERPTR &&
			    rk_rga_userptr_backing_overlaps(import, other))
				return true;
		}
	}

	return false;
}

/*
 * Two USERPTR imports with equal backing are one import by now.  Any other
 * overlap means two mappings, with their own bounce and shadow copies, of the
 * same bytes.  Tasks map and unmap in turn and readers write nothing back, so
 * that is only unsafe between a destination plane and another plane of the
 * same task.
 */
static bool
rk_rga_task_writes_overlapping_userptr(const struct rk_rga_task *task)
{
	for (u32 p = 0; p < RK_RGA_PLANES; p++) {
		const struct rk_rga_import *import =
			task->planes[RK_RGA_IMAGE_DST][p];

		if (import && import->type == RK_RGA_IMPORT_USERPTR &&
		    rk_rga_task_overlaps_userptr(task, import))
			return true;
	}

	return false;
}

int rk_rga_validate_task_import_aliases(const struct rk_rga_task *task)
{
	struct rk_rga_import *const *src = task->planes[RK_RGA_IMAGE_SRC];
	struct rk_rga_import *const *dst = task->planes[RK_RGA_IMAGE_DST];

	/*
	 * Distinct DMA-BUF objects have no generic backing identity. Even when
	 * their device targets are disjoint bounce/staging buffers, unmapping
	 * multiple writable destination planes can copy stale full-buffer data
	 * back onto overlapping logical backing. A single object (including
	 * duplicated fds canonicalized to it) has one mapping and copyback.
	 */
	if (!rk_rga_dmabuf_destination_copyback_safe(task))
		return -EOPNOTSUPP;
	if (rk_rga_task_writes_overlapping_userptr(task))
		return -EOPNOTSUPP;

	if (task->req->render_mode != RK_RGA_RENDER_BITBLT &&
	    task->req->render_mode != RK_RGA_RENDER_COLOR_PALETTE)
		return 0;

	/*
	 * A supported in-place operation must use the same backing for every
	 * plane. Partial or cross-plane read/write aliases are not represented
	 * by the backends' Y-base overlap controls and could silently corrupt
	 * chroma or packed data.
	 */
	if (rk_rga_planes_intersect(src, dst) &&
	    memcmp(src, dst, sizeof(task->planes[0])))
		return -EOPNOTSUPP;

	/* Pattern data is read while the destination is written. */
	if (rk_rga_planes_intersect(task->planes[RK_RGA_IMAGE_PAT], dst))
		return -EOPNOTSUPP;

	return 0;
}

/* Find or make the imports that the images of @task name. */
int rk_rga_resolve_task_locked(struct rk_rga_session *session,
			       struct rk_rga_task *task,
			       struct rk_rga_import **imports,
			       u32 *import_count)
{
	const struct rga_req *req = task->req;
	const struct rga_img_info_t *img[] = { &req->src, &req->dst, &req->pat };
	u32 mask = rk_rga_task_img_mask(req);
	int ret = mask ? 0 : -EINVAL;

	for (u32 i = 0; !ret && i < ARRAY_SIZE(img); i++) {
		if (!(mask & BIT(i)))
			continue;
		if (req->handle_flag & 1)
			ret = rk_rga_resolve_img_handles_locked(
				session, img[i], imports, import_count,
				task->planes[i]);
		else
			ret = rk_rga_resolve_direct_img(
				session->rga, img[i], imports, import_count,
				task->planes[i]);
	}

	return ret;
}

/*
 * Where in a page an import begins for either engine, and so what is known of
 * its device address before a core is chosen.
 */
static u32 rk_rga_import_base_offset(const struct rk_rga_import *import)
{
	return import->type == RK_RGA_IMPORT_USERPTR ? import->page_offset : 0;
}

/*
 * Predict rk_rga2_check_img_base_align() before a core is chosen. An RGA2
 * plane address is a page-aligned MMU address plus the import's sub-page
 * offset, and a plane carried in the same import follows the previous one,
 * as rk_rga2_mmu_fill_img() lays them out.
 */
static bool rk_rga2_img_base_aligned(const struct rga_img_info_t *img,
				     struct rk_rga_import *const planes[RK_RGA_PLANES],
				     bool write)
{
	struct rga_img_info_t probe;
	struct rk_rga_img_layout layout;

	if (!planes[0])
		return true;
	if (rk_rga_img_layout(img, &layout))
		return false;

	probe = *img;
	probe.yrgb_addr = rk_rga_import_base_offset(planes[0]);
	if (!planes[1] || planes[1] == planes[0]) {
		if (rk_rga_addr_add_size(probe.yrgb_addr, layout.yrgb_size,
					 &probe.uv_addr))
			return false;
	} else {
		probe.uv_addr = rk_rga_import_base_offset(planes[1]);
	}

	return !rk_rga2_check_img_base_align(&probe, write);
}

/*
 * A task RGA3 cannot fetch moves to RGA2 only if RGA2 will accept every one
 * of its plane bases; otherwise both engines refuse it and RGA3 keeps it.
 */
bool rk_rga2_task_bases_aligned(const struct rk_rga_task *task)
{
	const struct rga_req *req = task->req;

	return rk_rga2_img_base_aligned(&req->src,
					task->planes[RK_RGA_IMAGE_SRC], false) &&
	       rk_rga2_img_base_aligned(&req->dst,
					task->planes[RK_RGA_IMAGE_DST], true) &&
	       rk_rga2_img_base_aligned(&req->pat,
					task->planes[RK_RGA_IMAGE_PAT], false);
}

/* RGA3 cannot start a plane there.  RGA2's MMU maps to the byte. */
bool rk_rga_task_rga3_misaligned(const struct rk_rga_task *task)
{
	for (u32 i = 0; i < RK_RGA_IMAGES; i++) {
		for (u32 p = 0; p < RK_RGA_PLANES; p++) {
			const struct rk_rga_import *import = task->planes[i][p];

			if (import &&
			    !IS_ALIGNED(rk_rga_import_base_offset(import),
					RK_RGA3_BASE_ALIGN))
				return true;
		}
	}

	return false;
}
