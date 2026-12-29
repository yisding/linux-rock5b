/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_IMPORT_H__
#define __MPP_IMPORT_H__

#include "mpp.h"

/**
 * struct rk_mpp_import - a dma-buf that is mapped for a core's IOMMU group
 * @link: in the session's list of imports
 * @srv: the service
 * @fd: the number that userspace names the buffer by.  It can come to mean
 *	another buffer, so @dmabuf decides.
 * @dev: the device the mapping was made with
 * @dma_group_id: the group @iova is valid in, 0 without one
 * @dmabuf: the buffer
 * @attach: our attachment
 * @sgt: the mapping
 * @iova: its first address
 * @refs: the session holds one, and so does every register with the address
 */
struct rk_mpp_import {
	struct list_head link;
	struct rk_mpp_service *srv;
	int fd;
	struct device *dev;
	u64 dma_group_id;
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	dma_addr_t iova;
	refcount_t refs;
};

struct device *
rk_mpp_session_get_explicit_map_dev(struct rk_mpp_session *session);
void rk_mpp_import_put(struct rk_mpp_import *import);
void rk_mpp_session_release_imports(struct rk_mpp_session *session);
int rk_mpp_dma_u32_span(dma_addr_t addr, size_t size);
int rk_mpp_import_iova_at_offset(const struct rk_mpp_import *import,
				 u32 offset, dma_addr_t *iova);
int rk_mpp_job_iova_at_offset(const struct rk_mpp_job *job, u32 index,
			      const struct rk_mpp_import *import,
			      u32 offset, dma_addr_t *iova);
struct rk_mpp_import *
rk_mpp_find_iova_import_locked(struct rk_mpp_session *session,
			       const struct rk_mpp_hw *hw, u32 iova);
struct rk_mpp_import *rk_mpp_import_fd(struct rk_mpp_session *session,
				       int fd, struct rk_mpp_hw *map_hw,
				       u64 state_seq);
int rk_mpp_trans_fd_to_iova(struct rk_mpp_session *session,
			    const struct rk_mpp_request *req);
int rk_mpp_release_fds(struct rk_mpp_session *session,
		       const struct rk_mpp_request *req);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_import_list_put(struct list_head *imports);
struct rk_mpp_import *
rk_mpp_find_import_locked(struct rk_mpp_session *session, int fd,
			  const struct rk_mpp_hw *hw, struct dma_buf *dmabuf);
void
rk_mpp_collect_stale_imports_locked(struct rk_mpp_session *session, int fd,
				    struct dma_buf *dmabuf,
				    struct list_head *stale_imports);
int rk_mpp_dma_contiguous_span(struct sg_table *sgt,
			       size_t required_size,
			       dma_addr_t *base);
int rk_mpp_release_fd_locked(struct rk_mpp_session *session, int fd);
int rk_mpp_fd_array_count(const struct rk_mpp_request *req, u32 *count);
#endif

#endif /* __MPP_IMPORT_H__ */
