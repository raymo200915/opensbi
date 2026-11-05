/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (c) 2026 RISCstar Solutions Corporation.
 *
 * Author: Raymond Mao <raymond.mao@riscstar.com>
 */

#ifndef __PLATFORM_GENERIC_WORLDGUARD_H__
#define __PLATFORM_GENERIC_WORLDGUARD_H__

#include <sbi/sbi_types.h>

int worldguard_setup(const void *fdt);
bool worldguard_is_enabled(void);

#endif
