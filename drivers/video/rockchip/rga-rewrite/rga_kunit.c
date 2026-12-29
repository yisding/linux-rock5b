// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"
#include <kunit/platform_device.h>
#include <linux/irq.h>

/*
 * The engines that can run one task of a synthetic job, each as the mask of
 * all its cores.
 */
int rk_rga_kunit_task_engines(struct rk_rga_job *job, u32 task_index,
			      u32 *engines)
{
	u32 core_mask = 0;
	int ret = rk_rga_task_find_cores(job, task_index, &core_mask);

	*engines = 0;
	if (core_mask & RK_RGA_CORE_RGA3_MASK)
		*engines |= RK_RGA_CORE_RGA3_MASK;
	if (core_mask & RK_RGA_CORE_RGA2_MASK)
		*engines |= RK_RGA_CORE_RGA2_MASK;

	return ret;
}

/* The same for the current task, once every task is known to be valid. */
int rk_rga_kunit_engines(struct rk_rga_job *job, u32 *engines)
{
	int ret;

	for (u32 i = 0; i < job->task_count; i++) {
		ret = rk_rga_kunit_task_engines(job, i, engines);
		if (ret)
			return ret;
	}

	return rk_rga_kunit_task_engines(job, job->current_task, engines);
}

/* The engine the current task goes to: RGA3 when either can run it. */
int rk_rga_kunit_engine(struct rk_rga_job *job)
{
	u32 engines;
	int ret = rk_rga_kunit_engines(job, &engines);

	if (ret)
		return ret;

	return engines & RK_RGA_CORE_RGA3_MASK ?: engines;
}

/* Go to the next task, if @result allows it and there is one. */
int rk_rga_kunit_advance_task(struct rk_rga_job *job, int result)
{
	if (result || job->current_task + 1 >= job->task_count)
		return 0;
	job->current_task++;

	return 1;
}

/* Give @job a task for each request.  They have no imports. */
void rk_rga_kunit_set_tasks(struct kunit *test, struct rk_rga_job *job,
			    const struct rga_req *reqs, u32 count)
{
	job->tasks = kunit_kcalloc(test, count, sizeof(*job->tasks), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->tasks);
	for (u32 i = 0; i < count; i++)
		job->tasks[i].req = &reqs[i];
	job->task_count = count;
}

/*
 * A job as submission leaves it, with room for either engine's commands.  The
 * test can still change @reqs.
 */
struct rk_rga_job *rk_rga_kunit_job(struct kunit *test,
				    const struct rga_req *reqs,
				    u32 task_count, u32 import_count)
{
	const size_t cmd_size = sizeof(u32) * max(RK_RGA2_CMD_REG_COUNT,
						  RK_RGA3_CMD_REG_COUNT);
	struct rk_rga_job *job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);
	rk_rga_kunit_set_tasks(test, job, reqs, task_count);
	job->import_count = import_count;
	job->run.cmd = kunit_kzalloc(test, cmd_size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->run.cmd);

	return job;
}

/* The command words, zero until rk_rga_kunit_emit*(). */
u32 *rk_rga_kunit_cmd(struct rk_rga_job *job)
{
	return rk_rga_job_run(job)->cmd;
}

/* Plan the synthetic request as it stands now.  Its addresses are final. */
int rk_rga_kunit_plan(struct rk_rga_job *job, const struct rk_rga_engine *engine)
{
	struct rk_rga_run *run = rk_rga_job_run(job);

	rk_rga_run_init_plan(run);

	return rk_rga_run_finish_plan(run, engine);
}

/* Plan the request and emit it. */
int rk_rga_kunit_emit_on(struct rk_rga_job *job,
			 const struct rk_rga_engine *engine)
{
	struct rk_rga_run *run = rk_rga_job_run(job);
	int ret = rk_rga_kunit_plan(job, engine);

	if (ret)
		return ret;
	memset(run->cmd, 0, engine->cmd_size);
	engine->emit(&run->plan, run->cmd);

	return 0;
}

/* The same on the engine the task goes to, which is the return value. */
int rk_rga_kunit_emit(struct rk_rga_job *job)
{
	int engine = rk_rga_kunit_engine(job);

	if (engine < 0)
		return engine;

	return rk_rga_kunit_emit_on(job, engine == RK_RGA_CORE_RGA3_MASK ?
					 &rk_rga3_engine : &rk_rga2_engine) ?:
	       engine;
}

/*
 * The register of the window that reads the source: WIN0, or its WIN1 twin
 * when the overlay unit places the result over the destination.
 */
u32 rk_rga3_kunit_src_win(const u32 *cmd, u32 win0_offset)
{
	u32 win1 = RK_RGA3_WIN1_RD_CTRL_OFFSET;

	if (cmd[win1 / 4] & RK_RGA3_WIN0_ENABLE)
		win0_offset += win1 - RK_RGA3_WIN0_RD_CTRL_OFFSET;

	return cmd[win0_offset / 4];
}

/* The write base is the surface's; only the overlay offset moves the window. */
void rk_rga3_kunit_expect_placed(struct kunit *test, const u32 *cmd,
				 const struct rga_img_info_t *dst)
{
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_WR_Y_BASE_OFFSET / 4],
			lower_32_bits(dst->yrgb_addr));
	KUNIT_EXPECT_EQ(test, cmd[RK_RGA3_OVLP_OFF_OFFSET / 4],
			dst->x_offset | ((u32)dst->y_offset << 16));
}

struct rga_req rk_rga_fill_task(u32 core)
{
	return (struct rga_req) {
		.render_mode = RK_RGA_RENDER_COLOR_FILL,
		.core = core,
		.dst = {
			.act_w = 64,
			.act_h = 32,
			.vir_w = 64,
			.vir_h = 32,
			.format = RK_RGA_FORMAT_RGBA_8888,
		},
	};
}

static DEFINE_SPINLOCK(rk_rga_kunit_fence_lock);

struct rk_rga_kunit_service {
	struct rk_rga_service rga;
	struct rk_rga_session session;
};

void rk_rga_kunit_sync_cleanup(void *data)
{
	struct rk_rga_kunit_sync_cleanup *cleanup = data;
	unsigned long flags;

	spin_lock_irqsave(&cleanup->hw->job_lock, flags);
	cleanup->hw->removing = true;
	spin_unlock_irqrestore(&cleanup->hw->job_lock, flags);
	rk_rga_sched_abort(cleanup->hw, cleanup->session, -ECANCELED);
	cancel_work_sync(&cleanup->ioctl->work);
	cancel_delayed_work_sync(&cleanup->hw->recover_work);
}

struct rk_rga_service *
rk_rga_kunit_alloc_service(struct kunit *test)
{
	struct rk_rga_kunit_service *service;

	service = kunit_kzalloc(test, sizeof(*service), GFP_KERNEL);
	if (!service)
		return NULL;
	rk_rga_service_state_init(&service->rga);
	rk_rga_session_init(&service->session, &service->rga);

	return &service->rga;
}

/* The session of the jobs on @hw that did not bring one. */
struct rk_rga_session *rk_rga_kunit_session(struct rk_rga_hw *hw)
{
	return &container_of(hw->rga, struct rk_rga_kunit_service, rga)->session;
}

struct rk_rga_service *
rk_rga_kunit_session_init(struct kunit *test,
			   struct rk_rga_session *session)
{
	struct rk_rga_service *rga = rk_rga_kunit_alloc_service(test);

	if (!rga)
		return NULL;
	rk_rga_session_init(session, rga);

	return rga;
}

void __user *rk_rga_kunit_user_buffer(struct kunit *test, size_t size)
{
	unsigned long useraddr;

	useraddr = kunit_vm_mmap(test, NULL, 0, PAGE_ALIGN(size ? size : 1),
				 PROT_READ | PROT_WRITE,
				 MAP_ANONYMOUS | MAP_PRIVATE, 0);
	if (!useraddr || useraddr >= TASK_SIZE) {
		KUNIT_FAIL(test, "failed to allocate userspace buffer");
		return NULL;
	}

	return (void __user *)useraddr;
}

void rk_rga_kunit_fence_put(void *data)
{
	dma_fence_put(data);
}

void rk_rga_kunit_close_fd(void *data)
{
	close_fd((int)(unsigned long)data - 1);
}

void rk_rga_kunit_release_file(void *data)
{
	struct file *file = data;

	if (file->private_data)
		rk_rga_release(NULL, file);
}

/* What userspace gets for an ioctl on the file of @session. */
long rk_rga_kunit_ioctl(struct rk_rga_session *session, unsigned int cmd,
			void __user *arg)
{
	struct file file = { .private_data = session };

	return rk_rga_ioctl(&file, cmd, (unsigned long)arg);
}

int rk_rga_kunit_track_fd(struct kunit *test, int fd)
{
	if (fd < 0)
		return fd;
	return kunit_add_action_or_reset(test, rk_rga_kunit_close_fd,
					 (void *)(unsigned long)(fd + 1));
}

void rk_rga_kunit_release_fd(struct kunit *test, int fd)
{
	kunit_release_action(test, rk_rga_kunit_close_fd,
			     (void *)(unsigned long)(fd + 1));
}

int rk_rga_kunit_track_fence(struct kunit *test,
			      struct dma_fence *fence)
{
	if (!fence)
		return 0;
	return kunit_add_action_or_reset(test, rk_rga_kunit_fence_put, fence);
}

struct dma_fence *rk_rga_kunit_get_fence(struct kunit *test, int fd)
{
	struct dma_fence *fence = sync_file_get_fence(fd);

	if (rk_rga_kunit_track_fence(test, fence))
		return NULL;
	return fence;
}

struct dma_fence *rk_rga_kunit_alloc_fence(struct kunit *test)
{
	struct dma_fence *fence;

	fence = kzalloc_obj(*fence, GFP_KERNEL);
	if (!fence)
		return NULL;

	dma_fence_init(fence, &rk_rga_fence_ops, &rk_rga_kunit_fence_lock,
		       dma_fence_context_alloc(1), 1);
	if (rk_rga_kunit_track_fence(test, fence))
		return NULL;

	return fence;
}

int rk_rga_kunit_install_fence_fd(struct kunit *test,
				   struct dma_fence *fence)
{
	struct sync_file *sync_file;
	int reserved_fd;
	int fd;
	int ret;

	/*
	 * A case runs in a fresh kthread whose file table starts empty, so the
	 * lowest descriptor handed out here would be zero.  A process never
	 * submits descriptor zero as an acquire fence -- there it is stdin --
	 * which is why the legacy BLIT ABI reads in_fence_fd == 0 as "no
	 * fence".  A fixture that installs its sync-file there hands over a
	 * fence the ABI is required to ignore, which un-gates the jobs the
	 * pending-acquire cases need to stay blocked.  Burn the low descriptor
	 * first, the way the MPP suite does for its dma-buf descriptors, so
	 * this one is positive like a process's.
	 */
	reserved_fd = get_unused_fd_flags(O_CLOEXEC);
	if (reserved_fd < 0)
		return reserved_fd;

	fd = rk_rga_fence_create_fd(fence, &sync_file);
	put_unused_fd(reserved_fd);
	if (fd < 0)
		return fd;

	rk_rga_fence_install_fd(fd, sync_file);
	ret = rk_rga_kunit_track_fd(test, fd);
	if (ret)
		return ret;

	return fd;
}

struct rga_img_info_t rk_rga_kunit_img(u64 addr, u32 format,
				       u16 width, u16 height)
{
	return (struct rga_img_info_t) {
		.yrgb_addr = addr,
		.uv_addr = rk_rga_format_has(format, RK_RGA_FMT_YUV) ?
			   addr + 0x100000 : 0,
		.format = format,
		.act_w = width,
		.act_h = height,
		.vir_w = width,
		.vir_h = height,
	};
}

/*
 * Convert a pixel-width test image to the raster 10-bit byte-stride ABI
 * (compact rows pack 10 bits/pixel, incompact rows 2 bytes/pixel).  Call
 * after rk_rga_kunit_img() for every RASTER 10-bit image; TILE/FBC 10-bit
 * images keep the pixel convention.
 */
void rk_rga_kunit_img_10b_stride(struct rga_img_info_t *img)
{
	img->vir_w = img->compact_mode == RK_RGA_10BIT_INCOMPACT ?
		     img->vir_w * 2 :
		     DIV_ROUND_UP((u32)img->vir_w * 10, 8);
}

struct rga_req rk_rga_ffmpeg_bitblt_task(u32 src_format,
					 u32 dst_format)
{
	return (struct rga_req) {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0x10000000, src_format, 1920, 1080),
		.dst = rk_rga_kunit_img(0x20000000, dst_format, 1280, 720),
		.yuv2rgb_mode = 1,
		.in_fence_fd = -1,
	};
}

struct rk_rga_hw *rk_rga_kunit_alloc_hw(struct kunit *test)
{
	struct rk_rga_hw *hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, hw);
	rk_rga_hw_state_init(hw);
	hw->rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, hw->rga);
	hw->engine = &rk_rga3_engine;
	/* Masking this one does nothing.  Zero would be somebody's interrupt. */
	hw->irq = IRQ_NOTCONNECTED;

	return hw;
}

static void rk_rga_kunit_fake_read_irq(struct rk_rga_hw *hw,
				       struct rk_rga_irq *irq)
{
	*irq = rk_rga_kunit_engine_of(hw)->irq;
}

static void rk_rga_kunit_fake_read_status(struct rk_rga_hw *hw,
					  struct rk_rga_irq *irq)
{
}

static void rk_rga_kunit_fake_clear_irq(struct rk_rga_hw *hw)
{
}

static void rk_rga_kunit_fake_start(struct rk_rga_hw *hw,
				    const struct rk_rga_run *run)
{
	rk_rga_kunit_engine_of(hw)->starts++;
	rk_rga_kunit_engine_of(hw)->start_refs = refcount_read(&hw->refs);
}

static int rk_rga_kunit_fake_validate(const struct rga_req *task,
				      union rk_rga_profile *profile)
{
	return 0;
}

static void rk_rga_kunit_fake_emit(const struct rk_rga_plan *plan, u32 *cmd)
{
}

static int rk_rga_kunit_fake_pre_start(struct rk_rga_hw *hw)
{
	return rk_rga_kunit_engine_of(hw)->start_result;
}

static int rk_rga_kunit_fake_soft_reset(struct rk_rga_hw *hw)
{
	struct rk_rga_kunit_engine *engine = rk_rga_kunit_engine_of(hw);

	engine->resets++;
	if (engine->failures && engine->resets > engine->failures)
		return 0;

	return engine->reset_result;
}

/*
 * A core whose engine is not hardware: what its interrupt register says and
 * whether a reset stops it is up to the test.
 */
struct rk_rga_hw *rk_rga_kunit_fake_hw(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_kunit_engine *engine =
		kunit_kzalloc(test, sizeof(*engine), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, engine);
	engine->ops = (struct rk_rga_engine) {
		.name = "fake",
		.cmd_size = SZ_64,
		.validate = rk_rga_kunit_fake_validate,
		.emit = rk_rga_kunit_fake_emit,
		.pre_start = rk_rga_kunit_fake_pre_start,
		.read_irq = rk_rga_kunit_fake_read_irq,
		.read_status = rk_rga_kunit_fake_read_status,
		.clear_irq = rk_rga_kunit_fake_clear_irq,
		.start = rk_rga_kunit_fake_start,
		.soft_reset = rk_rga_kunit_fake_soft_reset,
	};
	hw->engine = &engine->ops;
	/* Its registers can be read, although nobody powers it. */
	hw->regs_live_count = 1;

	return hw;
}

static void rk_rga_kunit_disable_pm(void *data)
{
	pm_runtime_disable(data);
}

/* Give a fake core what it takes to start a job: power and command memory. */
void rk_rga_kunit_add_device(struct kunit *test, struct rk_rga_hw *hw)
{
	struct platform_device *pdev =
		kunit_platform_device_alloc(test, "rga-fake",
					    PLATFORM_DEVID_AUTO);

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, pdev), 0);
	hw->dev = &pdev->dev;
	pm_runtime_enable(hw->dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							rk_rga_kunit_disable_pm,
							hw->dev), 0);
}

static void rk_rga_kunit_free_line(void *data)
{
	struct rk_rga_hw *hw = data;

	free_irq(hw->irq, hw);
	irq_free_desc(hw->irq);
}

/*
 * Give a core an interrupt line that nothing raises, to see if it is masked.
 * Another core can share it.
 */
void rk_rga_kunit_add_line(struct kunit *test, struct rk_rga_hw *hw)
{
	int irq = irq_alloc_desc(NUMA_NO_NODE);

	KUNIT_ASSERT_GT(test, irq, 0);
	irq_set_chip_and_handler(irq, &dummy_irq_chip, handle_simple_irq);
	hw->irq = irq;
	if (request_threaded_irq(irq, rk_rga_irq_handler, rk_rga_irq_thread,
				 IRQF_SHARED, "rga-kunit", hw)) {
		irq_free_desc(irq);
		KUNIT_FAIL_AND_ABORT(test, "no interrupt line");
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							rk_rga_kunit_free_line,
							hw), 0);
}

/*
 * Let the callbacks of the platform driver run on a core.  Another one is on
 * its line, as an IOMMU is on that of RGA3.
 */
void rk_rga_kunit_bind(struct kunit *test, struct rk_rga_hw *hw)
{
	struct rk_rga_hw *peer = rk_rga_kunit_fake_hw(test);
	int ret;

	rk_rga_kunit_add_line(test, peer);
	hw->irq = peer->irq;
	rk_rga_kunit_add_device(test, hw);
	dev_set_drvdata(hw->dev, hw);
	ret = devm_request_threaded_irq(hw->dev, hw->irq, rk_rga_irq_handler,
					rk_rga_irq_thread, IRQF_SHARED,
					"rga-kunit", hw);
	KUNIT_ASSERT_EQ(test, ret, 0);
}

bool rk_rga_kunit_line_masked(const struct rk_rga_hw *hw)
{
	return irqd_irq_disabled(irq_get_irq_data(hw->irq));
}

/* A new job without tasks. */
struct rk_rga_job *rk_rga_kunit_bare_job(struct kunit *test)
{
	/* A job embeds work items, so it cannot live on the stack. */
	struct rk_rga_job *job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	return job;
}

/* The same with a release fence, which the case puts and not the job. */
struct rk_rga_job *rk_rga_kunit_fenced_job(struct kunit *test)
{
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);

	job->release_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, job->release_fence);

	return job;
}

/* A job of @count tasks, for a fake core that can start it. */
struct rk_rga_job *
rk_rga_kunit_startable_job(struct kunit *test, struct rk_rga_session *session,
			   u32 count, u32 core_mask)
{
	struct rga_req *reqs = kunit_kcalloc(test, count, sizeof(*reqs),
					     GFP_KERNEL);
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);

	KUNIT_ASSERT_NOT_NULL(test, reqs);
	rk_rga_kunit_set_tasks(test, job, reqs, count);
	for (u32 i = 0; i < count; i++)
		job->tasks[i].core_mask = core_mask;
	KUNIT_ASSERT_EQ(test, rk_rga_session_track_job(session, job), 0);

	return job;
}

/*
 * A job of @count tasks, which go from core 0 to core 1 and back.  Its last
 * reference frees it.
 */
struct rk_rga_job *
rk_rga_kunit_owned_job(struct kunit *test, struct rk_rga_session *session,
		       u32 count)
{
	struct rk_rga_job *job = kzalloc_obj(*job, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);
	job->reqs = kcalloc(count, sizeof(*job->reqs), GFP_KERNEL);
	job->tasks = kcalloc(count, sizeof(*job->tasks), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->reqs);
	KUNIT_ASSERT_NOT_NULL(test, job->tasks);
	job->task_count = count;
	for (u32 i = 0; i < count; i++) {
		job->tasks[i].req = &job->reqs[i];
		job->tasks[i].core_mask = BIT(i % 2);
	}
	KUNIT_ASSERT_EQ(test, rk_rga_session_track_job(session, job), 0);

	return job;
}

/* The engine of @hw is done with its task. */
void rk_rga_kunit_interrupt(struct kunit *test, struct rk_rga_hw *hw)
{
	rk_rga_kunit_engine_of(hw)->irq.done = true;
	KUNIT_ASSERT_EQ(test, rk_rga_irq_handler(0, hw), IRQ_WAKE_THREAD);
	rk_rga_irq_thread(0, hw);
}

/*
 * Submit @job, unless it is already, to its session or to that of the core's
 * service.  The caller keeps the reference it was created with.
 */
void rk_rga_kunit_track(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	if (list_empty(&job->session_node))
		WARN_ON(rk_rga_session_track_job(job->session ?:
						 rk_rga_kunit_session(hw), job));
}

/* Queue @job on a core that is not in the list. */
int rk_rga_kunit_queue_on(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	rk_rga_kunit_track(hw, job);
	refcount_inc(&hw->refs);

	return rk_rga_sched_queue_on_hw(job, hw);
}

/* Let @job have @hw, as after queueing. */
static void rk_rga_kunit_give(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	rk_rga_kunit_track(hw, job);
	memset(&job->run, 0, sizeof(job->run));
	refcount_inc(&hw->refs);
	job->run.hw = hw;
}

/* Put @job into the slot of @hw, as dispatch does. */
void rk_rga_kunit_install(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	rk_rga_kunit_give(hw, job);

	mutex_lock(&hw->run_lock);
	spin_lock_irq(&hw->job_lock);
	hw->active = job;
	spin_unlock_irq(&hw->job_lock);
	mutex_unlock(&hw->run_lock);
}

/* Put @job into the queue of @hw in the same way, without starting anything. */
void rk_rga_kunit_park(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	rk_rga_kunit_give(hw, job);
	list_add_tail(&job->node, &hw->job_queue);
	hw->queued_jobs++;
}

/* End a job in the slot that the case did not end. */
void rk_rga_kunit_uninstall(struct rk_rga_hw *hw)
{
	struct rk_rga_job *job;

	mutex_lock(&hw->run_lock);
	job = rk_rga_run_claim(hw, RK_RGA_CLAIM_ABORT, NULL);
	mutex_unlock(&hw->run_lock);
	if (job)
		rk_rga_job_complete(job, -ECANCELED);
}

/* @job ended with @result, and is no longer part of anything. */
void rk_rga_kunit_expect_ended(struct kunit *test, struct rk_rga_job *job,
			       int result)
{
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, result);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), NULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&job->node));
	KUNIT_EXPECT_TRUE(test, list_empty(&job->session_node));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	if (job->release_fence)
		KUNIT_EXPECT_EQ(test, dma_fence_get_status(job->release_fence),
				result ?: 1);
}

/* The run of a new job, in the slot of @hw if there is one. */
struct rk_rga_run *rk_rga_kunit_run(struct kunit *test, struct rk_rga_hw *hw)
{
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);

	if (hw)
		rk_rga_kunit_install(hw, job);

	return &job->run;
}

/* Turn an address task into one that names two imported buffers. */
void rk_rga_kunit_use_handles(struct rga_req *task, u32 src, u32 dst)
{
	task->handle_flag = 1;
	task->src.yrgb_addr = src;
	task->src.uv_addr = 0;
	task->src.v_addr = 0;
	task->dst.yrgb_addr = dst;
	task->dst.uv_addr = 0;
	task->dst.v_addr = 0;
}

/* The buffers of rk_rga_ffmpeg_bitblt_task(), imported under two handles. */
void rk_rga_kunit_add_imports(struct kunit *test,
			      struct rk_rga_session *session,
			      u32 src_handle, struct rk_rga_import **src,
			      u32 dst_handle, struct rk_rga_import **dst)
{
	*src = rk_rga_kunit_import(test);
	*dst = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, *src);
	KUNIT_ASSERT_NOT_NULL(test, *dst);
	(*src)->size = (size_t)1920 * 1080 * 4;
	(*dst)->size = (size_t)1280 * 720 * 4;
	KUNIT_ASSERT_EQ(test, idr_alloc(&session->imports, *src, src_handle,
					src_handle + 1, GFP_KERNEL),
			src_handle);
	KUNIT_ASSERT_EQ(test, idr_alloc(&session->imports, *dst, dst_handle,
					dst_handle + 1, GFP_KERNEL),
			dst_handle);
}

/* The case is over: both handles must still be there. */
void rk_rga_kunit_drop_imports(struct kunit *test,
			       struct rk_rga_session *session,
			       u32 src_handle, struct rk_rga_import *src,
			       u32 dst_handle, struct rk_rga_import *dst)
{
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session->imports, src_handle),
			    src);
	KUNIT_EXPECT_PTR_EQ(test, idr_remove(&session->imports, dst_handle),
			    dst);
	rk_rga_import_put(src);
	rk_rga_import_put(dst);
	idr_destroy(&session->requests);
	idr_destroy(&session->imports);
}

/* Wait for an asynchronous owner to drop its reference; false on timeout. */
bool rk_rga_kunit_wait_refs(refcount_t *refs, unsigned int want)
{
	unsigned int i;

	for (i = 0; i < 1000; i++) {
		if (refcount_read(refs) == want)
			return true;
		usleep_range(1000, 2000);
	}

	return refcount_read(refs) == want;
}

struct rk_rga_import *rk_rga_kunit_import(struct kunit *test)
{
	struct rk_rga_import *import;
	struct rk_rga_service *rga;

	rga = rk_rga_kunit_alloc_service(test);
	if (!rga)
		return NULL;
	import = kzalloc_obj(*import, GFP_KERNEL);
	if (!import) {
		KUNIT_FAIL(test, "failed to allocate fake import");
		return NULL;
	}
	rk_rga_import_init(import, rga, RK_RGA_IMPORT_USERPTR);
	/* No pages: none are pinned or charged, and releasing it must not try. */
	import->userptr_extents =
		kcalloc(1, sizeof(*import->userptr_extents), GFP_KERNEL);
	if (!import->userptr_extents) {
		kfree(import);
		KUNIT_FAIL(test, "failed to allocate fake import backing");
		return NULL;
	}

	import->userptr_extents[0].start = virt_to_phys(import);
	import->userptr_extents[0].length = 1;
	import->userptr_extent_count = 1;
	return import;
}

static int rk_rga_kunit_racer_thread(void *data)
{
	struct rk_rga_kunit_racer *racer = data;
	int round = 0;

	while (!kthread_should_stop()) {
		if (atomic_read_acquire(&racer->round) == round) {
			cond_resched();
			continue;
		}
		racer->run(racer->data);
		atomic_set_release(&racer->ended, ++round);
	}

	return 0;
}

static void rk_rga_kunit_stop_thread(void *data)
{
	kthread_stop(data);
}

struct rk_rga_kunit_racer *
rk_rga_kunit_racer(struct kunit *test, void (*run)(void *data), void *data)
{
	struct rk_rga_kunit_racer *racer = kunit_kzalloc(test, sizeof(*racer),
							 GFP_KERNEL);
	struct task_struct *thread;

	KUNIT_ASSERT_NOT_NULL(test, racer);
	racer->run = run;
	racer->data = data;
	thread = kthread_run(rk_rga_kunit_racer_thread, racer, "rga-kunit-race");
	KUNIT_ASSERT_FALSE(test, IS_ERR(thread));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							rk_rga_kunit_stop_thread,
							thread), 0);

	return racer;
}

/* It takes the other thread about a microsecond to notice. */
void rk_rga_kunit_go(struct rk_rga_kunit_racer *racer)
{
	atomic_inc_return_release(&racer->round);
}

/* Wait until the other thread is done with this round. */
void rk_rga_kunit_join(struct rk_rga_kunit_racer *racer)
{
	while (atomic_read_acquire(&racer->ended) != atomic_read(&racer->round))
		cond_resched();
}
