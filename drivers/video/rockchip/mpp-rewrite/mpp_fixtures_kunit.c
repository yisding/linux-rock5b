// SPDX-License-Identifier: GPL-2.0-only
/*
 * Shared builders for the KUnit suites: service, core, session, job, dma-buf.
 */

#include "mpp.h"
#include "mpp_drv.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_hw.h"
#include "mpp_import.h"
#include "mpp_job.h"
#include "mpp_reset.h"
#include "mpp_run.h"
#include "mpp_session.h"
#include "mpp_slot.h"
#include "mpp_topology.h"

static struct sg_table *
rk_mpp_kunit_dmabuf_map(struct dma_buf_attachment *attach,
			enum dma_data_direction direction)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static void rk_mpp_kunit_dmabuf_unmap(struct dma_buf_attachment *attach,
				      struct sg_table *sgt,
				      enum dma_data_direction direction)
{
}

static void rk_mpp_kunit_dmabuf_release(struct dma_buf *dmabuf)
{
	kfree(dmabuf->priv);
}

static const struct dma_buf_ops rk_mpp_kunit_dmabuf_ops = {
	.map_dma_buf = rk_mpp_kunit_dmabuf_map,
	.unmap_dma_buf = rk_mpp_kunit_dmabuf_unmap,
	.release = rk_mpp_kunit_dmabuf_release,
};

static void rk_mpp_kunit_close_fd(void *data)
{
	close_fd((unsigned long)data);
}

void rk_mpp_kunit_dma_buf_put(void *data)
{
	dma_buf_put(data);
}

void rk_mpp_kunit_cancel_hw_work(void *data)
{
	struct rk_mpp_hw *hw = data;

	cancel_work_sync(&hw->slot->fault_work);
	cancel_delayed_work_sync(&hw->slot->timeout_work);
}

/* A core without a service cannot end a job when its watchdog expires. */
static void rk_mpp_kunit_ignore_timeout(struct work_struct *work)
{
}

/* For a core of which a case does not say what device or what kind it is. */
static struct device rk_mpp_kunit_any_device = { .init_name = "kunit" };
static const struct rk_mpp_hw_match rk_mpp_kunit_any_core = { .name = "kunit" };
static const struct rk_mpp_hw_match rk_mpp_kunit_any_ccu = {
	.name = "kunit-ccu",
	.type = RK_MPP_DEVICE_BUTT,
};

/*
 * Build a fixture hardware object the way probe does.  Cases set only what
 * their scenario needs on top: back-pointers, register windows, match data,
 * and a reference count other than probe's one.  The watchdog can be armed but
 * does nothing, because a busy machine may let it expire in the middle of a
 * case.  The work items are cancelled before KUnit frees the object.
 */
int rk_mpp_kunit_hw_init(struct kunit *test, struct rk_mpp_hw *hw,
			 bool coordinator)
{
	struct rk_mpp_slot *slot = kunit_kzalloc(test, sizeof(*slot), GFP_KERNEL);

	if (!slot)
		return -ENOMEM;
	hw->dev = &rk_mpp_kunit_any_device;
	hw->match = coordinator ? &rk_mpp_kunit_any_ccu : &rk_mpp_kunit_any_core;
	rk_mpp_hw_state_init(hw, coordinator);
	rk_mpp_slot_init(hw, slot);
	slot->timeout_work.work.func = rk_mpp_kunit_ignore_timeout;

	return kunit_add_action_or_reset(test, rk_mpp_kunit_cancel_hw_work,
					 hw);
}

void rk_mpp_kunit_set_match(struct rk_mpp_hw *hw,
			    const struct rk_mpp_hw_match *match)
{
	hw->match = match;
	if (match->ops)
		hw->ops = match->ops;
}

struct rk_mpp_hw *
rk_mpp_kunit_alloc_hw(struct kunit *test, bool coordinator)
{
	struct rk_mpp_hw *hw;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	KUNIT_ASSERT_EQ(test, rk_mpp_kunit_hw_init(test, hw, coordinator), 0);

	return hw;
}

void rk_mpp_kunit_add_hw(struct rk_mpp_service *srv, struct rk_mpp_hw *hw)
{
	hw->srv = srv;
	list_add_tail(&hw->admit.link, &srv->hw_list);
}

struct rk_mpp_session *
rk_mpp_kunit_alloc_session(struct kunit *test, struct rk_mpp_service *srv)
{
	struct rk_mpp_session *session;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	rk_mpp_session_init(session, srv);

	return session;
}

struct rk_mpp_job *
rk_mpp_kunit_alloc_job(struct kunit *test, struct rk_mpp_session *session,
		       struct rk_mpp_hw *hw)
{
	struct rk_mpp_job *job;

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_job_init(job, session);
	job->hw = hw;

	return job;
}

struct rk_mpp_job *
rk_mpp_kunit_queue_job(struct kunit *test, struct rk_mpp_session *session,
		       struct rk_mpp_hw *hw)
{
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session, hw);
	struct rk_mpp_service *srv = session->srv;

	job->state = RK_MPP_JOB_ACTIVE;
	job->result = -EINPROGRESS;
	rk_mpp_hw_get(hw);
	rk_mpp_job_get(job);
	guard(mutex)(&srv->sched_lock);
	list_add_tail(&job->sched_link, &srv->queued_jobs);
	atomic_inc(&hw->admit.queued);
	atomic_inc(&srv->counters.queued_job_count);

	return job;
}

u64 rk_mpp_kunit_run_job(struct kunit *test, struct rk_mpp_hw *hw,
			 struct rk_mpp_job *job)
{
	guard(raw_spinlock_irqsave)(&hw->slot->lock);
	KUNIT_ASSERT_PTR_EQ(test, hw->slot->job, NULL);

	return rk_mpp_slot_install_locked(hw->slot, job);
}

void rk_mpp_kunit_drop_job_locked(struct rk_mpp_hw *hw)
{
	rk_mpp_hw_disarm_watchdog(hw);
	rk_mpp_job_put(rk_mpp_slot_clear(hw));
}

void rk_mpp_kunit_drop_job(struct kunit *test, struct rk_mpp_hw *hw,
			   struct rk_mpp_job *job)
{
	guard(mutex)(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
	rk_mpp_kunit_drop_job_locked(hw);
}

struct device *rk_mpp_kunit_device(struct kunit *test, const char *name)
{
	struct device *dev = kunit_device_register(test, name);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	return dev;
}

KUNIT_DEFINE_ACTION_WRAPPER(rk_mpp_kunit_pm_disable, pm_runtime_disable,
			    struct device *);

void rk_mpp_kunit_add_power(struct kunit *test, struct rk_mpp_hw *hw,
			    const char *name)
{
	hw->dev = rk_mpp_kunit_device(test, name);
	pm_runtime_enable(hw->dev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rk_mpp_kunit_pm_disable,
						  hw->dev), 0);
}

static void rk_mpp_kunit_drop_ccu_node(void *data)
{
	struct device *dev = data;

	dev->of_node = NULL;
}

struct device_node *rk_mpp_kunit_add_ccu_node(struct kunit *test,
					      struct rk_mpp_hw *ccu)
{
	struct device_node *node = kunit_kzalloc(test, sizeof(*node), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, node);
	of_node_init(node);
	node->full_name = "ccu";
	ccu->dev->of_node = node;
	/* The node is freed first, and unregistering the device prints it. */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  rk_mpp_kunit_drop_ccu_node,
						  ccu->dev), 0);

	return node;
}

void rk_mpp_kunit_cancel_service_work(void *data)
{
	struct rk_mpp_service *srv = data;

	cancel_work_sync(&srv->sched_work);
}

struct rk_mpp_service *
rk_mpp_kunit_alloc_service(struct kunit *test)
{
	struct rk_mpp_service *srv;
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	rk_mpp_service_state_init(srv);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_cancel_service_work,
					srv);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return srv;
}

void rk_mpp_kunit_vp9_cleanup(void *data)
{
	struct rk_mpp_kunit_vp9_cleanup *cleanup = data;
	struct rk_mpp_reg_image *image = &cleanup->job->reg_image;

	while (image->binding_count)
		rk_mpp_import_put(image->bindings[--image->binding_count].import);
	kfree(image->bindings);
	image->bindings = NULL;
	image->binding_capacity = 0;
	if (!list_empty(&cleanup->import->link))
		list_del_init(&cleanup->import->link);
	rk_mpp_import_put(cleanup->import);
}

int rk_mpp_kunit_dmabuf_fd(struct kunit *test, size_t size,
			   struct dma_buf **held_dmabuf)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct dma_buf *dmabuf;
	void *priv;
	int reserved_fd;
	int fd;
	int ret;

	reserved_fd = get_unused_fd_flags(O_CLOEXEC);
	if (reserved_fd < 0)
		return reserved_fd;

	priv = kzalloc(1, GFP_KERNEL);
	if (!priv) {
		ret = -ENOMEM;
		goto put_reserved_fd;
	}

	exp_info.ops = &rk_mpp_kunit_dmabuf_ops;
	exp_info.size = size;
	exp_info.flags = O_RDWR;
	exp_info.priv = priv;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		kfree(priv);
		goto put_reserved_fd;
	}

	fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	put_unused_fd(reserved_fd);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return fd;
	}
	if (fd > 0x3ff) {
		close_fd(fd);
		return -EMFILE;
	}

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf)) {
		close_fd(fd);
		return PTR_ERR(dmabuf);
	}
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_close_fd,
					(void *)(unsigned long)fd);
	if (ret) {
		dma_buf_put(dmabuf);
		return ret;
	}
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_dma_buf_put,
					dmabuf);
	if (ret)
		return ret;

	*held_dmabuf = dmabuf;

	return fd;

put_reserved_fd:
	put_unused_fd(reserved_fd);
	return ret;
}

void __user *rk_mpp_kunit_user_payload(struct kunit *test,
				       const void *src, size_t size)
{
	unsigned long useraddr;
	void __user *dst;

	useraddr = kunit_vm_mmap(test, NULL, 0, PAGE_ALIGN(size ? size : 1),
				 PROT_READ | PROT_WRITE,
				 MAP_ANONYMOUS | MAP_PRIVATE, 0);
	if (!useraddr || useraddr >= TASK_SIZE) {
		KUNIT_FAIL(test, "failed to allocate userspace payload");
		return NULL;
	}

	dst = (void __user *)useraddr;
	if (size && copy_to_user(dst, src, size)) {
		KUNIT_FAIL(test, "failed to copy userspace payload");
		return NULL;
	}

	return dst;
}

static int rk_mpp_kunit_record_reset(struct rk_mpp_hw *hw, bool deassert)
{
	struct rk_mpp_kunit_reset_trace *trace = kunit_get_current_test()->priv;
	u32 index = trace->count++;

	if (WARN_ON_ONCE(index >= ARRAY_SIZE(trace->targets)))
		return -EOVERFLOW;
	trace->targets[index] = hw;
	trace->deassert[index] = deassert;

	return index == trace->fail_at ? trace->fail_error : 0;
}

static int rk_mpp_kunit_reset_assert(struct rk_mpp_hw *hw)
{
	struct kunit *test = kunit_get_current_test();
	struct rk_mpp_kunit_reset_trace *trace = test->priv;
	u32 i;

	KUNIT_EXPECT_TRUE(test, mutex_is_locked(&hw->srv->reset_lock));
	KUNIT_EXPECT_TRUE(test, hw->power.reset_pulse_active);
	/* No handler may read a register from now on, not even of a later one. */
	for (i = 0; i < trace->num_hws; i++)
		KUNIT_EXPECT_FALSE(test, trace->hws[i]->io.window_open);
	if (trace->at_pulse)
		trace->at_pulse(test, hw);

	return rk_mpp_kunit_record_reset(hw, false);
}

static int rk_mpp_kunit_reset_deassert(struct rk_mpp_hw *hw)
{
	KUNIT_EXPECT_TRUE(kunit_get_current_test(),
			  mutex_is_locked(&hw->srv->reset_lock));

	return rk_mpp_kunit_record_reset(hw, true);
}

struct rk_mpp_kunit_reset_trace *rk_mpp_kunit_trace_resets(struct kunit *test)
{
	struct rk_mpp_kunit_reset_trace *trace;

	trace = kunit_kzalloc(test, sizeof(*trace), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trace);
	trace->fail_at = U32_MAX;
	test->priv = trace;
	kunit_activate_static_stub(test, rk_mpp_reset_line_assert,
				   rk_mpp_kunit_reset_assert);
	kunit_activate_static_stub(test, rk_mpp_reset_line_deassert,
				   rk_mpp_kunit_reset_deassert);

	return trace;
}

void rk_mpp_kunit_add_reset(struct rk_mpp_kunit_reset_trace *trace,
			    struct rk_mpp_hw *hw)
{
	/* Nobody looks at it: rk_mpp_kunit_trace_resets() took the two users. */
	hw->power.resets = (struct reset_control *)&hw->power.resets;
	hw->io.window_open = true;
	trace->hws[trace->num_hws++] = hw;
}

void rk_mpp_kunit_restart_trace(struct rk_mpp_kunit_reset_trace *trace,
				u32 fail_at)
{
	trace->count = 0;
	trace->fail_at = fail_at;
	trace->fail_error = -EIO;
}
