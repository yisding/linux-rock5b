// SPDX-License-Identifier: GPL-2.0-only
/*
 * The /proc files that Rockchip's userspace reads.
 *
 * Locking: none.
 * Does not: grow: anything new belongs in debugfs.
 */

#include "mpp.h"
#include "mpp_procfs.h"
#include "mpp_topology.h"

struct rk_mpp_support_cmd {
	const char *name;
	__u32 cmd;
};

struct rk_mpp_support_device {
	const char *name;
	enum rk_mpp_device_type type;
};

static const struct rk_mpp_support_cmd rk_mpp_support_cmds[] = {
	{ "QUERY_HW_SUPPORT:", MPP_CMD_QUERY_HW_SUPPORT },
	{ "QUERY_HW_ID:", MPP_CMD_QUERY_HW_ID },
	{ "QUERY_CMD_SUPPORT:", MPP_CMD_QUERY_CMD_SUPPORT },
	{ "QUERY_BUTT:", MPP_CMD_QUERY_BUTT },
	{ NULL, 0 },
	{ "INIT_CLIENT_TYPE:", MPP_CMD_INIT_CLIENT_TYPE },
	{ "INIT_DRIVER_DATA:", MPP_CMD_INIT_DRIVER_DATA },
	{ "INIT_TRANS_TABLE:", MPP_CMD_INIT_TRANS_TABLE },
	{ "INIT_BUTT:", MPP_CMD_INIT_BUTT },
	{ NULL, 0 },
	{ "SET_REG_WRITE:", MPP_CMD_SET_REG_WRITE },
	{ "SET_REG_READ:", MPP_CMD_SET_REG_READ },
	{ "SET_REG_ADDR_OFFSET:", MPP_CMD_SET_REG_ADDR_OFFSET },
	{ "SET_RCB_INFO:", MPP_CMD_SET_RCB_INFO },
	{ "SET_SESSION_FD:", MPP_CMD_SET_SESSION_FD },
	{ "SEND_BUTT:", MPP_CMD_SEND_BUTT },
	{ NULL, 0 },
	{ "POLL_HW_FINISH:", MPP_CMD_POLL_HW_FINISH },
	{ "POLL_HW_IRQ:", MPP_CMD_POLL_HW_IRQ },
	{ "POLL_BUTT:", MPP_CMD_POLL_BUTT },
	{ NULL, 0 },
	{ "RESET_SESSION:", MPP_CMD_RESET_SESSION },
	{ "TRANS_FD_TO_IOVA:", MPP_CMD_TRANS_FD_TO_IOVA },
	{ "RELEASE_FD:", MPP_CMD_RELEASE_FD },
	{ "SEND_CODEC_INFO:", MPP_CMD_SEND_CODEC_INFO },
	{ "SET_ERR_REF_HACK:", MPP_CMD_SET_ERR_REF_HACK },
	{ "CONTROL_BUTT:", MPP_CMD_CONTROL_BUTT },
};

static const struct rk_mpp_support_device rk_mpp_support_devices[] = {
	{ "AV1DEC", RK_MPP_DEVICE_AV1DEC },
	{ "RKVDEC", RK_MPP_DEVICE_RKVDEC },
	{ "RKVENC", RK_MPP_DEVICE_RKVENC },
};

#if IS_ENABLED(CONFIG_PROC_FS)

static int rk_mpp_support_cmd_show(struct seq_file *s, void *unused)
{
	__u32 i;

	seq_puts(s, "------------- SUPPORT CMD -------------\n");
	for (i = 0; i < ARRAY_SIZE(rk_mpp_support_cmds); i++) {
		const struct rk_mpp_support_cmd *cmd = &rk_mpp_support_cmds[i];

		if (!cmd->name)
			seq_puts(s, "----\n");
		else
			seq_printf(s, "%-22s0x%08x\n", cmd->name, cmd->cmd);
	}

	return 0;
}

static int rk_mpp_support_device_show(struct seq_file *s, void *unused)
{
	struct rk_mpp_service *srv = s->private;
	u32 support = rk_mpp_get_hw_support(srv);
	u32 i;

	seq_puts(s, "---- SUPPORT DEVICES ----\n");
	for (i = 0; i < ARRAY_SIZE(rk_mpp_support_devices); i++) {
		const struct rk_mpp_support_device *device =
			&rk_mpp_support_devices[i];
		u32 hw_id;

		if (!(support & BIT(device->type)))
			continue;
		hw_id = rk_mpp_get_hw_id(srv, device->type);
		seq_printf(s, "DEVICE[%2u]:%-10s", device->type,
			   device->name);
		if (hw_id)
			seq_printf(s, "HW_ID:0x%08x", hw_id);
		seq_putc(s, '\n');
	}

	return 0;
}

int rk_mpp_create_procfs(struct rk_mpp_service *srv)
{
	srv->procfs_root = proc_mkdir("mpp_service", NULL);
	if (IS_ERR_OR_NULL(srv->procfs_root)) {
		int ret = srv->procfs_root ? PTR_ERR(srv->procfs_root) : -ENOMEM;

		srv->procfs_root = NULL;
		return ret;
	}

	if (!proc_create_single("supports-cmd", 0444, srv->procfs_root,
				rk_mpp_support_cmd_show) ||
	    !proc_create_single("support_cmd", 0444, srv->procfs_root,
				rk_mpp_support_cmd_show) ||
	    !proc_create_single_data("supports-device", 0444,
				     srv->procfs_root,
				     rk_mpp_support_device_show, srv)) {
		proc_remove(srv->procfs_root);
		srv->procfs_root = NULL;
		return -ENOMEM;
	}

	return 0;
}

void rk_mpp_remove_procfs(struct rk_mpp_service *srv)
{
	proc_remove(srv->procfs_root);
	srv->procfs_root = NULL;
}

#else

int rk_mpp_create_procfs(struct rk_mpp_service *srv)
{
	return 0;
}

void rk_mpp_remove_procfs(struct rk_mpp_service *srv)
{
}

#endif
