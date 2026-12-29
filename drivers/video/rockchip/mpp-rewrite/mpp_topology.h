/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_TOPOLOGY_H__
#define __MPP_TOPOLOGY_H__

/*
 * Part of mpp.h: struct rk_mpp_hw and struct rk_mpp_service contain structures
 * from here by value.
 */
#ifndef __MPP_H__
#error "include mpp.h instead"
#endif

/**
 * struct rk_mpp_hw_admit - may this core get work, and who still uses it
 * @link: in srv->hw_list; srv->hw_lock
 * @refs: probe holds one, and every job that selected the core
 * @released: @refs reached zero, remove may go on
 * @online: bound and not going away; written under srv->hw_lock
 * @failed: a reset or an IOMMU restore failed; never cleared
 * @queued: jobs that wait for this core
 *
 * @online and @failed are read without a lock, by rk_mpp_hw_usable().
 */
struct rk_mpp_hw_admit {
	struct list_head link;
	refcount_t refs;
	struct completion released;
	bool online;
	bool failed;
	atomic_t queued;
};

bool rk_mpp_hw_is_coordinator(const struct rk_mpp_hw *hw);
struct device_node *rk_mpp_hw_ccu_node(const struct rk_mpp_hw *hw);
bool rk_mpp_hw_same_ccu(const struct rk_mpp_hw *a, const struct rk_mpp_hw *b);
bool rk_mpp_hw_depends_on(const struct rk_mpp_hw *core, const struct rk_mpp_hw *hw);
bool rk_mpp_hw_group_ready_locked(struct rk_mpp_hw *hw);
bool rk_mpp_hw_serving_locked(struct rk_mpp_service *srv,
			      struct rk_mpp_hw *hw);
bool
rk_mpp_job_hw_available_locked(struct rk_mpp_service *srv,
			       const struct rk_mpp_job *job);
bool rk_mpp_hw_ccu_online(struct rk_mpp_service *srv,
			  struct rk_mpp_hw *core);
struct rk_mpp_hw *rk_mpp_hw_get_ccu_for_core(struct rk_mpp_service *srv,
					     struct rk_mpp_hw *core);
void rk_mpp_refresh_hw_support_locked(struct rk_mpp_service *srv);
u32 rk_mpp_get_hw_support(struct rk_mpp_service *srv);
void rk_mpp_hw_get(struct rk_mpp_hw *hw);
void rk_mpp_hw_put(struct rk_mpp_hw *hw);
struct rk_mpp_hw *
rk_mpp_hw_get_idlest(struct rk_mpp_service *srv, u32 client_type);
struct rk_mpp_hw *
rk_mpp_hw_get_first(struct rk_mpp_service *srv, u32 client_type,
		    struct device *dev);
u32 rk_mpp_get_hw_id(struct rk_mpp_service *srv, u32 client_type);
int rk_mpp_alloc_core_id_locked(struct rk_mpp_service *srv,
				const struct rk_mpp_hw_match *match,
				int alias_id);
int
rk_mpp_validate_core_mask_locked(struct rk_mpp_service *srv,
				 const struct rk_mpp_hw_match *match,
				 const struct device_node *ccu_node,
				 u32 core_mask);
void rk_mpp_hw_fail(struct rk_mpp_hw *hw, int error);

#endif /* __MPP_TOPOLOGY_H__ */
