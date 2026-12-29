/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA_KUNIT_H__
#define __RGA_KUNIT_H__

#include "rga_drv.h"
#include "rga2_regs.h"
#include "rga3_regs.h"

#include <linux/iopoll.h>
#include <linux/kthread.h>
#include <linux/mman.h>
#include <kunit/test.h>

/* Linux 6.18 does not have it. */
#ifndef kzalloc_obj
#define kzalloc_obj(obj, flags)	kzalloc(sizeof(obj), flags)
#endif

struct rk_rga_kunit_sync_ioctl {
	struct work_struct work;
	struct completion completed;
	struct rk_rga_session *session;
	void __user *task_user;
	long ret;
	bool done;
};

struct rk_rga_kunit_sync_cleanup {
	struct rk_rga_kunit_sync_ioctl *ioctl;
	struct rk_rga_session *session;
	struct rk_rga_hw *hw;
};

/* What hw->engine points to in a core of rk_rga_kunit_fake_hw(). */
struct rk_rga_kunit_engine {
	struct rk_rga_engine ops;
	struct rk_rga_irq irq;	/* what its interrupt register says */
	int start_result;
	int reset_result;	/* 0: a reset stops it */
	unsigned int failures;	/* so many resets fail; 0: all of them */
	unsigned int starts;
	unsigned int start_refs;	/* on its core at the last start */
	unsigned int resets;
};

static inline struct rk_rga_kunit_engine *
rk_rga_kunit_engine_of(const struct rk_rga_hw *hw)
{
	return container_of(hw->engine, struct rk_rga_kunit_engine, ops);
}

static inline struct rk_rga_run *rk_rga_job_run(struct rk_rga_job *job)
{
	return &job->run;
}

/* A second thread, which does one thing in every round of a race. */
struct rk_rga_kunit_racer {
	void (*run)(void *data);
	void *data;
	atomic_t round;		/* the one that may begin */
	atomic_t ended;		/* the last one that is over */
};

int rk_rga_kunit_task_engines(struct rk_rga_job *job, u32 task_index,
			      u32 *engines);
int rk_rga_kunit_engines(struct rk_rga_job *job, u32 *engines);
int rk_rga_kunit_engine(struct rk_rga_job *job);
int rk_rga_kunit_advance_task(struct rk_rga_job *job, int result);
void rk_rga_kunit_set_tasks(struct kunit *test, struct rk_rga_job *job,
			    const struct rga_req *reqs, u32 count);
struct rk_rga_job *rk_rga_kunit_job(struct kunit *test,
				    const struct rga_req *reqs,
				    u32 task_count, u32 import_count);
u32 *rk_rga_kunit_cmd(struct rk_rga_job *job);
int rk_rga_kunit_plan(struct rk_rga_job *job,
		      const struct rk_rga_engine *engine);
int rk_rga_kunit_emit_on(struct rk_rga_job *job,
			 const struct rk_rga_engine *engine);
int rk_rga_kunit_emit(struct rk_rga_job *job);
u32 rk_rga3_kunit_src_win(const u32 *cmd, u32 win0_offset);
void rk_rga3_kunit_expect_placed(struct kunit *test, const u32 *cmd,
				 const struct rga_img_info_t *dst);
struct rga_req rk_rga_fill_task(u32 core);
void rk_rga_kunit_sync_cleanup(void *data);
struct rk_rga_service *
rk_rga_kunit_alloc_service(struct kunit *test);
struct rk_rga_session *rk_rga_kunit_session(struct rk_rga_hw *hw);
struct rk_rga_service *
rk_rga_kunit_session_init(struct kunit *test,
			   struct rk_rga_session *session);
void __user *rk_rga_kunit_user_buffer(struct kunit *test, size_t size);
void rk_rga_kunit_fence_put(void *data);
void rk_rga_kunit_close_fd(void *data);
void rk_rga_kunit_release_file(void *data);
long rk_rga_kunit_ioctl(struct rk_rga_session *session, unsigned int cmd,
			void __user *arg);
int rk_rga_kunit_track_fd(struct kunit *test, int fd);
void rk_rga_kunit_release_fd(struct kunit *test, int fd);
int rk_rga_kunit_track_fence(struct kunit *test,
			      struct dma_fence *fence);
struct dma_fence *rk_rga_kunit_get_fence(struct kunit *test, int fd);
struct dma_fence *rk_rga_kunit_alloc_fence(struct kunit *test);
int rk_rga_kunit_install_fence_fd(struct kunit *test,
				   struct dma_fence *fence);
struct rga_img_info_t rk_rga_kunit_img(u64 addr, u32 format,
				       u16 width, u16 height);
void rk_rga_kunit_img_10b_stride(struct rga_img_info_t *img);
struct rga_req rk_rga_ffmpeg_bitblt_task(u32 src_format,
					 u32 dst_format);
struct rk_rga_hw *rk_rga_kunit_alloc_hw(struct kunit *test);
struct rk_rga_hw *rk_rga_kunit_fake_hw(struct kunit *test);
void rk_rga_kunit_add_device(struct kunit *test, struct rk_rga_hw *hw);
void rk_rga_kunit_add_line(struct kunit *test, struct rk_rga_hw *hw);
void rk_rga_kunit_bind(struct kunit *test, struct rk_rga_hw *hw);
bool rk_rga_kunit_line_masked(const struct rk_rga_hw *hw);
struct rk_rga_job *rk_rga_kunit_bare_job(struct kunit *test);
struct rk_rga_job *rk_rga_kunit_fenced_job(struct kunit *test);
struct rk_rga_job *
rk_rga_kunit_startable_job(struct kunit *test, struct rk_rga_session *session,
			   u32 count, u32 core_mask);
struct rk_rga_job *
rk_rga_kunit_owned_job(struct kunit *test, struct rk_rga_session *session,
		       u32 count);
void rk_rga_kunit_interrupt(struct kunit *test, struct rk_rga_hw *hw);
void rk_rga_kunit_install(struct rk_rga_hw *hw, struct rk_rga_job *job);
void rk_rga_kunit_park(struct rk_rga_hw *hw, struct rk_rga_job *job);
void rk_rga_kunit_uninstall(struct rk_rga_hw *hw);
void rk_rga_kunit_track(struct rk_rga_hw *hw, struct rk_rga_job *job);
int rk_rga_kunit_queue_on(struct rk_rga_hw *hw, struct rk_rga_job *job);
void rk_rga_kunit_expect_ended(struct kunit *test, struct rk_rga_job *job,
			       int result);
struct rk_rga_run *rk_rga_kunit_run(struct kunit *test, struct rk_rga_hw *hw);
void rk_rga_kunit_use_handles(struct rga_req *task, u32 src, u32 dst);
void rk_rga_kunit_add_imports(struct kunit *test,
			      struct rk_rga_session *session,
			      u32 src_handle, struct rk_rga_import **src,
			      u32 dst_handle, struct rk_rga_import **dst);
void rk_rga_kunit_drop_imports(struct kunit *test,
			       struct rk_rga_session *session,
			       u32 src_handle, struct rk_rga_import *src,
			       u32 dst_handle, struct rk_rga_import *dst);
bool rk_rga_kunit_wait_refs(refcount_t *refs, unsigned int want);
struct rk_rga_import *rk_rga_kunit_import(struct kunit *test);
struct rk_rga_kunit_racer *
rk_rga_kunit_racer(struct kunit *test, void (*run)(void *data), void *data);
void rk_rga_kunit_go(struct rk_rga_kunit_racer *racer);
void rk_rga_kunit_join(struct rk_rga_kunit_racer *racer);

#endif /* __RGA_KUNIT_H__ */
