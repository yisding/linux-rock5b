/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared builders for the KUnit suites: service, core, session, job, dma-buf.
 */
#ifndef __MPP_FIXTURES_KUNIT_H__
#define __MPP_FIXTURES_KUNIT_H__

#include <linux/clk-provider.h>
#include <linux/fdtable.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test-bug.h>
#include <kunit/test.h>

#include "mpp.h"
#include "mpp_import.h"
#include "mpp_job.h"
#include "mpp_session.h"

struct rk_mpp_kunit_vp9_cleanup {
	struct rk_mpp_job *job;
	struct rk_mpp_import *import;
};

/**
 * struct rk_mpp_kunit_reset_trace - what a test sees instead of reset lines
 * @hws: the devices that have one, from rk_mpp_kunit_add_reset()
 * @num_hws: how many there are
 * @targets: the devices whose reset was moved, in this order
 * @deassert: which way
 * @count: how many moves there were
 * @fail_at: number of the move that fails, U32_MAX for none
 * @fail_error: with this
 * @at_pulse: called when a device goes into reset; may be NULL
 */
struct rk_mpp_kunit_reset_trace {
	struct rk_mpp_hw *hws[RK_MPP_MAX_CORES + 1];
	u32 num_hws;
	struct rk_mpp_hw *targets[32];
	bool deassert[32];
	u32 count;
	u32 fail_at;
	int fail_error;
	void (*at_pulse)(struct kunit *test, struct rk_mpp_hw *hw);
};

void rk_mpp_kunit_dma_buf_put(void *data);
void rk_mpp_kunit_cancel_hw_work(void *data);
int rk_mpp_kunit_hw_init(struct kunit *test, struct rk_mpp_hw *hw,
			 bool coordinator);
/* Make @hw this kind of core, as probe does; after rk_mpp_kunit_hw_init(). */
void rk_mpp_kunit_set_match(struct rk_mpp_hw *hw,
			    const struct rk_mpp_hw_match *match);
struct rk_mpp_hw *
rk_mpp_kunit_alloc_hw(struct kunit *test, bool coordinator);
/* Make @hw one of the cores that @srv knows, like the end of probe. */
void rk_mpp_kunit_add_hw(struct rk_mpp_service *srv, struct rk_mpp_hw *hw);
struct rk_mpp_session *
rk_mpp_kunit_alloc_session(struct kunit *test, struct rk_mpp_service *srv);
struct rk_mpp_job *
rk_mpp_kunit_alloc_job(struct kunit *test, struct rk_mpp_session *session,
		       struct rk_mpp_hw *hw);
/* A job of @session that waits for @hw.  The caller has one reference to it. */
struct rk_mpp_job *
rk_mpp_kunit_queue_job(struct kunit *test, struct rk_mpp_session *session,
		       struct rk_mpp_hw *hw);
/*
 * Put @job on @hw as a start does, and take it off again.  Neither touches a
 * register.  Return: the generation the job got.
 */
u64 rk_mpp_kunit_run_job(struct kunit *test, struct rk_mpp_hw *hw,
			 struct rk_mpp_job *job);
void rk_mpp_kunit_drop_job(struct kunit *test, struct rk_mpp_hw *hw,
			   struct rk_mpp_job *job);
/* The same if the caller has the run_lock of @hw, whatever is on it. */
void rk_mpp_kunit_drop_job_locked(struct rk_mpp_hw *hw);
struct device *rk_mpp_kunit_device(struct kunit *test, const char *name);
/* Give @hw a device, so that rk_mpp_hw_power_on() works.  It is off now. */
void rk_mpp_kunit_add_power(struct kunit *test, struct rk_mpp_hw *hw,
			    const char *name);
/* Give @ccu, which has a device, a node that its cores can name. */
struct device_node *rk_mpp_kunit_add_ccu_node(struct kunit *test,
					      struct rk_mpp_hw *ccu);
void rk_mpp_kunit_cancel_service_work(void *data);
struct rk_mpp_service *
rk_mpp_kunit_alloc_service(struct kunit *test);
void rk_mpp_kunit_vp9_cleanup(void *data);
int rk_mpp_kunit_dmabuf_fd(struct kunit *test, size_t size,
			   struct dma_buf **held_dmabuf);
void __user *rk_mpp_kunit_user_payload(struct kunit *test,
				       const void *src, size_t size);
/* Record every move of a reset line from here on, and move none. */
struct rk_mpp_kunit_reset_trace *rk_mpp_kunit_trace_resets(struct kunit *test);
/* Make @hw a device that has a reset line and an open register window. */
void rk_mpp_kunit_add_reset(struct rk_mpp_kunit_reset_trace *trace,
			    struct rk_mpp_hw *hw);
/* Forget what was recorded, and let move number @fail_at fail with -EIO. */
void rk_mpp_kunit_restart_trace(struct rk_mpp_kunit_reset_trace *trace,
				u32 fail_at);

#endif /* __MPP_FIXTURES_KUNIT_H__ */
