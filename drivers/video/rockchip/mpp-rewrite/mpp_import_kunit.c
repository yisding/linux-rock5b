// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_import.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_import.h"
#include "mpp_ioctl.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_session.h"

static void rk_mpp_fd_array_count_kunit(struct kunit *test)
{
	struct rk_mpp_request req = {};
	u32 count = U32_MAX;

	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), -EINVAL);

	req.size = sizeof(u32) - 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), -EINVAL);
	req.size = sizeof(u32) + 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), -EINVAL);
	req.size = RK_MPP_MAX_REG_TRANS_NUM * sizeof(u32) + sizeof(u32);
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), -EINVAL);

	req.size = sizeof(u32);
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), 0);
	KUNIT_EXPECT_EQ(test, count, 1U);
	req.size = RK_MPP_MAX_REG_TRANS_NUM * sizeof(u32);
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), 0);
	KUNIT_EXPECT_EQ(test, count, (u32)RK_MPP_MAX_REG_TRANS_NUM);
}

static void rk_mpp_dma_contiguous_span_kunit(struct kunit *test)
{
	struct scatterlist sgl[2];
	struct sg_table sgt = {
		.sgl = sgl,
		.nents = ARRAY_SIZE(sgl),
		.orig_nents = ARRAY_SIZE(sgl),
	};
	struct rk_mpp_import import = {};
	struct dma_buf *dmabuf;
	struct rk_mpp_job *job;
	dma_addr_t base = DMA_MAPPING_ERROR;
	dma_addr_t iova = DMA_MAPPING_ERROR;

	KUNIT_EXPECT_EQ(test, rk_mpp_dma_u32_span(0, 1), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_dma_u32_span(U32_MAX, 1), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_dma_u32_span(0, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_dma_u32_span(U32_MAX, 2), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_u32_span((dma_addr_t)U32_MAX + 1, 1),
			-EOVERFLOW);

	sg_init_table(sgl, ARRAY_SIZE(sgl));
	sg_dma_address(&sgl[0]) = 0x1000;
	sg_dma_len(&sgl[0]) = 0x1000;
	sg_dma_address(&sgl[1]) = 0x2000;
	sg_dma_len(&sgl[1]) = 0x2000;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x2800, &base), 0);
	KUNIT_EXPECT_EQ(test, base, (dma_addr_t)0x1000);

	sg_dma_address(&sgl[1]) = 0x3000;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x2000, &base),
			-ERANGE);

	sg_dma_address(&sgl[1]) = 0x2000;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x3001, &base),
			-ERANGE);

	sgt.nents = 1;
	sg_dma_address(&sgl[0]) = 0xfffff000;
	sg_dma_len(&sgl[0]) = 0x1000;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x1000, &base), 0);
	KUNIT_EXPECT_EQ(test, base, (dma_addr_t)0xfffff000);

	sg_dma_len(&sgl[0]) = 0x1001;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x1000, &base),
			-EOVERFLOW);

	sg_dma_address(&sgl[0]) = DMA_BIT_MASK(32) + 1;
	sg_dma_len(&sgl[0]) = 1;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 1, &base),
			-EOVERFLOW);

	sg_dma_address(&sgl[0]) = 0x1000;
	sg_dma_len(&sgl[0]) = 0;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 1, &base), -EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0, &base), -EINVAL);

	dmabuf = kunit_kzalloc(test, sizeof(*dmabuf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);
	dmabuf->size = 0x2000;
	import.dmabuf = dmabuf;
	import.iova = 0x1000;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_import_iova_at_offset(&import, 0x1fff, &iova), 0);
	KUNIT_EXPECT_EQ(test, iova, (dma_addr_t)0x2fff);
	/* The generic helper describes dereferenceable addresses, not limits. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_import_iova_at_offset(&import, 0x2000, &iova),
			-ERANGE);

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	job->client_type = RK_MPP_DEVICE_RKVENC;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_iova_at_offset(
				job, RK_MPP_RKVENC_BS_TOP_WORD,
				&import, 0x2000, &iova),
			0);
	KUNIT_EXPECT_EQ(test, iova, (dma_addr_t)0x3000);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_iova_at_offset(
				job, RK_MPP_RKVENC_BS_TOP_WORD + 1,
				&import, 0x2000, &iova),
			-ERANGE);
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_iova_at_offset(
				job, RK_MPP_RKVENC_BS_TOP_WORD,
				&import, 0x2000, &iova),
			-ERANGE);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_import_iova_at_offset(&import, 0x2001, &iova),
			-ERANGE);

	dmabuf->size = 2;
	import.iova = U32_MAX;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_import_iova_at_offset(&import, 1, &iova),
			-EOVERFLOW);
	KUNIT_EXPECT_EQ(test, rk_mpp_import_iova_at_offset(NULL, 0, &iova),
			-EINVAL);
}

/*
 * The core that writes a frame and the core that reads it as a reference must
 * be given the same address, or the hardware cannot hold the reader back.
 */
static void rk_mpp_rkvdec2_reference_iova_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *writer = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_hw *reader = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_import *written;
	struct rk_mpp_import *read;
	struct rk_mpp_dma_group group = { .id = 1 };
	struct dma_buf *dmabuf = NULL;
	int fd;

	writer->dev = rk_mpp_kunit_device(test, "kunit-writer");
	writer->iommu.group = &group;
	reader->dev = rk_mpp_kunit_device(test, "kunit-reader");
	reader->iommu.group = &group;
	fd = rk_mpp_kunit_dmabuf_fd(test, PAGE_SIZE, &dmabuf);
	KUNIT_ASSERT_GT(test, fd, 0);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);

	written = kzalloc(sizeof(*written), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, written);
	get_dma_buf(dmabuf);
	written->fd = fd;
	written->srv = srv;
	written->dev = get_device(writer->dev);
	written->dma_group_id = group.id;
	written->dmabuf = dmabuf;
	written->iova = 0x80000000;
	refcount_set(&written->refs, 1);
	atomic_set(&srv->counters.import_count, 1);
	list_add_tail(&written->link, &session->imports);

	/* The fixture's dma-buf cannot be mapped, so only reuse succeeds. */
	read = rk_mpp_import_fd(session, fd, reader, session->state_seq);
	KUNIT_EXPECT_PTR_EQ(test, read, written);
	if (!IS_ERR(read))
		rk_mpp_import_put(read);

	/* A core in another group, or in none, cannot use that address. */
	reader->iommu.group = NULL;
	read = rk_mpp_import_fd(session, fd, reader, session->state_seq);
	KUNIT_EXPECT_TRUE(test, IS_ERR(read));

	/* The group went away and a new one was allocated in its place. */
	group.id = 2;
	reader->iommu.group = &group;
	read = rk_mpp_import_fd(session, fd, reader, session->state_seq);
	KUNIT_EXPECT_TRUE(test, IS_ERR(read));

	rk_mpp_session_release_imports(session);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.import_count), 0);
}

/* What the exporter of a test buffer does while the driver maps it. */
enum rk_mpp_kunit_map_step {
	RK_MPP_KUNIT_MAP_OK,
	RK_MPP_KUNIT_ATTACH_FAILS,
	RK_MPP_KUNIT_MAP_FAILS,
	RK_MPP_KUNIT_MAP_HAS_GAP,
	RK_MPP_KUNIT_SESSION_RESET,
	RK_MPP_KUNIT_MAPPED_BY_OTHER,
	RK_MPP_KUNIT_CORE_GOES,
};

struct rk_mpp_kunit_exporter {
	enum rk_mpp_kunit_map_step step;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *hw;
	struct rk_mpp_import *other;
	struct sg_table sgt;
	int mapped;
};

static int rk_mpp_kunit_exporter_attach(struct dma_buf *dmabuf,
					struct dma_buf_attachment *attach)
{
	struct rk_mpp_kunit_exporter *exporter = dmabuf->priv;

	return exporter->step == RK_MPP_KUNIT_ATTACH_FAILS ? -EBUSY : 0;
}

static struct sg_table *
rk_mpp_kunit_exporter_map(struct dma_buf_attachment *attach,
			  enum dma_data_direction dir)
{
	struct rk_mpp_kunit_exporter *exporter = attach->dmabuf->priv;
	struct sg_table *sgt = &exporter->sgt;

	if (exporter->step == RK_MPP_KUNIT_MAP_FAILS)
		return ERR_PTR(-EIO);
	if (sg_alloc_table(sgt, 2, GFP_KERNEL))
		return ERR_PTR(-ENOMEM);
	sg_dma_address(sgt->sgl) = 0x10000;
	sg_dma_len(sgt->sgl) = PAGE_SIZE;
	sg_dma_address(sg_next(sgt->sgl)) = 0x10000 + PAGE_SIZE;
	sg_dma_len(sg_next(sgt->sgl)) = PAGE_SIZE;
	if (exporter->step == RK_MPP_KUNIT_MAP_HAS_GAP)
		sg_dma_address(sg_next(sgt->sgl)) += PAGE_SIZE;
	exporter->mapped++;

	if (exporter->step == RK_MPP_KUNIT_CORE_GOES)
		exporter->hw->admit.online = false;
	mutex_lock(&exporter->session->lock);
	if (exporter->step == RK_MPP_KUNIT_SESSION_RESET)
		exporter->session->state_seq++;
	if (exporter->step == RK_MPP_KUNIT_MAPPED_BY_OTHER)
		list_add_tail(&exporter->other->link,
			      &exporter->session->imports);
	mutex_unlock(&exporter->session->lock);

	return sgt;
}

static void rk_mpp_kunit_exporter_unmap(struct dma_buf_attachment *attach,
					struct sg_table *sgt,
					enum dma_data_direction dir)
{
	struct rk_mpp_kunit_exporter *exporter = attach->dmabuf->priv;

	exporter->mapped--;
	sg_free_table(&exporter->sgt);
}

static void rk_mpp_kunit_exporter_release(struct dma_buf *dmabuf)
{
}

static const struct dma_buf_ops rk_mpp_kunit_exporter_ops = {
	.attach = rk_mpp_kunit_exporter_attach,
	.map_dma_buf = rk_mpp_kunit_exporter_map,
	.unmap_dma_buf = rk_mpp_kunit_exporter_unmap,
	.release = rk_mpp_kunit_exporter_release,
};

/* A buffer of two pages; dmabuf->priv is its struct rk_mpp_kunit_exporter. */
static int rk_mpp_kunit_export(struct kunit *test,
			       struct rk_mpp_session *session,
			       struct rk_mpp_hw *hw, struct dma_buf **dmabuf)
{
	struct rk_mpp_kunit_exporter *exporter;
	int fd = rk_mpp_kunit_dmabuf_fd(test, 2 * PAGE_SIZE, dmabuf);

	KUNIT_ASSERT_GT(test, fd, 0);
	exporter = kunit_kzalloc(test, sizeof(*exporter), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, exporter);
	exporter->session = session;
	exporter->hw = hw;
	kfree((*dmabuf)->priv);
	(*dmabuf)->priv = exporter;
	(*dmabuf)->ops = &rk_mpp_kunit_exporter_ops;

	return fd;
}

/* Whatever goes wrong on the way, the buffer is left as it was found. */
static void rk_mpp_import_fd_unwind_kunit(struct kunit *test)
{
	static const struct {
		enum rk_mpp_kunit_map_step step;
		int err;
	} steps[] = {
		{ RK_MPP_KUNIT_ATTACH_FAILS, -EBUSY },
		{ RK_MPP_KUNIT_MAP_FAILS, -EIO },
		{ RK_MPP_KUNIT_MAP_HAS_GAP, -ERANGE },
		{ RK_MPP_KUNIT_SESSION_RESET, -ECANCELED },
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_kunit_exporter *exporter;
	struct dma_buf *dmabuf = NULL;
	struct rk_mpp_import *import;
	struct rk_mpp_import *other;
	long users;
	int fd;
	u32 i;

	hw->dev = rk_mpp_kunit_device(test, "kunit-importer");
	fd = rk_mpp_kunit_export(test, session, hw, &dmabuf);
	exporter = dmabuf->priv;
	users = file_count(dmabuf->file);

	for (i = 0; i < ARRAY_SIZE(steps); i++) {
		exporter->step = steps[i].step;
		import = rk_mpp_import_fd(session, fd, hw, session->state_seq);
		KUNIT_ASSERT_TRUE(test, IS_ERR(import));
		KUNIT_EXPECT_EQ(test, PTR_ERR(import), steps[i].err);
		KUNIT_EXPECT_EQ(test, exporter->mapped, 0);
		KUNIT_EXPECT_TRUE(test, list_empty(&dmabuf->attachments));
		KUNIT_EXPECT_TRUE(test, list_empty(&session->imports));
		KUNIT_EXPECT_EQ(test, file_count(dmabuf->file), users);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.import_count), 0);

	/* A thread that maps the same buffer meanwhile has the only mapping. */
	other = kzalloc(sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);
	other->fd = fd;
	other->dev = get_device(hw->dev);
	other->dmabuf = dmabuf;
	get_dma_buf(dmabuf);
	refcount_set(&other->refs, 1);
	exporter->other = other;
	exporter->step = RK_MPP_KUNIT_MAPPED_BY_OTHER;
	import = rk_mpp_import_fd(session, fd, hw, session->state_seq);
	KUNIT_ASSERT_PTR_EQ(test, import, other);
	KUNIT_EXPECT_EQ(test, refcount_read(&other->refs), 2);
	KUNIT_EXPECT_EQ(test, exporter->mapped, 0);
	rk_mpp_import_put(import);
	rk_mpp_session_release_imports(session);
	KUNIT_EXPECT_EQ(test, file_count(dmabuf->file), users);

	/* The session and the caller hold a good one, and it is counted. */
	exporter->step = RK_MPP_KUNIT_MAP_OK;
	import = rk_mpp_import_fd(session, fd, hw, session->state_seq);
	KUNIT_ASSERT_FALSE(test, IS_ERR(import));
	KUNIT_EXPECT_EQ(test, import->iova, (dma_addr_t)0x10000);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 2);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.import_count), 1);
	KUNIT_EXPECT_EQ(test, exporter->mapped, 1);
	rk_mpp_import_put(import);
	rk_mpp_session_release_imports(session);
	KUNIT_EXPECT_EQ(test, exporter->mapped, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.import_count), 0);
	KUNIT_EXPECT_EQ(test, file_count(dmabuf->file), users);
}

/* Userspace closed a buffer, and the next one got the same number. */
static void rk_mpp_import_fd_reused_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_kunit_exporter *exporters[2];
	struct dma_buf *dmabufs[2] = {};
	struct rk_mpp_import *import;
	int fds[2];
	u32 i;

	hw->dev = rk_mpp_kunit_device(test, "kunit-importer");
	for (i = 0; i < ARRAY_SIZE(fds); i++) {
		fds[i] = rk_mpp_kunit_export(test, session, hw, &dmabufs[i]);
		exporters[i] = dmabufs[i]->priv;
	}

	import = rk_mpp_import_fd(session, fds[0], hw, session->state_seq);
	KUNIT_ASSERT_FALSE(test, IS_ERR(import));
	import->fd = fds[1];
	rk_mpp_import_put(import);
	KUNIT_EXPECT_EQ(test, exporters[0]->mapped, 1);

	import = rk_mpp_import_fd(session, fds[1], hw, session->state_seq);
	KUNIT_ASSERT_FALSE(test, IS_ERR(import));
	KUNIT_EXPECT_PTR_EQ(test, import->dmabuf, dmabufs[1]);
	KUNIT_EXPECT_EQ(test, exporters[0]->mapped, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.import_count), 1);
	rk_mpp_import_put(import);
	rk_mpp_session_release_imports(session);
	KUNIT_EXPECT_EQ(test, exporters[1]->mapped, 0);
}

/* MPP_CMD_TRANS_FD_TO_IOVA and MPP_CMD_RELEASE_FD, as userspace calls them. */
static void rk_mpp_trans_fd_to_iova_kunit(struct kunit *test)
{
	static const struct {
		enum rk_mpp_kunit_map_step step;
		int ret;
	} failures[] = {
		{ RK_MPP_KUNIT_MAP_FAILS, -EINVAL },
		{ RK_MPP_KUNIT_SESSION_RESET, -ECANCELED },
		{ RK_MPP_KUNIT_CORE_GOES, -ENODEV },
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_batch_state batch = {
		.jobs = LIST_HEAD_INIT(batch.jobs),
	};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_TRANS_FD_TO_IOVA,
		.size = sizeof(u32),
	};
	struct rk_mpp_kunit_exporter *exporter;
	struct dma_buf *dmabuf = NULL;
	struct rk_mpp_import *import;
	struct rk_mpp_hw *hws[2];
	u32 data;
	u32 fd;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_mpp_kunit_alloc_hw(test, false);
		rk_mpp_kunit_set_match(hws[i], &rk_mpp_rkvenc2_core);
		hws[i]->dev = rk_mpp_kunit_device(test, i ? "kunit-core1" :
							    "kunit-core0");
		hws[i]->admit.online = true;
	}
	list_add(&hws[0]->admit.link, &srv->hw_list);
	fd = rk_mpp_kunit_export(test, session, hws[0], &dmabuf);
	exporter = dmabuf->priv;
	req.data = rk_mpp_kunit_user_payload(test, &fd, sizeof(fd));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(session, &req, &batch),
			-EINVAL);
	session->client_type = RK_MPP_DEVICE_RKVENC;
	session->initialized = true;

	/* After a failure userspace still has its fds, and no core is set. */
	for (i = 0; i < ARRAY_SIZE(failures); i++) {
		exporter->step = failures[i].step;
		KUNIT_EXPECT_EQ(test,
				rk_mpp_process_request(session, &req, &batch),
				failures[i].ret);
		KUNIT_ASSERT_EQ(test, get_user(data, (u32 __user *)req.data), 0);
		KUNIT_EXPECT_EQ(test, data, fd);
		KUNIT_EXPECT_PTR_EQ(test, session->explicit_map_dev, NULL);
		KUNIT_EXPECT_FALSE(test, batch.restart_unsafe);
		KUNIT_EXPECT_EQ(test, refcount_read(&hws[0]->admit.refs), 1);
	}
	hws[0]->admit.online = true;
	exporter->step = RK_MPP_KUNIT_MAP_OK;

	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(session, &req, &batch), 0);
	KUNIT_ASSERT_EQ(test, get_user(data, (u32 __user *)req.data), 0);
	KUNIT_EXPECT_EQ(test, data, 0x10000U);
	KUNIT_EXPECT_PTR_EQ(test, session->explicit_map_dev, hws[0]->dev);
	KUNIT_EXPECT_TRUE(test, batch.restart_unsafe);
	KUNIT_EXPECT_EQ(test, exporter->mapped, 1);
	import = list_first_entry(&session->imports, struct rk_mpp_import, link);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 1);

	/* Its addresses are good for that core only, so no other will do. */
	list_add(&hws[1]->admit.link, &srv->hw_list);
	KUNIT_ASSERT_EQ(test, put_user(fd, (u32 __user *)req.data), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(session, &req, &batch), 0);
	KUNIT_EXPECT_EQ(test, exporter->mapped, 1);
	hws[0]->admit.online = false;
	KUNIT_ASSERT_EQ(test, put_user(fd, (u32 __user *)req.data), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(session, &req, &batch),
			-ENODEV);

	batch.restart_unsafe = false;
	req.cmd = MPP_CMD_RELEASE_FD;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(session, &req, &batch), 0);
	KUNIT_EXPECT_TRUE(test, batch.restart_unsafe);
	KUNIT_EXPECT_EQ(test, exporter->mapped, 0);
	KUNIT_EXPECT_PTR_EQ(test, session->explicit_map_dev, NULL);
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(session, &req, &batch),
			-EINVAL);
}

static void rk_mpp_import_cache_identity_kunit(struct kunit *test)
{
	struct rk_mpp_import_cache_fixture {
		struct rk_mpp_session session;
		struct device dev0;
		struct device dev1;
		struct dma_buf dmabuf0;
		struct dma_buf dmabuf1;
		struct dma_buf dmabuf2;
		struct rk_mpp_import import0;
		struct rk_mpp_import import1;
		struct rk_mpp_import import2;
		struct rk_mpp_import import3;
		struct rk_mpp_import import4;
		struct rk_mpp_dma_group group;
		struct rk_mpp_dma_group other_group;
	} *fixture;
	struct rk_mpp_import *found;
	struct rk_mpp_hw *hw0;
	struct rk_mpp_hw *hw1;
	LIST_HEAD(stale_imports);

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	hw0 = rk_mpp_kunit_alloc_hw(test, false);
	hw0->dev = &fixture->dev0;
	hw1 = rk_mpp_kunit_alloc_hw(test, false);
	hw1->dev = &fixture->dev1;
	INIT_LIST_HEAD(&fixture->session.imports);

	fixture->import0.fd = 7;
	fixture->import0.dev = &fixture->dev0;
	fixture->import0.dmabuf = &fixture->dmabuf0;
	refcount_set(&fixture->import0.refs, 2);
	fixture->import1.fd = 7;
	fixture->import1.dev = &fixture->dev0;
	fixture->import1.dmabuf = &fixture->dmabuf1;
	fixture->import2.fd = 7;
	fixture->import2.dev = &fixture->dev1;
	fixture->import2.dmabuf = &fixture->dmabuf1;
	fixture->import3.fd = 8;
	fixture->import3.dev = &fixture->dev0;
	fixture->import3.dmabuf = &fixture->dmabuf1;
	fixture->import4.fd = 7;
	fixture->import4.dev = &fixture->dev1;
	fixture->import4.dmabuf = &fixture->dmabuf0;
	refcount_set(&fixture->import4.refs, 2);
	INIT_LIST_HEAD(&fixture->import0.link);
	INIT_LIST_HEAD(&fixture->import1.link);
	INIT_LIST_HEAD(&fixture->import2.link);
	INIT_LIST_HEAD(&fixture->import3.link);
	INIT_LIST_HEAD(&fixture->import4.link);
	list_add_tail(&fixture->import0.link, &fixture->session.imports);
	list_add_tail(&fixture->import1.link, &fixture->session.imports);
	list_add_tail(&fixture->import2.link, &fixture->session.imports);
	list_add_tail(&fixture->import3.link, &fixture->session.imports);
	list_add_tail(&fixture->import4.link, &fixture->session.imports);

	found = rk_mpp_find_import_locked(&fixture->session, 7, hw0,
					  &fixture->dmabuf0);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import0);
	found = rk_mpp_find_import_locked(&fixture->session, 7, hw0,
					  &fixture->dmabuf1);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import1);
	found = rk_mpp_find_import_locked(&fixture->session, 7, hw0,
					  &fixture->dmabuf2);
	KUNIT_EXPECT_PTR_EQ(test, found, NULL);

	/* Cores in one IOMMU group share a mapping; others have their own. */
	found = rk_mpp_find_import_locked(&fixture->session, 7, hw1,
					  &fixture->dmabuf0);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import4);
	fixture->group.id = 1;
	fixture->other_group.id = 2;
	fixture->import0.dma_group_id = 1;
	hw1->iommu.group = &fixture->group;
	found = rk_mpp_find_import_locked(&fixture->session, 7, hw1,
					  &fixture->dmabuf0);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import0);
	hw1->iommu.group = &fixture->other_group;
	found = rk_mpp_find_import_locked(&fixture->session, 7, hw1,
					  &fixture->dmabuf0);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import4);

	rk_mpp_collect_stale_imports_locked(&fixture->session, 7,
					    &fixture->dmabuf1,
					    &stale_imports);
	KUNIT_EXPECT_FALSE(test, list_is_singular(&stale_imports));
	found = list_first_entry(&stale_imports, struct rk_mpp_import, link);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import0);
	found = list_next_entry(found, link);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import4);
	KUNIT_EXPECT_TRUE(test, list_is_last(&found->link, &stale_imports));
	KUNIT_EXPECT_FALSE(test, list_empty(&fixture->import1.link));
	KUNIT_EXPECT_FALSE(test, list_empty(&fixture->import2.link));
	KUNIT_EXPECT_FALSE(test, list_empty(&fixture->import3.link));
	rk_mpp_import_list_put(&stale_imports);
	KUNIT_EXPECT_TRUE(test, list_empty(&stale_imports));
	KUNIT_EXPECT_EQ(test, refcount_read(&fixture->import0.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&fixture->import4.refs), 1);
}

static int rk_mpp_kunit_release_fd(struct rk_mpp_session *session, int fd)
{
	int ret;

	mutex_lock(&session->explicit_map_lock);
	ret = rk_mpp_release_fd_locked(session, fd);
	mutex_unlock(&session->explicit_map_lock);

	return ret;
}

static void rk_mpp_release_fd_all_devices_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct device *dev0;
	struct device *dev1;
	struct rk_mpp_import *fd0_dev0;
	struct rk_mpp_import *fd0_dev1;
	struct rk_mpp_import *fd1_dev0;
	struct rk_mpp_import *iter;
	unsigned int remaining = 0;

	rk_mpp_session_init(&session, NULL);

	dev0 = rk_mpp_kunit_device(test, "kunit-dev0");
	dev1 = rk_mpp_kunit_device(test, "kunit-dev1");
	session.explicit_map_dev = get_device(dev0);

	fd0_dev0 = kunit_kzalloc(test, sizeof(*fd0_dev0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fd0_dev0);
	fd0_dev0->fd = 7;
	fd0_dev0->dev = dev0;
	refcount_set(&fd0_dev0->refs, 2);
	INIT_LIST_HEAD(&fd0_dev0->link);
	list_add_tail(&fd0_dev0->link, &session.imports);

	fd0_dev1 = kunit_kzalloc(test, sizeof(*fd0_dev1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fd0_dev1);
	fd0_dev1->fd = 7;
	fd0_dev1->dev = dev1;
	refcount_set(&fd0_dev1->refs, 2);
	INIT_LIST_HEAD(&fd0_dev1->link);
	list_add_tail(&fd0_dev1->link, &session.imports);

	fd1_dev0 = kunit_kzalloc(test, sizeof(*fd1_dev0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fd1_dev0);
	fd1_dev0->fd = 8;
	fd1_dev0->dev = dev0;
	refcount_set(&fd1_dev0->refs, 2);
	INIT_LIST_HEAD(&fd1_dev0->link);
	list_add_tail(&fd1_dev0->link, &session.imports);

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_release_fd(&session, 7), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&fd0_dev0->link));
	KUNIT_EXPECT_TRUE(test, list_empty(&fd0_dev1->link));
	KUNIT_EXPECT_FALSE(test, list_empty(&fd1_dev0->link));
	KUNIT_EXPECT_EQ(test, refcount_read(&fd0_dev0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&fd0_dev1->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&fd1_dev0->refs), 2);
	KUNIT_EXPECT_PTR_EQ(test, session.explicit_map_dev, dev0);

	list_for_each_entry(iter, &session.imports, link) {
		remaining++;
		KUNIT_EXPECT_EQ(test, iter->fd, 8);
		KUNIT_EXPECT_PTR_EQ(test, iter->dev, dev0);
	}
	KUNIT_EXPECT_EQ(test, remaining, 1U);

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_release_fd(&session, 7), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_release_fd(&session, 99), -EINVAL);
	KUNIT_EXPECT_FALSE(test, list_empty(&fd1_dev0->link));

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_release_fd(&session, 8), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&fd1_dev0->link));
	KUNIT_EXPECT_EQ(test, refcount_read(&fd1_dev0->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, session.explicit_map_dev, NULL);
}

static struct kunit_case rk_mpp_import_test_cases[] = {
	KUNIT_CASE(rk_mpp_fd_array_count_kunit),
	KUNIT_CASE(rk_mpp_dma_contiguous_span_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_reference_iova_kunit),
	KUNIT_CASE(rk_mpp_import_fd_unwind_kunit),
	KUNIT_CASE(rk_mpp_import_fd_reused_kunit),
	KUNIT_CASE(rk_mpp_trans_fd_to_iova_kunit),
	KUNIT_CASE(rk_mpp_import_cache_identity_kunit),
	KUNIT_CASE(rk_mpp_release_fd_all_devices_kunit),
	{}
};

static struct kunit_suite rk_mpp_import_test_suite = {
	.name = "rk_mpp_rewrite_import",
	.test_cases = rk_mpp_import_test_cases,
};

kunit_test_suite(rk_mpp_import_test_suite);
