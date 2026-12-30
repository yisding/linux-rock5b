/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SKW_FIRMWARE_H__
#define __SKW_FIRMWARE_H__

#include <linux/errno.h>
#include <linux/firmware.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>

typedef int (*skw_firmware_loader)(const struct firmware **fw,
				   const char *name, struct device *dev);

static inline bool skw_firmware_relative_path(const char *path)
{
	const char *end;

	if (*path == '/')
		return false;

	while (*path) {
		end = strchrnul(path, '/');
		if (end - path == 2 && path[0] == '.' && path[1] == '.')
			return false;
		if (!*end)
			break;
		path = end + 1;
	}

	return true;
}

/* armbian-firmware (and linux-firmware style trees) keep the files here */
#define SKW_FIRMWARE_SUBDIR "seekwave"

/* <directory>/<name>, or <name> for an empty directory */
static inline char *skw_firmware_path(const char *directory, const char *name)
{
	if (*directory)
		return kasprintf(GFP_KERNEL, "%s/%s", directory, name);
	return kstrdup(name, GFP_KERNEL);
}

/* <path> with ".<board>" before the extension of its last component */
static inline char *skw_firmware_board_path(const char *path, const char *board)
{
	const char *base, *dot;

	base = strrchr(path, '/');
	base = base ? base + 1 : path;
	dot = strrchr(base, '.');
	if (!dot || dot == base)
		dot = path + strlen(path);

	return kasprintf(GFP_KERNEL, "%.*s.%s%s", (int)(dot - path), path,
			 board, dot);
}

/*
 * Search order, board-specific names first:
 *   <dir>/<name>.<root-compatible>.<extension>, for each dir
 *   <dir>/<name>, for each dir
 * A non-empty directory is the only dir searched. An empty one (the default)
 * searches the firmware root, then SKW_FIRMWARE_SUBDIR, so both the root
 * layout (swt6621s-firmware deb) and seekwave/ (armbian-firmware) work
 * without a module parameter.
 * The board-specific lookups and all but the last generic one never invoke
 * the userspace fallback; the caller's loader is used for the last one.
 */
static inline int skw_firmware_request(const struct firmware **fw,
		const char *name, struct device *dev, const char *directory,
		skw_firmware_loader load)
{
	const char *dirs[2];
	struct device_node *root;
	const char *board = NULL;
	char *path, *board_path;
	int ndirs, i, ret = -ENOENT;

	*fw = NULL;
	if (!name || !*name || !skw_firmware_relative_path(name) ||
	    (directory && !skw_firmware_relative_path(directory)))
		return -EINVAL;

	if (directory && *directory) {
		dirs[0] = directory;
		ndirs = 1;
	} else {
		dirs[0] = "";
		dirs[1] = SKW_FIRMWARE_SUBDIR;
		ndirs = 2;
	}

	root = of_find_node_by_path("/");
	if (root && (of_property_read_string(root, "compatible", &board) ||
		     !*board || strchr(board, '/') || !strcmp(board, ".") ||
		     !strcmp(board, "..")))
		board = NULL;

	for (i = 0; board && i < ndirs; i++) {
		path = skw_firmware_path(dirs[i], name);
		board_path = path ? skw_firmware_board_path(path, board) : NULL;
		kfree(path);
		if (!board_path) {
			ret = -ENOMEM;
			goto out;
		}

		ret = request_firmware_direct(fw, board_path, dev);
		if (!ret)
			pr_info("skw firmware: loaded %s\n", board_path);
		kfree(board_path);
		if (ret != -ENOENT)
			goto out;
	}

	for (i = 0; i < ndirs; i++) {
		path = skw_firmware_path(dirs[i], name);
		if (!path) {
			ret = -ENOMEM;
			goto out;
		}

		ret = (i == ndirs - 1 ? load : request_firmware_direct)(fw, path, dev);
		if (!ret)
			pr_info("skw firmware: loaded %s\n", path);
		kfree(path);
		if (ret != -ENOENT)
			goto out;
	}
out:
	of_node_put(root);
	return ret;
}

#endif /* __SKW_FIRMWARE_H__ */
