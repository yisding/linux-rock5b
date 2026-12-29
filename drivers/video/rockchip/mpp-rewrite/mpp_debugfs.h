/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_DEBUGFS_H__
#define __MPP_DEBUGFS_H__

#include "mpp.h"

/* Create and remove the directory "rk_mpp_rewrite" in debugfs. */
void rk_mpp_debugfs_init(struct rk_mpp_service *srv);
void rk_mpp_debugfs_exit(struct rk_mpp_service *srv);

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_debug_state_show(struct seq_file *s, void *unused);
#endif

#endif /* __MPP_DEBUGFS_H__ */
