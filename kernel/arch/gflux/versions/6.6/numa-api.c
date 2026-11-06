// SPDX-License-Identifier: GPL-2.0
#include <linux/export.h>
#include <linux/mmzone.h>

/* Linux 7.2 moved this storage to mm/numa.c. */
struct pglist_data *node_data[MAX_NUMNODES] __read_mostly;
EXPORT_SYMBOL(node_data);
