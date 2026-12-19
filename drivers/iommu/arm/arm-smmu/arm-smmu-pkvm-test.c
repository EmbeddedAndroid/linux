// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the register rules of the pKVM MMU-500 driver.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <kunit/test.h>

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
		.cba2r	= ARM_SMMU_CBA2R_VA64,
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
	/* The AArch32 format reads the same VTCR differently */
	r = ok;
	r.cba2r = 0;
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

/* The Eliza apps SMMU, 192 groups and 112 banks */
#define ELIZA_NR_SMR	192
#define ELIZA_NR_CB	112

struct smmu_image {
	u32 smr[SMMU_MAX_ENTRIES];
	u32 s2cr[SMMU_MAX_ENTRIES];
	u32 cbar[SMMU_MAX_ENTRIES];
	u32 sec[ARM_SMMU_PKVM_MAX_SECURE];
};

/*
 * The secure world's display and codec streams as OP-TEE leaves them:
 * groups 188 to 191, banks 108 to 111, VMIDs 0xf0 to 0xf3.
 */
static struct smmu_image *smmu_eliza_image(struct kunit *test)
{
	static const u32 sec[] = { 0x801, 0x41941, 0x1944, 0x1943 };
	struct smmu_image *im;
	u32 i;

	im = kunit_kzalloc(test, sizeof(*im), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, im);
	for (i = 0; i < ARRAY_SIZE(sec); i++) {
		im->sec[i] = sec[i];
		im->smr[188 + i] = ARM_SMMU_SMR_VALID | sec[i];
		im->s2cr[188 + i] = S2CR(S2CR_TYPE_TRANS, 108 + i);
		im->cbar[108 + i] = CBAR(CBAR_TYPE_S2_TRANS, 0xf0 + i);
	}
	/* A bootloader stream on a host bank */
	im->smr[0] = SMR(0x800);
	im->s2cr[0] = S2CR(S2CR_TYPE_TRANS, 3);
	return im;
}

static int smmu_eliza_layout(struct smmu_image *im, u32 nr_sec, struct smmu_layout *l)
{
	return smmu_layout_secure(l, ELIZA_NR_SMR, ELIZA_NR_CB, im->sec, nr_sec,
				  im->smr, im->s2cr, im->cbar);
}

static void arm_smmu_pkvm_test_secure_layout(struct kunit *test)
{
	struct smmu_image *im = smmu_eliza_image(test);
	struct smmu_layout l;

	/* Without the secure streams the shadow bank would be one of theirs */
	KUNIT_ASSERT_EQ(test, smmu_eliza_layout(im, 0, &l), 0);
	KUNIT_EXPECT_EQ(test, l.cb_shadow, 111);
	KUNIT_EXPECT_TRUE(test, smmu_boot_uses_shadow(&l, im->smr, im->s2cr));

	KUNIT_ASSERT_EQ(test, smmu_eliza_layout(im, 4, &l), 0);
	KUNIT_EXPECT_EQ(test, l.smr_host, 188);
	KUNIT_EXPECT_EQ(test, l.cb_shadow, 107);
	KUNIT_EXPECT_EQ(test, l.cb_host, 107);
	KUNIT_EXPECT_EQ(test, l.vmid_shadow, 255);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, im->smr, im->s2cr));

	/* A host group on a secure bank */
	im->smr[1] = SMR(0x1940);
	im->s2cr[1] = S2CR(S2CR_TYPE_TRANS, 110);
	KUNIT_EXPECT_TRUE(test, smmu_boot_uses_shadow(&l, im->smr, im->s2cr));
	im->s2cr[1] = S2CR(S2CR_TYPE_TRANS, 107);
	KUNIT_EXPECT_TRUE(test, smmu_boot_uses_shadow(&l, im->smr, im->s2cr));
}

static void arm_smmu_pkvm_test_secure_shared(struct kunit *test)
{
	struct smmu_image *im = smmu_eliza_image(test);
	struct smmu_layout l;

	/* Two streams on one bank: three banks, the shadow below them */
	im->s2cr[191] = S2CR(S2CR_TYPE_TRANS, 110);
	im->s2cr[190] = S2CR(S2CR_TYPE_TRANS, 109);
	im->s2cr[189] = S2CR(S2CR_TYPE_TRANS, 109);
	im->s2cr[188] = S2CR(S2CR_TYPE_TRANS, 111);
	im->cbar[108] = 0;
	KUNIT_ASSERT_EQ(test, smmu_eliza_layout(im, 4, &l), 0);
	KUNIT_EXPECT_EQ(test, l.smr_host, 188);
	KUNIT_EXPECT_EQ(test, l.cb_shadow, 108);

	/* A secure VMID that is the top one */
	im->cbar[110] = CBAR(CBAR_TYPE_S2_TRANS, 255);
	im->cbar[111] = CBAR(CBAR_TYPE_S2_TRANS, 254);
	KUNIT_ASSERT_EQ(test, smmu_eliza_layout(im, 4, &l), 0);
	KUNIT_EXPECT_EQ(test, l.vmid_shadow, 253);
}

static void arm_smmu_pkvm_test_secure_refused(struct kunit *test)
{
	struct smmu_image *im;
	struct smmu_layout l;
	u32 i;

	/* Not the top groups */
	im = smmu_eliza_image(test);
	im->smr[187] = im->smr[191];
	im->s2cr[187] = im->s2cr[191];
	im->smr[191] = 0;
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EBUSY);

	/* Not the top banks */
	im = smmu_eliza_image(test);
	im->s2cr[191] = S2CR(S2CR_TYPE_TRANS, 105);
	im->cbar[105] = im->cbar[111];
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EBUSY);

	/* Bypass, fault, a bank that does stage 1, a bank out of range */
	im = smmu_eliza_image(test);
	im->s2cr[189] = S2CR(S2CR_TYPE_BYPASS, 109);
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EBUSY);
	im->s2cr[189] = S2CR(S2CR_TYPE_FAULT, 109);
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EBUSY);
	im->s2cr[189] = S2CR(S2CR_TYPE_TRANS, 109);
	im->cbar[109] = CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 0xf1);
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EBUSY);
	im->cbar[109] = CBAR(CBAR_TYPE_S2_TRANS, 0xf1);
	im->s2cr[189] = S2CR(S2CR_TYPE_TRANS, 200);
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EBUSY);

	/* A stream not programmed, invalid, with another mask, or twice */
	im = smmu_eliza_image(test);
	im->smr[190] &= ~ARM_SMMU_SMR_VALID;
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EBUSY);
	im->smr[190] = ARM_SMMU_SMR_VALID | 0x41944;
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EBUSY);
	im->smr[190] = ARM_SMMU_SMR_VALID | 0x1944;
	im->smr[5] = im->smr[190];
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EBUSY);

	/* The same stream declared twice */
	im = smmu_eliza_image(test);
	im->sec[3] = im->sec[2];
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EINVAL);
	/* Two declared streams one stream could match, each on its own group */
	im = smmu_eliza_image(test);
	im->sec[3] = 0x1945;
	im->smr[191] = ARM_SMMU_SMR_VALID | 0x1945;
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EINVAL);
	im->sec[3] = 0x61940;
	im->smr[191] = ARM_SMMU_SMR_VALID | 0x61940;
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), -EINVAL);

	/* No group or bank left to the host */
	im = smmu_eliza_image(test);
	KUNIT_EXPECT_EQ(test, smmu_layout_secure(&l, 4, ELIZA_NR_CB, im->sec, 4,
						 im->smr, im->s2cr, im->cbar), -ENOSPC);
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, ARM_SMMU_PKVM_MAX_SECURE + 1, &l),
			-ENOSPC);
	/* Four secure banks of five leave none to the host */
	for (i = 0; i < 4; i++) {
		im->s2cr[188 + i] = S2CR(S2CR_TYPE_TRANS, 1 + i);
		im->cbar[1 + i] = CBAR(CBAR_TYPE_S2_TRANS, 0xf0 + i);
	}
	KUNIT_EXPECT_EQ(test, smmu_layout_secure(&l, ELIZA_NR_SMR, 5, im->sec, 4,
						 im->smr, im->s2cr, im->cbar), -ENOSPC);
}

static void arm_smmu_pkvm_test_secure_masked_id(struct kunit *test)
{
	struct smmu_image *im = smmu_eliza_image(test);
	struct smmu_layout l;

	/* ID bit 2 is under the mask: kept by the hardware, not in the DT */
	im->smr[189] = ARM_SMMU_SMR_VALID | 0x41945;
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), 0);
	/* And the other way round */
	im->smr[189] = ARM_SMMU_SMR_VALID | 0x41941;
	im->sec[1] = 0x41945;
	KUNIT_EXPECT_EQ(test, smmu_eliza_layout(im, 4, &l), 0);
}

static void arm_smmu_pkvm_test_secure_stream(struct kunit *test)
{
	const u32 two[] = { 0x1941, 0x4 }, big[] = { 0x8000, 0 }, wide[] = { 0x1941, 0x8000 };
	u32 v;

	KUNIT_EXPECT_EQ(test, smmu_secure_stream(two, 2, 0x7f, &v), 0);
	KUNIT_EXPECT_EQ(test, v, 0x41941);
	/* One cell: the SMMU's stream-match-mask */
	KUNIT_EXPECT_EQ(test, smmu_secure_stream(two, 1, 0x400, &v), 0);
	KUNIT_EXPECT_EQ(test, v, 0x4001941);
	KUNIT_EXPECT_EQ(test, smmu_secure_stream(two, 1, 0, &v), 0);
	KUNIT_EXPECT_EQ(test, v, 0x1941);
	/* The masked ID bits are dropped */
	KUNIT_EXPECT_EQ(test, smmu_secure_stream((const u32 []){ 0x1945, 0x4 }, 2, 0, &v), 0);
	KUNIT_EXPECT_EQ(test, v, 0x41941);

	KUNIT_EXPECT_EQ(test, smmu_secure_stream(two, 0, 0, &v), -EINVAL);
	KUNIT_EXPECT_EQ(test, smmu_secure_stream(two, 3, 0, &v), -EINVAL);
	KUNIT_EXPECT_EQ(test, smmu_secure_stream(big, 2, 0, &v), -EINVAL);
	KUNIT_EXPECT_EQ(test, smmu_secure_stream(wide, 2, 0, &v), -EINVAL);
	KUNIT_EXPECT_EQ(test, smmu_secure_stream(two, 1, 0x8000, &v), -EINVAL);
}

static void arm_smmu_pkvm_test_secure_kept(struct kunit *test)
{
	u32 smr = ARM_SMMU_SMR_VALID | 0x41941, s2cr = S2CR(S2CR_TYPE_TRANS, 108);
	u32 cbar = CBAR(CBAR_TYPE_S2_TRANS, 0xf0), sctlr = ARM_SMMU_SCTLR_M;

	KUNIT_EXPECT_TRUE(test, smmu_secure_kept(smr, s2cr, cbar, smr, s2cr, cbar, sctlr));
	KUNIT_EXPECT_TRUE(test, smmu_secure_kept(smr, s2cr, cbar, smr | 0x4, s2cr, cbar,
						 sctlr | ARM_SMMU_SCTLR_CFIE));
	/* What a reset may leave */
	KUNIT_EXPECT_FALSE(test, smmu_secure_kept(smr, s2cr, cbar, 0, s2cr, cbar, sctlr));
	KUNIT_EXPECT_FALSE(test, smmu_secure_kept(smr, s2cr, cbar, ARM_SMMU_SMR_VALID | 0x7fff0000,
						  s2cr, cbar, sctlr));
	KUNIT_EXPECT_FALSE(test, smmu_secure_kept(smr, s2cr, cbar, smr,
						  S2CR(S2CR_TYPE_BYPASS, 0), cbar, sctlr));
	KUNIT_EXPECT_FALSE(test, smmu_secure_kept(smr, s2cr, cbar, smr, s2cr,
						  CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 0), sctlr));
	KUNIT_EXPECT_FALSE(test, smmu_secure_kept(smr, s2cr, cbar, smr, s2cr, cbar, 0));
}

static void arm_smmu_pkvm_test_secure_smr(struct kunit *test)
{
	static const u32 sec[] = { 0x801, 0x41941 };

	KUNIT_EXPECT_EQ(test, smmu_filter_smr(sec, 2, SMR(0x800)), SMR(0x800));
	KUNIT_EXPECT_EQ(test, smmu_filter_smr(sec, 2, SMR(0x801)), 0x801);
	/* The host's mask or the secure world's makes them overlap */
	KUNIT_EXPECT_EQ(test, smmu_filter_smr(sec, 2, SMR(0x800) | 0x10000), 0x10800);
	KUNIT_EXPECT_EQ(test, smmu_filter_smr(sec, 2, SMR(0x1945)), 0x1945);
	KUNIT_EXPECT_EQ(test, smmu_filter_smr(sec, 2, SMR(0x1940)), SMR(0x1940));
	KUNIT_EXPECT_EQ(test, smmu_filter_smr(sec, 2, SMR(0x1900) | 0x7f0000), 0x7f1900);
	/* Bit 15 is not matched */
	KUNIT_EXPECT_EQ(test, smmu_filter_smr(sec, 2, SMR(0x8801)), 0x8801);
	/* Invalid stays invalid, no secure stream changes nothing */
	KUNIT_EXPECT_EQ(test, smmu_filter_smr(sec, 2, 0x801), 0x801);
	KUNIT_EXPECT_EQ(test, smmu_filter_smr(sec, 0, SMR(0x801)), SMR(0x801));
}

static void arm_smmu_pkvm_test_secure_instances(struct kunit *test)
{
	struct arm_smmu_pkvm_smmu *s;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->base = 0x15000000;
	s->size = SZ_1M;
	s->nr_secure = 1;
	s->secure[0] = 0x41941;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), 0);
	s->secure[0] = SMR(0x1941);
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->secure[0] = 0x9941;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->secure[0] = 0x41941;
	s->nr_secure = ARM_SMMU_PKVM_MAX_SECURE + 1;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);

	/* None on a power-gated instance */
	s->nr_secure = 1;
	s->base = 0x3da0000;
	s->size = SZ_256K;
	s->nr_cb = 25;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->nr_secure = 0;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), 0);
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
	KUNIT_CASE(arm_smmu_pkvm_test_secure_layout),
	KUNIT_CASE(arm_smmu_pkvm_test_secure_shared),
	KUNIT_CASE(arm_smmu_pkvm_test_secure_refused),
	KUNIT_CASE(arm_smmu_pkvm_test_secure_masked_id),
	KUNIT_CASE(arm_smmu_pkvm_test_secure_stream),
	KUNIT_CASE(arm_smmu_pkvm_test_secure_kept),
	KUNIT_CASE(arm_smmu_pkvm_test_secure_smr),
	KUNIT_CASE(arm_smmu_pkvm_test_secure_instances),
	{}
};

static struct kunit_suite arm_smmu_pkvm_test_suite = {
	.name = "arm-smmu-pkvm",
	.test_cases = arm_smmu_pkvm_test_cases,
};

kunit_test_suite(arm_smmu_pkvm_test_suite);

MODULE_DESCRIPTION("KUnit tests for the pKVM MMU-500 driver");
MODULE_LICENSE("GPL");
