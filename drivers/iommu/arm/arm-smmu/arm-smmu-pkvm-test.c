// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the register rules of the pKVM MMU-500 driver.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <kunit/test.h>
#include <uapi/linux/psci.h>

#include "pkvm/arm-smmu-hyp.h"

#define SMR(id)		(ARM_SMMU_SMR_VALID | FIELD_PREP(ARM_SMMU_SMR_ID, (id)))
#define S2CR(type, cb)	(FIELD_PREP(ARM_SMMU_S2CR_TYPE, (type)) |		\
			 FIELD_PREP(ARM_SMMU_S2CR_CBNDX, (cb)))
#define CBAR(type, v)	(FIELD_PREP(ARM_SMMU_CBAR_TYPE, (type)) |		\
			 FIELD_PREP(ARM_SMMU_CBAR_VMID, (v)))

/* 24 groups, 25 banks: the hypervisor takes bank 24 */
static void smmu_layout(struct kunit *test, struct smmu_layout *l)
{
	KUNIT_ASSERT_EQ(test, smmu_layout_init(24, 25, l), 0);
}

static void arm_smmu_pkvm_test_layout(struct kunit *test)
{
	struct smmu_layout l;

	smmu_layout(test, &l);
	KUNIT_EXPECT_EQ(test, l.smr_host, 24);
	KUNIT_EXPECT_EQ(test, l.cb_host, 24);
	KUNIT_EXPECT_EQ(test, l.cb_shadow, 24);
	KUNIT_EXPECT_EQ(test, l.cb_s1, 0);
	KUNIT_EXPECT_EQ(test, l.vmid_shadow, 255);

	KUNIT_EXPECT_EQ(test, smmu_layout_init(0, 25, &l), -ENOSPC);
	KUNIT_EXPECT_EQ(test, smmu_layout_init(24, 1, &l), -ENOSPC);
	KUNIT_EXPECT_EQ(test, smmu_layout_init(257, 25, &l), -E2BIG);
	KUNIT_EXPECT_EQ(test, smmu_layout_init(24, 257, &l), -E2BIG);
	KUNIT_EXPECT_EQ(test, smmu_layout_init(1, 2, &l), 0);
	KUNIT_EXPECT_EQ(test, l.cb_host, 1);
}

static void arm_smmu_pkvm_test_boot_shadow(struct kunit *test)
{
	u32 smr[24] = { }, s2cr[24] = { };
	struct smmu_layout l;

	smmu_layout(test, &l);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, smr, s2cr));

	/* A bootloader stream on a host bank, and one on the shadow but invalid */
	smr[0] = SMR(0x800);
	s2cr[0] = S2CR(S2CR_TYPE_TRANS, 3);
	s2cr[1] = S2CR(S2CR_TYPE_TRANS, 24);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, smr, s2cr));

	/* Bypass and fault streams do not use a bank */
	smr[1] = SMR(0x801);
	s2cr[1] = S2CR(S2CR_TYPE_BYPASS, 24);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, smr, s2cr));

	s2cr[1] = S2CR(S2CR_TYPE_TRANS, 24);
	KUNIT_EXPECT_TRUE(test, smmu_boot_uses_shadow(&l, smr, s2cr));
}

static void arm_smmu_pkvm_test_shadow(struct kunit *test)
{
	const struct smmu_shadow_regs ok = {
		.ttbr0	= 0x81234000,
		.cbar	= CBAR(CBAR_TYPE_S2_TRANS, 255),
		.tcr	= 0x80023510,
		.sctlr	= ARM_SMMU_SCTLR_M | ARM_SMMU_SCTLR_HUPCF,
	};
	u32 blocks = ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG;
	struct smmu_shadow_regs r;
	struct smmu_layout l;

	smmu_layout(test, &l);
	KUNIT_EXPECT_TRUE(test, smmu_shadow_intact(&l, &ok, 0x81234000, 0x80023510));
	/* Ignored writes, or a bank that lost its state */
	r = (struct smmu_shadow_regs){};
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, &r, 0x81234000, 0x80023510));
	r = ok;
	r.ttbr0 = 0;
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, &r, 0x81234000, 0x80023510));
	r = ok;
	r.cbar = CBAR(CBAR_TYPE_S2_TRANS, 1);
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, &r, 0x81234000, 0x80023510));
	r.cbar = CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 255);
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, &r, 0x81234000, 0x80023510));
	/* RES1 as the SMMU reads it back */
	r = ok;
	r.tcr &= ~ARM_SMMU_VTCR_RES1;
	KUNIT_EXPECT_TRUE(test, smmu_shadow_intact(&l, &r, 0x81234000, 0x80023510));
	/* Another translation regime, or translation off in the bank */
	r.tcr = 0;
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, &r, 0x81234000, 0x80023510));
	r = ok;
	r.tcr ^= ARM_SMMU_VTCR_SL0;
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, &r, 0x81234000, 0x80023510));
	r = ok;
	r.sctlr = ARM_SMMU_SCTLR_HUPCF;
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, &r, 0x81234000, 0x80023510));

	/* sCR0 as programmed, and as a reset leaves it */
	KUNIT_EXPECT_TRUE(test, smmu_scr0_intact(blocks | ARM_SMMU_sCR0_GFRE));
	KUNIT_EXPECT_FALSE(test, smmu_scr0_intact(blocks | ARM_SMMU_sCR0_CLIENTPD));
	KUNIT_EXPECT_FALSE(test, smmu_scr0_intact(ARM_SMMU_sCR0_USFCFG));
	KUNIT_EXPECT_FALSE(test, smmu_scr0_intact(ARM_SMMU_sCR0_SMCFCFG));
	KUNIT_EXPECT_FALSE(test, smmu_scr0_intact(0));
}

static void arm_smmu_pkvm_test_cbar(struct kunit *test)
{
	struct smmu_layout l;
	u32 irq = FIELD_PREP(ARM_SMMU_CBAR_IRPTNDX, 7);
	u32 nested = irq | FIELD_PREP(ARM_SMMU_CBAR_TYPE, CBAR_TYPE_S1_TRANS_S2_TRANS) |
		     FIELD_PREP(ARM_SMMU_CBAR_S2CBNDX, 24) | FIELD_PREP(ARM_SMMU_CBAR_VMID, 255);
	u32 s2_fault = FIELD_PREP(ARM_SMMU_CBAR_TYPE, CBAR_TYPE_S1_TRANS_S2_FAULT) |
		       FIELD_PREP(ARM_SMMU_CBAR_VMID, 255);

	smmu_layout(test, &l);
	/* Every stage-1 bank is nested on the shadow with its VMID, interrupt kept */
	KUNIT_EXPECT_EQ(test, smmu_filter_cbar(&l, irq | CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 0)),
			nested);
	KUNIT_EXPECT_EQ(test, smmu_filter_cbar(&l, irq | CBAR(CBAR_TYPE_S1_TRANS_S2_FAULT, 3)),
			nested);
	KUNIT_EXPECT_EQ(test, smmu_filter_cbar(&l, irq | CBAR(CBAR_TYPE_S1_TRANS_S2_TRANS, 3) |
						   FIELD_PREP(ARM_SMMU_CBAR_S2CBNDX, 5)),
			nested);

	/* A host stage-2 bank is never one in the hardware: it faults at stage 2 */
	KUNIT_EXPECT_EQ(test, smmu_filter_cbar(&l, CBAR(CBAR_TYPE_S2_TRANS, 5)), s2_fault);
	KUNIT_EXPECT_EQ(test, smmu_filter_cbar(&l, irq | CBAR(CBAR_TYPE_S2_TRANS, 255)),
			irq | s2_fault);
}

static void arm_smmu_pkvm_test_s2cr(struct kunit *test)
{
	u32 cbar[24] = { }, fault = S2CR(S2CR_TYPE_FAULT, 0);
	struct smmu_layout l;

	smmu_layout(test, &l);
	cbar[3] = CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 0);
	cbar[4] = CBAR(CBAR_TYPE_S2_TRANS, 4);

	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_BYPASS, 0)),
			S2CR(S2CR_TYPE_TRANS, 24));
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 3)),
			S2CR(S2CR_TYPE_TRANS, 3));
	/* Only the fields arm-smmu writes */
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 3) |
					       FIELD_PREP(ARM_SMMU_S2CR_PRIVCFG,
							  S2CR_PRIVCFG_PRIV) |
					       ARM_SMMU_S2CR_EXIDVALID | GENMASK(31, 26) |
					       GENMASK(23, 18)),
			S2CR(S2CR_TYPE_TRANS, 3) |
			FIELD_PREP(ARM_SMMU_S2CR_PRIVCFG, S2CR_PRIVCFG_PRIV));
	/* Host stage-2 banks cannot be nested */
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 4)), fault);
	/* Nor banks that only do stage 2, whatever their CBAR says */
	l.cb_s1 = 4;
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 3)), fault);
	cbar[5] = CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 0);
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 5)),
			S2CR(S2CR_TYPE_TRANS, 5));
	l.cb_s1 = 0;
	/* Banks the host does not have */
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 24)), fault);
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 200)), fault);
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_FAULT, 3)), fault);
	/* The reserved type */
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(3, 3)), fault);
}

static void arm_smmu_pkvm_test_restage(struct kunit *test)
{
	u32 s1 = CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 0), s2 = CBAR(CBAR_TYPE_S2_TRANS, 4);
	struct smmu_layout l;
	u32 cbar[24] = { };

	smmu_layout(test, &l);
	KUNIT_EXPECT_EQ(test, smmu_cbar_restage(s1, s1), SMMU_RESTAGE_NONE);
	KUNIT_EXPECT_EQ(test, smmu_cbar_restage(s2, CBAR(CBAR_TYPE_S2_TRANS, 5)),
			SMMU_RESTAGE_NONE);
	KUNIT_EXPECT_EQ(test, smmu_cbar_restage(s1, CBAR(CBAR_TYPE_S1_TRANS_S2_FAULT, 0)),
			SMMU_RESTAGE_NONE);

	/*
	 * Turning stage 2, the streams fault before the bank changes;
	 * turning stage 1, they translate only once it has.
	 */
	KUNIT_EXPECT_EQ(test, smmu_cbar_restage(s1, s2), SMMU_RESTAGE_BEFORE);
	cbar[3] = s2;
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 3)),
			S2CR(S2CR_TYPE_FAULT, 0));
	KUNIT_EXPECT_EQ(test, smmu_cbar_restage(s2, s1), SMMU_RESTAGE_AFTER);
	cbar[3] = s1;
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 3)),
			S2CR(S2CR_TYPE_TRANS, 3));
}

static void arm_smmu_pkvm_test_gr1(struct kunit *test)
{
	struct smmu_layout l;
	u32 n = ~0;

	smmu_layout(test, &l);
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, ARM_SMMU_GR1_CBAR(0), &n), SMMU_GR1_CBAR);
	KUNIT_EXPECT_EQ(test, n, 0);
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, ARM_SMMU_GR1_CBAR(23), &n), SMMU_GR1_CBAR);
	KUNIT_EXPECT_EQ(test, n, 23);
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, ARM_SMMU_GR1_CBFRSYNRA(5), &n),
			SMMU_GR1_BANK);
	KUNIT_EXPECT_EQ(test, n, 5);
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, ARM_SMMU_GR1_CBA2R(23), &n), SMMU_GR1_BANK);
	KUNIT_EXPECT_EQ(test, n, 23);

	/* The shadow bank and the registers past the last bank */
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, ARM_SMMU_GR1_CBAR(24), &n), SMMU_GR1_NONE);
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, ARM_SMMU_GR1_CBFRSYNRA(24), &n),
			SMMU_GR1_NONE);
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, ARM_SMMU_GR1_CBA2R(24), &n), SMMU_GR1_NONE);
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, ARM_SMMU_GR1_CBA2R(SMMU_MAX_ENTRIES), &n),
			SMMU_GR1_NONE);
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, SZ_4K - 4, &n), SMMU_GR1_NONE);
}

static void arm_smmu_pkvm_test_scr0(struct kunit *test)
{
	u32 val = smmu_filter_scr0(ARM_SMMU_sCR0_CLIENTPD | ARM_SMMU_sCR0_VMID16EN |
				   ARM_SMMU_sCR0_EXIDENABLE | ARM_SMMU_sCR0_GFRE);

	KUNIT_EXPECT_EQ(test, val, ARM_SMMU_sCR0_GFRE | ARM_SMMU_sCR0_USFCFG |
			ARM_SMMU_sCR0_SMCFCFG);
}

static void arm_smmu_pkvm_test_gr0_write(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_sACR));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_sGFSR));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_TLBIVMID));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_TLBIALLNSNH));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_TLBIALLH));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_sTLBGSYNC));
	/* Not sCR2, the NSCR0 alias or an ID register */
	KUNIT_EXPECT_FALSE(test, smmu_gr0_host_write(0x8));
	KUNIT_EXPECT_FALSE(test, smmu_gr0_host_write(0x400));
	KUNIT_EXPECT_FALSE(test, smmu_gr0_host_write(ARM_SMMU_GR0_ID0));

	/* sACR: what arm_mmu500_reset() changes, the rest stays */
	KUNIT_EXPECT_EQ(test, smmu_filter_sacr(ARM_MMU500_ACR_CACHE_LOCK | BIT(3),
					       ARM_MMU500_ACR_S2CRB_TLBEN |
					       ARM_MMU500_ACR_SMTNMB_TLBEN | BIT(0)),
			ARM_MMU500_ACR_S2CRB_TLBEN | ARM_MMU500_ACR_SMTNMB_TLBEN | BIT(3));
	KUNIT_EXPECT_EQ(test, smmu_filter_sacr(0, ~0U), SMMU_SACR_HOST);
}

static void arm_smmu_pkvm_test_id(struct kunit *test)
{
	u32 id0 = ARM_SMMU_ID0_S1TS | ARM_SMMU_ID0_SMS | FIELD_PREP(ARM_SMMU_ID0_NUMSMRG, 24);
	u32 id1 = FIELD_PREP(ARM_SMMU_ID1_NUMCB, 25) | FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 25);
	struct smmu_layout l;

	smmu_layout(test, &l);
	/* Stage 1 only: the host never gets a stage-2 or nested bank */
	KUNIT_EXPECT_EQ(test, smmu_filter_id(&l, ARM_SMMU_GR0_ID0,
					     id0 | ARM_SMMU_ID0_S2TS | ARM_SMMU_ID0_NTS), id0);
	KUNIT_EXPECT_EQ(test, smmu_filter_id(&l, ARM_SMMU_GR0_ID1, id1),
			FIELD_PREP(ARM_SMMU_ID1_NUMCB, 24) |
			FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 24));
	/* Fewer stage-2 banks than the host has stays as it is */
	KUNIT_EXPECT_EQ(test, smmu_filter_id(&l, ARM_SMMU_GR0_ID1,
					     FIELD_PREP(ARM_SMMU_ID1_NUMCB, 25) |
					     FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 8)),
			FIELD_PREP(ARM_SMMU_ID1_NUMCB, 24) |
			FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 8));
	KUNIT_EXPECT_EQ(test, smmu_filter_id(&l, ARM_SMMU_GR0_ID2,
					     ARM_SMMU_ID2_VMID16 | ARM_SMMU_ID2_PTFS_4K),
			ARM_SMMU_ID2_PTFS_4K);
	KUNIT_EXPECT_EQ(test, smmu_filter_id(&l, ARM_SMMU_GR0_ID7, 0x21), 0x21);
}

static void arm_smmu_pkvm_test_id_ok(struct kunit *test)
{
	/* 2^(7+1) pages of global space, 25 banks: 281 pages */
	u32 id0 = ARM_SMMU_ID0_SMS | ARM_SMMU_ID0_NTS | ARM_SMMU_ID0_CTTW;
	u32 id2 = ARM_SMMU_ID2_PTFS_4K;
	u32 id1 = FIELD_PREP(ARM_SMMU_ID1_NUMPAGENDXB, 7) |
		  FIELD_PREP(ARM_SMMU_ID1_NUMCB, 25);
	u64 size = 512 * SZ_4K;

	KUNIT_EXPECT_TRUE(test, smmu_id_ok(id0, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0, id1 | ARM_SMMU_ID1_PAGESIZE, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 | ARM_SMMU_ID0_EXIDS, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 & ~ARM_SMMU_ID0_SMS, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 & ~ARM_SMMU_ID0_NTS, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 & ~ARM_SMMU_ID0_CTTW, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0, id1, ARM_SMMU_ID2_PTFS_64K, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0, id1, id2, 280 * SZ_4K, SZ_4K));
	/* More stage-2-only banks than banks */
	KUNIT_EXPECT_TRUE(test, smmu_id_ok(id0, id1 | FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 25), id2,
					   size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0, id1 | FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 26), id2,
					    size, SZ_4K));
	KUNIT_EXPECT_TRUE(test, smmu_id_ok(id0, id1, id2, 281 * SZ_4K, SZ_4K));

	KUNIT_EXPECT_EQ(test, smmu_id_size_to_bits(0), 32);
	KUNIT_EXPECT_EQ(test, smmu_id_size_to_bits(1), 36);
	KUNIT_EXPECT_EQ(test, smmu_id_size_to_bits(5), 48);
	KUNIT_EXPECT_EQ(test, smmu_id_size_to_bits(7), 48);
}

static void arm_smmu_pkvm_test_instances(struct kunit *test)
{
	struct arm_smmu_pkvm_smmu *s;

	s = kunit_kcalloc(test, 2, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s[0].base = 0x15000000;
	s[0].size = SZ_1M;
	s[0].nr_global = 128;
	s[1].base = 0x3da0000;
	s[1].size = SZ_64K;
	s[1].nr_global = 8;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 2, SZ_4K), 0);
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 0, SZ_4K), -EINVAL);
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, ARM_SMMU_PKVM_MAX_SMMUS + 1, SZ_4K),
			-EINVAL);

	KUNIT_EXPECT_PTR_EQ(test, smmu_for_addr(s, 2, 0x15000000, SZ_4K), &s[0]);
	KUNIT_EXPECT_PTR_EQ(test, smmu_for_addr(s, 2, 0x15001ffc, SZ_4K), &s[0]);
	KUNIT_EXPECT_PTR_EQ(test, smmu_for_addr(s, 2, 0x3da1000, SZ_4K), &s[1]);
	/* Every global page is the hypervisor's, no context bank page */
	KUNIT_EXPECT_PTR_EQ(test, smmu_for_addr(s, 2, 0x15002000, SZ_4K), &s[0]);
	KUNIT_EXPECT_PTR_EQ(test, smmu_for_addr(s, 2, 0x1507fffc, SZ_4K), &s[0]);
	KUNIT_EXPECT_NULL(test, smmu_for_addr(s, 2, 0x15080000, SZ_4K));
	KUNIT_EXPECT_NULL(test, smmu_for_addr(s, 2, 0x3da8000, SZ_4K));
	KUNIT_EXPECT_NULL(test, smmu_for_addr(s, 2, 0x14fff000, SZ_4K));

	s[1].base = 0x150f0000;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 2, SZ_4K), -EINVAL);
	s[1].base = 0x3da0800;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 2, SZ_4K), -EINVAL);
	s[1].base = 0x3da0000;
	s[1].size = 3 * SZ_4K;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 2, SZ_4K), -EINVAL);
	s[1].size = SZ_64K;
	s[1].base = 0;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 2, SZ_4K), -EINVAL);
}

static void arm_smmu_pkvm_test_gated_instance(struct kunit *test)
{
	struct arm_smmu_pkvm_smmu *s;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	/* The Eliza Adreno SMMU */
	s->base = 0x3da0000;
	s->size = SZ_256K;
	KUNIT_EXPECT_FALSE(test, smmu_power_gated(s));
	s->nr_cb = 25;
	KUNIT_EXPECT_TRUE(test, smmu_power_gated(s));
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), 0);

	/* Its banks must fit the upper half of its space */
	s->nr_cb = 33;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->nr_cb = 1;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->nr_cb = 25;
	/* Halves of whole pages */
	s->size = 5 * SZ_64K + SZ_4K;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->size = SZ_256K;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), 0);
}

static void arm_smmu_pkvm_test_gated_access(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, smmu_gated_ready(true, true, true));
	/* The first host access since the host disabled it arms it */
	KUNIT_EXPECT_FALSE(test, smmu_gated_ready(false, false, false));
	/* Powered off and up behind the hypervisor's back: armed again */
	KUNIT_EXPECT_FALSE(test, smmu_gated_ready(true, true, false));
	/* Not armed before: tried again, as it may have been reset since */
	KUNIT_EXPECT_FALSE(test, smmu_gated_ready(true, false, false));
}

static void arm_smmu_pkvm_test_gated_boot(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, smmu_gated_boot_act(false, false), SMMU_BOOT_READ);
	/* After a failed take too: the SMMU now holds the hypervisor's writes */
	KUNIT_EXPECT_EQ(test, smmu_gated_boot_act(true, false), SMMU_BOOT_KEEP);
	/* A retry would read the block, which leaves no stream on the shadow */
	KUNIT_EXPECT_EQ(test, smmu_gated_boot_act(true, true), SMMU_BOOT_REFUSE);
}

static void arm_smmu_pkvm_test_gated_flush(struct kunit *test)
{
	/* Parked: left alone, invalidated when next armed */
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(false, false, true), SMMU_FLUSH_NONE);
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(false, false, false), SMMU_FLUSH_NONE);
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(true, true, false), SMMU_FLUSH_INVAL);
	/* Blocked: nothing translates while the block holds */
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(true, false, true), SMMU_FLUSH_NONE);
	/* A block that did not take is tried again, and fails the change */
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(true, false, false), SMMU_FLUSH_BLOCK);
}

static void arm_smmu_pkvm_test_block_held(struct kunit *test)
{
	u32 blocks = ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG;

	KUNIT_EXPECT_TRUE(test, smmu_block_held(0, 25, 0, blocks));
	/* An SMMU that does not answer */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 0, 0, 0));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(-ETIMEDOUT, 25, 0, blocks));
	/* No stream match registers to block with */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 0, 0, blocks));
	/* A group still matches */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, ARM_SMMU_SMR_VALID, blocks));
	/* Reset: translation off, or unmatched streams bypass */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, ARM_SMMU_sCR0_CLIENTPD));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, blocks | ARM_SMMU_sCR0_CLIENTPD));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, ARM_SMMU_sCR0_SMCFCFG));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, ARM_SMMU_sCR0_USFCFG));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, ~0U));
}

static void arm_smmu_pkvm_test_gated_park(struct kunit *test)
{
	/* arm_smmu_device_shutdown() and the host's runtime suspend */
	KUNIT_EXPECT_TRUE(test, smmu_gated_parks(ARM_SMMU_sCR0_CLIENTPD));
	KUNIT_EXPECT_TRUE(test, smmu_gated_parks(ARM_SMMU_sCR0_CLIENTPD |
						 ARM_SMMU_sCR0_USFCFG));
	/* arm_smmu_device_reset() */
	KUNIT_EXPECT_FALSE(test, smmu_gated_parks(ARM_SMMU_sCR0_GFRE | ARM_SMMU_sCR0_GFIE |
						  ARM_SMMU_sCR0_GCFGFRE |
						  ARM_SMMU_sCR0_GCFGFIE |
						  ARM_SMMU_sCR0_USFCFG));
	KUNIT_EXPECT_FALSE(test, smmu_gated_parks(0));
	KUNIT_EXPECT_FALSE(test, smmu_gated_parks((u32)~ARM_SMMU_sCR0_CLIENTPD));
}

static void arm_smmu_pkvm_test_gated_id(struct kunit *test)
{
	u32 id1 = FIELD_PREP(ARM_SMMU_ID1_NUMPAGENDXB, 4) | FIELD_PREP(ARM_SMMU_ID1_NUMCB, 25);

	/* 32 global pages and 25 banks in a 256 KiB space */
	KUNIT_EXPECT_TRUE(test, smmu_gated_id_ok(id1, SZ_256K, 25, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_gated_id_ok(id1, SZ_256K, 24, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_gated_id_ok(id1, SZ_512K, 25, SZ_4K));
}

/* An SCM call with x1-x5 as qcom_scm_set_gpu_smmu_aperture() passes them */
static bool smmu_scm(const struct smmu_layout *l, u64 func_id, u64 x2)
{
	u64 x[6] = { func_id, 4, x2, 0xffffffff, 0xffffffff, 0xffffffff };

	return smmu_scm_allowed(l, func_id, x);
}

static void arm_smmu_pkvm_test_scm(struct kunit *test)
{
	u32 aperture = ARM_SMCCC_CALL_VAL(ARM_SMCCC_STD_CALL, ARM_SMCCC_SMC_64,
					  ARM_SMCCC_OWNER_SIP, SMMU_SCM_CP_APERTURE);
	u32 aperture32 = ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_32,
					    ARM_SMCCC_OWNER_SIP, SMMU_SCM_CP_APERTURE);
	u32 oem = ARM_SMCCC_CALL_VAL(ARM_SMCCC_STD_CALL, ARM_SMCCC_SMC_64,
				     ARM_SMCCC_OWNER_OEM, SMMU_SCM_CP_APERTURE);
	u32 other = ARM_SMCCC_CALL_VAL(ARM_SMCCC_STD_CALL, ARM_SMCCC_SMC_64,
				       ARM_SMCCC_OWNER_SIP, 0x0c1c);
	u64 x[6] = { aperture, 4, 0xffff0017, 0xffffffff, 0xffffffff, 0xffffffff };
	struct smmu_layout l;
	int i;

	smmu_layout(test, &l);
	/* As qcom_scm_set_gpu_smmu_aperture() passes the bank */
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, aperture, 0xffff0000));
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, aperture, 0xffff0017));
	KUNIT_EXPECT_FALSE(test, smmu_scm(&l, aperture, 0xffff0018));
	KUNIT_EXPECT_FALSE(test, smmu_scm(&l, aperture, 0xffff00ff));
	/* Nor with any other bit set or clear */
	KUNIT_EXPECT_FALSE(test, smmu_scm(&l, aperture, 0xffff0100));
	KUNIT_EXPECT_FALSE(test, smmu_scm(&l, aperture, 0x00000017));
	KUNIT_EXPECT_FALSE(test, smmu_scm(&l, aperture, 0x1ffff0017));
	/* Nor with other argument info or other unused arguments */
	KUNIT_EXPECT_TRUE(test, smmu_scm_allowed(&l, aperture, x));
	for (i = 1; i < ARRAY_SIZE(x); i++) {
		if (i == 2)
			continue;
		x[i] ^= BIT(i);
		KUNIT_EXPECT_FALSE(test, smmu_scm_allowed(&l, aperture, x));
		x[i] ^= BIT(i) | BIT_ULL(32);
		KUNIT_EXPECT_FALSE(test, smmu_scm_allowed(&l, aperture, x));
		/* SMC32 too: firmware may read the whole register */
		KUNIT_EXPECT_FALSE(test, smmu_scm_allowed(&l, aperture32, x));
		x[i] ^= BIT_ULL(32);
	}
	/* Whatever the call type and convention */
	KUNIT_EXPECT_FALSE(test, smmu_scm(&l, aperture32, 0xffff0018));
	KUNIT_EXPECT_FALSE(test, smmu_scm(&l, aperture32, 0x1ffff0017));
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, aperture32, 0xffff0017));
	/* Other calls go to firmware, those of other owners too */
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, oem, 0xffff0018));
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, other, 0xffff0018));
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, PSCI_0_2_FN64_CPU_ON, 0x18));
}

static void arm_smmu_pkvm_test_scm_io(struct kunit *test)
{
	u32 rd = ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64,
				    ARM_SMCCC_OWNER_SIP, SMMU_SCM_IO_READ);
	u32 wr = ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64,
				    ARM_SMCCC_OWNER_SIP, SMMU_SCM_IO_WRITE);
	u32 wr32 = ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_32,
				      ARM_SMCCC_OWNER_SIP, SMMU_SCM_IO_WRITE);
	u64 x[6] = { wr, 2, 0x15000000, 0 };

	/* Into the SMMU at 0x15000000, 1 MiB: refused */
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(wr, x, 0x15000000, SZ_1M));
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(rd, x, 0x15000000, SZ_1M));
	x[2] = 0x150ffffc;
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(wr, x, 0x15000000, SZ_1M));
	/* The low half, which firmware may take, or the whole register */
	x[2] = BIT_ULL(32) | 0x15000000;
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(wr32, x, 0x15000000, SZ_1M));
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(wr, x, 0x15000000, SZ_1M));
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(wr, x, 0x115000000, SZ_1M));
	x[2] = BIT_ULL(32) | 0x16000000;
	KUNIT_EXPECT_TRUE(test, smmu_scm_io_allowed(wr, x, 0x15000000, SZ_1M));
	x[2] = 0x15000000;
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(wr32, x, 0x15000000, SZ_1M));
	/* Elsewhere, or another call */
	x[2] = 0x15100000;
	KUNIT_EXPECT_TRUE(test, smmu_scm_io_allowed(wr, x, 0x15000000, SZ_1M));
	x[2] = 0x14fffffc;
	KUNIT_EXPECT_TRUE(test, smmu_scm_io_allowed(wr, x, 0x15000000, SZ_1M));
	/* Unaligned into the first or past the last register, or wrapping */
	x[2] = 0x14fffffd;
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(wr, x, 0x15000000, SZ_1M));
	x[2] = 0x150fffff;
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(rd, x, 0x15000000, SZ_1M));
	x[2] = U64_MAX - 1;
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(wr, x, 0, SZ_1M));
	x[2] = U64_MAX - 3;
	KUNIT_EXPECT_TRUE(test, smmu_scm_io_allowed(wr, x, 0x15000000, SZ_1M));
	/*
	 * The GPU's power controller below an Adreno SMMU at 0x3da0000: the
	 * GDSC register passes, the shadow bank page does not.
	 */
	x[2] = 0x3d99110;
	KUNIT_EXPECT_TRUE(test, smmu_scm_io_allowed(wr, x, 0x3da0000, SZ_256K));
	x[2] = 0x3dd8000;
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(wr, x, 0x3da0000, SZ_256K));
	KUNIT_EXPECT_FALSE(test, smmu_scm_io_allowed(rd, x, 0x3da0000, SZ_256K));
	x[2] = 0x15000000;
	KUNIT_EXPECT_TRUE(test, smmu_scm_io_allowed(PSCI_0_2_FN64_CPU_ON, x, 0x15000000, SZ_1M));
	KUNIT_EXPECT_TRUE(test, smmu_scm_io_allowed(ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL,
								       ARM_SMCCC_SMC_64,
								       ARM_SMCCC_OWNER_OEM,
								       SMMU_SCM_IO_WRITE),
						    x, 0x15000000, SZ_1M));
}

static struct kunit_case arm_smmu_pkvm_test_cases[] = {
	KUNIT_CASE(arm_smmu_pkvm_test_layout),
	KUNIT_CASE(arm_smmu_pkvm_test_boot_shadow),
	KUNIT_CASE(arm_smmu_pkvm_test_shadow),
	KUNIT_CASE(arm_smmu_pkvm_test_cbar),
	KUNIT_CASE(arm_smmu_pkvm_test_s2cr),
	KUNIT_CASE(arm_smmu_pkvm_test_restage),
	KUNIT_CASE(arm_smmu_pkvm_test_gr1),
	KUNIT_CASE(arm_smmu_pkvm_test_scr0),
	KUNIT_CASE(arm_smmu_pkvm_test_gr0_write),
	KUNIT_CASE(arm_smmu_pkvm_test_id),
	KUNIT_CASE(arm_smmu_pkvm_test_id_ok),
	KUNIT_CASE(arm_smmu_pkvm_test_instances),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_instance),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_access),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_boot),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_flush),
	KUNIT_CASE(arm_smmu_pkvm_test_block_held),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_park),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_id),
	KUNIT_CASE(arm_smmu_pkvm_test_scm),
	KUNIT_CASE(arm_smmu_pkvm_test_scm_io),
	{}
};

static struct kunit_suite arm_smmu_pkvm_test_suite = {
	.name = "arm-smmu-pkvm",
	.test_cases = arm_smmu_pkvm_test_cases,
};

kunit_test_suite(arm_smmu_pkvm_test_suite);

MODULE_DESCRIPTION("KUnit tests for the pKVM MMU-500 driver");
MODULE_LICENSE("GPL");
