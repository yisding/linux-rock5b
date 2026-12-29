/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_TOPOLOGY_H__
#define __MPP_TOPOLOGY_H__

#include "mpp.h"

bool rk_mpp_hw_is_cluster_coordinator(const struct rk_mpp_hw *hw);
int rk_mpp_cluster_validate_ccu(const struct rk_mpp_cluster *cluster,
				const struct rk_mpp_hw *ccu);
int rk_mpp_cluster_validate_job(const struct rk_mpp_cluster *cluster,
				const struct rk_mpp_job *job);
int rk_mpp_cluster_unregister_member_locked(struct rk_mpp_hw *hw);
int rk_mpp_hw_init_cluster_locked(struct rk_mpp_hw *hw);
bool
rk_mpp_cluster_contains_published_view_locked(struct rk_mpp_service *srv,
					      struct rk_mpp_cluster *cluster);
u32
rk_mpp_cluster_dma_group_count_locked(const struct rk_mpp_cluster *cluster);
void rk_mpp_clusters_destroy(struct rk_mpp_service *srv);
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
void rk_mpp_hw_handle_reset_failure(struct rk_mpp_hw *hw, int error);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_cluster_init(struct rk_mpp_cluster *cluster,
			 struct device_node *node);
struct rk_mpp_cluster *
rk_mpp_cluster_get_locked(struct rk_mpp_service *srv,
			  struct device_node *node, bool *added);
int
rk_mpp_cluster_register_member_locked(struct rk_mpp_cluster *cluster,
				      struct rk_mpp_hw *hw);
#endif

#endif /* __MPP_TOPOLOGY_H__ */
