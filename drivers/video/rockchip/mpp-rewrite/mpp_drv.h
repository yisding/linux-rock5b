/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_DRV_H__
#define __MPP_DRV_H__

#include "mpp.h"

/*
 * The one service of the module.  Only probe needs this: everything else gets
 * the service from its core, its session or its caller.
 */
struct rk_mpp_service *rk_mpp_service(void);

extern const struct file_operations rk_mpp_fops;

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_service_state_init(struct rk_mpp_service *srv);
#endif

#endif /* __MPP_DRV_H__ */
