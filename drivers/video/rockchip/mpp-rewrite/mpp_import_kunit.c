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

/*
 * An import is found by its fd, its buffer and who can use its addresses.  One
 * whose fd has become another buffer's is dropped on the way.
 */
static void rk_mpp_import_cache_identity_kunit(struct kunit *test)
{
	static const struct {
		int fd;
		u32 dev;
		u32 dmabuf;
	} cached[] = {
		{ 7, 0, 1 },
		{ 7, 0, 0 },
		{ 7, 1, 1 },
		{ 8, 0, 1 },
		{ 7, 1, 0 },
	};
	static const struct {
		int fd;
		u32 hw;
		u32 dmabuf;
		u64 group_id;
		int found;
		u32 left;
	} cases[] = {
		{ .fd = 7, .hw = 1, .dmabuf = 0, .found = 4, .left = 0x1a },
		/* Cores in one IOMMU group share a mapping. */
		{ .fd = 7, .hw = 1, .dmabuf = 0, .group_id = 1, .found = 1,
		  .left = 0x1a },
		{ .fd = 7, .hw = 1, .dmabuf = 0, .group_id = 2, .found = 4,
		  .left = 0x1a },
		{ .fd = 7, .hw = 0, .dmabuf = 0, .found = 1, .left = 0x1a },
		{ .fd = 8, .hw = 0, .dmabuf = 1, .found = 3, .left = 0x1a },
		{ .fd = 7, .hw = 0, .dmabuf = 2, .found = -1, .left = 0x08 },
	};
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, NULL);
	struct rk_mpp_import *imports;
	struct rk_mpp_import *found;
	struct rk_mpp_dma_group group = {};
	struct rk_mpp_hw *hws[2];
	struct dma_buf *dmabufs;
	struct device *devs;
	u32 i, j;

	imports = kunit_kcalloc(test, ARRAY_SIZE(cached), sizeof(*imports),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, imports);
	dmabufs = kunit_kcalloc(test, 3, sizeof(*dmabufs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmabufs);
	devs = kunit_kcalloc(test, ARRAY_SIZE(hws), sizeof(*devs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, devs);
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_mpp_kunit_alloc_hw(test, false);
		hws[i]->dev = &devs[i];
	}
	for (i = 0; i < ARRAY_SIZE(cached); i++) {
		imports[i].fd = cached[i].fd;
		imports[i].dev = &devs[cached[i].dev];
		imports[i].dmabuf = &dmabufs[cached[i].dmabuf];
		/* One for the session, and one that keeps it from being freed. */
		refcount_set(&imports[i].refs, 2);
		list_add_tail(&imports[i].link, &session->imports);
	}
	imports[1].dma_group_id = 1;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct rk_mpp_import *expected = NULL;

		if (cases[i].found >= 0)
			expected = &imports[cases[i].found];
		group.id = cases[i].group_id;
		hws[1]->iommu.group = group.id ? &group : NULL;
		found = rk_mpp_session_get_import(session, cases[i].fd,
						  hws[cases[i].hw],
						  &dmabufs[cases[i].dmabuf],
						  session->state_seq, NULL);
		KUNIT_EXPECT_PTR_EQ_MSG(test, found, expected, "case %u", i);
		rk_mpp_import_put(found);
		for (j = 0; j < ARRAY_SIZE(cached); j++) {
			bool left = cases[i].left & BIT(j);

			KUNIT_EXPECT_EQ_MSG(test, !list_empty(&imports[j].link),
					    left, "case %u import %u", i, j);
			KUNIT_EXPECT_EQ(test, refcount_read(&imports[j].refs),
					left ? 2 : 1);
		}
	}
	list_del_init(&imports[3].link);
}

static int rk_mpp_kunit_release_fd(struct kunit *test,
				   struct rk_mpp_session *session, u32 fd)
{
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_RELEASE_FD,
		.size = sizeof(fd),
		.data = rk_mpp_kunit_user_payload(test, &fd, sizeof(fd)),
	};

	KUNIT_ASSERT_NOT_NULL(test, req.data);

	return rk_mpp_release_fds(session, &req);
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

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_release_fd(test, &session, 7), 0);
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

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_release_fd(test, &session, 7), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_release_fd(test, &session, 99), -EINVAL);
	KUNIT_EXPECT_FALSE(test, list_empty(&fd1_dev0->link));

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_release_fd(test, &session, 8), 0);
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
