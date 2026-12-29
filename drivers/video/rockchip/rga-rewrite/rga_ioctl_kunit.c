// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

/* A blit of another thread that shares our memory and file. */
struct rk_rga_kunit_blit {
	struct rk_rga_session *session;
	struct mm_struct *mm;
	void __user *task;
	long ret;
};

static void rk_rga_kunit_sync_blit(void *data)
{
	struct rk_rga_kunit_blit *blit = data;

	kthread_use_mm(blit->mm);
	blit->ret = rk_rga_kunit_ioctl(blit->session, RGA_BLIT_SYNC,
				       blit->task);
	kthread_unuse_mm(blit->mm);
}

static void rk_rga_kunit_fput(void *data)
{
	__fput_sync(data);
}

static void rk_rga_request_check_kunit(struct kunit *test)
{
	struct rga_user_request user = {
		.task_ptr = 0x1000,
		.task_num = 1,
		.id = 1,
		.sync_mode = RGA_BLIT_SYNC,
	};

	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), 0);

	user.id = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);

	user.id = 1;
	user.task_ptr = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);

	user.task_ptr = 0x1000;
	user.task_num = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);

	user.task_num = RGA_TASK_NUM_MAX + 1;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EFBIG);

	user.task_num = RGA_TASK_NUM_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), 0);

	user.sync_mode = RGA_BLIT_ASYNC;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), 0);

	user.sync_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);
	user.sync_mode = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_request_check(&user), -EINVAL);
}

static void rk_rga_request_create_cancel_ioctl_kunit(struct kunit *test)
{
	struct rk_rga_session session = {};
	void __user *user;
	unsigned long read_only;
	unsigned long uncopied;
	__u32 value = 0x55;
	__u32 id = 0;

	user = rk_rga_kunit_user_buffer(test, sizeof(value));
	KUNIT_ASSERT_NOT_NULL(test, user);
	uncopied = copy_to_user(user, &value, sizeof(value));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_REQUEST_CREATE,
					   user),
			0L);
	uncopied = copy_from_user(&id, user, sizeof(id));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_NE(test, id, 0U);
	KUNIT_EXPECT_NOT_NULL(test, idr_find(&session.requests, id));

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_REQUEST_CANCEL,
					   user),
			0L);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.requests, id), NULL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_REQUEST_CANCEL,
					   user),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_REQUEST_CREATE,
					   (void __user *)TASK_SIZE),
			-EFAULT);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_REQUEST_CANCEL,
					   (void __user *)TASK_SIZE),
			-EFAULT);

	/* An id that the caller cannot be told does not stay. */
	read_only = kunit_vm_mmap(test, NULL, 0, PAGE_SIZE, PROT_READ,
				  MAP_ANONYMOUS | MAP_PRIVATE, 0);
	KUNIT_ASSERT_NE(test, read_only, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_REQUEST_CREATE,
					   (void __user *)read_only),
			-EFAULT);
	KUNIT_EXPECT_TRUE(test, idr_is_empty(&session.requests));

	idr_destroy(&session.requests);
}

/*
 * An async submission against a fence that never signals, on a service without
 * cores: the release fence reports -ENODEV and every reference comes back.
 */
static void rk_rga_kunit_expect_async_end(struct kunit *test,
					  struct rk_rga_session *session,
					  struct rk_rga_import *src_import,
					  struct rk_rga_import *dst_import,
					  struct dma_fence *acquire_fence,
					  int acquire_fd, int release_fd)
{
	struct dma_fence *release_fence;
	struct dma_fence *fd_fence;

	fd_fence = rk_rga_kunit_get_fence(test, acquire_fd);
	KUNIT_ASSERT_NOT_NULL(test, fd_fence);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, acquire_fence);
	kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);

	release_fence = rk_rga_kunit_get_fence(test, release_fd);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	KUNIT_EXPECT_GT(test,
			dma_fence_wait_timeout(release_fence, false,
					       msecs_to_jiffies(1000)),
			0L);
	/*
	 * The fence signals first.  Then the job leaves the caller's session
	 * and puts its imports.
	 */
	rk_rga_session_end_jobs(session);
	rk_rga_kunit_wait_refs(&src_import->refs, 1);
	rk_rga_kunit_wait_refs(&dst_import->refs, 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	rk_rga_fence_signal(acquire_fence, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);

	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
	rk_rga_kunit_release_fd(test, release_fd);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
}

static void rk_rga_request_config_handles_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 7,
		.sync_mode = RGA_BLIT_ASYNC,
		/* This is imendJob()'s public absent-fence default. */
		.acquire_fence_fd = 0,
	};
	struct rk_rga_session session = {};
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct rk_rga_job *job;

	rk_rga_kunit_use_handles(&task, 11, 12);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, &session, 7, 8,
				  GFP_KERNEL),
			7);
	rk_rga_kunit_add_imports(test, &session, 11, &src_import,
				 12, &dst_import);

	/* A CONFIG leaves nothing behind but the id. */
	job = rk_rga_job_create(&session, &user,
				kmemdup(&task, sizeof(task), GFP_KERNEL),
				false);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, job);
	KUNIT_EXPECT_NOT_NULL(test, idr_find(&session.requests, 7));
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	rk_rga_job_put(job);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	/* A submit consumes it. */
	job = rk_rga_job_create(&session, &user,
				kmemdup(&task, sizeof(task), GFP_KERNEL),
				true);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, job);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.requests, 7), NULL);
	KUNIT_EXPECT_EQ(test, job->task_count, 1U);
	KUNIT_EXPECT_EQ(test, job->sync_mode, (u32)RGA_BLIT_ASYNC);
	KUNIT_EXPECT_EQ(test, job->acquire.count, 0U);
	KUNIT_EXPECT_EQ(test, job->import_count, 2U);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);
	KUNIT_EXPECT_PTR_EQ(test, job->tasks[0].planes[RK_RGA_IMAGE_SRC][0],
			    src_import);
	KUNIT_EXPECT_PTR_EQ(test, job->tasks[0].planes[RK_RGA_IMAGE_DST][0],
			    dst_import);
	/* The handles are gone from the request. */
	KUNIT_EXPECT_EQ(test, job->tasks[0].req->src.yrgb_addr,
			(u64)(uintptr_t)src_import);
	KUNIT_EXPECT_EQ(test, job->tasks[0].req->dst.yrgb_addr,
			(u64)(uintptr_t)dst_import);
	rk_rga_job_put(job);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	job = rk_rga_job_create(&session, &user,
				kmemdup(&task, sizeof(task), GFP_KERNEL),
				true);
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(job), -EINVAL);

	rk_rga_kunit_drop_imports(test, &session, 11, src_import,
				  12, dst_import);
}

static void rk_rga_request_config_direct_phys_reject_kunit(struct kunit *test)
{
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888),
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888),
	};
	struct rga_user_request user = {
		.task_num = ARRAY_SIZE(tasks),
		.id = 8,
		.acquire_fence_fd = -1,
	};
	struct rk_rga_session *session;
	struct rk_rga_job *job;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct dma_fence *fd_fence;
	int acquire_fd;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);

	/* user_close_fence is 0, so the driver owns and must close this fd. */
	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);
	tasks[1].in_fence_fd = acquire_fd;

	tasks[0].handle_flag = 1;
	tasks[0].src.yrgb_addr = 81;
	tasks[0].src.uv_addr = 0;
	tasks[0].src.v_addr = 0;
	tasks[0].dst.yrgb_addr = 82;
	tasks[0].dst.uv_addr = 0;
	tasks[0].dst.v_addr = 0;
	tasks[1].handle_flag = 0;
	tasks[1].mmu_info.mmu_flag = 0;
	tasks[1].src.yrgb_addr = 0x10000000;
	tasks[1].src.uv_addr = 0;
	tasks[1].src.v_addr = 0;
	tasks[1].dst.yrgb_addr = 0x20000000;
	tasks[1].dst.uv_addr = 0;
	tasks[1].dst.v_addr = 0;

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->requests, session, 8, 9,
				  GFP_KERNEL),
			8);
	rk_rga_kunit_add_imports(test, session, 81, &src_import,
				 82, &dst_import);

	job = rk_rga_job_create(session, &user,
				kmemdup(tasks, sizeof(tasks), GFP_KERNEL),
				true);
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(job), -EOPNOTSUPP);
	fd_fence = sync_file_get_fence(acquire_fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, NULL);
	if (fd_fence)
		dma_fence_put(fd_fence);
	else
		kunit_remove_action(test, rk_rga_kunit_close_fd,
				    (void *)(unsigned long)(acquire_fd + 1));
	/* A refused submit leaves the id for another try. */
	KUNIT_EXPECT_NOT_NULL(test, idr_find(&session->requests, 8));
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	rk_rga_kunit_drop_imports(test, session, 81, src_import,
				  82, dst_import);
}

static void rk_rga_request_config_ioctl_acquire_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 12,
		.sync_mode = RGA_BLIT_ASYNC,
		.release_fence_fd = 0x12345678,
	};
	struct rk_rga_session session = {};
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct dma_fence *fd_fence;
	struct file *acquire_file;
	void __user *task_user;
	void __user *request_user;
	unsigned long uncopied;
	int acquire_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	request_user = rk_rga_kunit_user_buffer(test, sizeof(user));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	KUNIT_ASSERT_NOT_NULL(test, request_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);

	acquire_file = fget(acquire_fd);
	KUNIT_ASSERT_NOT_NULL(test, acquire_file);
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_fput,
					acquire_file);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	rk_rga_kunit_use_handles(&task, 51, 52);
	user.task_ptr = (uintptr_t)task_user;
	user.acquire_fence_fd = acquire_fd;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(request_user, &user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, &session, 12, 13,
				  GFP_KERNEL),
			12);
	rk_rga_kunit_add_imports(test, &session, 51, &src_import,
				 52, &dst_import);

	ret = rk_rga_kunit_ioctl(&session, RGA_IOC_REQUEST_CONFIG,
				 request_user);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_NOT_NULL(test, idr_find(&session.requests, 12));

	uncopied = copy_from_user(&user, request_user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, user.release_fence_fd, 0x12345678U);

	fd_fence = sync_file_get_fence(acquire_fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, NULL);
	if (fd_fence) {
		KUNIT_ASSERT_EQ(test,
				rk_rga_kunit_track_fence(test, fd_fence), 0);
		kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);
	}
	/*
	 * The config ioctl consumed and closed acquire_fd (user_close_fence
	 * is 0), so the tracked close action must be canceled without
	 * running: at teardown the number may already belong to a reused fd.
	 */
	kunit_remove_action(test, rk_rga_kunit_close_fd,
			    (void *)(unsigned long)(acquire_fd + 1));

	kunit_release_action(test, rk_rga_kunit_fput, acquire_file);
	KUNIT_EXPECT_EQ(test, kref_read(&acquire_fence->refcount), 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	rk_rga_kunit_drop_imports(test, &session, 51, src_import,
				  52, dst_import);
}

static void rk_rga_release_configured_request_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 14,
		.sync_mode = RGA_BLIT_ASYNC,
	};
	struct rk_rga_session *session;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct file file = {};
	void __user *task_user;
	void __user *request_user;
	unsigned int acquire_base_refs;
	unsigned long uncopied;
	int acquire_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	request_user = rk_rga_kunit_user_buffer(test, sizeof(user));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	KUNIT_ASSERT_NOT_NULL(test, request_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);
	acquire_base_refs = kref_read(&acquire_fence->refcount);

	session = kzalloc_obj(*session, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	file.private_data = session;
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_release_file,
					&file);
	KUNIT_ASSERT_EQ(test, ret, 0L);

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session->requests, session, 14, 15,
				  GFP_KERNEL),
			14);
	rk_rga_kunit_add_imports(test, session, 71, &src_import,
				 72, &dst_import);
	refcount_inc(&src_import->refs);
	refcount_inc(&dst_import->refs);

	rk_rga_kunit_use_handles(&task, 71, 72);
	task.feature.user_close_fence = 1;
	user.task_ptr = (uintptr_t)task_user;
	user.acquire_fence_fd = acquire_fd;
	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(request_user, &user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	ret = rk_rga_kunit_ioctl(session, RGA_IOC_REQUEST_CONFIG,
				 request_user);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);

	KUNIT_EXPECT_EQ(test, rk_rga_release(NULL, &file), 0);
	kunit_remove_action(test, rk_rga_kunit_release_file, &file);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	KUNIT_EXPECT_EQ(test, kref_read(&acquire_fence->refcount),
			acquire_base_refs);

	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
}

/* A synchronous blit returns when its job is complete, and not before. */
static void rk_rga_legacy_blit_sync_wait_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_session *session = rk_rga_kunit_session(hw);
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct rk_rga_kunit_racer *caller;
	struct rk_rga_kunit_blit *blit;
	u32 queued;

	blit = kunit_kzalloc(test, sizeof(*blit), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, blit);
	blit->session = session;
	blit->task = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, blit->task);
	blit->mm = current->mm;

	rk_rga_kunit_use_handles(&task, 11, 12);
	/* Legacy librga leaves an absent acquire fence at zero. */
	task.in_fence_fd = 0;
	task.out_fence_fd = -1;
	KUNIT_ASSERT_EQ(test, copy_to_user(blit->task, &task, sizeof(task)),
			0UL);
	rk_rga_kunit_add_imports(test, session, 11, &src_import,
				 12, &dst_import);

	/* The job stays in the queue of a core that sleeps. */
	hw->core_mask = BIT(0);
	hw->suspended = true;
	list_add_tail(&hw->node, &hw->rga->hw_list);

	caller = rk_rga_kunit_racer(test, rk_rga_kunit_sync_blit, blit);
	rk_rga_kunit_go(caller);
	KUNIT_EXPECT_EQ(test,
			read_poll_timeout(READ_ONCE, queued, queued, 1000,
					  USEC_PER_SEC, false,
					  hw->queued_jobs), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&caller->ended), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);

	KUNIT_EXPECT_EQ(test, rk_rga_sched_abort(hw, session, 0), 0);
	/* Whatever went wrong above, this lets the other thread go. */
	rk_rga_session_end_jobs(session);
	rk_rga_kunit_join(caller);
	KUNIT_EXPECT_EQ(test, blit->ret, 0L);
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);

	/* The request is as it was. */
	KUNIT_ASSERT_EQ(test, copy_from_user(&task, blit->task, sizeof(task)),
			0UL);
	KUNIT_EXPECT_EQ(test, task.handle_flag & 1, 1U);
	KUNIT_EXPECT_EQ(test, task.src.yrgb_addr, 11ULL);
	KUNIT_EXPECT_EQ(test, task.dst.yrgb_addr, 12ULL);
	KUNIT_EXPECT_EQ(test, task.in_fence_fd, 0);
	KUNIT_EXPECT_EQ(test, task.out_fence_fd, -1);

	rk_rga_kunit_drop_imports(test, session, 11, src_import,
				  12, dst_import);
}

static void rk_rga_legacy_blit_async_acquire_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_session session = {};
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	void __user *task_user;
	unsigned long uncopied;
	int acquire_fd;
	int release_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, task_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);

	rk_rga_kunit_use_handles(&task, 11, 12);
	task.feature.user_close_fence = 1;
	task.in_fence_fd = acquire_fd;
	task.out_fence_fd = -1;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	rk_rga_kunit_add_imports(test, &session, 11, &src_import,
				 12, &dst_import);

	ret = rk_rga_kunit_ioctl(&session, RGA_BLIT_ASYNC, task_user);
	KUNIT_ASSERT_EQ(test, ret, 0L);

	uncopied = copy_from_user(&task, task_user, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	/*
	 * The async reply is the caller's own request with only out_fence_fd
	 * filled in: handle_flag and the handle-shaped addresses come back
	 * exactly as submitted, and no kernel-resolved IOVA is disclosed.
	 */
	KUNIT_EXPECT_EQ(test, task.handle_flag & 1, 1U);
	KUNIT_EXPECT_EQ(test, task.src.yrgb_addr, 11ULL);
	KUNIT_EXPECT_EQ(test, task.dst.yrgb_addr, 12ULL);
	release_fd = task.out_fence_fd;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_track_fd(test, release_fd), 0);

	rk_rga_kunit_expect_async_end(test, &session, src_import, dst_import,
				      acquire_fence, acquire_fd, release_fd);
	rk_rga_kunit_drop_imports(test, &session, 11, src_import,
				  12, dst_import);
}

static void rk_rga_request_submit_async_acquire_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 7,
		.sync_mode = RGA_BLIT_ASYNC,
	};
	struct rk_rga_session session = {};
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	void __user *task_user;
	void __user *request_user;
	unsigned long uncopied;
	int acquire_fd = -1;
	int release_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	request_user = rk_rga_kunit_user_buffer(test, sizeof(user));
	KUNIT_ASSERT_NOT_NULL(test, task_user);
	KUNIT_ASSERT_NOT_NULL(test, request_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);

	rk_rga_kunit_use_handles(&task, 11, 12);
	task.feature.user_close_fence = 1;
	user.task_ptr = (uintptr_t)task_user;
	user.acquire_fence_fd = acquire_fd;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(request_user, &user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, &session, 7, 8,
				  GFP_KERNEL),
			7);
	rk_rga_kunit_add_imports(test, &session, 11, &src_import,
				 12, &dst_import);

	ret = rk_rga_kunit_ioctl(&session, RGA_IOC_REQUEST_SUBMIT,
				 request_user);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.requests, 7), NULL);

	uncopied = copy_from_user(&user, request_user, sizeof(user));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	release_fd = (int)user.release_fence_fd;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_track_fd(test, release_fd), 0);

	rk_rga_kunit_expect_async_end(test, &session, src_import, dst_import,
				      acquire_fence, acquire_fd, release_fd);
	rk_rga_kunit_drop_imports(test, &session, 11, src_import,
				  12, dst_import);
}

static void rk_rga_version_queries_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	struct rk_rga_hw *rga3;
	struct rk_rga_hw *rga2;
	struct rk_rga_session session = {};
	struct rga_hw_versions_t hw_versions = {};
	struct rga_version_t driver_version = {};
	char legacy_version[RGA_VERSION_SIZE] = {};
	char rga2_version[RGA_VERSION_SIZE] = {};
	void __user *legacy_user;
	void __user *rga2_user;
	void __user *hw_user;
	void __user *driver_user;
	unsigned long uncopied;

	legacy_user = rk_rga_kunit_user_buffer(test, sizeof(legacy_version));
	rga2_user = rk_rga_kunit_user_buffer(test, sizeof(rga2_version));
	hw_user = rk_rga_kunit_user_buffer(test, sizeof(hw_versions));
	driver_user = rk_rga_kunit_user_buffer(test, sizeof(driver_version));
	KUNIT_ASSERT_NOT_NULL(test, legacy_user);
	KUNIT_ASSERT_NOT_NULL(test, rga2_user);
	KUNIT_ASSERT_NOT_NULL(test, hw_user);
	KUNIT_ASSERT_NOT_NULL(test, driver_user);

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	session.rga = rga;
	rga3 = rk_rga_kunit_alloc_hw(test);
	rga2 = rk_rga_kunit_alloc_hw(test);
	rga3->core_mask = BIT(0);
	rga3->version = (struct rga_version_t){ 3, 0, 0x76831, "3.0.76831" };
	rga2->core_mask = BIT(2);
	rga2->version = (struct rga_version_t){ 3, 2, 0x63318, "3.2.63318" };
	list_add_tail(&rga3->node, &rga->hw_list);
	list_add_tail(&rga2->node, &rga->hw_list);

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_GET_VERSION, legacy_user),
			0L);
	uncopied = copy_from_user(legacy_version, legacy_user,
				  sizeof(legacy_version));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_STREQ(test, legacy_version, "3.00");

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA2_GET_VERSION, rga2_user),
			1L);
	uncopied = copy_from_user(rga2_version, rga2_user,
				  sizeof(rga2_version));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_STREQ(test, rga2_version, "3.2.63318");

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_GET_HW_VERSION, hw_user),
			1L);
	uncopied = copy_from_user(&hw_versions, hw_user, sizeof(hw_versions));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, hw_versions.size, 2U);
	KUNIT_EXPECT_STREQ(test, hw_versions.version[0].str, "3.0.76831");
	KUNIT_EXPECT_STREQ(test, hw_versions.version[1].str, "3.2.63318");

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_GET_DRVIER_VERSION,
					   driver_user),
			1L);
	uncopied = copy_from_user(&driver_version, driver_user,
				  sizeof(driver_version));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, driver_version.major, 1U);
	KUNIT_EXPECT_EQ(test, driver_version.minor, 3U);
	KUNIT_EXPECT_EQ(test, driver_version.revision, 11U);
	KUNIT_EXPECT_STREQ(test, driver_version.str, "1.3.11");

	strscpy(rga2_version, "unchanged", sizeof(rga2_version));
	uncopied = copy_to_user(rga2_user, rga2_version,
				sizeof(rga2_version));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	list_del_init(&rga2->node);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA2_GET_VERSION, rga2_user),
			-EFAULT);
	memset(rga2_version, 0, sizeof(rga2_version));
	uncopied = copy_from_user(rga2_version, rga2_user,
				  sizeof(rga2_version));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_STREQ(test, rga2_version, "unchanged");

	list_del_init(&rga3->node);
}

static void rk_rga_legacy_noop_ioctls_kunit(struct kunit *test)
{
	static const unsigned int cmds[] = {
		RGA_CACHE_FLUSH,
		RGA_FLUSH,
		RGA2_FLUSH,
		RGA_GET_RESULT,
		RGA2_GET_RESULT,
	};
	struct rk_rga_session session = {};
	struct file file = {
		.private_data = &session,
	};
	int base_count;
	size_t i;

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));
	base_count = atomic_read(&session.rga->stats.ioctl_count);

	for (i = 0; i < ARRAY_SIZE(cmds); i++) {
		KUNIT_EXPECT_EQ(test, rk_rga_ioctl(&file, cmds[i], 0), 0L);
		KUNIT_EXPECT_EQ(test, atomic_read(&session.rga->stats.ioctl_count),
				base_count + (int)i + 1);
	}

	file.private_data = NULL;
	KUNIT_EXPECT_EQ(test, rk_rga_ioctl(&file, RGA_FLUSH, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(&session.rga->stats.ioctl_count),
			base_count + (int)ARRAY_SIZE(cmds));
	idr_destroy(&session.imports);
	idr_destroy(&session.requests);
}

static void rk_rga_import_buffer_ioctl_errors_kunit(struct kunit *test)
{
	struct rga_external_buffer buffer = {
		.type = RGA_PHYSICAL_ADDRESS,
		.memory = 0x100000,
		.memory_parm = {
			.size = 4096,
		},
	};
	struct rga_buffer_pool pool = {
		.size = 1,
	};
	struct rk_rga_session session = {};
	void __user *pool_user;
	void __user *buffer_user;
	unsigned long uncopied;

	pool_user = rk_rga_kunit_user_buffer(test, sizeof(pool));
	buffer_user = rk_rga_kunit_user_buffer(test, sizeof(buffer));
	KUNIT_ASSERT_NOT_NULL(test, pool_user);
	KUNIT_ASSERT_NOT_NULL(test, buffer_user);

	pool.buffers_ptr = (uintptr_t)buffer_user;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(buffer_user, &buffer, sizeof(buffer));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_IMPORT_BUFFER,
					   pool_user),
			-EOPNOTSUPP);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.imports, 1), NULL);

	buffer.type = RGA_DMA_BUFFER;
	buffer.memory = (u64)INT_MAX + 1;
	uncopied = copy_to_user(buffer_user, &buffer, sizeof(buffer));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_IMPORT_BUFFER,
					   pool_user),
			-EINVAL);
	KUNIT_EXPECT_TRUE(test, idr_is_empty(&session.imports));

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_IMPORT_BUFFER,
					   (void __user *)TASK_SIZE),
			-EFAULT);

	pool.size = RGA_BUFFER_POOL_SIZE_MAX + 1;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_IMPORT_BUFFER,
					   pool_user),
			-EFBIG);

	pool.size = 1;
	pool.buffers_ptr = 0;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_IMPORT_BUFFER,
					   pool_user),
			-EFAULT);

	pool.buffers_ptr = TASK_SIZE;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_IMPORT_BUFFER,
					   pool_user),
			-EFAULT);

	idr_destroy(&session.imports);
}

/* An import that fails, however late, leaves no handle and no pinned page. */
static void rk_rga_import_undo_kunit(struct kunit *test)
{
	static const struct {
		u32 last_type;
		unsigned long prot;	/* of the array, which gets the handles */
		long ret;
	} cases[] = {
		/* The last handle, as in the vendor driver. */
		{ RGA_VIRTUAL_ADDRESS, PROT_READ | PROT_WRITE, 2 },
		{ RGA_PHYSICAL_ADDRESS, PROT_READ | PROT_WRITE, -EOPNOTSUPP },
		{ RGA_VIRTUAL_ADDRESS, PROT_READ, -EFAULT },
	};
	struct rga_buffer_pool pool = { .size = 2 };
	struct rk_rga_session session = {};
	struct rk_rga_import *ours, *theirs;
	struct rk_rga_service *rga;
	void __user *pool_user = rk_rga_kunit_user_buffer(test, sizeof(pool));
	void __user *memory = rk_rga_kunit_user_buffer(test, PAGE_SIZE);

	KUNIT_ASSERT_NOT_NULL(test, pool_user);
	KUNIT_ASSERT_NOT_NULL(test, memory);
	rga = rk_rga_kunit_session_init(test, &session);
	KUNIT_ASSERT_NOT_NULL(test, rga);

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		struct rga_external_buffer buffers[2] = {
			[0 ... 1] = {
				.memory = (uintptr_t)memory,
				.type = RGA_VIRTUAL_ADDRESS,
				.memory_parm.size = PAGE_SIZE,
			},
		};
		struct page *page;
		long ret;

		buffers[1].type = cases[i].last_type;
		pool.buffers_ptr = kunit_vm_mmap(test, NULL, 0, PAGE_SIZE,
						 cases[i].prot,
						 MAP_ANONYMOUS | MAP_PRIVATE, 0);
		KUNIT_ASSERT_NE(test, pool.buffers_ptr, 0ULL);
		/* As a debugger writes to memory that is read-only. */
		KUNIT_ASSERT_EQ(test,
				get_user_pages_unlocked(pool.buffers_ptr, 1,
							&page, FOLL_WRITE |
							FOLL_FORCE), 1L);
		memcpy_to_page(page, 0, (void *)buffers, sizeof(buffers));
		put_page(page);
		KUNIT_ASSERT_EQ(test, copy_to_user(pool_user, &pool,
						   sizeof(pool)), 0UL);

		ret = rk_rga_kunit_ioctl(&session, RGA_IOC_IMPORT_BUFFER,
					 pool_user);
		KUNIT_EXPECT_EQ_MSG(test, ret, cases[i].ret, "case %u", i);
		if (ret > 0) {
			KUNIT_EXPECT_EQ(test,
					atomic_read(&rga->stats.import_count),
					2);
			KUNIT_EXPECT_EQ(test,
					rk_rga_kunit_ioctl(&session,
							   RGA_IOC_RELEASE_BUFFER,
							   pool_user), 0L);
		}
		KUNIT_EXPECT_TRUE(test, idr_is_empty(&session.imports));
		KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.import_count), 0);
		KUNIT_EXPECT_EQ(test, atomic_long_read(&rga->pinned_userptr_pages),
				0L);
	}

	/* Another thread has released our handle and got the number again. */
	rk_rga_kunit_add_imports(test, &session, 1, &theirs, 2, &ours);
	rk_rga_undo_import(&session, 1, ours);
	KUNIT_EXPECT_EQ(test, refcount_read(&theirs->refs), 1);
	rk_rga_kunit_drop_imports(test, &session, 1, theirs, 2, ours);
}

static void rk_rga_release_buffer_ioctl_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	struct rga_external_buffer buffers[2] = {
		{ .handle = 11 },
		{ .handle = 12 },
	};
	struct rga_buffer_pool pool = {
		.size = ARRAY_SIZE(buffers),
	};
	struct rk_rga_session session = {};
	struct rk_rga_import *import_a;
	struct rk_rga_import *import_b;
	void __user *pool_user;
	void __user *buffers_user;
	unsigned long uncopied;

	pool_user = rk_rga_kunit_user_buffer(test, sizeof(pool));
	buffers_user = rk_rga_kunit_user_buffer(test, sizeof(buffers));
	KUNIT_ASSERT_NOT_NULL(test, pool_user);
	KUNIT_ASSERT_NOT_NULL(test, buffers_user);

	pool.buffers_ptr = (uintptr_t)buffers_user;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	uncopied = copy_to_user(buffers_user, buffers, sizeof(buffers));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	mutex_init(&session.lock);
	idr_init(&session.imports);
	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	session.rga = rga;
	import_a = rk_rga_kunit_import(test);
	import_b = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, import_a);
	KUNIT_ASSERT_NOT_NULL(test, import_b);
	import_a->rga = rga;
	import_b->rga = rga;
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, import_b, 12, 13,
				  GFP_KERNEL),
			12);
	/* The first bad handle ends it. */
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_RELEASE_BUFFER,
					   pool_user),
			-EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.imports, 12), import_b);

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, import_a, 11, 12,
				  GFP_KERNEL),
			11);
	atomic_set(&rga->stats.import_count, 2);

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_RELEASE_BUFFER,
					   pool_user),
			0L);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.imports, 11), NULL);
	KUNIT_EXPECT_PTR_EQ(test, idr_find(&session.imports, 12), NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.import_count), 0);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_RELEASE_BUFFER,
					   pool_user),
			-EINVAL);

	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_RELEASE_BUFFER,
					   (void __user *)TASK_SIZE),
			-EFAULT);

	pool.size = RGA_BUFFER_POOL_SIZE_MAX + 1;
	pool.buffers_ptr = 0;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_RELEASE_BUFFER,
					   pool_user),
			-EFBIG);

	pool.size = 1;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_RELEASE_BUFFER,
					   pool_user),
			-EFAULT);

	idr_destroy(&session.imports);
}

static void rk_rga_buffer_pool_zero_count_kunit(struct kunit *test)
{
	struct rga_external_buffer buffer = {};
	struct rga_buffer_pool pool = {};
	struct rk_rga_session session = {};
	void __user *pool_user;
	void __user *buffer_user;
	unsigned long uncopied;

	pool_user = rk_rga_kunit_user_buffer(test, sizeof(pool));
	buffer_user = rk_rga_kunit_user_buffer(test, sizeof(buffer));
	KUNIT_ASSERT_NOT_NULL(test, pool_user);
	KUNIT_ASSERT_NOT_NULL(test, buffer_user);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	pool.size = 0;
	pool.buffers_ptr = (uintptr_t)buffer_user;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_IMPORT_BUFFER,
					   pool_user),
			0L);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_RELEASE_BUFFER,
					   pool_user),
			0L);
	KUNIT_EXPECT_TRUE(test, idr_is_empty(&session.imports));

	pool.buffers_ptr = 0;
	uncopied = copy_to_user(pool_user, &pool, sizeof(pool));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_IMPORT_BUFFER,
					   pool_user),
			-EFAULT);
	KUNIT_EXPECT_EQ(test,
			rk_rga_kunit_ioctl(&session, RGA_IOC_RELEASE_BUFFER,
					   pool_user),
			-EFAULT);
	KUNIT_EXPECT_TRUE(test, idr_is_empty(&session.imports));

	idr_destroy(&session.imports);
}

static struct kunit_case rk_rga_ioctl_test_cases[] = {
	KUNIT_CASE(rk_rga_request_check_kunit),
	KUNIT_CASE(rk_rga_request_create_cancel_ioctl_kunit),
	KUNIT_CASE(rk_rga_request_config_handles_kunit),
	KUNIT_CASE(rk_rga_request_config_direct_phys_reject_kunit),
	KUNIT_CASE(rk_rga_request_config_ioctl_acquire_kunit),
	KUNIT_CASE(rk_rga_release_configured_request_kunit),
	KUNIT_CASE(rk_rga_legacy_blit_sync_wait_kunit),
	KUNIT_CASE(rk_rga_legacy_blit_async_acquire_kunit),
	KUNIT_CASE(rk_rga_request_submit_async_acquire_kunit),
	KUNIT_CASE(rk_rga_version_queries_kunit),
	KUNIT_CASE(rk_rga_legacy_noop_ioctls_kunit),
	KUNIT_CASE(rk_rga_import_buffer_ioctl_errors_kunit),
	KUNIT_CASE(rk_rga_import_undo_kunit),
	KUNIT_CASE(rk_rga_release_buffer_ioctl_kunit),
	KUNIT_CASE(rk_rga_buffer_pool_zero_count_kunit),
	{ }
};

static struct kunit_suite rk_rga_ioctl_test_suite = {
	.name = "rk_rga_rewrite_ioctl",
	.test_cases = rk_rga_ioctl_test_cases,
};

kunit_test_suite(rk_rga_ioctl_test_suite);
