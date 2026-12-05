/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared inside the apple_ftl module: the FTL block devices and the MTD mode. */
#ifndef APPLE_FTL_INT_H
#define APPLE_FTL_INT_H

#include <linux/mutex.h>
#include <linux/types.h>

#include "sftl.h"

/* Taken around mount/unmount and MTD attach/detach: one user of the NAND. */
extern struct mutex apple_ftl_lock;
extern const struct sftl_ops apple_ftl_glue_ops;
bool apple_ftl_is_mounted(void);

#ifdef CONFIG_APPLE_PPN_MTD
bool apple_mtd_attached(void);
void apple_mtd_exit(void);
#else
static inline bool apple_mtd_attached(void) { return false; }
static inline void apple_mtd_exit(void) { }
#endif

#endif
