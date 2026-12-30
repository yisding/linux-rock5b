// SPDX-License-Identifier: GPL-2.0-only
/*
 * dma-buf imports: file descriptor to device address, cached per session.
 *
 * Locking: session->lock protects the cache; explicit_map_lock the explicit mappings.
 * Does not: know which registers carry addresses.  rk_mpp_job_iova_at_offset()
 * knows the one that may point just behind its buffer.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_import.h"
#include "mpp_job.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_session.h"
#include "mpp_topology.h"

struct device *
rk_mpp_session_get_explicit_map_dev(struct rk_mpp_session *session)
{
	struct device *dev;

	mutex_lock(&session->lock);
	dev = get_device(session->explicit_map_dev);
	mutex_unlock(&session->lock);

	return dev;
}

/* Undoes as much of rk_mpp_import_map() as was done. */
static void rk_mpp_import_release(struct rk_mpp_import *import)
{
	if (!import)
		return;
	if (import->sgt)
		dma_buf_unmap_attachment_unlocked(import->attach, import->sgt,
						  DMA_BIDIRECTIONAL);
	if (import->attach)
		dma_buf_detach(import->dmabuf, import->attach);
	if (import->dmabuf)
		dma_buf_put(import->dmabuf);
	if (import->dev)
		put_device(import->dev);
	if (import->srv)
		atomic_dec(&import->srv->counters.import_count);
	kfree(import);
}

DEFINE_FREE(rk_mpp_import, struct rk_mpp_import *, rk_mpp_import_release(_T))

void rk_mpp_import_put(struct rk_mpp_import *import)
{
	if (import && refcount_dec_and_test(&import->refs))
		rk_mpp_import_release(import);
}

static void rk_mpp_import_list_put(struct list_head *imports)
{
	struct rk_mpp_import *import, *tmp;

	list_for_each_entry_safe(import, tmp, imports, link) {
		list_del_init(&import->link);
		rk_mpp_import_put(import);
	}
}

void rk_mpp_session_release_imports(struct rk_mpp_session *session)
{
	struct device *map_dev;
	LIST_HEAD(release_list);

	mutex_lock(&session->explicit_map_lock);
	mutex_lock(&session->lock);
	list_splice_init(&session->imports, &release_list);
	map_dev = session->explicit_map_dev;
	session->explicit_map_dev = NULL;
	mutex_unlock(&session->lock);

	rk_mpp_import_list_put(&release_list);
	put_device(map_dev);
	mutex_unlock(&session->explicit_map_lock);
}

/*
 * Does @import's IOVA name the same memory on @hw?
 *
 * Cores in one IOMMU group must share the mapping too, not only be able to.
 * Two decoder cores working on consecutive frames of one stream keep the
 * second from reading reference rows the first has not written yet, and the
 * hardware pairs the two by the reference's address.  Mapped once per core, the
 * frame would be written at one IOVA and read at another, the pair would never
 * match, and the reader would run ahead of the writer.
 *
 * An import can outlive the core that mapped it, so it remembers the group by a
 * number.  A pointer could match a new group that took the old one's place.
 */
static bool rk_mpp_import_visible_to(const struct rk_mpp_import *import,
				     const struct rk_mpp_hw *hw)
{
	if (import->dev == hw->dev)
		return true;

	return hw->iommu.group && import->dma_group_id == hw->iommu.group->id;
}

static struct rk_mpp_import *
rk_mpp_find_import_locked(struct rk_mpp_session *session, int fd,
			  const struct rk_mpp_hw *hw, struct dma_buf *dmabuf)
{
	struct rk_mpp_import *import;

	lockdep_assert_held(&session->lock);
	list_for_each_entry(import, &session->imports, link) {
		if (import->fd == fd && import->dmabuf == dmabuf &&
		    rk_mpp_import_visible_to(import, hw))
			return import;
	}

	return NULL;
}

static void
rk_mpp_collect_stale_imports_locked(struct rk_mpp_session *session, int fd,
				    struct dma_buf *dmabuf,
				    struct list_head *stale_imports)
{
	struct rk_mpp_import *import, *tmp;

	lockdep_assert_held(&session->lock);
	list_for_each_entry_safe(import, tmp, &session->imports, link) {
		if (import->fd == fd && import->dmabuf != dmabuf)
			list_move_tail(&import->link, stale_imports);
	}
}

int rk_mpp_dma_u32_span(dma_addr_t addr, size_t size)
{
	if (!size)
		return -EINVAL;
	if (addr > U32_MAX || size - 1 > U32_MAX - addr)
		return -EOVERFLOW;

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_dma_contiguous_span(struct sg_table *sgt,
						size_t required_size,
						dma_addr_t *base)
{
	struct scatterlist *sg;
	dma_addr_t first = 0;
	dma_addr_t next = 0;
	size_t mapped = 0;
	unsigned int i;
	bool seen = false;

	if (!sgt || !sgt->sgl || !sgt->nents || !required_size || !base)
		return -EINVAL;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t addr = sg_dma_address(sg);
		size_t len = sg_dma_len(sg);
		int ret;

		ret = rk_mpp_dma_u32_span(addr, len);
		if (ret)
			return ret;
		if (!seen) {
			first = addr;
			next = addr;
			seen = true;
		}
		if (addr != next)
			return -ERANGE;
		if (check_add_overflow(mapped, len, &mapped))
			return -EOVERFLOW;
		next = addr + len;
	}

	if (!seen || mapped < required_size)
		return -ERANGE;

	*base = first;
	return 0;
}

static int rk_mpp_import_add_offset(const struct rk_mpp_import *import,
				    u32 offset, dma_addr_t *iova)
{
	if (check_add_overflow(import->iova, (dma_addr_t)offset, iova) ||
	    upper_32_bits(*iova))
		return -EOVERFLOW;

	return 0;
}

int rk_mpp_import_iova_at_offset(const struct rk_mpp_import *import,
				 u32 offset, dma_addr_t *iova)
{
	/* Only the core's row buffers are bound without one. */
	if (!import)
		return -EINVAL;
	if (offset >= import->dmabuf->size)
		return -ERANGE;

	return rk_mpp_import_add_offset(import, offset, iova);
}

int rk_mpp_job_iova_at_offset(const struct rk_mpp_job *job, u32 index,
			      const struct rk_mpp_import *import,
			      u32 offset, dma_addr_t *iova)
{
	/*
	 * Only VEPU580's bitstream-top register is an end-exclusive limit.
	 * libmpp through 1.0.11 programmed base + size there; broadening this
	 * compatibility exception to ordinary address registers admitted a
	 * one-past pointer that those engines can dereference directly.
	 */
	if (job->client_type == RK_MPP_DEVICE_RKVENC &&
	    index == RK_MPP_RKVENC_BS_TOP_WORD &&
	    import && offset == import->dmabuf->size)
		return rk_mpp_import_add_offset(import, offset, iova);

	return rk_mpp_import_iova_at_offset(import, offset, iova);
}

struct rk_mpp_import *
rk_mpp_find_iova_import_locked(struct rk_mpp_session *session,
			       const struct rk_mpp_hw *hw, u32 iova)
{
	struct rk_mpp_import *import;

	lockdep_assert_held(&session->lock);
	list_for_each_entry(import, &session->imports, link) {
		dma_addr_t offset;

		if (!rk_mpp_import_visible_to(import, hw) || !import->dmabuf ||
		    (dma_addr_t)iova < import->iova)
			continue;

		offset = (dma_addr_t)iova - import->iova;
		if (offset < import->dmabuf->size)
			return import;
	}

	return NULL;
}

/* Map @dmabuf for @hw.  Takes over the reference to @dmabuf, also on failure. */
static struct rk_mpp_import *rk_mpp_import_map(struct dma_buf *dmabuf, int fd,
					       const struct rk_mpp_hw *hw)
{
	struct rk_mpp_import *import __free(rk_mpp_import) =
		kzalloc(sizeof(*import), GFP_KERNEL);
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	int ret;

	if (!import) {
		dma_buf_put(dmabuf);
		return ERR_PTR(-ENOMEM);
	}
	import->fd = fd;
	import->dmabuf = dmabuf;
	import->dev = get_device(hw->dev);
	import->dma_group_id = hw->iommu.group ? hw->iommu.group->id : 0;
	INIT_LIST_HEAD(&import->link);

	attach = dma_buf_attach(dmabuf, import->dev);
	if (IS_ERR(attach))
		return ERR_CAST(attach);
	import->attach = attach;

	sgt = dma_buf_map_attachment_unlocked(attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt))
		return ERR_CAST(sgt);
	import->sgt = sgt;

	ret = rk_mpp_dma_contiguous_span(sgt, dmabuf->size, &import->iova);
	if (ret) {
		dev_err_ratelimited(import->dev,
				    "reject dma-buf fd %d DMA span: %d (nents %u size %zu)\n",
				    fd, ret, sgt->nents, dmabuf->size);
		return ERR_PTR(ret);
	}

	return no_free_ptr(import);
}

/*
 * Get the session's import of @dmabuf for @hw.  If there is none, add @new,
 * or return NULL without one.  Userspace has closed @fd and used the number
 * again if another buffer goes by it, so that import is dropped.
 */
VISIBLE_IF_KUNIT struct rk_mpp_import *
rk_mpp_session_get_import(struct rk_mpp_session *session, int fd,
			  const struct rk_mpp_hw *hw, struct dma_buf *dmabuf,
			  u64 state_seq, struct rk_mpp_import *new)
{
	struct rk_mpp_import *import;
	LIST_HEAD(stale_imports);

	mutex_lock(&session->lock);
	if (session->state_seq != state_seq) {
		mutex_unlock(&session->lock);
		return ERR_PTR(-ECANCELED);
	}
	import = rk_mpp_find_import_locked(session, fd, hw, dmabuf);
	if (import) {
		refcount_inc(&import->refs);
	} else if (new) {
		import = new;
		import->srv = session->srv;
		atomic_inc(&import->srv->counters.import_count);
		/* One for the session and one for the caller. */
		refcount_set(&import->refs, 2);
		list_add_tail(&import->link, &session->imports);
	}
	rk_mpp_collect_stale_imports_locked(session, fd, dmabuf,
					    &stale_imports);
	mutex_unlock(&session->lock);
	rk_mpp_import_list_put(&stale_imports);

	return import;
}

/* Map @fd for @map_hw, or reuse a mapping made for a core in its IOMMU group. */
struct rk_mpp_import *rk_mpp_import_fd(struct rk_mpp_session *session,
				       int fd, struct rk_mpp_hw *map_hw,
				       u64 state_seq)
{
	struct rk_mpp_import *import;
	struct rk_mpp_import *new;
	struct dma_buf *dmabuf;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return ERR_CAST(dmabuf);

	import = rk_mpp_session_get_import(session, fd, map_hw, dmabuf,
					   state_seq, NULL);
	if (import) {
		dma_buf_put(dmabuf);
		return import;
	}

	new = rk_mpp_import_map(dmabuf, fd, map_hw);
	if (IS_ERR(new))
		return new;

	/* Mapping took a while: look again before adding it. */
	import = rk_mpp_session_get_import(session, fd, map_hw, dmabuf,
					   state_seq, new);
	if (import != new)
		rk_mpp_import_release(new);

	return import;
}

static int rk_mpp_release_fd_locked(struct rk_mpp_session *session, int fd)
{
	struct rk_mpp_import *import, *tmp;
	struct device *map_dev = NULL;
	LIST_HEAD(release_list);
	bool found = false;

	lockdep_assert_held(&session->explicit_map_lock);
	mutex_lock(&session->lock);
	list_for_each_entry_safe(import, tmp, &session->imports, link) {
		if (import->fd != fd)
			continue;
		list_move_tail(&import->link, &release_list);
		found = true;
	}
	if (found && list_empty(&session->imports)) {
		map_dev = session->explicit_map_dev;
		session->explicit_map_dev = NULL;
	}
	mutex_unlock(&session->lock);

	if (!found)
		return -EINVAL;

	rk_mpp_import_list_put(&release_list);
	put_device(map_dev);

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_fd_array_count(const struct rk_mpp_request *req, u32 *count)
{
	if (!req->size || req->size > RK_MPP_MAX_REG_TRANS_NUM * sizeof(u32) ||
	    req->size % sizeof(u32))
		return -EINVAL;

	*count = req->size / sizeof(u32);

	return 0;
}

static int rk_mpp_copy_fds(const struct rk_mpp_request *req, u32 *fds, u32 *count)
{
	int ret = rk_mpp_fd_array_count(req, count);

	if (ret)
		return ret;

	return copy_from_user(fds, req->data, req->size) ? -EINVAL : 0;
}

/* Replace each file descriptor in @data by the address of its buffer on @hw. */
static int rk_mpp_session_map_fds(struct rk_mpp_session *session,
				  struct rk_mpp_hw *hw, u64 state_seq,
				  u32 *data, u32 count)
{
	u32 i;

	for (i = 0; i < count; i++) {
		struct rk_mpp_import *import;

		import = rk_mpp_import_fd(session, data[i], hw, state_seq);
		if (IS_ERR(import))
			return PTR_ERR(import) == -ECANCELED ? -ECANCELED :
							       -EINVAL;
		data[i] = lower_32_bits(import->iova);
		/* The session keeps the buffer mapped. */
		rk_mpp_import_put(import);
	}

	return 0;
}

/* From here on, the session needs a core that can use the addresses of @hw. */
static int rk_mpp_session_set_explicit_map_dev(struct rk_mpp_session *session,
					       struct rk_mpp_hw *hw,
					       u64 state_seq)
{
	guard(mutex)(&session->lock);
	if (session->state_seq != state_seq)
		return -ECANCELED;
	if (!session->explicit_map_dev)
		session->explicit_map_dev = get_device(hw->dev);

	return session->explicit_map_dev == hw->dev ? 0 : -ENODEV;
}

/* Usability of the CCU/DMA state must be sampled under hw_lock. */
static int rk_mpp_hw_check_serving(struct rk_mpp_hw *hw)
{
	guard(mutex)(&hw->srv->hw_lock);

	return rk_mpp_hw_serving_locked(hw) ? 0 : -ENODEV;
}

int rk_mpp_trans_fd_to_iova(struct rk_mpp_session *session,
			    const struct rk_mpp_request *req)
{
	u32 data[RK_MPP_MAX_REG_TRANS_NUM];
	struct device *map_dev;
	struct rk_mpp_hw *hw;
	u64 state_seq;
	u32 count;
	int ret;

	guard(mutex)(&session->explicit_map_lock);
	mutex_lock(&session->lock);
	state_seq = session->state_seq;
	mutex_unlock(&session->lock);

	ret = rk_mpp_copy_fds(req, data, &count);
	if (ret)
		return ret;

	map_dev = rk_mpp_session_get_explicit_map_dev(session);
	hw = rk_mpp_hw_get_first(session->srv, session->client_type, map_dev);
	put_device(map_dev);
	if (!hw)
		return -ENODEV;

	ret = rk_mpp_session_map_fds(session, hw, state_seq, data, count);
	if (!ret)
		ret = rk_mpp_hw_check_serving(hw);
	/*
	 * Publish the translated IOVAs with no driver-global lock held.  A
	 * user page fault here is unbounded (uffd-wp, a FUSE-backed mapping, a
	 * swap-in), and srv->hw_lock gates job admission and hardware
	 * completion for every session on the device.  session->
	 * explicit_map_lock is still held, so a racing RELEASE_FD cannot
	 * unmap an IOVA before it is returned.
	 */
	if (!ret && copy_to_user(req->data, data, req->size))
		ret = -EINVAL;
	if (!ret)
		ret = rk_mpp_session_set_explicit_map_dev(session, hw,
							  state_seq);
	rk_mpp_hw_put(hw);

	return ret;
}

int rk_mpp_release_fds(struct rk_mpp_session *session,
		       const struct rk_mpp_request *req)
{
	u32 fds[RK_MPP_MAX_REG_TRANS_NUM];
	u32 count;
	u32 i;
	int ret;

	ret = rk_mpp_copy_fds(req, fds, &count);
	if (ret)
		return ret;

	guard(mutex)(&session->explicit_map_lock);
	for (i = 0; i < count; i++) {
		ret = rk_mpp_release_fd_locked(session, fds[i]);
		if (ret)
			return ret;
	}

	return 0;
}
