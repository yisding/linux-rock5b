/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RESET_H__
#define __MPP_RESET_H__

/*
 * Part of mpp.h: struct rk_mpp_hw and struct rk_mpp_service contain structures
 * from here by value.
 */
#ifndef __MPP_H__
#error "include mpp.h instead"
#endif

#define RK_MPP_MAX_RESET_DOMAINS	4

struct rk_mpp_cluster_reset_request;

enum rk_mpp_reset_domain_state {
	RK_MPP_RESET_DOMAIN_IDLE,
	RK_MPP_RESET_DOMAIN_POWER_DEASSERT,
	RK_MPP_RESET_DOMAIN_RESETTING,
	RK_MPP_RESET_DOMAIN_FAILED,
};

enum rk_mpp_reset_effect {
	RK_MPP_RESET_NONE,
	RK_MPP_RESET_TRANSLATIONS_LOST,
	RK_MPP_RESET_TERMINALLY_ISOLATED,
};

struct rk_mpp_reset_backend_ops {
	int (*assert)(struct rk_mpp_reset_domain *domain,
		      struct rk_mpp_hw *hw);
	int (*deassert)(struct rk_mpp_reset_domain *domain,
			struct rk_mpp_hw *hw);
};

/*
 * One reset/translation outcome. A zero function return means hardware is
 * quiesced enough for the caller to retire its current job; only reusable
 * permits another activation. Terminal isolation is therefore a successful
 * retirement proof, never a reusable recovery.
 */
struct rk_mpp_cluster_recovery_result {
	enum rk_mpp_reset_effect reset_effect;
	u64 reset_epoch;
	int reset_error;
	int refresh_error;
	int isolation_error;
	u32 dma_group_count;
	u32 dma_group_refresh_count;
	u32 dma_group_isolation_count;
	bool quiesced;
	bool reusable;
};

/*
 * One stable construction object per immutable reset topology identity. The
 * service owns the table and its OF-node references; members join and leave
 * under the domain lock, while slots are never compacted. Single-target reset
 * operations and cluster-validated hard-CCU group pulses own state/epoch here.
 * The reset mutex is the innermost sleepable leaf: no callback, allocation,
 * PM operation, or logging may move under it. The sole nested lock is the
 * hard-IRQ-safe register lease lock, held briefly to revoke register access
 * before the first reset write; no path acquires a reset mutex under it.
 */
struct rk_mpp_reset_domain {
	struct device_node *node;
	const struct rk_mpp_reset_backend_ops *backend_ops;
	void *backend_data;
	struct mutex lock; /* everything below, and each reset pulse */
	struct list_head members;
	struct rk_mpp_hw *reset_domain_responsible;
	enum rk_mpp_reset_domain_state reset_domain_state;
	u64 reset_domain_epoch;
	u32 reset_domain_member_count;
};

int
rk_mpp_reset_domain_begin(struct rk_mpp_hw *hw,
			  enum rk_mpp_reset_domain_state operation,
			  const struct rk_mpp_cluster_reset_request *request);
void rk_mpp_reset_domain_finish(struct rk_mpp_hw *hw, int error);
int rk_mpp_reset_domain_assert(struct rk_mpp_hw *hw);
int rk_mpp_reset_domain_deassert(struct rk_mpp_hw *hw);
int rk_mpp_reset_domain_power_deassert(struct rk_mpp_hw *hw);
int rk_mpp_hw_init_reset_domain(struct rk_mpp_hw *hw);
void rk_mpp_reset_domains_destroy(struct rk_mpp_service *srv);
void
rk_mpp_recovery_result_init(struct rk_mpp_cluster_recovery_result *result);
void
rk_mpp_recovery_result_terminal(struct rk_mpp_cluster_recovery_result *result);
int
rk_mpp_hw_stop_and_recover(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			   struct rk_mpp_cluster_recovery_result *result);
int
rk_mpp_hw_recover_iommu_fault(struct rk_mpp_hw *hw,
			      struct rk_mpp_cluster_recovery_result *result);

#if IS_ENABLED(CONFIG_KUNIT)
void
rk_mpp_reset_domain_init(struct rk_mpp_reset_domain *domain,
			 struct device_node *node);
struct rk_mpp_reset_domain *
rk_mpp_reset_domain_get_locked(struct rk_mpp_service *srv,
			       struct device_node *node, bool *added);
int
rk_mpp_reset_domain_register_member(struct rk_mpp_reset_domain *domain,
				    struct rk_mpp_hw *hw);
int rk_mpp_reset_domain_unregister_member(struct rk_mpp_hw *hw);
#endif

#endif /* __MPP_RESET_H__ */
