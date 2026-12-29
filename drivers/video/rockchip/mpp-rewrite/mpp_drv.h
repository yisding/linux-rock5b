/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_DRV_H__
#define __MPP_DRV_H__

#include "mpp.h"

extern struct rk_mpp_service rk_mpp_srv;
extern const struct file_operations rk_mpp_fops;

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_service_state_init(struct rk_mpp_service *srv);
#endif

#endif /* __MPP_DRV_H__ */
