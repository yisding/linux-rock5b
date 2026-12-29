/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_PROCFS_H__
#define __MPP_PROCFS_H__

#include "mpp.h"

#if IS_ENABLED(CONFIG_PROC_FS)
int rk_mpp_create_procfs(struct rk_mpp_service *srv);
void rk_mpp_remove_procfs(struct rk_mpp_service *srv);
#else
static inline int rk_mpp_create_procfs(struct rk_mpp_service *srv)
{
	return 0;
}

static inline void rk_mpp_remove_procfs(struct rk_mpp_service *srv)
{
}
#endif

#endif /* __MPP_PROCFS_H__ */
