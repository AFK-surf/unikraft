/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Public configuration and entry point for the shared storage acceptance core.
 */

#ifndef L4H_STORAGE_CORE_H
#define L4H_STORAGE_CORE_H

#include <stdint.h>
#include "storage_blk.h"

enum storage_run_mode {
	STORAGE_MODE_RW = 0,
	STORAGE_MODE_VERIFY_RO = 1,
};

struct storage_run_cfg {
	enum storage_run_mode mode;
	uint64_t start_epoch;
	uint32_t rounds;
	uint32_t queue_depth;
};

int storage_run_acceptance(const struct storage_blk_ops *ops,
			   void *ctx,
			   const struct storage_blk_info *info,
			   const struct storage_run_cfg *cfg);

#endif /* L4H_STORAGE_CORE_H */
