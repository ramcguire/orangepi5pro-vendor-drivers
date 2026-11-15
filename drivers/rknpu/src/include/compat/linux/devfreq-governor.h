/* SPDX-License-Identifier: GPL-2.0 */
/*
 * opi5: until 6.19 the devfreq governor API is the kernel-internal
 * drivers/devfreq/governor.h. Built in-tree, use it rather than a copy.
 * From 6.19 include/linux/devfreq-governor.h comes first on the include
 * path and this file is unused.
 */
#include "../../../../../devfreq/governor.h"
