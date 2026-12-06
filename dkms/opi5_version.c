// SPDX-License-Identifier: GPL-2.0
/*
 * The package build each module came from: modinfo's opi5_version on disk, and
 * /sys/module/<module>/parameters/opi5_version once loaded. opi5_version.h is
 * generated with the sources.
 */
#include <linux/moduleparam.h>
#include <linux/module.h>
#include <linux/sysfs.h>
#include "opi5_version.h"

MODULE_INFO(opi5_version, OPI5_VERSION);

/* Read-only: a value given at load is ignored rather than failing the load. */
static int opi5_version_set(const char *val, const struct kernel_param *kp)
{
	return 0;
}

static int opi5_version_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%s\n", OPI5_VERSION);
}

static const struct kernel_param_ops opi5_version_ops = {
	.set = opi5_version_set,
	.get = opi5_version_get,
};
module_param_cb(opi5_version, &opi5_version_ops, NULL, 0444);
MODULE_PARM_DESC(opi5_version, "the orangepi5pro-vendor-drivers build");
