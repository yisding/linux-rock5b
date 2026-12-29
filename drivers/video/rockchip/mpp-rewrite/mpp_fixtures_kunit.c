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
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_hard_ccu.h"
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

/*
 * Build a fixture hardware object the way probe does.  Cases set only what
 * their scenario needs on top: back-pointers, register windows, match data,
 * and a reference count other than probe's one.  The work items are cancelled
 * before KUnit frees the object.
 */
int rk_mpp_kunit_hw_init(struct kunit *test, struct rk_mpp_hw *hw,
			 bool coordinator)
{
	struct rk_mpp_slot *slot = kunit_kzalloc(test, sizeof(*slot), GFP_KERNEL);

	if (!slot)
		return -ENOMEM;
	rk_mpp_hw_state_init(hw, coordinator);
	rk_mpp_slot_init(hw, slot);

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

struct rk_mpp_hw *
rk_mpp_kunit_alloc_hard_hw(struct kunit *test, bool coordinator)
{
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, coordinator);

	hw->hard = kunit_kzalloc(test, sizeof(*hw->hard), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw->hard);
	rk_mpp_hard_ccu_hw_init(hw->hard);

	return hw;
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
	job->current_activation->selected_hw = hw;

	return job;
}

u64 rk_mpp_kunit_run_job(struct kunit *test, struct rk_mpp_hw *hw,
			 struct rk_mpp_job *job)
{
	unsigned long flags;
	u64 generation;

	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);

	return generation;
}

void rk_mpp_kunit_drop_job(struct kunit *test, struct rk_mpp_hw *hw,
			   struct rk_mpp_job *job)
{
	struct rk_mpp_activation_claim_token claim = {};
	bool finished = false;
	bool cleared;

	mutex_lock(&hw->run_lock);
	cleared = rk_mpp_hw_clear_active_job(hw, job, RK_MPP_END_START_FAILURE,
					     &claim);
	if (cleared)
		finished = rk_mpp_kunit_finish_observed(hw, NULL, &claim,
							RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
							0, false, 0);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, cleared);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&claim));
}

struct device *rk_mpp_kunit_device(struct kunit *test, const char *name)
{
	struct device *dev = kunit_device_register(test, name);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	return dev;
}

struct rk_mpp_kunit_service {
	struct rk_mpp_service service;
	struct rk_mpp_debug_event events[RK_MPP_DEBUG_EVENT_COUNT];
};

void rk_mpp_kunit_cancel_service_work(void *data)
{
	struct rk_mpp_service *srv = data;

	cancel_work_sync(&srv->sched_work);
}

struct rk_mpp_service *
rk_mpp_kunit_alloc_service(struct kunit *test)
{
	struct rk_mpp_kunit_service *ctx;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	rk_mpp_service_state_init(&ctx->service);
	ctx->service.debug_events = ctx->events;
	ret = kunit_add_action_or_reset(test,
					rk_mpp_kunit_cancel_service_work,
					&ctx->service);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return &ctx->service;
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

bool
rk_mpp_kunit_finish_observed(struct rk_mpp_hw *hw, struct rk_mpp_hw *ccu,
			     struct rk_mpp_activation_claim_token *token,
			     enum rk_mpp_activation_terminal_observation observation,
			     u32 hw_status, bool bus_idle_checked,
			     int bus_idle_status)
{
	return rk_mpp_activation_finish_observed_terminal(hw, ccu, token,
							  observation, hw_status,
							  bus_idle_checked,
							  bus_idle_status);
}

noinline_for_stack void
rk_mpp_activation_retry_quarantine_subtest(struct kunit *test)
{
	struct rk_mpp_activation_ref quarantine_ref = {};
	struct rk_mpp_activation_retry_token token = {};
	struct rk_mpp_activation_claim_token cleanup_claim = {};
	struct rk_mpp_cluster_recovery_result group = {
		.reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST,
		.quiesced = true,
		.reusable = true,
	};
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu;
	struct device *hw_dev;
	struct device *ccu_dev;
	struct rk_mpp_job *job;
	struct rk_mpp_activation *initial;
	struct rk_mpp_activation *successor;
	struct rk_mpp_activation *claimed;
	unsigned long flags;
	u64 generation;
	bool cleanup_ready = false;
	bool committed;
	bool finished;

	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	hw_dev = rk_mpp_kunit_device(test, "kunit-phase3j-core");
	ccu_dev = rk_mpp_kunit_device(test, "kunit-phase3j-ccu");
	job = rk_mpp_kunit_alloc_job(test, session, NULL);
	successor = kunit_kzalloc(test, sizeof(*successor), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, successor);

	hw->srv = srv;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	hw->dev = hw_dev;
	hw->admit.online = true;
	ccu->srv = srv;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvdec2_ccu);
	ccu->dev = ccu_dev;
	ccu->admit.online = true;

	rk_mpp_hw_get(ccu);
	rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
	initial = job->current_activation;
	initial->selected_hw = hw;
	rk_mpp_hw_get(hw);
	rk_mpp_activation_storage_init(successor, job);
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);

	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);
	committed = rk_mpp_hw_commit_active_retry(hw, job, initial,
						  successor, &group, &token);
	KUNIT_EXPECT_TRUE(test, committed);
	if (!committed)
		goto out_unlock;
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, hw);
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, hw);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, initial);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, successor);

	finished = rk_mpp_activation_finish_retry(hw, &token, -EIO, NULL);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&token.ref));
	KUNIT_EXPECT_EQ(test, initial->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_QUARANTINED);
	KUNIT_EXPECT_FALSE(test, list_empty(&initial->quarantine_link));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.quarantine_count), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_EXPECT_TRUE(test, hw->admit.failed);
	KUNIT_EXPECT_TRUE(test, ccu->admit.failed);

	spin_lock_irqsave(&hw->slot->lock, flags);
	claimed =
		rk_mpp_hw_claim_active_locked(hw, successor,
					      successor->generation,
					      RK_MPP_END_START_FAILURE,
					      &cleanup_claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_PTR_EQ(test, claimed, successor);
	if (claimed != successor)
		goto out_unlock;
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &cleanup_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_EXPECT_TRUE(test, finished);
	if (!finished)
		goto out_unlock;
	cleanup_ready = true;
out_unlock:
	mutex_unlock(&hw->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	if (!cleanup_ready)
		return;
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&cleanup_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_release_selected_hw(successor));
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, NULL);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, hw);

	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 2);
	rk_mpp_job_resources(job)->rkvdec_ccu = NULL;
	rk_mpp_hw_put(ccu);
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->admit.refs), 1);

	mutex_lock(&srv->quarantine_lock);
	quarantine_ref.activation = initial;
	quarantine_ref.generation = initial->generation;
	list_del_init(&initial->quarantine_link);
	atomic_dec(&srv->counters.quarantine_count);
	mutex_unlock(&srv->quarantine_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&quarantine_ref));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.quarantine_count), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
}

static int
rk_mpp_kunit_reset_record(struct rk_mpp_reset_domain *domain,
			  struct rk_mpp_hw *hw, bool deassert)
{
	struct rk_mpp_kunit_reset_trace *trace = domain->backend_data;
	u32 index = trace->count++;

	if (WARN_ON_ONCE(index >= ARRAY_SIZE(trace->targets)))
		return -EOVERFLOW;
	trace->targets[index] = hw;
	trace->deassert[index] = deassert;
	if (index == trace->fail_at)
		return trace->fail_error;

	return 0;
}

static int
rk_mpp_kunit_reset_assert(struct rk_mpp_reset_domain *domain,
			  struct rk_mpp_hw *hw)
{
	return rk_mpp_kunit_reset_record(domain, hw, false);
}

static int
rk_mpp_kunit_reset_deassert(struct rk_mpp_reset_domain *domain,
			    struct rk_mpp_hw *hw)
{
	return rk_mpp_kunit_reset_record(domain, hw, true);
}

const struct rk_mpp_reset_backend_ops rk_mpp_kunit_reset_ops = {
	.assert = rk_mpp_kunit_reset_assert,
	.deassert = rk_mpp_kunit_reset_deassert,
};
