// SPDX-License-Identifier: BSD-2-Clause
/*
 * Generic WorldGuard checker setup
 *
 * Copyright (c) 2026 RISCstar Solutions Corporation.
 *
 * Author: Raymond Mao <raymond.mao@riscstar.com>
 */

#include <wgchecker.h>
#include <worldguard.h>

int worldguard_setup(const void *fdt)
{
	if (!fdt)
		return 0;

	return wgchecker_init((void *)fdt);
}

bool worldguard_is_enabled(void)
{
	return wgchecker_checker_count() != 0;
}
