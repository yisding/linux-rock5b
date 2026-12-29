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

#define RK_MPP_MAX_CLUSTERS		4

/*
 * Stable construction-time view of one explicit CCU topology. The service
 * owns these slots and their OF-node references; hardware members only borrow
 * the cluster pointer. Topology publication remains under service hw_lock.
 * The existing coordinator ccu_recovery_lock remains the provisional
 * transition lock until all admission and recovery callers migrate together.
 *
 * Reset domains and DMA groups deliberately remain separate owners. The
 * explicit CCU identity currently gives every member one construction-time
 * reset authority; DMA-group and IOMMU-domain relationships remain on the
 * member records, so the cluster does not claim those groupings are identical.
 */
struct rk_mpp_cluster {
	struct device_node *node;
	struct list_head members;
	struct rk_mpp_hw *coordinator;
	struct rk_mpp_reset_domain *reset_domain;
	enum rk_mpp_device_type member_type;
	u32 member_count;
	u32 core_count;
};

/**
 * struct rk_mpp_hw_admit - may this core get work, and who still uses it
 * @link: in srv->hw_list; srv->hw_lock
 * @refs: probe holds one, and every job that selected the core
 * @released: @refs reached zero, remove may go on
 * @online: bound and not going away; written under srv->hw_lock
 * @failed: a reset or an IOMMU restore failed; never cleared
 * @queued: jobs that wait for this core
 * @cluster: the cores with the same coordinator, or NULL
 * @cluster_link: in @cluster->members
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
	struct rk_mpp_cluster *cluster;
	struct list_head cluster_link;
};

bool rk_mpp_hw_is_coordinator(const struct rk_mpp_hw *hw);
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
