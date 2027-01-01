// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"
#include <linux/dma-map-ops.h>
#include <linux/dma-resv.h>
#include <linux/sched/signal.h>
#include <linux/swiotlb.h>

/*
 * The import of a plane decides which mapping it gets, and the addresses in
 * the request reach neither the engine nor the next run.
 */
static void rk_rga_run_map_kunit(struct kunit *test)
{
	struct rga_req req = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_YCBCR_420_SP, 128, 64),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64),
		/* Filled in, but the task does not use it. */
		.pat = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64),
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &req, 1);
	struct rk_rga_task *task = &job->tasks[0];
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_run *run = rk_rga_job_run(job);
	const struct rga_req *planned = &run->plan.req;
	struct rk_rga_import *imports;
	atomic_t *misaligned;

	imports = kunit_kcalloc(test, 2, sizeof(*imports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, imports);
	hw->rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, hw->rga);
	misaligned = &hw->rga->stats.misaligned_base_reject_count;
	task->planes[RK_RGA_IMAGE_SRC][0] = &imports[1];
	task->planes[RK_RGA_IMAGE_SRC][1] = &imports[1];
	task->planes[RK_RGA_IMAGE_DST][0] = &imports[0];
	rk_rga_task_use_import_identities(&req, task);
	run->mem.maps[0].import = &imports[0];
	run->mem.maps[0].iova = 0x50000000;
	run->mem.maps[1].import = &imports[1];
	run->mem.maps[1].iova = 0x60000000;
	run->mem.count = 2;

	mutex_lock(&hw->run_lock);
	rk_rga_run_init_plan(run);
	KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), 0);
	KUNIT_EXPECT_EQ(test, planned->src.yrgb_addr, 0x60000000ULL);
	KUNIT_EXPECT_EQ(test, planned->src.uv_addr, 0x60000000ULL + 128 * 64);
	KUNIT_EXPECT_EQ(test, planned->src.v_addr, 0ULL);
	KUNIT_EXPECT_EQ(test, planned->dst.yrgb_addr, 0x50000000ULL);
	KUNIT_EXPECT_EQ(test, planned->dst.uv_addr, 0ULL);
	KUNIT_EXPECT_EQ(test, planned->pat.yrgb_addr, 0ULL);
	KUNIT_EXPECT_EQ(test, run->mem.count, 2U);
	KUNIT_EXPECT_EQ(test, req.src.yrgb_addr, (u64)(uintptr_t)&imports[1]);

	/* Zero is an address like any other. */
	run->mem.maps[0].iova = 0x70000000;
	run->mem.maps[1].iova = 0;
	rk_rga_run_init_plan(run);
	KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), 0);
	KUNIT_EXPECT_EQ(test, planned->src.yrgb_addr, 0ULL);
	KUNIT_EXPECT_EQ(test, planned->src.uv_addr, 128ULL * 64);
	KUNIT_EXPECT_EQ(test, planned->dst.yrgb_addr, 0x70000000ULL);

	/* RGA3 cannot start a plane between two of its bus words. */
	KUNIT_EXPECT_EQ(test, atomic_read(misaligned), 0);
	run->mem.maps[0].iova = 0x70000000 + RK_RGA3_BASE_ALIGN / 2;
	rk_rga_run_init_plan(run);
	KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(misaligned), 1);
	KUNIT_EXPECT_EQ(test, planned->dst.yrgb_addr, 0ULL);
	mutex_unlock(&hw->run_lock);
}

/* Only the running task's destination is mapped for writing. */
static void rk_rga_task_dma_dir_kunit(struct kunit *test)
{
	struct rk_rga_import y = {};
	struct rk_rga_import uv = {};
	struct rk_rga_import dst = {};
	struct rk_rga_task task = {
		.planes = {
			[RK_RGA_IMAGE_SRC] = { &y, &uv },
			[RK_RGA_IMAGE_DST] = { &dst },
		},
	};

	KUNIT_EXPECT_EQ(test, rk_rga_task_dma_dir(&task, &uv), DMA_TO_DEVICE);
	KUNIT_EXPECT_EQ(test, rk_rga_task_dma_dir(&task, &dst),
			DMA_BIDIRECTIONAL);
	task.planes[RK_RGA_IMAGE_DST][1] = &uv;
	KUNIT_EXPECT_EQ(test, rk_rga_task_dma_dir(&task, &uv),
			DMA_BIDIRECTIONAL);
}

/* What the exporter of a two-page DMA-BUF answers, and what it has given out. */
struct rk_rga_kunit_buf {
	dma_addr_t page[2];	/* where the device finds them; 0: missing */
	struct page *piece;	/* or 1 MiB, which the DMA API has to map */
	int attach_ret;
	int map_ret;
	unsigned int attached;
	unsigned int mapped;
	void *cpu;		/* where the CPU finds them; NULL: nowhere */
	bool iomem;
	int access_ret;
	unsigned int vmapped;
	unsigned int accesses;	/* that have begun and not ended */
};

static int rk_rga_kunit_buf_attach(struct dma_buf *dmabuf,
				   struct dma_buf_attachment *attach)
{
	struct rk_rga_kunit_buf *buf = dmabuf->priv;

	if (!buf->attach_ret)
		buf->attached++;

	return buf->attach_ret;
}

static void rk_rga_kunit_buf_detach(struct dma_buf *dmabuf,
				    struct dma_buf_attachment *attach)
{
	struct rk_rga_kunit_buf *buf = dmabuf->priv;

	buf->attached--;
}

static struct sg_table *
rk_rga_kunit_buf_map(struct dma_buf_attachment *attach,
		     enum dma_data_direction dir)
{
	struct rk_rga_kunit_buf *buf = attach->dmabuf->priv;
	struct scatterlist *sg;
	struct sg_table *sgt;
	unsigned int i;
	int ret;

	if (buf->map_ret)
		return ERR_PTR(buf->map_ret);
	sgt = kzalloc_obj(*sgt, GFP_KERNEL);
	if (!sgt)
		return ERR_PTR(-ENOMEM);
	if (sg_alloc_table(sgt, buf->page[1] ? 2 : 1, GFP_KERNEL)) {
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}
	if (buf->piece) {
		sg_set_page(sgt->sgl, buf->piece, SZ_1M, 0);
		ret = dma_map_sgtable(attach->dev, sgt, dir, 0);
		if (ret) {
			sg_free_table(sgt);
			kfree(sgt);
			return ERR_PTR(ret);
		}
	} else {
		for_each_sgtable_sg(sgt, sg, i) {
			sg_dma_address(sg) = buf->page[i];
			sg_dma_len(sg) = PAGE_SIZE;
		}
	}
	buf->mapped++;

	return sgt;
}

static void rk_rga_kunit_buf_unmap(struct dma_buf_attachment *attach,
				   struct sg_table *sgt,
				   enum dma_data_direction dir)
{
	struct rk_rga_kunit_buf *buf = attach->dmabuf->priv;

	buf->mapped--;
	if (buf->piece)
		dma_unmap_sgtable(attach->dev, sgt, dir, 0);
	sg_free_table(sgt);
	kfree(sgt);
}

static int rk_rga_kunit_buf_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct rk_rga_kunit_buf *buf = dmabuf->priv;

	if (buf->iomem)
		iosys_map_set_vaddr_iomem(map, (void __iomem *)buf->cpu);
	else
		iosys_map_set_vaddr(map, buf->cpu);
	buf->vmapped++;

	return 0;
}

static void rk_rga_kunit_buf_vunmap(struct dma_buf *dmabuf,
				    struct iosys_map *map)
{
	struct rk_rga_kunit_buf *buf = dmabuf->priv;

	buf->vmapped--;
}

static int rk_rga_kunit_buf_begin(struct dma_buf *dmabuf,
				  enum dma_data_direction dir)
{
	struct rk_rga_kunit_buf *buf = dmabuf->priv;

	if (!buf->access_ret)
		buf->accesses++;

	return buf->access_ret;
}

static int rk_rga_kunit_buf_end(struct dma_buf *dmabuf,
				enum dma_data_direction dir)
{
	struct rk_rga_kunit_buf *buf = dmabuf->priv;

	buf->accesses--;

	return 0;
}

/* This can come after the case has ended, so it leaves dmabuf->priv alone. */
static void rk_rga_kunit_buf_release(struct dma_buf *dmabuf)
{
}

static const struct dma_buf_ops rk_rga_kunit_buf_ops = {
	.attach = rk_rga_kunit_buf_attach,
	.detach = rk_rga_kunit_buf_detach,
	.map_dma_buf = rk_rga_kunit_buf_map,
	.unmap_dma_buf = rk_rga_kunit_buf_unmap,
	.release = rk_rga_kunit_buf_release,
};

/* The same for memory that the CPU can use. */
static const struct dma_buf_ops rk_rga_kunit_cpu_buf_ops = {
	.attach = rk_rga_kunit_buf_attach,
	.detach = rk_rga_kunit_buf_detach,
	.map_dma_buf = rk_rga_kunit_buf_map,
	.unmap_dma_buf = rk_rga_kunit_buf_unmap,
	.begin_cpu_access = rk_rga_kunit_buf_begin,
	.end_cpu_access = rk_rga_kunit_buf_end,
	.vmap = rk_rga_kunit_buf_vmap,
	.vunmap = rk_rga_kunit_buf_vunmap,
	.release = rk_rga_kunit_buf_release,
};

static struct rk_rga_import *
rk_rga_kunit_import_buf(struct kunit *test, struct rk_rga_service *rga,
			struct rk_rga_kunit_buf *buf)
{
	struct rk_rga_import *import = kzalloc_obj(*import, GFP_KERNEL);
	DEFINE_DMA_BUF_EXPORT_INFO(info);

	KUNIT_ASSERT_NOT_NULL(test, import);
	rk_rga_import_init(import, rga, RK_RGA_IMPORT_DMABUF);
	info.ops = buf->cpu ? &rk_rga_kunit_cpu_buf_ops : &rk_rga_kunit_buf_ops;
	info.size = buf->piece ? SZ_1M : 2 * PAGE_SIZE;
	info.priv = buf;
	import->size = info.size;
	import->dmabuf = dma_buf_export(&info);
	if (IS_ERR(import->dmabuf)) {
		kfree(import);
		KUNIT_FAIL_AND_ABORT(test, "no DMA-BUF");
	}

	return import;
}

/* Pin @size bytes of new user memory that starts @offset bytes into a page. */
static struct rk_rga_import *
rk_rga_kunit_import_user(struct kunit *test, struct rk_rga_service *rga,
			 u32 offset, u32 size, u8 __user **user)
{
	struct rga_external_buffer buffer = { .memory_parm.size = size };
	struct rk_rga_import *import;

	*user = rk_rga_kunit_user_buffer(test, offset + size);
	KUNIT_ASSERT_NOT_NULL(test, *user);
	buffer.memory = (uintptr_t)*user + offset;
	KUNIT_ASSERT_EQ(test, rk_rga_import_userptr(rga, &buffer, &import), 0);

	return import;
}

/* A powered core for mapping, with all that a probe prepares for that. */
static struct rk_rga_hw *
rk_rga_kunit_map_hw(struct kunit *test, const struct rk_rga_engine *engine)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);

	hw->rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, hw->rga);
	hw->regs_live_count = 1;
	hw->engine = engine;
	rk_rga_kunit_add_device(test, hw);
	if (engine->init)
		KUNIT_ASSERT_EQ(test, engine->init(hw), 0);
	/* RGA3 sets one for its IOMMU, which this device does not have. */
	hw->dev->bus_dma_limit = 0;

	return hw;
}

/* The run of a copy between two imports that is to go to @hw. */
static struct rk_rga_run *
rk_rga_kunit_map_run(struct kunit *test, struct rk_rga_hw *hw,
		     struct rga_req *req, struct rk_rga_import *src,
		     struct rk_rga_import *dst)
{
	struct rk_rga_job *job = rk_rga_kunit_job(test, req, 1);
	struct rk_rga_task *task = &job->tasks[0];

	task->core_mask = RK_RGA_CORE_RGA2_MASK | RK_RGA_CORE_RGA3_MASK;
	task->planes[RK_RGA_IMAGE_SRC][0] = src;
	task->planes[RK_RGA_IMAGE_DST][0] = dst;
	rk_rga_task_use_import_identities(req, task);
	job->run.hw = hw;
	rk_rga_run_init_plan(&job->run);

	return &job->run;
}

#define RK_RGA_KUNIT_SRC	0x10000000
#define RK_RGA_KUNIT_DST	0x20000000

/*
 * A step of the way to map the destination that fails, or none.  The source is
 * a DMA-BUF that is mapped by then.
 */
struct rk_rga_kunit_map_step {
	const char *name;
	const struct rk_rga_engine *engine;
	int ret;
	u32 count;		/* mappings that stay until the run ends */
	bool rga2_out;		/* the task is left to RGA3 */
	bool no_table;		/* no memory for a page table */
	bool no_map;		/* the DMA API cannot reach any memory */
	struct rk_rga_kunit_buf buf;
	/* the same for RGA2 alone, which then needs a copy */
	bool rga2_only;
	bool cpu;		/* the CPU can read it */
	size_t size;		/* it is said to have */
	bool staged;		/* there is a copy until the run ends */
	/* user memory instead, from the middle of its first page on */
	u32 user_size;
	bool no_view;		/* no sound list of its pages */
	bool route_b;		/* the DMA API has them, but not in one piece */
	bool force_remap;	/* as if it could not */
};

static void rk_rga_kunit_map_unwind(struct kunit *test,
				    const struct rk_rga_kunit_map_step *step)
{
	/* A device that has to use bounce buffers and has none. */
	static struct io_tlb_mem no_bounce = { .force_bounce = true };
	struct rk_rga_kunit_buf src_buf = {
		.page = { RK_RGA_KUNIT_SRC, RK_RGA_KUNIT_SRC + PAGE_SIZE },
	};
	struct rk_rga_kunit_buf dst_buf = step->buf;
	u32 core_mask = RK_RGA_CORE_RGA2_MASK |
			(step->rga2_only ? 0 : RK_RGA_CORE_RGA3_MASK);
	struct rga_req req = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 2),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 2),
	};
	struct rk_rga_hw *hw = rk_rga_kunit_map_hw(test, step->engine);
	struct rk_rga_stats *stats = &hw->rga->stats;
	bool rga2 = step->engine->scattered;
	struct rk_rga_import *src;
	struct rk_rga_import *dst;
	struct rk_rga_run *run;
	u8 __user *user;
	u32 left;

	src = rk_rga_kunit_import_buf(test, hw->rga, &src_buf);
	if (step->user_size) {
		dst = rk_rga_kunit_import_user(test, hw->rga, 16,
					       step->user_size, &user);
		/* Two pages that happen to be neighbours would be one piece. */
		if (dst->page_count > 1 &&
		    page_to_phys(dst->pages[1]) ==
		    page_to_phys(dst->pages[0]) + PAGE_SIZE)
			swap(dst->pages[0], dst->pages[1]);
		if (step->no_view)
			dst->size = 0;
		req.dst.vir_w = step->user_size / (4 * req.dst.vir_h);
	} else {
		if (step->cpu) {
			dst_buf.cpu = kunit_kzalloc(test, 2 * PAGE_SIZE,
						    GFP_KERNEL);
			KUNIT_ASSERT_NOT_NULL(test, dst_buf.cpu);
		}
		dst = rk_rga_kunit_import_buf(test, hw->rga, &dst_buf);
		dst->size = step->size ?: dst->size;
	}
	hw->rga->route_b_force_remap = step->force_remap;
	if (step->no_map)
		hw->dev->dma_io_tlb_mem = &no_bounce;
	if (step->no_table)
		hw->dev->coherent_dma_mask = DMA_BIT_MASK(PAGE_SHIFT);
	run = rk_rga_kunit_map_run(test, hw, &req, src, dst);
	rk_rga_run_task(run)->core_mask = core_mask;

	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_EQ_MSG(test, rk_rga_run_map(hw, run), step->ret,
			    "%s", step->name);
	/* A mapping that failed has undone itself. */
	KUNIT_EXPECT_EQ_MSG(test, run->mem.count, step->count, "%s", step->name);
	KUNIT_EXPECT_EQ(test, src_buf.mapped, 1U);
	left = step->user_size || step->staged ? 0 : step->count - 1;
	KUNIT_EXPECT_EQ_MSG(test, dst_buf.attached, left, "%s", step->name);
	KUNIT_EXPECT_EQ_MSG(test, dst_buf.mapped, left, "%s", step->name);
	KUNIT_EXPECT_EQ_MSG(test, dst_buf.vmapped, (unsigned int)step->staged,
			    "%s", step->name);
	if (!step->ret)
		KUNIT_EXPECT_EQ_MSG(test, rk_rga_run_to_device(hw, run),
				    step->buf.access_ret, "%s", step->name);
	KUNIT_EXPECT_EQ_MSG(test, rk_rga_run_unmap(hw, run), 0, "%s",
			    step->name);
	mutex_unlock(&hw->run_lock);

	KUNIT_EXPECT_EQ(test, run->mem.count, 0U);
	KUNIT_EXPECT_FALSE(test, run->mem.maps[1].on_device);
	KUNIT_EXPECT_NULL(test, run->mem.rga2_mmu);
	KUNIT_EXPECT_EQ(test, src_buf.mapped + src_buf.attached, 0U);
	KUNIT_EXPECT_EQ_MSG(test, dst_buf.mapped + dst_buf.attached, 0U,
			    "%s", step->name);
	KUNIT_EXPECT_EQ_MSG(test, dst_buf.vmapped + dst_buf.accesses, 0U,
			    "%s", step->name);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->stage_active_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->shadow_head_active_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->shadow_tail_active_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->route_b_active_count), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);

	KUNIT_EXPECT_EQ_MSG(test, rk_rga_run_task(run)->core_mask,
			    core_mask &
			    ~(step->rga2_out ? RK_RGA_CORE_RGA2_MASK : 0),
			    "%s", step->name);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->shadow_setup_failure_count),
			step->no_view);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->route_b_attempt_count),
			step->route_b);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->route_b_ok_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->userptr_rga2_map_attempt_count),
			rga2 && step->user_size);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->userptr_rga2_map_failure_count),
			rga2 && step->user_size && step->count == 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->userptr_rga2_mmu_mapping_count),
			rga2 && step->user_size && step->count == 2);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&stats->userptr_rga2_mmu_prepare_failure_count),
			step->user_size && step->no_table);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->dmabuf_rga2_map_failure_count),
			rga2 && step->buf.map_ret == -EIO);
	KUNIT_EXPECT_EQ_MSG(test, atomic_read(&stats->stage_count),
			    (int)step->staged, "%s", step->name);
	KUNIT_EXPECT_EQ_MSG(test, atomic_read(&stats->stage_failure_count),
			    step->rga2_only && !step->staged, "%s", step->name);

	rk_rga_import_put(src);
	rk_rga_import_put(dst);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->import_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&hw->rga->pinned_userptr_pages),
			0L);
}

/* Whatever step fails, nothing stays mapped, attached or allocated. */
static void rk_rga_map_unwind_dmabuf_kunit(struct kunit *test)
{
	static const struct rk_rga_kunit_map_step steps[] = {
		{ "attach", &rk_rga3_engine, -ENOSPC, 1,
		  .buf = { .attach_ret = -ENOSPC } },
		{ "attach, RGA2", &rk_rga2_engine, -EIO, 1,
		  .buf = { .attach_ret = -EIO } },
		{ "map", &rk_rga3_engine, -EIO, 1, .buf = { .map_ret = -EIO } },
		/* RGA3's IOMMU may reach what RGA2 cannot. */
		{ "map, RGA2", &rk_rga2_engine, -EIO, 1, .rga2_out = true,
		  .buf = { .map_ret = -EIO } },
		{ "map, RGA2, no memory", &rk_rga2_engine, -ENOMEM, 1,
		  .buf = { .map_ret = -ENOMEM } },
		{ "too short", &rk_rga3_engine, -EINVAL, 1,
		  .buf.page = { RK_RGA_KUNIT_DST } },
		{ "too short, RGA2", &rk_rga2_engine, -EINVAL, 1,
		  .buf.page = { RK_RGA_KUNIT_DST } },
		{ "gap", &rk_rga3_engine, -EOPNOTSUPP, 1,
		  .buf.page = { RK_RGA_KUNIT_DST,
				RK_RGA_KUNIT_DST + 2 * PAGE_SIZE } },
		{ "beyond 4 GiB", &rk_rga3_engine, -EOVERFLOW, 1,
		  .buf.page = { SZ_4G - PAGE_SIZE, SZ_4G } },
		{ "one page twice", &rk_rga2_engine, -EOPNOTSUPP, 1,
		  .buf.page = { RK_RGA_KUNIT_DST, RK_RGA_KUNIT_DST } },
		{ "a page of the source", &rk_rga3_engine, -EOPNOTSUPP, 1,
		  .buf.page = { RK_RGA_KUNIT_SRC + PAGE_SIZE,
				RK_RGA_KUNIT_SRC + 2 * PAGE_SIZE } },
		{ "table entry beyond 4 GiB", &rk_rga2_engine, -EOPNOTSUPP, 2,
		  .buf.page = { SZ_4G - PAGE_SIZE, SZ_4G } },
		{ "table memory", &rk_rga2_engine, -ENOMEM, 2, .no_table = true,
		  .buf.page = { RK_RGA_KUNIT_DST,
				RK_RGA_KUNIT_DST + 2 * PAGE_SIZE } },
		{ "none", &rk_rga3_engine, 0, 2,
		  .buf.page = { RK_RGA_KUNIT_DST,
				RK_RGA_KUNIT_DST + PAGE_SIZE } },
		{ "none, RGA2", &rk_rga2_engine, 0, 2,
		  .buf.page = { RK_RGA_KUNIT_DST,
				RK_RGA_KUNIT_DST + 2 * PAGE_SIZE } },
	};

	for (u32 i = 0; i < ARRAY_SIZE(steps); i++)
		rk_rga_kunit_map_unwind(test, &steps[i]);
}

/* The same for the copy of a DMA-BUF that only RGA2 may use and cannot map. */
static void rk_rga_map_unwind_stage_kunit(struct kunit *test)
{
	static const struct rk_rga_kunit_map_step steps[] = {
		{ "not for the CPU", &rk_rga2_engine, -EIO, 1,
		  .rga2_only = true, .buf = { .map_ret = -EIO } },
		{ "no memory", &rk_rga2_engine, -EIO, 1,
		  .rga2_only = true, .cpu = true,
		  .buf = { .map_ret = -EIO, .iomem = true } },
		{ "too large", &rk_rga2_engine, -ENOMEM, 1,
		  .rga2_only = true, .cpu = true, .size = SZ_256M + PAGE_SIZE,
		  .buf = { .map_ret = -EIO } },
		{ "map", &rk_rga2_engine, -EIO, 1,
		  .rga2_only = true, .cpu = true, .no_map = true,
		  .buf = { .map_ret = -EIO } },
		{ "access", &rk_rga2_engine, 0, 2, .staged = true,
		  .rga2_only = true, .cpu = true,
		  .buf = { .map_ret = -EIO, .access_ret = -ENXIO } },
		{ "none", &rk_rga2_engine, 0, 2, .staged = true,
		  .rga2_only = true, .cpu = true,
		  .buf = { .map_ret = -EIO } },
	};

	for (u32 i = 0; i < ARRAY_SIZE(steps); i++)
		rk_rga_kunit_map_unwind(test, &steps[i]);
}

static void rk_rga_map_unwind_user_kunit(struct kunit *test)
{
	static const struct rk_rga_kunit_map_step steps[] = {
		{ "view", &rk_rga3_engine, -EINVAL, 1, .user_size = SZ_2K,
		  .no_view = true },
		{ "view, RGA2", &rk_rga2_engine, -EINVAL, 1, .user_size = SZ_2K,
		  .no_view = true },
		{ "map", &rk_rga3_engine, -EIO, 1, .user_size = SZ_2K,
		  .no_map = true },
		{ "map, RGA2", &rk_rga2_engine, -EIO, 1, .rga2_out = true,
		  .user_size = SZ_2K, .no_map = true },
		/* The device has no IOMMU in which it could be put together. */
		{ "IOVA", &rk_rga3_engine, -EOPNOTSUPP, 1, .user_size = SZ_8K,
		  .route_b = true },
		{ "IOVA, one piece", &rk_rga3_engine, -EOPNOTSUPP, 1,
		  .user_size = SZ_2K, .route_b = true, .force_remap = true },
		{ "table memory", &rk_rga2_engine, -ENOMEM, 2, .no_table = true,
		  .user_size = SZ_8K },
		{ "none", &rk_rga3_engine, 0, 2, .user_size = SZ_2K },
		{ "none, RGA2", &rk_rga2_engine, 0, 2, .user_size = SZ_8K },
	};

	for (u32 i = 0; i < ARRAY_SIZE(steps); i++)
		rk_rga_kunit_map_unwind(test, &steps[i]);
}

/* Two DMA-BUFs of a task with some memory in common would be a hidden overlap. */
static void rk_rga_map_shared_memory_kunit(struct kunit *test)
{
	static const struct {
		const char *name;
		dma_addr_t page;	/* the first one of the destination */
		int ret;
	} cases[] = {
		{ "nothing", RK_RGA_KUNIT_DST, 0 },
		{ "first plane", RK_RGA_KUNIT_SRC, -EOPNOTSUPP },
		{ "second plane", RK_RGA_KUNIT_SRC + 2 * PAGE_SIZE, -EOPNOTSUPP },
		{ "next to it", RK_RGA_KUNIT_SRC + 4 * PAGE_SIZE, 0 },
	};
	struct rk_rga_kunit_buf buf[] = {
		{ { RK_RGA_KUNIT_SRC, RK_RGA_KUNIT_SRC + PAGE_SIZE } },
		{ { RK_RGA_KUNIT_SRC + 2 * PAGE_SIZE,
		    RK_RGA_KUNIT_SRC + 3 * PAGE_SIZE } },
		{},
	};
	struct rk_rga_hw *hw = rk_rga_kunit_map_hw(test, &rk_rga3_engine);
	struct rk_rga_import *imports[ARRAY_SIZE(buf)];

	for (u32 i = 0; i < ARRAY_SIZE(imports); i++)
		imports[i] = rk_rga_kunit_import_buf(test, hw->rga, &buf[i]);
	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		struct rga_req req = {
			.render_mode = RK_RGA_RENDER_BITBLT,
			.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_YCBCR_420_SP,
						128, 32),
			.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888,
						128, 16),
		};
		struct rk_rga_run *run = rk_rga_kunit_map_run(test, hw, &req,
							      imports[0],
							      imports[2]);

		rk_rga_run_task(run)->planes[RK_RGA_IMAGE_SRC][1] = imports[1];
		buf[2].page[0] = cases[i].page;
		buf[2].page[1] = cases[i].page + PAGE_SIZE;
		mutex_lock(&hw->run_lock);
		KUNIT_EXPECT_EQ_MSG(test, rk_rga_run_map(hw, run), cases[i].ret,
				    "%s", cases[i].name);
		rk_rga_run_unmap(hw, run);
		mutex_unlock(&hw->run_lock);
	}
	for (u32 i = 0; i < ARRAY_SIZE(imports); i++)
		rk_rga_import_put(imports[i]);
}

static void rk_rga_kunit_buffer_has_moved(void *fence)
{
	msleep(50);
	dma_fence_signal(fence);
}

/* A signal is for the thread that starts a job, not for the job. */
static void rk_rga_map_signal_kunit(struct kunit *test)
{
	struct rk_rga_kunit_buf bufs[] = {
		{ { RK_RGA_KUNIT_SRC, RK_RGA_KUNIT_SRC + PAGE_SIZE } },
		{ { RK_RGA_KUNIT_DST, RK_RGA_KUNIT_DST + PAGE_SIZE } },
	};
	struct rga_req req = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 2),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 2),
	};
	struct rk_rga_hw *hw = rk_rga_kunit_map_hw(test, &rk_rga3_engine);
	struct dma_fence *move = rk_rga_kunit_alloc_fence(test);
	struct rk_rga_kunit_racer *exporter;
	struct rk_rga_import *src, *dst;
	struct rk_rga_run *run;
	struct dma_resv *resv;

	KUNIT_ASSERT_NOT_NULL(test, move);
	exporter = rk_rga_kunit_racer(test, rk_rga_kunit_buffer_has_moved, move);
	src = rk_rga_kunit_import_buf(test, hw->rga, &bufs[0]);
	dst = rk_rga_kunit_import_buf(test, hw->rga, &bufs[1]);
	run = rk_rga_kunit_map_run(test, hw, &req, src, dst);
	resv = src->dmabuf->resv;
	dma_resv_lock(resv, NULL);
	KUNIT_EXPECT_EQ(test, dma_resv_reserve_fences(resv, 1), 0);
	dma_resv_add_fence(resv, move, DMA_RESV_USAGE_KERNEL);
	dma_resv_unlock(resv);

	allow_signal(SIGUSR1);
	send_sig(SIGUSR1, current, 1);
	rk_rga_kunit_go(exporter);
	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), 0);
	KUNIT_EXPECT_TRUE(test, dma_fence_is_signaled(move));
	KUNIT_EXPECT_TRUE(test, signal_pending(current));
	rk_rga_run_unmap(hw, run);
	mutex_unlock(&hw->run_lock);
	flush_signals(current);
	disallow_signal(SIGUSR1);

	rk_rga_kunit_join(exporter);
	rk_rga_import_put(src);
	rk_rga_import_put(dst);
}

/* What RGA2 writes past the ends of an image is noticed and wiped. */
static void rk_rga_map_guard_kunit(struct kunit *test)
{
	struct rk_rga_kunit_buf src_buf = {
		.page = { RK_RGA_KUNIT_SRC, RK_RGA_KUNIT_SRC + PAGE_SIZE },
	};
	struct rk_rga_kunit_buf dst_buf = {
		.page = { RK_RGA_KUNIT_DST, RK_RGA_KUNIT_DST + 2 * PAGE_SIZE },
	};
	struct rga_req req = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 2),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 2),
	};
	struct rk_rga_hw *hw = rk_rga_kunit_map_hw(test, &rk_rga2_engine);
	atomic_t *hits = &hw->rga->stats.rga2_mmu_sink_hit_count;
	struct rk_rga_import *src, *dst;
	struct rk_rga_run *run;

	src = rk_rga_kunit_import_buf(test, hw->rga, &src_buf);
	dst = rk_rga_kunit_import_buf(test, hw->rga, &dst_buf);
	run = rk_rga_kunit_map_run(test, hw, &req, src, dst);

	for (u32 i = 0; i < RK_RGA2_MMU_SINK_PAGES; i++) {
		u8 *sink = hw->rga2_mmu_sink + i * PAGE_SIZE;
		/* Only the destination has a table, and with it sinks. */
		bool seen = i / RK_RGA2_MMU_SINK_SIDES == RK_RGA2_MMU_DST;

		atomic_set(hits, 0);
		mutex_lock(&hw->run_lock);
		rk_rga_run_init_plan(run);
		KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), 0);
		KUNIT_EXPECT_EQ(test, rk_rga_run_to_device(hw, run), 0);
		sink[PAGE_SIZE - 1] = 0;
		rk_rga_run_unmap(hw, run);
		mutex_unlock(&hw->run_lock);
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(hits), seen, "page %u", i);
		KUNIT_EXPECT_EQ_MSG(test, sink[PAGE_SIZE - 1],
				    seen ? RK_RGA2_MMU_SINK_POISON : 0,
				    "page %u", i);
	}
	rk_rga_import_put(src);
	rk_rga_import_put(dst);
}

/* Where the engine finds byte @at of user memory. */
static u8 *rk_rga_kunit_engine_byte(const struct rk_rga_mapping *map, size_t at)
{
	struct scatterlist *sg;
	unsigned int i;

	/* Without an IOMMU a DMA address is a physical one. */
	for_each_sgtable_dma_sg(map->sgt, sg, i) {
		if (at < sg_dma_len(sg))
			return phys_to_virt(sg_dma_address(sg) + at);
		at -= sg_dma_len(sg);
	}

	return NULL;
}

struct rk_rga_kunit_user_memory {
	const char *name;
	const struct rk_rga_engine *engine;
	u32 size;
	bool bounce;	/* the DMA API copies what the device cannot reach */
};

/*
 * What the engine writes reaches the user.  What the CPU wrote meanwhile into
 * the same cache lines, around the buffer and in a part of it that the engine
 * left alone, is not undone.
 */
static void rk_rga_kunit_user_memory(struct kunit *test,
				     const struct rk_rga_kunit_user_memory *c)
{
	static struct io_tlb_mem bounce;
	struct rk_rga_kunit_buf src_buf = {
		.page = { RK_RGA_KUNIT_SRC, RK_RGA_KUNIT_SRC + PAGE_SIZE },
	};
	struct rga_req req = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 512, 1),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, c->size / 4,
					1),
	};
	struct rk_rga_hw *hw = rk_rga_kunit_map_hw(test, c->engine);
	const u32 offset = 16, first = SZ_1K, last = 100, end = offset + c->size;
	const size_t all = PAGE_ALIGN(end);
	struct rk_rga_import *src, *dst;
	struct rk_rga_mapping *map;
	struct page *own[4] = {};
	struct rk_rga_run *run;
	struct scatterlist *sg;
	u8 __user *user;
	unsigned int n;
	u32 wrong = 0;
	u8 *seen;
	u8 *want;

	if (c->bounce) {
		bounce = *hw->dev->dma_io_tlb_mem;
		bounce.force_bounce = true;
		hw->dev->dma_io_tlb_mem = &bounce;
	}
	seen = kunit_kmalloc(test, all, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, seen);
	want = kunit_kmalloc(test, all, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, want);
	memset(want, 0xa5, all);
	src = rk_rga_kunit_import_buf(test, hw->rga, &src_buf);
	dst = rk_rga_kunit_import_user(test, hw->rga, offset, c->size, &user);
	KUNIT_ASSERT_EQ(test, copy_to_user(user, want, all), 0UL);
	run = rk_rga_kunit_map_run(test, hw, &req, src, dst);
	map = &run->mem.maps[1];

	mutex_lock(&hw->run_lock);
	/* Until the engine gets the pages, there is nothing to copy back. */
	KUNIT_ASSERT_EQ(test, rk_rga_run_map(hw, run), 0);
	memset(want + c->size / 2, 0x44, SZ_1K);
	KUNIT_ASSERT_EQ(test, copy_to_user(user, want, all), 0UL);
	rk_rga_run_unmap(hw, run);
	KUNIT_ASSERT_EQ(test, copy_from_user(seen, user, all), 0UL);
	KUNIT_EXPECT_EQ_MSG(test, memcmp(seen, want, all), 0, "%s", c->name);

	rk_rga_run_init_plan(run);
	KUNIT_ASSERT_EQ(test, rk_rga_run_map(hw, run), 0);
	KUNIT_ASSERT_EQ(test, rk_rga_run_to_device(hw, run), 0);
	KUNIT_EXPECT_TRUE(test, map->on_device);
	for (u32 i = 0; i < c->size; i++)
		wrong += *rk_rga_kunit_engine_byte(map, i) != want[offset + i];
	KUNIT_EXPECT_EQ_MSG(test, wrong, 0U, "%s", c->name);
	if (!c->bounce) {
		/* It sees nothing of the rest of the first and last page. */
		KUNIT_EXPECT_NULL(test,
				  memchr_inv(rk_rga_kunit_engine_byte(map, 0) -
					     offset, 0, offset));
		KUNIT_EXPECT_NULL(test,
				  memchr_inv(rk_rga_kunit_engine_byte(map, c->size - 1) + 1,
					     0, all - end));
	}
	for (u32 i = 0; i < c->size; i++) {
		if (i >= first && i < c->size - last)
			continue;
		*rk_rga_kunit_engine_byte(map, i) = 0x3c;
		want[offset + i] = 0x3c;
	}
	/* An engine writes to memory, not to a cache. */
	for_each_sgtable_dma_sg(map->sgt, sg, n)
		arch_sync_dma_for_device(sg_dma_address(sg), sg_dma_len(sg),
					 DMA_TO_DEVICE);
	want[offset - 1] = 0x11;
	want[offset + first] = 0x22;
	want[end] = 0x33;
	KUNIT_EXPECT_EQ(test, put_user(0x11, user + offset - 1), 0);
	KUNIT_EXPECT_EQ(test, put_user(0x22, user + offset + first), 0);
	KUNIT_EXPECT_EQ(test, put_user(0x33, user + end), 0);

	/* Hold the driver's own pages to see that it lets go of them. */
	n = 0;
	for (u32 i = 0; i < map->view->shadow_count; i++) {
		own[n++] = map->view->shadows[i].shadow;
		own[n++] = map->view->shadows[i].before;
	}
	for (u32 i = 0; i < n; i++)
		get_page(own[i]);
	rk_rga_run_unmap(hw, run);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_GE(test, n, 2U);
	for (u32 i = 0; i < n; i++) {
		KUNIT_EXPECT_EQ(test, page_ref_count(own[i]), 1);
		put_page(own[i]);
	}

	KUNIT_EXPECT_FALSE(test, run->mem.maps[1].on_device);
	KUNIT_EXPECT_EQ(test, copy_from_user(seen, user, all), 0UL);
	KUNIT_EXPECT_EQ_MSG(test, memcmp(seen, want, all), 0, "%s", c->name);

	rk_rga_import_put(src);
	rk_rga_import_put(dst);
}

static void rk_rga_user_memory_kunit(struct kunit *test)
{
	static const struct rk_rga_kunit_user_memory cases[] = {
		{ "one page", &rk_rga3_engine, SZ_2K },
		{ "one page, bounced", &rk_rga3_engine, SZ_2K, true },
		{ "three pages", &rk_rga2_engine, 2 * PAGE_SIZE + SZ_2K },
		{ "three pages, bounced", &rk_rga2_engine,
		  2 * PAGE_SIZE + SZ_2K, true },
	};

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		/* A pool that can grow is a list, which has no simple copy. */
		if (cases[i].bounce && IS_ENABLED(CONFIG_SWIOTLB_DYNAMIC))
			continue;
		rk_rga_kunit_user_memory(test, &cases[i]);
	}
}

/* An engine writes to memory, not to a cache. */
static void rk_rga_kunit_engine_writes(const struct rk_rga_mapping *map,
				       size_t at, u8 value, size_t length)
{
	u8 *byte = rk_rga_kunit_engine_byte(map, at);

	memset(byte, value, length);
	arch_sync_dma_for_device(virt_to_phys(byte), length, DMA_TO_DEVICE);
}

/* A release fence that is on the buffers of its own job. */
struct rk_rga_kunit_own_fence {
	struct dma_fence *fence;
	struct completion job_done;
};

/* Only for a driver that waits for it, or the case would never end. */
static void rk_rga_kunit_own_fence_rescue(void *data)
{
	struct rk_rga_kunit_own_fence *own = data;

	if (!wait_for_completion_timeout(&own->job_done, 5 * HZ))
		dma_fence_signal(own->fence);
}

/*
 * A job on a copy, from the queue to its end.  The engine gets what is in the
 * buffers.  What it changes comes back, and nothing else does: others may write
 * to the buffers meanwhile.  @lost: the exporter refuses that access.
 */
static void rk_rga_kunit_stage_job(struct kunit *test, int lost)
{
	const size_t size = 2 * PAGE_SIZE, line = L1_CACHE_BYTES;
	const size_t ours = PAGE_SIZE - line, others = PAGE_SIZE + line;
	struct rk_rga_kunit_own_fence *own;
	struct rk_rga_kunit_buf bufs[2] = {
		{ .map_ret = -EIO }, { .map_ret = -EIO },
	};
	struct rga_req req = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 2),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 2),
	};
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_kunit_engine *engine = rk_rga_kunit_engine_of(hw);
	struct rk_rga_stats *stats = &hw->rga->stats;
	struct rk_rga_import *imports[2];
	struct rk_rga_kunit_racer *rescue;
	struct rk_rga_job *job;
	struct rk_rga_run *run;
	u8 *want[2];

	own = kunit_kzalloc(test, sizeof(*own), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, own);
	own->fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, own->fence);
	init_completion(&own->job_done);
	rk_rga_kunit_add_device(test, hw);
	engine->ops.scattered = true;
	engine->ops.base_align = 1;
	for (u32 i = 0; i < 2; i++) {
		struct dma_resv *resv;

		want[i] = kunit_kmalloc(test, size, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, want[i]);
		get_random_bytes(want[i], size);
		bufs[i].cpu = kunit_kmalloc(test, size, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, bufs[i].cpu);
		memcpy(bufs[i].cpu, want[i], size);
		imports[i] = rk_rga_kunit_import_buf(test, hw->rga, &bufs[i]);
		resv = imports[i]->dmabuf->resv;
		dma_resv_lock(resv, NULL);
		KUNIT_EXPECT_EQ(test, dma_resv_reserve_fences(resv, 1), 0);
		dma_resv_add_fence(resv, own->fence, DMA_RESV_USAGE_WRITE);
		dma_resv_unlock(resv);
	}
	rescue = rk_rga_kunit_racer(test, rk_rga_kunit_own_fence_rescue, own);
	rk_rga_kunit_go(rescue);

	run = rk_rga_kunit_map_run(test, hw, &req, imports[0], imports[1]);
	rk_rga_run_task(run)->core_mask = RK_RGA_CORE_RGA2_MASK;
	run->hw = NULL;
	job = container_of(run, struct rk_rga_job, run);
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_queue_on(hw, job), 0);
	KUNIT_ASSERT_EQ(test, engine->starts, 1U);
	KUNIT_ASSERT_EQ(test, run->mem.count, 2U);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->stage_active_count), 2);
	for (u32 i = 0; i < 2; i++) {
		u32 wrong = 0;

		for (u32 b = 0; b < size; b++)
			wrong += *rk_rga_kunit_engine_byte(&run->mem.maps[i], b) !=
				 want[i][b];
		KUNIT_EXPECT_EQ_MSG(test, wrong, 0U, "buffer %u", i);
		KUNIT_EXPECT_EQ(test, bufs[i].attached + bufs[i].accesses, 0U);
		/* It is as if somebody else wrote these. */
		memset(bufs[i].cpu + others, 0x22, line);
		memset(want[i] + others, 0x22, line);
	}
	rk_rga_kunit_engine_writes(&run->mem.maps[1], ours, 0x3c, line);
	if (!lost)
		memset(want[1] + ours, 0x3c, line);
	bufs[1].access_ret = lost;
	rk_rga_kunit_interrupt(test, hw);

	KUNIT_EXPECT_FALSE(test, dma_fence_is_signaled(own->fence));
	complete(&own->job_done);
	rk_rga_kunit_join(rescue);
	rk_rga_kunit_expect_ended(test, job, lost);
	for (u32 i = 0; i < 2; i++) {
		KUNIT_EXPECT_MEMEQ(test, (u8 *)bufs[i].cpu, want[i], size);
		KUNIT_EXPECT_EQ(test, bufs[i].vmapped + bufs[i].accesses, 0U);
		rk_rga_import_put(imports[i]);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->stage_count), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->stage_active_count), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&stats->stage_copy_to_bytes),
			2LL * size);
	KUNIT_EXPECT_EQ(test, atomic64_read(&stats->stage_copy_from_bytes),
			lost ? 0LL : (s64)line);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
}

static void rk_rga_map_stage_kunit(struct kunit *test)
{
	rk_rga_kunit_stage_job(test, 0);
	rk_rga_kunit_stage_job(test, -ENXIO);
}

/* The limit is for all copies of a run. */
static void rk_rga_map_stage_limit_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_map_hw(test, &rk_rga2_engine);
	struct rk_rga_import other = { .size = SZ_256M - PAGE_SIZE };
	struct rk_rga_kunit_buf buf = {};
	struct rk_rga_run_mem *mem;
	struct rk_rga_mapping map;

	mem = kunit_kzalloc(test, sizeof(*mem), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mem);
	mem->maps[0].import = &other;
	mem->maps[0].stage = ERR_PTR(-ENODATA);
	mem->count = 1;
	buf.cpu = kunit_kzalloc(test, 2 * PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf.cpu);
	map = (struct rk_rga_mapping) {
		.import = rk_rga_kunit_import_buf(test, hw->rga, &buf),
		.dir = DMA_BIDIRECTIONAL,
	};

	KUNIT_EXPECT_EQ(test, rk_rga_stage_map(hw, mem, &map), -ENOMEM);
	KUNIT_EXPECT_NULL(test, map.stage);
	other.size -= PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, rk_rga_stage_map(hw, mem, &map), 0);
	KUNIT_EXPECT_NOT_NULL(test, map.sgt);
	if (map.stage)
		rk_rga_stage_unmap(hw, &map);
	KUNIT_EXPECT_EQ(test, buf.vmapped, 0U);
	rk_rga_import_put((struct rk_rga_import *)map.import);
}

/*
 * The case that all this is for: 1 MiB in one piece, as the system heap hands
 * it out, above 4 GiB.  Here the DMA API really refuses to map it for RGA2.
 */
static void rk_rga_map_high_piece_kunit(struct kunit *test)
{
	struct rk_rga_kunit_buf src_buf = {
		.page = { RK_RGA_KUNIT_SRC, RK_RGA_KUNIT_SRC + PAGE_SIZE },
	};
	struct rga_req req = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 2),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 1024, 256),
	};
	const size_t last = SZ_1M - L1_CACHE_BYTES;
	struct rk_rga_kunit_buf dst_buf = {};
	struct rk_rga_import *src, *dst;
	struct rk_rga_run *run;
	struct rk_rga_hw *hw;
	u8 *cpu;

	dst_buf.piece = alloc_pages(GFP_KERNEL | __GFP_COMP | __GFP_NOWARN |
				    __GFP_NORETRY, get_order(SZ_1M));
	if (!dst_buf.piece || page_to_phys(dst_buf.piece) < SZ_4G) {
		if (dst_buf.piece)
			__free_pages(dst_buf.piece, get_order(SZ_1M));
		kunit_skip(test, "no such memory above 4 GiB");
	}
	cpu = page_address(dst_buf.piece);
	dst_buf.cpu = cpu;
	memset(cpu, 0xa5, SZ_1M);

	hw = rk_rga_kunit_map_hw(test, &rk_rga2_engine);
	src = rk_rga_kunit_import_buf(test, hw->rga, &src_buf);
	dst = rk_rga_kunit_import_buf(test, hw->rga, &dst_buf);
	run = rk_rga_kunit_map_run(test, hw, &req, src, dst);

	mutex_lock(&hw->run_lock);
	/* RGA3 could run it, too. */
	KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), -EIO);
	rk_rga_run_unmap(hw, run);
	KUNIT_EXPECT_EQ(test, rk_rga_run_task(run)->core_mask,
			RK_RGA_CORE_RGA3_MASK);

	rk_rga_run_task(run)->core_mask = RK_RGA_CORE_RGA2_MASK;
	rk_rga_run_init_plan(run);
	KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.stage_count), 1);
	KUNIT_EXPECT_EQ(test, rk_rga_run_to_device(hw, run), 0);
	if (run->mem.count == 2) {
		const struct rk_rga_mapping *map = &run->mem.maps[1];
		struct scatterlist *sg;
		u32 bounced = 0;
		unsigned int i;

		/* RGA2 reaches the copy itself. */
		for_each_sgtable_sg(map->sgt, sg, i)
			bounced += sg_dma_address(sg) != sg_phys(sg);
		KUNIT_EXPECT_EQ(test, bounced, 0U);
		KUNIT_EXPECT_EQ(test, *rk_rga_kunit_engine_byte(map, last), 0xa5);
		rk_rga_kunit_engine_writes(map, last, 0x3c, L1_CACHE_BYTES);
	}
	KUNIT_EXPECT_EQ(test, rk_rga_run_unmap(hw, run), 0);
	mutex_unlock(&hw->run_lock);

	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(cpu, 0xa5, SZ_1M),
			    (void *)(cpu + last));
	KUNIT_EXPECT_NULL(test, memchr_inv(cpu + last, 0x3c, L1_CACHE_BYTES));
	KUNIT_EXPECT_EQ(test, dst_buf.mapped + dst_buf.attached, 0U);
	rk_rga_import_put(src);
	rk_rga_import_put(dst);
	__free_pages(dst_buf.piece, get_order(SZ_1M));
}

static struct kunit_case rk_rga_map_test_cases[] = {
	KUNIT_CASE(rk_rga_run_map_kunit),
	KUNIT_CASE(rk_rga_task_dma_dir_kunit),
	KUNIT_CASE(rk_rga_map_unwind_dmabuf_kunit),
	KUNIT_CASE(rk_rga_map_unwind_stage_kunit),
	KUNIT_CASE(rk_rga_map_unwind_user_kunit),
	KUNIT_CASE(rk_rga_map_shared_memory_kunit),
	KUNIT_CASE(rk_rga_map_signal_kunit),
	KUNIT_CASE(rk_rga_map_guard_kunit),
	KUNIT_CASE(rk_rga_user_memory_kunit),
	KUNIT_CASE(rk_rga_map_stage_kunit),
	KUNIT_CASE(rk_rga_map_stage_limit_kunit),
	KUNIT_CASE(rk_rga_map_high_piece_kunit),
	{ }
};

static struct kunit_suite rk_rga_map_test_suite = {
	.name = "rk_rga_rewrite_map",
	.test_cases = rk_rga_map_test_cases,
};

kunit_test_suite(rk_rga_map_test_suite);
