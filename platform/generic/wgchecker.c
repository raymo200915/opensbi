// SPDX-License-Identifier: BSD-2-Clause
/*
 * wgchecker model support
 *
 * Copyright (c) 2026 RISCstar Solutions Corporation.
 *
 * Author: Raymond Mao <raymond.mao@riscstar.com>
 */

#include <libfdt.h>
#include <sbi/riscv_encoding.h>
#include <sbi/riscv_io.h>
#include <sbi/sbi_console.h>
#include <sbi/sbi_error.h>
#include <sbi/sbi_hart.h>
#include <sbi/sbi_heap.h>
#include <sbi/sbi_scratch.h>
#include <sbi/sbi_string.h>
#include <wgchecker.h>
#include <sbi_utils/fdt/fdt_helper.h>

struct wgchecker_checker {
	char name[32];
	u64 mmio_base;
	u64 mmio_size;
	u32 slot_count;
	u32 range_count;
	bool qemu_virt_uart;
	bool qemu_virt_dram;
	struct wgchecker_range *ranges;
};

struct wgchecker_platform_ctx {
	u32 checker_count;
	struct wgchecker_checker *checkers;
};

static struct wgchecker_platform_ctx *wgchecker_platform;

static void wgchecker_free_platform_ctx(struct wgchecker_platform_ctx *platform)
{
	u32 i;

	if (!platform)
		return;

	for (i = 0; i < platform->checker_count; i++)
		sbi_free(platform->checkers[i].ranges);

	sbi_free(platform->checkers);
	sbi_free(platform);
}

static void wgchecker_write64(u64 addr, u64 val)
{
#if __riscv_xlen != 32
	writeq(val, (void *)(unsigned long)addr);
#else
	writel((u32)val, (void *)(unsigned long)addr);
	writel((u32)(val >> 32), (void *)(unsigned long)(addr + 4));
#endif
}

static void wgchecker_write32(u64 addr, u32 val)
{
	writel(val, (void *)(unsigned long)addr);
}

static u64 wgchecker_read64(u64 addr)
{
#if __riscv_xlen != 32
	return readq((void *)(unsigned long)addr);
#else
	return (u64)readl((void *)(unsigned long)addr) |
	       ((u64)readl((void *)(unsigned long)(addr + 4)) << 32);
#endif
}

static u32 wgchecker_encode_slot_cfg(u32 policy, u32 a_field)
{
	u32 cfg = a_field & WGCHECKER_SLOT_CFG_A_MASK;

	if (policy & WGCHECKER_CONFIG_ER)
		cfg |= WGCHECKER_SLOT_CFG_ER;
	if (policy & WGCHECKER_CONFIG_EW)
		cfg |= WGCHECKER_SLOT_CFG_EW;
	if (policy & WGCHECKER_CONFIG_IR)
		cfg |= WGCHECKER_SLOT_CFG_IR;
	if (policy & WGCHECKER_CONFIG_IW)
		cfg |= WGCHECKER_SLOT_CFG_IW;
	if (policy & WGCHECKER_CONFIG_L)
		cfg |= WGCHECKER_SLOT_CFG_LOCK;

	return cfg;
}

static u64 wgchecker_slot_addr_encode(u64 addr)
{
	return addr >> 2;
}

static bool wgchecker_range_is_aligned(u64 base, u64 size)
{
	if (!size)
		return false;

	if (base & (WGCHECKER_MIN_ALIGN - 1))
		return false;
	if (size & (WGCHECKER_MIN_ALIGN - 1))
		return false;

	return true;
}

static void wgchecker_sort_ranges(struct wgchecker_checker *checker)
{
	struct wgchecker_range tmp;
	u32 i, j;

	for (i = 1; i < checker->range_count; i++) {
		tmp = checker->ranges[i];
		j = i;
		while (j > 0 && checker->ranges[j - 1].base > tmp.base) {
			checker->ranges[j] = checker->ranges[j - 1];
			j--;
		}
		checker->ranges[j] = tmp;
	}
}

static int wgchecker_compact_ranges(struct wgchecker_checker *checker)
{
	struct wgchecker_range *prev, *cur;
	u64 prev_end, cur_end;
	u32 i, out = 0;

	if (!checker->range_count)
		return 0;

	wgchecker_sort_ranges(checker);

	for (i = 0; i < checker->range_count; i++) {
		cur = &checker->ranges[i];
		cur_end = cur->base + cur->size;
		if (cur_end <= cur->base)
			return SBI_EINVAL;

		if (!out) {
			checker->ranges[out++] = *cur;
			continue;
		}

		prev = &checker->ranges[out - 1];
		prev_end = prev->base + prev->size;
		if (cur->base < prev_end) {
			sbi_printf("[WG] %s: partition %u overlaps at 0x%llx\n",
				   checker->name, cur->id, (unsigned long long)cur->base);
			return SBI_EINVAL;
		}

		if (cur->base == prev_end && cur->perm == prev->perm &&
		    cur->cfg == prev->cfg) {
			prev->size += cur->size;
			continue;
		}

		checker->ranges[out++] = *cur;
	}

	checker->range_count = out;
	return 0;
}

static bool
wgchecker_access_rule_is_full_checker(const struct wgchecker_checker *checker)
{
	return checker->slot_count == 1 && checker->range_count == 1;
}

static int wgchecker_get_slot_count(const struct wgchecker_checker *checker)
{
	return readl((void *)(unsigned long)(checker->mmio_base +
					     WGCHECKER_MMIO_NSLOTS));
}

static bool wgchecker_node_is_compatible(const void *fdt, int nodeoff)
{
	return !fdt_node_check_compatible(fdt, nodeoff, WGCHECKER_COMPAT) ||
	       !fdt_node_check_compatible(fdt, nodeoff, WGCHECKER_QEMU_COMPAT);
}

static bool wgchecker_is_partition_node(const void *fdt, int nodeoff)
{
	const char *name = fdt_get_name(fdt, nodeoff, NULL);

	return name && !sbi_strncmp(name, "partition@", 10);
}

static int wgchecker_parse_partition_region(const void *fdt, int nodeoff,
					     u64 *base, u64 *size)
{
	const fdt32_t *prop;
	int len;

	if (!base || !size)
		return SBI_EINVAL;

	prop = fdt_getprop(fdt, nodeoff, WGCHECKER_PROP_WG_REGION, &len);
	if (!prop)
		return SBI_ENOENT;
	if (len != (int)(4 * sizeof(fdt32_t)))
		return SBI_EINVAL;

	*base = ((u64)fdt32_to_cpu(prop[0]) << 32) | fdt32_to_cpu(prop[1]);
	*size = ((u64)fdt32_to_cpu(prop[2]) << 32) | fdt32_to_cpu(prop[3]);
	return 0;
}

static int wgchecker_parse_partition(const void *fdt, int checker_node,
				      int part_node,
				      struct wgchecker_range *range)
{
	u32 part_id, cfg;
	u64 perm;
	int rc;

	rc = fdt_parse_u32(fdt, part_node, "reg", &part_id);
	if (rc)
		return rc;
	if (part_id == WGCHECKER_PARTITION_UNPROTECTED_ID) {
		sbi_printf("[WG] checker %s uses reserved partition id 0x%x\n",
			   fdt_get_name(fdt, checker_node, NULL), part_id);
		return SBI_EINVAL;
	}
	range->id = part_id;

	rc = wgchecker_parse_partition_region(fdt, part_node, &range->base,
						 &range->size);
	if (rc)
		return rc;

	rc = fdt_parse_u64(fdt, part_node, WGCHECKER_PROP_SLOT_PERMISSIONS,
			   &perm);
	if (rc)
		return rc;
	range->perm = perm;

	rc = fdt_parse_u32(fdt, part_node, WGCHECKER_PROP_SLOT_CONFIG, &cfg);
	if (rc)
		return rc;
	if (cfg & ~WGCHECKER_CONFIG_MASK) {
		sbi_printf("[WG] checker %s invalid config=0x%x\n",
			   fdt_get_name(fdt, checker_node, NULL), cfg);
		return SBI_EINVAL;
	}
	range->cfg = cfg;

	if (!wgchecker_range_is_aligned(range->base, range->size)) {
		sbi_printf("[WG] checker %s unaligned base=0x%llx size=0x%llx\n",
			   fdt_get_name(fdt, checker_node, NULL),
			   (unsigned long long)range->base,
			   (unsigned long long)range->size);
		return SBI_EINVAL;
	}

	return 0;
}

static int wgchecker_validate_cell_property(const void *fdt, int nodeoff,
					    const char *property, u32 expected)
{
	const fdt32_t *val;
	int len;

	val = fdt_getprop(fdt, nodeoff, property, &len);
	if (!val || len != (int)sizeof(*val)) {
		sbi_printf("[WG] checker %s missing or malformed %s\n",
			   fdt_get_name(fdt, nodeoff, NULL), property);
		return SBI_EINVAL;
	}

	if (fdt32_to_cpu(val[0]) != expected) {
		sbi_printf("[WG] checker %s invalid %s=%u\n",
			   fdt_get_name(fdt, nodeoff, NULL), property,
			   fdt32_to_cpu(val[0]));
		return SBI_EINVAL;
	}

	return 0;
}

static int wgchecker_parse_checker(void *fdt, int checker_node,
				    struct wgchecker_checker *checker)
{
	u64 base = 0, size = 0;
	u32 nranges = 0;
	int part_node, rc;
	u32 i;

	rc = wgchecker_validate_cell_property(fdt, checker_node,
					     "#address-cells",
					     WGCHECKER_ADDRESS_CELLS);
	if (rc)
		return rc;

	rc = wgchecker_validate_cell_property(fdt, checker_node,
					     "#size-cells",
					     WGCHECKER_SIZE_CELLS);
	if (rc)
		return rc;

	rc = wgchecker_validate_cell_property(fdt, checker_node,
					     "#access-controller-cells",
					     WGCHECKER_ACCESS_CONTROLLER_CELLS);
	if (rc)
		return rc;

	rc = fdt_get_node_addr_size(fdt, checker_node, 0, &base, &size);
	if (rc)
		return rc;
	if (size < WGCHECKER_MMIO_SLOT_BASE)
		return SBI_EINVAL;

	checker->mmio_base = base;
	checker->mmio_size = size;
	checker->qemu_virt_uart =
		!fdt_node_check_compatible(fdt, 0, "riscv-virtio") &&
		!fdt_node_check_compatible(fdt, checker_node, WGCHECKER_QEMU_COMPAT) &&
		checker_node == fdt_path_offset(fdt, "/soc/wgchecker@6002000");
	checker->qemu_virt_dram =
		!fdt_node_check_compatible(fdt, 0, "riscv-virtio") &&
		!fdt_node_check_compatible(fdt, checker_node, WGCHECKER_QEMU_COMPAT) &&
		checker_node == fdt_path_offset(fdt, "/soc/wgchecker@6000000");
	checker->slot_count = wgchecker_get_slot_count(checker);
	if (!checker->slot_count || size < WGCHECKER_MMIO_SLOT_BASE ||
	    (u64)checker->slot_count + 1 >
		(size - WGCHECKER_MMIO_SLOT_BASE) / WGCHECKER_MMIO_SLOT_STRIDE) {
		sbi_printf("[WG] checker %s has invalid slot count or MMIO size\n",
			   fdt_get_name(fdt, checker_node, NULL));
		return SBI_EINVAL;
	}
	sbi_snprintf(checker->name, sizeof(checker->name), "%s",
		     fdt_get_name(fdt, checker_node, NULL));

	fdt_for_each_subnode(part_node, fdt, checker_node) {
		if (!fdt_node_is_enabled(fdt, part_node) ||
		    !wgchecker_is_partition_node(fdt, part_node))
			continue;
		nranges++;
	}

	if (!nranges)
		return 0;

	checker->ranges = sbi_calloc(sizeof(*checker->ranges), nranges);
	if (!checker->ranges)
		return SBI_ENOMEM;

	checker->range_count = 0;
	fdt_for_each_subnode(part_node, fdt, checker_node) {
		if (!fdt_node_is_enabled(fdt, part_node) ||
		    !wgchecker_is_partition_node(fdt, part_node))
			continue;
		rc = wgchecker_parse_partition(fdt, checker_node, part_node,
						&checker->ranges[checker->range_count]);
		if (rc)
			return rc;
		for (i = 0; i < checker->range_count; i++) {
			if (checker->ranges[i].id ==
			    checker->ranges[checker->range_count].id) {
				sbi_printf("[WG] checker %s duplicate partition id %u\n",
					   checker->name, checker->ranges[i].id);
				return SBI_EINVAL;
			}
		}
		checker->range_count++;
	}

	return wgchecker_compact_ranges(checker);
}

static int wgchecker_program_clear_slots_from(const struct wgchecker_checker *checker,
					       u32 first_slot)
{
	u32 slot;

	if (first_slot >= checker->slot_count)
		return 0;

	for (slot = first_slot; slot < checker->slot_count; slot++) {
		wgchecker_write64(checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
				   slot * WGCHECKER_MMIO_SLOT_STRIDE +
				   WGCHECKER_MMIO_SLOT_ADDR, 0);
		wgchecker_write64(checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
				   slot * WGCHECKER_MMIO_SLOT_STRIDE +
				   WGCHECKER_MMIO_SLOT_PERM, 0);
		wgchecker_write32(checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
				   slot * WGCHECKER_MMIO_SLOT_STRIDE +
				   WGCHECKER_MMIO_SLOT_CFG, 0);
		if (wgchecker_read64(checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
				     slot * WGCHECKER_MMIO_SLOT_STRIDE +
				     WGCHECKER_MMIO_SLOT_PERM) ||
		    readl((void *)(unsigned long)(checker->mmio_base +
			  WGCHECKER_MMIO_SLOT_BASE + slot * WGCHECKER_MMIO_SLOT_STRIDE +
			  WGCHECKER_MMIO_SLOT_CFG)))
			return SBI_EIO;
	}
	return 0;
}

static bool wgchecker_range_is_napot(const struct wgchecker_range *range)
{
	return !(range->size & (range->size - 1)) &&
	       !(range->base & (range->size - 1));
}

static int wgchecker_verify_slot(const struct wgchecker_checker *checker,
				 u32 slot, u64 addr, u64 perm, u32 cfg,
				 bool verify_addr)
{
	u64 reg = checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
		  (u64)slot * WGCHECKER_MMIO_SLOT_STRIDE;

	if ((verify_addr && wgchecker_read64(reg + WGCHECKER_MMIO_SLOT_ADDR) != addr) ||
	    wgchecker_read64(reg + WGCHECKER_MMIO_SLOT_PERM) != perm ||
	    readl((void *)(unsigned long)(reg + WGCHECKER_MMIO_SLOT_CFG)) != cfg)
		return SBI_EIO;
	return 0;
}

static int wgchecker_lock_slot(const struct wgchecker_checker *checker, u32 slot)
{
	u64 reg = checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
		  (u64)slot * WGCHECKER_MMIO_SLOT_STRIDE + WGCHECKER_MMIO_SLOT_CFG;
	u32 cfg = readl((void *)(unsigned long)reg);

	wgchecker_write32(reg, cfg | WGCHECKER_SLOT_CFG_LOCK);
	if (!(readl((void *)(unsigned long)reg) & WGCHECKER_SLOT_CFG_LOCK))
		return SBI_EIO;
	return 0;
}

static int wgchecker_enable_default_errors(const struct wgchecker_checker *checker)
{
	u64 reg = checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
		  WGCHECKER_MMIO_SLOT_CFG;
	u32 cfg = WGCHECKER_SLOT_CFG_ER | WGCHECKER_SLOT_CFG_EW |
		  WGCHECKER_SLOT_CFG_IR | WGCHECKER_SLOT_CFG_IW;

	wgchecker_write32(reg, cfg);
	return readl((void *)(unsigned long)reg) == cfg ? 0 : SBI_EIO;
}

static bool wgchecker_address_is_permitted(const struct wgchecker_checker *checker,
					   u64 address, u64 size, u32 wid)
{
	u32 i;

	if (!size || address + size < address)
		return false;
	for (i = 0; i < checker->range_count; i++) {
		const struct wgchecker_range *range = &checker->ranges[i];

		if (address >= range->base && address + size <= range->base + range->size &&
		    (range->perm & wgchecker_perm_rw(wid)) == wgchecker_perm_rw(wid))
			return true;
	}
	return false;
}

static int wgchecker_validate_boot_access(const struct wgchecker_checker *checker)
{
	struct sbi_scratch *scratch = sbi_scratch_thishart_ptr();
	u32 wid, i;

	if (!checker->range_count)
		return 0;
	if (!sbi_hart_has_extension(scratch, SBI_HART_EXT_SMWID))
		return SBI_ENOTSUPP;
	wid = csr_read(CSR_MWID) & ~MWID_LOCK;
	if (wid >= WGCHECKER_MAX_WIDS)
		return SBI_EINVAL;
	for (i = 0; i < checker->range_count; i++) {
		if ((checker->ranges[i].perm & wgchecker_perm_rw(wid)) !=
		    wgchecker_perm_rw(wid))
			return SBI_EINVAL;
	}
	if (checker->qemu_virt_dram &&
	    (!wgchecker_address_is_permitted(checker, scratch->fw_start,
					     scratch->fw_size, wid) ||
	     !wgchecker_address_is_permitted(checker, (unsigned long)scratch,
					     sizeof(*scratch), wid) ||
	     !wgchecker_address_is_permitted(checker, (unsigned long)fdt_get_address(),
					     fdt_totalsize(fdt_get_address()), wid)))
		return SBI_EINVAL;
	return 0;
}

static void wgchecker_dump(const struct wgchecker_checker *checker)
{
	u64 addr, perm, reg, start, end, lower = 0;
	u32 slot, cfg, used = 0, prev_cfg = 0;

	sbi_printf("wgChecker Base       : 0x%llx\n",
		   (unsigned long long)checker->mmio_base);
	for (slot = 0; slot <= checker->slot_count; slot++) {
		reg = checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
		      (u64)slot * WGCHECKER_MMIO_SLOT_STRIDE;
		addr = wgchecker_read64(reg + WGCHECKER_MMIO_SLOT_ADDR);
		perm = wgchecker_read64(reg + WGCHECKER_MMIO_SLOT_PERM);
		cfg = readl((void *)(unsigned long)(reg + WGCHECKER_MMIO_SLOT_CFG));
		if (slot && (cfg & WGCHECKER_SLOT_CFG_A_MASK))
			used++;
		if (slot > 1 && (cfg & WGCHECKER_SLOT_CFG_A_MASK) ==
		    WGCHECKER_SLOT_CFG_A_TOR &&
		    !(prev_cfg & WGCHECKER_SLOT_CFG_A_MASK))
			used++;
		start = lower;
		end = addr << 2;
		if ((cfg & WGCHECKER_SLOT_CFG_A_MASK) ==
		    WGCHECKER_SLOT_CFG_A_NAPOT) {
			u64 encoded = (addr << 2) | 3;

			start = encoded & (encoded + 1);
			end = (encoded | (encoded + 1)) + 1;
		} else if ((cfg & WGCHECKER_SLOT_CFG_A_MASK) ==
			   WGCHECKER_SLOT_CFG_A_OFF) {
			start = end;
		}
		sbi_printf("wgChecker Slot%02u     : 0x%016llx-0x%016llx perm=0x%llx ", slot,
			   (unsigned long long)start, (unsigned long long)end,
			   (unsigned long long)perm);
		sbi_printf("A=%u ER=%u EW=%u IR=%u IW=%u L=%u\n",
			   cfg & WGCHECKER_SLOT_CFG_A_MASK,
			   !!(cfg & WGCHECKER_SLOT_CFG_ER),
			   !!(cfg & WGCHECKER_SLOT_CFG_EW),
			   !!(cfg & WGCHECKER_SLOT_CFG_IR),
			   !!(cfg & WGCHECKER_SLOT_CFG_IW),
			   !!(cfg & WGCHECKER_SLOT_CFG_LOCK));
		prev_cfg = cfg;
		lower = end;
	}
	sbi_printf("wgChecker Slot Usage : %u (total), %u (used), %u (free)\n",
		   checker->slot_count, used, checker->slot_count - used);
}

int wgchecker_plan_slots(const struct wgchecker_range *ranges, u32 count,
			 u64 initial_boundary, u64 final_boundary, u32 slot_count,
			 struct wgchecker_slot_plan *plan, u32 *next_slot)
{
	u64 prev_end = initial_boundary;
	u32 i, slot = 1;

	if ((!ranges && count) || !slot_count || !plan || !next_slot)
		return SBI_EINVAL;

	for (i = 0; i < count; i++) {
		const struct wgchecker_range *range = &ranges[i];
		bool napot = wgchecker_range_is_napot(range);
		bool fixed_end = i == count - 1 &&
				 range->base + range->size == final_boundary;

		if (fixed_end && slot == slot_count)
			napot = false;

		if (!napot && range->base != prev_end) {
			if (slot >= slot_count)
				return SBI_EINVAL;
			plan[slot++].addr = wgchecker_slot_addr_encode(range->base);
		}
		if (slot > slot_count || (slot == slot_count && (!fixed_end || napot)))
			return SBI_EINVAL;
		if (napot) {
			plan[slot].addr = (range->base >> 2) | ((range->size >> 3) - 1);
			plan[slot].cfg = wgchecker_encode_slot_cfg(range->cfg & ~WGCHECKER_CONFIG_L,
							      WGCHECKER_SLOT_CFG_A_NAPOT);
		} else {
			plan[slot].addr = wgchecker_slot_addr_encode(range->base + range->size);
			plan[slot].cfg = wgchecker_encode_slot_cfg(range->cfg & ~WGCHECKER_CONFIG_L,
							      WGCHECKER_SLOT_CFG_A_TOR);
		}
		plan[slot].perm = range->perm;
		if (range->cfg & WGCHECKER_CONFIG_L) {
			plan[slot].lock = true;
			if (!napot && slot > 1)
				plan[slot - 1].lock = true;
		}
		prev_end = range->base + range->size;
		slot++;
	}
	*next_slot = slot;
	return 0;
}

static bool wgchecker_range_overlaps(const struct wgchecker_range *range,
				     u64 addr, u64 size)
{
	return size && addr + size >= addr && addr < range->base + range->size &&
	       range->base < addr + size;
}

static bool wgchecker_final_ranges_have_boot_memory(const struct wgchecker_checker *checker,
						   u32 count)
{
	struct sbi_scratch *scratch = sbi_scratch_thishart_ptr();
	const void *fdt = fdt_get_address();
	u32 i = checker->range_count > count ? checker->range_count - count : 0;

	for (; i < checker->range_count; i++) {
		const struct wgchecker_range *range = &checker->ranges[i];

		if (wgchecker_range_overlaps(range, scratch->fw_start, scratch->fw_size) ||
		    wgchecker_range_overlaps(range, (unsigned long)scratch, sizeof(*scratch)) ||
		    wgchecker_range_overlaps(range, (unsigned long)fdt, fdt_totalsize(fdt)))
			return true;
	}
	return false;
}

static int wgchecker_program_checker(const struct wgchecker_checker *checker)
{
	struct wgchecker_slot_plan *plan;
	u64 initial_boundary, final_boundary;
	u32 slot, next_slot, i;
	u32 cfg;
	int rc;

	if (!checker->range_count)
		return 0;
	rc = wgchecker_validate_boot_access(checker);
	if (rc) {
		sbi_printf("[WG] checker %s does not preserve M-mode boot access\n",
			   checker->name);
		return rc;
	}
	for (i = 0; i <= checker->slot_count; i++) {
		u64 reg = checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
			  (u64)i * WGCHECKER_MMIO_SLOT_STRIDE + WGCHECKER_MMIO_SLOT_CFG;

		if (readl((void *)(unsigned long)reg) & WGCHECKER_SLOT_CFG_LOCK)
			return SBI_EINVAL;
	}

	wgchecker_write64(checker->mmio_base + WGCHECKER_MMIO_ERRCAUSE, 0);
	wgchecker_write64(checker->mmio_base + WGCHECKER_MMIO_ERRADDR, 0);

	if (wgchecker_access_rule_is_full_checker(checker)) {
		u64 start, end;

		start = wgchecker_read64(checker->mmio_base +
					 WGCHECKER_MMIO_SLOT_BASE +
					 WGCHECKER_MMIO_SLOT_ADDR) << 2;
		end = wgchecker_read64(checker->mmio_base +
				       WGCHECKER_MMIO_SLOT_BASE +
				       checker->slot_count * WGCHECKER_MMIO_SLOT_STRIDE +
				       WGCHECKER_MMIO_SLOT_ADDR) << 2;
		if ((checker->ranges[0].base != start ||
		     checker->ranges[0].base + checker->ranges[0].size != end) &&
		    !(checker->qemu_virt_uart &&
		      checker->ranges[0].base == 0x10000000ULL &&
		      checker->ranges[0].size == 0x1000ULL)) {
			sbi_printf("[WG] checker %s cannot represent single-slot region\n",
				   checker->name);
			return SBI_EINVAL;
		}

		rc = wgchecker_enable_default_errors(checker);
		if (rc)
			return rc;
		wgchecker_write64(checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
				   checker->slot_count * WGCHECKER_MMIO_SLOT_STRIDE +
				   WGCHECKER_MMIO_SLOT_PERM,
				   checker->ranges[0].perm);
		wgchecker_write32(checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
				   checker->slot_count * WGCHECKER_MMIO_SLOT_STRIDE +
				   WGCHECKER_MMIO_SLOT_CFG,
				   wgchecker_encode_slot_cfg(checker->ranges[0].cfg &
							      ~WGCHECKER_CONFIG_L,
							      WGCHECKER_SLOT_CFG_A_TOR));
		cfg = wgchecker_encode_slot_cfg(checker->ranges[0].cfg &
					       ~WGCHECKER_CONFIG_L,
					       WGCHECKER_SLOT_CFG_A_TOR);
		rc = wgchecker_verify_slot(checker, checker->slot_count, 0,
					   checker->ranges[0].perm, cfg, false);
		if (rc)
			return rc;
		if (checker->ranges[0].cfg & WGCHECKER_CONFIG_L)
			return wgchecker_lock_slot(checker, checker->slot_count);
		return 0;
	}

	initial_boundary = wgchecker_read64(checker->mmio_base +
					    WGCHECKER_MMIO_SLOT_BASE +
					    WGCHECKER_MMIO_SLOT_ADDR) << 2;
	final_boundary = wgchecker_read64(checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
					  (u64)checker->slot_count * WGCHECKER_MMIO_SLOT_STRIDE +
					  WGCHECKER_MMIO_SLOT_ADDR) << 2;
	plan = sbi_calloc((size_t)checker->slot_count + 1, sizeof(*plan));
	if (!plan)
		return SBI_ENOMEM;
	rc = wgchecker_plan_slots(checker->ranges, checker->range_count,
				  initial_boundary, final_boundary, checker->slot_count,
				  plan, &next_slot);
	if (rc)
		goto out;
	/* The last mutable slot is also the reset TOR bypass lower bound. */
	if (checker->qemu_virt_dram && next_slot >= checker->slot_count &&
	    wgchecker_final_ranges_have_boot_memory(checker,
					       next_slot > checker->slot_count ? 2 : 1)) {
		sbi_printf("[WG] checker %s cannot safely replace boot bypass\n",
			   checker->name);
		rc = SBI_EINVAL;
		goto out;
	}
	rc = wgchecker_enable_default_errors(checker);
	if (rc)
		goto out;

	for (slot = 1; slot < next_slot; slot++) {
		u64 reg = checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
			  (u64)slot * WGCHECKER_MMIO_SLOT_STRIDE;

		if (slot != checker->slot_count)
			wgchecker_write64(reg + WGCHECKER_MMIO_SLOT_ADDR, plan[slot].addr);
		wgchecker_write64(reg + WGCHECKER_MMIO_SLOT_PERM, plan[slot].perm);
		wgchecker_write32(reg + WGCHECKER_MMIO_SLOT_CFG, plan[slot].cfg);
		rc = wgchecker_verify_slot(checker, slot, plan[slot].addr,
					   plan[slot].perm, plan[slot].cfg, true);
		if (rc)
			goto out;
	}

	/*
	 * Keep the reset-time trusted-WID bypass slot alive until the new
	 * rule set is fully programmed, otherwise the DRAM checker can deny
	 * OpenSBI's own RAM accesses mid-update.
	 */
	rc = wgchecker_program_clear_slots_from(checker, next_slot);
	if (rc)
		goto out;
	if (next_slot <= checker->slot_count) {
		wgchecker_write32(checker->mmio_base + WGCHECKER_MMIO_SLOT_BASE +
			  checker->slot_count * WGCHECKER_MMIO_SLOT_STRIDE +
			  WGCHECKER_MMIO_SLOT_CFG, WGCHECKER_SLOT_CFG_A_OFF);
		if (readl((void *)(unsigned long)(checker->mmio_base +
		 WGCHECKER_MMIO_SLOT_BASE + checker->slot_count *
		 WGCHECKER_MMIO_SLOT_STRIDE + WGCHECKER_MMIO_SLOT_CFG)) !=
	    WGCHECKER_SLOT_CFG_A_OFF) {
			rc = SBI_EIO;
			goto out;
		}
	}

	for (slot = 1; slot < next_slot; slot++) {
		if (!plan[slot].lock)
			continue;
		rc = wgchecker_lock_slot(checker, slot);
		if (rc)
			goto out;
	}
out:
	sbi_free(plan);
	return rc;
}

u32 wgchecker_count_platform_checkers(void *fdt)
{
	int checker_node;
	u32 count = 0;

	if (!fdt)
		return 0;

	for (checker_node = 0; checker_node >= 0;
	     checker_node = fdt_next_node(fdt, checker_node, NULL)) {
		if (!wgchecker_node_is_compatible(fdt, checker_node) ||
		    !fdt_node_is_enabled(fdt, checker_node))
			continue;
		count++;
	}

	return count;
}

int wgchecker_init(void *fdt)
{
	struct wgchecker_platform_ctx *platform;
	int checker_node, rc;
	u32 count, idx = 0;

	wgchecker_cleanup();

	if (!fdt)
		return 0;

	count = wgchecker_count_platform_checkers(fdt);
	if (!count)
		return 0;

	platform = sbi_zalloc(sizeof(*platform));
	if (!platform)
		return SBI_ENOMEM;

	platform->checker_count = count;
	platform->checkers = sbi_calloc(sizeof(*platform->checkers), count);
	if (!platform->checkers) {
		sbi_free(platform);
		return SBI_ENOMEM;
	}

	for (checker_node = 0; checker_node >= 0;
	     checker_node = fdt_next_node(fdt, checker_node, NULL)) {
		if (!wgchecker_node_is_compatible(fdt, checker_node) ||
		    !fdt_node_is_enabled(fdt, checker_node))
			continue;
		rc = wgchecker_parse_checker(fdt, checker_node,
					      &platform->checkers[idx]);
		if (rc) {
			sbi_printf("[WG] failed to parse checker %s err=%d\n",
				   fdt_get_name(fdt, checker_node, NULL), rc);
			wgchecker_free_platform_ctx(platform);
			return rc;
		}

		idx++;
	}

	/* Reject conflicting DT policies before programming or locking any checker. */
	for (idx = 0; idx < count; idx++) {
		rc = wgchecker_program_checker(&platform->checkers[idx]);
		if (rc) {
			sbi_printf("[WG] failed to program checker %s err=%d\n",
				   platform->checkers[idx].name, rc);
			wgchecker_free_platform_ctx(platform);
			return rc;
		}
		wgchecker_dump(&platform->checkers[idx]);
	}

	wgchecker_platform = platform;
	return 0;
}

void wgchecker_cleanup(void)
{
	if (!wgchecker_platform)
		return;

	wgchecker_free_platform_ctx(wgchecker_platform);
	wgchecker_platform = NULL;
}

u32 wgchecker_checker_count(void)
{
	return wgchecker_platform ? wgchecker_platform->checker_count : 0;
}
