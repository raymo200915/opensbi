// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (c) 2026 RISCstar Solutions Corporation.
 *
 * Author: Raymond Mao <raymond.mao@riscstar.com>
 */
#include <libfdt.h>
#include <sbi/riscv_encoding.h>
#include <sbi/riscv_io.h>
#include <sbi/sbi_console.h>
#include <sbi/sbi_domain.h>
#include <sbi/sbi_error.h>
#include <sbi/sbi_hart.h>
#include <sbi/sbi_hart_protection.h>
#include <sbi/sbi_hart_protection_test.h>
#include <sbi/sbi_scratch.h>
#include <sbi/sbi_trap.h>
#include <sbi/sbi_string.h>
#include <sbi/sbi_unit_test.h>
#include <sbi/sbi_unpriv.h>
#include <sbi_utils/fdt/fdt_helper.h>
#include <wgchecker.h>
#include <worldguard.h>

struct qemu_virt_wg_slot_expect {
	bool check_addr;
	u64 addr;
	u64 perm;
	u32 cfg;
};

struct qemu_virt_wg_checker_expect {
	const char *path;
	u32 slot_count;
	struct qemu_virt_wg_slot_expect *slots;
	struct qemu_virt_wg_slot_expect last_slot;
};

struct qemu_virt_wg_expect {
	u32 wid;
	u64 mlwidlist_mask;
	u64 widlist_mask;
	bool check_slwid;
	u32 slwid;
};

#define QEMU_VIRT_WG_DENIED_STORE_ADDR		0xc0001000UL
#define QEMU_VIRT_WG_FLASH_BASE			0x08000000ULL
#define QEMU_VIRT_WG_FLASH_END			0x09000000ULL
#define QEMU_VIRT_WG_DRAM_BASE_GAP_END		0x20000000ULL
#define QEMU_VIRT_WG_DRAM_OPEN_BASE		0x30000000ULL
#define QEMU_VIRT_WG_DRAM_ENCLAVE_BASE		0x30400000ULL
#define QEMU_VIRT_WG_DRAM_END			0x40000000ULL

#define QEMU_VIRT_WG_PERM_WID0_RW		\
	(WGCHECKER_PERM_R(0) | WGCHECKER_PERM_W(0))
#define QEMU_VIRT_WG_PERM_WID1_RW		\
	(WGCHECKER_PERM_R(1) | WGCHECKER_PERM_W(1))
#define QEMU_VIRT_WG_PERM_WID3_RW		\
	(WGCHECKER_PERM_R(3) | WGCHECKER_PERM_W(3))
#define QEMU_VIRT_WG_PERM_WID01_3_RW		\
	(QEMU_VIRT_WG_PERM_WID0_RW | QEMU_VIRT_WG_PERM_WID1_RW | \
	 QEMU_VIRT_WG_PERM_WID3_RW)
#define QEMU_VIRT_WG_PERM_WID1_3_RW		\
	(QEMU_VIRT_WG_PERM_WID1_RW | QEMU_VIRT_WG_PERM_WID3_RW)
#define QEMU_VIRT_WG_PERM_WID0_3_RW		\
	(QEMU_VIRT_WG_PERM_WID0_RW | QEMU_VIRT_WG_PERM_WID3_RW)
#define QEMU_VIRT_WG_CFG_ERR_RW_TOR		\
	(WGCHECKER_SLOT_CFG_ER | WGCHECKER_SLOT_CFG_EW | \
	 WGCHECKER_SLOT_CFG_A_TOR)
#define QEMU_VIRT_WG_CFG_ERR_IRQ_RW_TOR		\
	(WGCHECKER_SLOT_CFG_ER | WGCHECKER_SLOT_CFG_EW | \
	 WGCHECKER_SLOT_CFG_IR | WGCHECKER_SLOT_CFG_IW | \
	 WGCHECKER_SLOT_CFG_A_TOR)
#define QEMU_VIRT_WG_CFG_ERR_R_TOR		\
	(WGCHECKER_SLOT_CFG_ER | WGCHECKER_SLOT_CFG_A_TOR)
#define QEMU_VIRT_WG_CFG_BYPASS_TOR		WGCHECKER_SLOT_CFG_A_TOR

static u64 qemu_virt_wg_mmio_read64(unsigned long addr)
{
#if __riscv_xlen != 32
	return readq((void *)addr);
#else
	return readl((void *)addr) | ((u64)readl((void *)(addr + 4)) << 32);
#endif
}

static struct qemu_virt_wg_slot_expect qemu_virt_wg_dram_slots[15] = {
	{
		.check_addr = true,
		.addr = 0x27ffffffULL,
		.perm = QEMU_VIRT_WG_PERM_WID01_3_RW,
		.cfg = WGCHECKER_SLOT_CFG_ER | WGCHECKER_SLOT_CFG_EW |
		       WGCHECKER_SLOT_CFG_IR | WGCHECKER_SLOT_CFG_IW |
		       WGCHECKER_SLOT_CFG_A_NAPOT,
	},
	{
		.check_addr = true,
		.addr = 0x301fffffULL,
		.perm = QEMU_VIRT_WG_PERM_WID1_3_RW,
		.cfg = WGCHECKER_SLOT_CFG_ER | WGCHECKER_SLOT_CFG_EW |
		       WGCHECKER_SLOT_CFG_IR | WGCHECKER_SLOT_CFG_IW |
		       WGCHECKER_SLOT_CFG_A_NAPOT,
	},
	{
		.check_addr = true,
		.addr = QEMU_VIRT_WG_DRAM_END,
		.perm = QEMU_VIRT_WG_PERM_WID01_3_RW,
		.cfg = QEMU_VIRT_WG_CFG_ERR_IRQ_RW_TOR,
	},
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
};

static struct qemu_virt_wg_slot_expect qemu_virt_wg_flash_slots[15] = {
	{
		.check_addr = true,
		.addr = 0x08000fffULL,
		.perm = QEMU_VIRT_WG_PERM_WID3_RW,
		.cfg = WGCHECKER_SLOT_CFG_ER | WGCHECKER_SLOT_CFG_EW |
		       WGCHECKER_SLOT_CFG_IR | WGCHECKER_SLOT_CFG_IW |
		       WGCHECKER_SLOT_CFG_A_NAPOT,
	},
	{
		.check_addr = true,
		.addr = 0x080047ffULL,
		.perm = QEMU_VIRT_WG_PERM_WID0_3_RW,
		.cfg = WGCHECKER_SLOT_CFG_ER | WGCHECKER_SLOT_CFG_EW |
		       WGCHECKER_SLOT_CFG_IR | WGCHECKER_SLOT_CFG_IW |
		       WGCHECKER_SLOT_CFG_A_NAPOT,
	},
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
	{ .check_addr = true, .addr = 0, .perm = 0, .cfg = 0 },
};

static const struct qemu_virt_wg_checker_expect qemu_virt_wg_checker_expects[] = {
	{
		.path = "/soc/wgchecker@6000000",
		.slot_count = 16,
		.slots = qemu_virt_wg_dram_slots,
		.last_slot = {
			.perm = QEMU_VIRT_WG_PERM_WID3_RW,
			.cfg = WGCHECKER_SLOT_CFG_A_OFF,
		},
	},
	{
		.path = "/soc/wgchecker@6001000",
		.slot_count = 16,
		.slots = qemu_virt_wg_flash_slots,
		.last_slot = {
			.perm = QEMU_VIRT_WG_PERM_WID3_RW,
			.cfg = WGCHECKER_SLOT_CFG_A_OFF,
		},
	},
	{
		.path = "/soc/wgchecker@6002000",
		.slot_count = 1,
		.slots = NULL,
		.last_slot = {
			.perm = QEMU_VIRT_WG_PERM_WID3_RW,
			.cfg = QEMU_VIRT_WG_CFG_ERR_IRQ_RW_TOR,
		},
	},
};

static const struct qemu_virt_wg_expect qemu_virt_wg_root_expect = {
	.wid = 3,
	.mlwidlist_mask = 0xfULL,
	.widlist_mask = 0,
	.check_slwid = false,
};

static const struct qemu_virt_wg_expect qemu_virt_wg_domain0_expect = {
	.wid = 0,
	.mlwidlist_mask = 0xfULL,
	.widlist_mask = 0xbULL,
	.check_slwid = true,
	.slwid = 0,
};

static const struct qemu_virt_wg_expect qemu_virt_wg_domain1_expect = {
	.wid = 1,
	.mlwidlist_mask = 0xfULL,
	.widlist_mask = 0xaULL,
	.check_slwid = true,
	.slwid = 1,
};

static struct sbi_domain *qemu_virt_wg_find_domain(const char *name)
{
	struct sbi_domain *dom;

	sbi_domain_for_each(dom) {
		if (!sbi_strcmp(dom->name, name))
			return dom;
	}

	return NULL;
}

static const struct qemu_virt_wg_expect *
qemu_virt_wg_domain_expect(const struct sbi_domain *dom)
{
	if (dom == &root)
		return &qemu_virt_wg_root_expect;
	if (dom && !sbi_strcmp(dom->name, "root"))
		return &qemu_virt_wg_root_expect;
	if (!dom)
		return NULL;
	if (!sbi_strcmp(dom->name, "domain@0"))
		return &qemu_virt_wg_domain0_expect;
	if (!sbi_strcmp(dom->name, "domain@1"))
		return &qemu_virt_wg_domain1_expect;

	return NULL;
}

static void qemu_virt_wg_assert_checker(struct sbiunit_test_case *test,
					const struct qemu_virt_wg_checker_expect *expect)
{
	const void *fdt = fdt_get_address();
	u64 base, size, addr, perm;
	u32 cfg, slot, policy = 0, expected_cfg;
	bool lock = false, slot0_test = false;
	int node, rc;

	node = fdt_path_offset(fdt, expect->path);
	SBIUNIT_ASSERT(test, node >= 0);

	rc = fdt_get_node_addr_size(fdt, node, 0, &base, &size);
	SBIUNIT_ASSERT_EQ(test, rc, 0);
	(void)size;
	if (!sbi_strcmp(expect->path, "/soc/wgchecker@6000000"))
		node = fdt_path_offset(fdt, "/soc/wgchecker@6000000/partition@2");
	else if (!sbi_strcmp(expect->path, "/soc/wgchecker@6002000"))
		node = fdt_path_offset(fdt, "/soc/wgchecker@6002000/partition@0");
	else
		node = -1;
	if (node >= 0 && !fdt_parse_u32(fdt, node, WGCHECKER_PROP_SLOT_CONFIG, &policy))
		lock = !!(policy & WGCHECKER_CONFIG_L);
	node = fdt_path_offset(fdt, "/chosen");
	if (node >= 0 && !sbi_strcmp(expect->path, "/soc/wgchecker@6001000") &&
	    fdt_getprop(fdt, node, "opensbi,worldguard-slot0-test", NULL))
		slot0_test = true;

	SBIUNIT_ASSERT_EQ(test,
			  readl((void *)(unsigned long)
				(base + WGCHECKER_MMIO_NSLOTS)),
			  expect->slot_count);
	SBIUNIT_ASSERT_EQ(test,
			  readl((void *)(unsigned long)(base + WGCHECKER_MMIO_SLOT_BASE +
							WGCHECKER_MMIO_SLOT_CFG)),
			  WGCHECKER_SLOT_CFG_ER | WGCHECKER_SLOT_CFG_EW |
			  WGCHECKER_SLOT_CFG_IR | WGCHECKER_SLOT_CFG_IW);
	SBIUNIT_ASSERT_EQ(test,
			  qemu_virt_wg_mmio_read64(base +
						  WGCHECKER_MMIO_ERRCAUSE),
			  0UL);
	SBIUNIT_ASSERT_EQ(test,
			  qemu_virt_wg_mmio_read64(base +
						  WGCHECKER_MMIO_ERRADDR),
			  0UL);

	for (slot = 1; slot < expect->slot_count; slot++) {
		addr = qemu_virt_wg_mmio_read64(base +
						WGCHECKER_MMIO_SLOT_BASE +
						slot * WGCHECKER_MMIO_SLOT_STRIDE +
						WGCHECKER_MMIO_SLOT_ADDR);
		perm = qemu_virt_wg_mmio_read64(base +
						WGCHECKER_MMIO_SLOT_BASE +
						slot * WGCHECKER_MMIO_SLOT_STRIDE +
						WGCHECKER_MMIO_SLOT_PERM);
		cfg = readl((void *)(unsigned long)
				    (base + WGCHECKER_MMIO_SLOT_BASE +
				     slot * WGCHECKER_MMIO_SLOT_STRIDE +
				     WGCHECKER_MMIO_SLOT_CFG));

		if (slot0_test && slot == 1)
			SBIUNIT_ASSERT_EQ(test, addr, 0xc00ULL);
		else if (expect->slots[slot - 1].check_addr)
			SBIUNIT_ASSERT_EQ(test, addr, expect->slots[slot - 1].addr);
		SBIUNIT_ASSERT_EQ(test, perm, expect->slots[slot - 1].perm);
		expected_cfg = expect->slots[slot - 1].cfg;
		if (slot0_test && slot == 1)
			expected_cfg = QEMU_VIRT_WG_CFG_ERR_IRQ_RW_TOR;
		if (lock && !sbi_strcmp(expect->path, "/soc/wgchecker@6000000") &&
		    (slot == 2 || slot == 3))
			expected_cfg |= WGCHECKER_SLOT_CFG_LOCK;
		SBIUNIT_ASSERT_EQ(test, cfg, expected_cfg);
		if (expected_cfg & WGCHECKER_SLOT_CFG_LOCK) {
			u64 reg = base + WGCHECKER_MMIO_SLOT_BASE +
				  slot * WGCHECKER_MMIO_SLOT_STRIDE +
				  WGCHECKER_MMIO_SLOT_CFG;

			writel(0, (void *)(unsigned long)reg);
			SBIUNIT_ASSERT_EQ(test, readl((void *)(unsigned long)reg), cfg);
			sbi_printf("[WG TEST] %s slot%u L=1: write 0, read 0x%x (unchanged)\n",
				   expect->path, slot, cfg);
		} else if (!sbi_strcmp(expect->path, "/soc/wgchecker@6000000") &&
			   (slot == 2 || slot == 3)) {
			sbi_printf("[WG TEST] %s slot%u L=0: lock bit clear; write test skipped\n",
				   expect->path, slot);
		}
	}

	perm = qemu_virt_wg_mmio_read64(base + WGCHECKER_MMIO_SLOT_BASE +
					expect->slot_count *
						WGCHECKER_MMIO_SLOT_STRIDE +
					WGCHECKER_MMIO_SLOT_PERM);
	cfg = readl((void *)(unsigned long)
		    (base + WGCHECKER_MMIO_SLOT_BASE +
		     expect->slot_count * WGCHECKER_MMIO_SLOT_STRIDE +
		     WGCHECKER_MMIO_SLOT_CFG));
	SBIUNIT_ASSERT_EQ(test, perm, expect->last_slot.perm);
	expected_cfg = expect->last_slot.cfg;
	if (lock && !sbi_strcmp(expect->path, "/soc/wgchecker@6002000"))
		expected_cfg |= WGCHECKER_SLOT_CFG_LOCK;
	SBIUNIT_ASSERT_EQ(test, cfg, expected_cfg);
	if (expected_cfg & WGCHECKER_SLOT_CFG_LOCK) {
		u64 reg = base + WGCHECKER_MMIO_SLOT_BASE +
			  expect->slot_count * WGCHECKER_MMIO_SLOT_STRIDE +
			  WGCHECKER_MMIO_SLOT_CFG;

		writel(0, (void *)(unsigned long)reg);
		SBIUNIT_ASSERT_EQ(test, readl((void *)(unsigned long)reg), cfg);
		sbi_printf("[WG TEST] %s slot%u L=1: write 0, read 0x%x (unchanged)\n",
			   expect->path, expect->slot_count, cfg);
	} else if (!sbi_strcmp(expect->path, "/soc/wgchecker@6002000")) {
		sbi_printf("[WG TEST] %s slot%u L=0: lock bit clear; write test skipped\n",
			   expect->path, expect->slot_count);
	}
}

static void qemu_virt_wg_assert_state(struct sbiunit_test_case *test,
				      const struct sbi_domain *dom)
{
	struct sbi_scratch *scratch = sbi_scratch_thishart_ptr();
	const struct qemu_virt_wg_expect *expect;

	if (!sbi_hart_has_extension(scratch, SBI_HART_EXT_SMLWID))
		return;
	expect = qemu_virt_wg_domain_expect(dom);
	if (!expect)
		return;

	SBIUNIT_ASSERT_EQ(test, csr_read(CSR_MLWID), expect->wid);
	if (sbi_hart_has_extension(scratch, SBI_HART_EXT_SMLWIDLIST))
		SBIUNIT_ASSERT_EQ(test, csr_read(CSR_MLWIDLIST),
				  expect->mlwidlist_mask);

	if (!sbi_hart_has_extension(scratch, SBI_HART_EXT_SSWID))
		return;

	SBIUNIT_ASSERT_EQ(test, csr_read(CSR_MWIDDELEG), expect->widlist_mask);
	if (!expect->check_slwid)
		return;

	SBIUNIT_ASSERT_EQ(test, csr_read(CSR_SLWID), expect->slwid);
}

static void qemu_virt_wg_assert_quiesced(struct sbiunit_test_case *test,
					 const struct sbi_domain *dom)
{
	struct sbi_scratch *scratch = sbi_scratch_thishart_ptr();

	(void)dom;

	if (!sbi_hart_has_extension(scratch, SBI_HART_EXT_SMLWID))
		return;

	SBIUNIT_ASSERT_EQ(test, csr_read(CSR_MLWID), dom->wid);
	if (sbi_hart_has_extension(scratch, SBI_HART_EXT_SMLWIDLIST))
		SBIUNIT_ASSERT_EQ(test, csr_read(CSR_MLWIDLIST),
				  qemu_virt_wg_root_expect.mlwidlist_mask);

	if (!sbi_hart_has_extension(scratch, SBI_HART_EXT_SSWID))
		return;

	SBIUNIT_ASSERT_EQ(test, csr_read(CSR_MWIDDELEG), 0UL);
}

static void qemu_virt_wg_plan_test(struct sbiunit_test_case *test)
{
	const struct wgchecker_range flash[] = {
		{ .base = 0x10000, .size = 0x8000, .perm = 0xc0, .cfg = 0xf },
		{ .base = 0xa00000, .size = 0x4000, .perm = 0xc3, .cfg = 0xf },
	};
	const struct wgchecker_range dram[] = {
		{ .base = 0x80000000, .size = 0x40000000, .perm = 0xcf, .cfg = 0xf },
		{ .base = 0xc0000000, .size = 0x01000000, .perm = 0xcc, .cfg = 0xf },
		{ .base = 0xc1000000, .size = 0x3f000000, .perm = 0xcf, .cfg = 0x1f },
	};
	const struct wgchecker_range boundary[] = {
		{ .base = 0, .size = 0x3000, .perm = 0xc0, .cfg = 0xf },
	};
	const struct wgchecker_range fixed_end[] = {
		{ .base = 0x1000, .size = 0x1000, .perm = 0xc0, .cfg = 0xf },
		{ .base = 0x2000, .size = 0x2000, .perm = 0xc3, .cfg = 0xf },
		{ .base = 0x4000, .size = 0x4000, .perm = 0xcf, .cfg = 0x1f },
	};
	const struct wgchecker_range fixed_end_gap[] = {
		{ .base = 0x1000, .size = 0x1000, .perm = 0xc0, .cfg = 0xf },
		{ .base = 0x5000, .size = 0x3000, .perm = 0xc3, .cfg = 0x1f },
	};
	struct wgchecker_slot_plan plan[6];
	u32 next;

	sbi_memset(plan, 0, sizeof(plan));
	SBIUNIT_ASSERT_EQ(test, wgchecker_plan_slots(flash, 2, 0, 0x1000000,
						     5, plan, &next), 0);
	SBIUNIT_ASSERT_EQ(test, next, 3);
	SBIUNIT_ASSERT_EQ(test, plan[1].cfg & WGCHECKER_SLOT_CFG_A_MASK,
			  WGCHECKER_SLOT_CFG_A_NAPOT);
	SBIUNIT_ASSERT_EQ(test, plan[2].cfg & WGCHECKER_SLOT_CFG_A_MASK,
			  WGCHECKER_SLOT_CFG_A_NAPOT);
	SBIUNIT_ASSERT_EQ(test, plan[1].perm, 0xc0ULL);
	SBIUNIT_ASSERT_EQ(test, plan[2].perm, 0xc3ULL);

	sbi_memset(plan, 0, sizeof(plan));
	SBIUNIT_ASSERT_EQ(test, wgchecker_plan_slots(dram, 3, 0, 0x200000000ULL,
						     5, plan, &next), 0);
	SBIUNIT_ASSERT_EQ(test, next, 4);
	SBIUNIT_ASSERT_EQ(test, plan[3].addr, 0x40000000ULL);
	SBIUNIT_ASSERT_EQ(test, plan[3].cfg & WGCHECKER_SLOT_CFG_A_MASK,
			  WGCHECKER_SLOT_CFG_A_TOR);
	SBIUNIT_ASSERT(test, plan[2].lock);
	SBIUNIT_ASSERT(test, plan[3].lock);

	sbi_memset(plan, 0, sizeof(plan));
	SBIUNIT_ASSERT_EQ(test, wgchecker_plan_slots(fixed_end_gap, 2, 0, 0x8000,
						     3, plan, &next), 0);
	SBIUNIT_ASSERT_EQ(test, next, 4);
	SBIUNIT_ASSERT_EQ(test, plan[2].addr, 0x1400ULL);
	SBIUNIT_ASSERT_EQ(test, plan[2].cfg, WGCHECKER_SLOT_CFG_A_OFF);
	SBIUNIT_ASSERT_EQ(test, plan[3].addr, 0x2000ULL);
	SBIUNIT_ASSERT(test, plan[2].lock);
	SBIUNIT_ASSERT(test, plan[3].lock);

	sbi_memset(plan, 0, sizeof(plan));
	SBIUNIT_ASSERT_EQ(test, wgchecker_plan_slots(fixed_end_gap, 2, 0, 0x9000,
						     3, plan, &next), SBI_EINVAL);

	sbi_memset(plan, 0, sizeof(plan));
	SBIUNIT_ASSERT_EQ(test, wgchecker_plan_slots(boundary, 1, 0, 0x8000,
						     2, plan, &next), 0);
	SBIUNIT_ASSERT_EQ(test, next, 2);
	SBIUNIT_ASSERT_EQ(test, plan[1].addr, 0xc00ULL);
	SBIUNIT_ASSERT_EQ(test, plan[1].cfg & WGCHECKER_SLOT_CFG_A_MASK,
			  WGCHECKER_SLOT_CFG_A_TOR);

	sbi_memset(plan, 0, sizeof(plan));
	SBIUNIT_ASSERT_EQ(test, wgchecker_plan_slots(boundary, 1, 0x1000, 0x8000, 2,
						     plan, &next), SBI_EINVAL);

	sbi_memset(plan, 0, sizeof(plan));
	SBIUNIT_ASSERT_EQ(test, wgchecker_plan_slots(fixed_end, 3, 0, 0x8000,
						     3, plan, &next), 0);
	SBIUNIT_ASSERT_EQ(test, next, 4);
	SBIUNIT_ASSERT_EQ(test, plan[3].addr, 0x2000ULL);
	SBIUNIT_ASSERT_EQ(test, plan[3].cfg & WGCHECKER_SLOT_CFG_A_MASK,
			  WGCHECKER_SLOT_CFG_A_TOR);
	SBIUNIT_ASSERT(test, plan[2].lock);
	SBIUNIT_ASSERT(test, plan[3].lock);
}

static void qemu_virt_wg_boot_test(struct sbiunit_test_case *test)
{
	struct sbi_domain *dom0, *dom1;
	u32 i;

	qemu_virt_wg_plan_test(test);

	for (i = 0;
	     i < (sizeof(qemu_virt_wg_checker_expects) /
		  sizeof(qemu_virt_wg_checker_expects[0]));
	     i++)
		qemu_virt_wg_assert_checker(test, &qemu_virt_wg_checker_expects[i]);

	SBIUNIT_ASSERT_EQ(test, wgchecker_checker_count(), 3);

	dom0 = qemu_virt_wg_find_domain("domain@0");
	dom1 = qemu_virt_wg_find_domain("domain@1");
	SBIUNIT_ASSERT_NE(test, dom0, NULL);
	SBIUNIT_ASSERT_NE(test, dom1, NULL);
}

static void qemu_virt_wg_failure_test(struct sbiunit_test_case *test)
{
	struct sbi_domain *cur_dom = sbi_domain_thishart_ptr();
	struct sbi_domain *dom0 = qemu_virt_wg_find_domain("domain@0");
	struct sbi_scratch *scratch = sbi_scratch_thishart_ptr();
	struct sbi_trap_info trap = { 0 };

	SBIUNIT_ASSERT_NE(test, cur_dom, NULL);
	SBIUNIT_ASSERT_NE(test, dom0, NULL);
	SBIUNIT_ASSERT_EQ(test, sbi_hart_protection_configure(scratch, cur_dom), 0);

	if (cur_dom != dom0)
		SBIUNIT_ASSERT_EQ(test,
				  sbi_hart_protection_reconfigure(scratch,
								  cur_dom,
								  dom0),
				  0);

	sbi_store_u32((u32 *)QEMU_VIRT_WG_DENIED_STORE_ADDR, 0x5a5aa5a5U,
		      &trap);

	if (cur_dom != dom0)
		SBIUNIT_ASSERT_EQ(test,
				  sbi_hart_protection_reconfigure(scratch,
								  dom0,
								  cur_dom),
				  0);

	sbi_printf("[WG TEST] failure trap cause=0x%lx tval=0x%lx\n",
		   trap.cause, trap.tval);

	SBIUNIT_ASSERT_EQ(test, trap.cause, CAUSE_STORE_ACCESS);
	SBIUNIT_ASSERT_EQ(test, trap.tval, QEMU_VIRT_WG_DENIED_STORE_ADDR);
}

const struct sbi_hart_protection_test_ops qemu_virt_worldguard_test_ops = {
	.boot_test = qemu_virt_wg_boot_test,
	.failure_test = qemu_virt_wg_failure_test,
	.domain_state_test = qemu_virt_wg_assert_state,
	.domain_quiesce_test = qemu_virt_wg_assert_quiesced,
};
