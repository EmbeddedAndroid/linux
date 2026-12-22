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
	/* The banks below ID1.NUMS2CB only do stage 2, at most the host's */
	KUNIT_EXPECT_EQ(test, smmu_cb_s1(&l, FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 4)), 4);
	KUNIT_EXPECT_EQ(test, smmu_cb_s1(&l, FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 25)), 24);

	KUNIT_EXPECT_EQ(test, smmu_layout_init(0, 25, &l), -ENOSPC);
	KUNIT_EXPECT_EQ(test, smmu_layout_init(24, 1, &l), -ENOSPC);
	KUNIT_EXPECT_EQ(test, smmu_layout_init(257, 25, &l), -E2BIG);
	KUNIT_EXPECT_EQ(test, smmu_layout_init(24, 257, &l), -E2BIG);
	KUNIT_EXPECT_EQ(test, smmu_layout_init(1, 2, &l), 0);
	KUNIT_EXPECT_EQ(test, l.cb_host, 1);
}

static void arm_smmu_pkvm_test_boot_shadow(struct kunit *test)
{
	u32 smr[24] = { }, s2cr[24] = { }, cbar[25] = { };
	struct smmu_layout l;

	smmu_layout(test, &l);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, smr, s2cr, cbar));

	/* A bootloader stream on a host bank, and one on the shadow but invalid */
	smr[0] = SMR(0x800);
	s2cr[0] = S2CR(S2CR_TYPE_TRANS, 3);
	s2cr[1] = S2CR(S2CR_TYPE_TRANS, 24);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, smr, s2cr, cbar));

	/* Bypass and fault streams do not use a bank */
	smr[1] = SMR(0x801);
	s2cr[1] = S2CR(S2CR_TYPE_BYPASS, 24);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, smr, s2cr, cbar));
	s2cr[1] = S2CR(S2CR_TYPE_FAULT, 24);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, smr, s2cr, cbar));

	s2cr[1] = S2CR(S2CR_TYPE_TRANS, 24);
	KUNIT_EXPECT_TRUE(test, smmu_boot_uses_shadow(&l, smr, s2cr, cbar));

	/* A host bank nested on the shadow, or on a host bank */
	s2cr[1] = S2CR(S2CR_TYPE_TRANS, 4);
	cbar[4] = CBAR(CBAR_TYPE_S1_TRANS_S2_TRANS, 1) |
		  FIELD_PREP(ARM_SMMU_CBAR_S2CBNDX, 24);
	KUNIT_EXPECT_TRUE(test, smmu_boot_uses_shadow(&l, smr, s2cr, cbar));
	cbar[4] = CBAR(CBAR_TYPE_S1_TRANS_S2_TRANS, 1) |
		  FIELD_PREP(ARM_SMMU_CBAR_S2CBNDX, 5);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, smr, s2cr, cbar));
	/* Stage 2 bypassed: the index means nothing */
	cbar[4] = CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 1) |
		  FIELD_PREP(ARM_SMMU_CBAR_S2CBNDX, 24);
	KUNIT_EXPECT_FALSE(test, smmu_boot_uses_shadow(&l, smr, s2cr, cbar));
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

	/* Only host banks that can do stage 1 get the host's CBAR */
	KUNIT_EXPECT_TRUE(test, smmu_cbar_written(&l, 0));
	l.cb_s1 = 4;
	KUNIT_EXPECT_FALSE(test, smmu_cbar_written(&l, 0));
	KUNIT_EXPECT_FALSE(test, smmu_cbar_written(&l, 3));
	KUNIT_EXPECT_TRUE(test, smmu_cbar_written(&l, 4));
	KUNIT_EXPECT_TRUE(test, smmu_cbar_written(&l, 23));
	KUNIT_EXPECT_FALSE(test, smmu_cbar_written(&l, 24));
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
	KUNIT_EXPECT_EQ(test, smmu_gr1_decode(&l, ARM_SMMU_GR1_CBA2R(23), &n), SMMU_GR1_CBA2R);
	KUNIT_EXPECT_EQ(test, n, 23);

	/* CBA2R: the bank's format only, not 16-bit VMIDs or MONC */
	KUNIT_EXPECT_EQ(test, smmu_filter_cba2r(~0U), ARM_SMMU_CBA2R_VA64);
	KUNIT_EXPECT_EQ(test, smmu_filter_cba2r(0), 0);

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
	u32 blocks = ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG;
	u32 val = smmu_filter_scr0(ARM_SMMU_sCR0_CLIENTPD | ARM_SMMU_sCR0_VMID16EN |
				   ARM_SMMU_sCR0_EXIDENABLE | ARM_SMMU_sCR0_GFRE);

	KUNIT_EXPECT_EQ(test, val, ARM_SMMU_sCR0_GFRE | blocks);

	/* What arm_smmu_device_reset() sets passes */
	KUNIT_EXPECT_EQ(test, smmu_filter_scr0(SMMU_SCR0_HOST), SMMU_SCR0_HOST | blocks);
	/* Global stall (bit 9), force broadcast, BSU and the attribute overrides do not */
	KUNIT_EXPECT_EQ(test, smmu_filter_scr0(BIT(9) | ARM_SMMU_sCR0_FB | ARM_SMMU_sCR0_BSU |
					       GENMASK(29, 16)), blocks);
	KUNIT_EXPECT_EQ(test, smmu_filter_scr0(~0U), SMMU_SCR0_HOST | blocks);
}

static void arm_smmu_pkvm_test_gr0_write(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_sGFSR));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_TLBIVMID));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_TLBIALLNSNH));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_TLBIALLH));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_sTLBGSYNC));
	/* Not sACR unfiltered, sCR2, the NSCR0 alias or an ID register */
	KUNIT_EXPECT_FALSE(test, smmu_gr0_host_write(ARM_SMMU_GR0_sACR));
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

static void arm_smmu_pkvm_test_host_copy(struct kunit *test)
{
	struct arm_smmu_pkvm_smmu *smmu = kunit_kzalloc(test, sizeof(*smmu), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, smmu);
	smmu_layout(test, &smmu->l);
	smmu_host_copy(smmu, ARM_SMMU_GR0_sCR0, ARM_SMMU_sCR0_GFRE, SZ_4K);
	KUNIT_EXPECT_EQ(test, smmu->scr0, ARM_SMMU_sCR0_GFRE);
	smmu_host_copy(smmu, ARM_SMMU_GR0_SMR(23), SMR(5), SZ_4K);
	KUNIT_EXPECT_EQ(test, smmu->smr[23], SMR(5));
	smmu_host_copy(smmu, ARM_SMMU_GR0_S2CR(3), S2CR(S2CR_TYPE_TRANS, 2), SZ_4K);
	KUNIT_EXPECT_EQ(test, smmu->s2cr[3], S2CR(S2CR_TYPE_TRANS, 2));
	smmu_host_copy(smmu, SZ_4K + ARM_SMMU_GR1_CBAR(23), CBAR(CBAR_TYPE_S2_TRANS, 4), SZ_4K);
	KUNIT_EXPECT_EQ(test, smmu->cbar[23], CBAR(CBAR_TYPE_S2_TRANS, 4));

	/* Not the host's: the group, the bank taken, past GR1 */
	smmu_host_copy(smmu, ARM_SMMU_GR0_SMR(24), SMR(6), SZ_4K);
	smmu_host_copy(smmu, ARM_SMMU_GR0_S2CR(24), S2CR(S2CR_TYPE_TRANS, 1), SZ_4K);
	smmu_host_copy(smmu, SZ_4K + ARM_SMMU_GR1_CBAR(24), CBAR(CBAR_TYPE_S2_TRANS, 5), SZ_4K);
	smmu_host_copy(smmu, 2 * SZ_4K + ARM_SMMU_GR1_CBAR(1), CBAR(CBAR_TYPE_S2_TRANS, 6), SZ_4K);
	KUNIT_EXPECT_EQ(test, smmu->smr[24], 0);
	KUNIT_EXPECT_EQ(test, smmu->s2cr[24], 0);
	KUNIT_EXPECT_EQ(test, smmu->cbar[24], 0);
	KUNIT_EXPECT_EQ(test, smmu->cbar[1], 0);
	/* Registers without a copy */
	smmu_host_copy(smmu, ARM_SMMU_GR0_sGFSR, ~0U, SZ_4K);
	smmu_host_copy(smmu, ARM_SMMU_GR0_sACR, ~0U, SZ_4K);
	KUNIT_EXPECT_EQ(test, smmu->scr0, ARM_SMMU_sCR0_GFRE);
	/* GR1 registers of a host bank other than its CBAR */
	smmu_host_copy(smmu, SZ_4K + ARM_SMMU_GR1_CBFRSYNRA(3), ~0U, SZ_4K);
	smmu_host_copy(smmu, SZ_4K + ARM_SMMU_GR1_CBA2R(3), ARM_SMMU_CBA2R_VA64, SZ_4K);
	KUNIT_EXPECT_EQ(test, smmu->cbar[3], 0);

	/* No layout: no group and no bank is the host's */
	memset(&smmu->l, 0, sizeof(smmu->l));
	smmu_host_copy(smmu, ARM_SMMU_GR0_SMR(0), SMR(7), SZ_4K);
	smmu_host_copy(smmu, ARM_SMMU_GR0_S2CR(0), S2CR(S2CR_TYPE_TRANS, 1), SZ_4K);
	smmu_host_copy(smmu, SZ_4K + ARM_SMMU_GR1_CBAR(0), CBAR(CBAR_TYPE_S2_TRANS, 7), SZ_4K);
	KUNIT_EXPECT_EQ(test, smmu->smr[0], 0);
	KUNIT_EXPECT_EQ(test, smmu->s2cr[0], 0);
	KUNIT_EXPECT_EQ(test, smmu->cbar[0], 0);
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
	/* Addresses no wider than the shadow: 48-bit IAS and OAS read as 40 */
	l.shadow_ias = 40;
	KUNIT_EXPECT_EQ(test, smmu_filter_id(&l, ARM_SMMU_GR0_ID2,
					     FIELD_PREP(ARM_SMMU_ID2_IAS, 5) |
					     FIELD_PREP(ARM_SMMU_ID2_OAS, 5)),
			FIELD_PREP(ARM_SMMU_ID2_IAS, 2) | FIELD_PREP(ARM_SMMU_ID2_OAS, 2));
	/* Narrower ones are kept */
	KUNIT_EXPECT_EQ(test, smmu_filter_id(&l, ARM_SMMU_GR0_ID2,
					     FIELD_PREP(ARM_SMMU_ID2_IAS, 1)),
			FIELD_PREP(ARM_SMMU_ID2_IAS, 1));
	KUNIT_EXPECT_EQ(test, smmu_filter_id(&l, ARM_SMMU_GR0_ID7, 0x21), 0x21);
}

static void arm_smmu_pkvm_test_id_ok(struct kunit *test)
{
	/* 2^(7+1) pages of global space, 25 banks: 281 pages */
	u32 id0 = ARM_SMMU_ID0_SMS | ARM_SMMU_ID0_S2TS | ARM_SMMU_ID0_NTS |
		  ARM_SMMU_ID0_CTTW | ARM_SMMU_ID0_ATOSNS |
		  FIELD_PREP(ARM_SMMU_ID0_NUMSMRG, 24);
	u32 id2 = ARM_SMMU_ID2_PTFS_4K;
	u32 id1 = FIELD_PREP(ARM_SMMU_ID1_NUMPAGENDXB, 7) |
		  FIELD_PREP(ARM_SMMU_ID1_NUMCB, 25);
	u64 size = 512 * SZ_4K;

	KUNIT_EXPECT_TRUE(test, smmu_id_ok(id0, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0, id1 | ARM_SMMU_ID1_PAGESIZE, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 | ARM_SMMU_ID0_EXIDS, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 & ~ARM_SMMU_ID0_SMS, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 & ~ARM_SMMU_ID0_NUMSMRG, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 & ~ARM_SMMU_ID0_NTS, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 & ~ARM_SMMU_ID0_S2TS, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 & ~ARM_SMMU_ID0_CTTW, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0 & ~ARM_SMMU_ID0_ATOSNS, id1, id2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0, id1, ARM_SMMU_ID2_PTFS_64K, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0, id1, id2, 280 * SZ_4K, SZ_4K));
	/* No stage-1 bank left for the host once bank 24 is taken */
	KUNIT_EXPECT_TRUE(test, smmu_id_ok(id0, id1 | FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 23), id2,
					   size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0, id1 | FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 24), id2,
					    size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_id_ok(id0, id1 | FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 26), id2,
					    size, SZ_4K));
	KUNIT_EXPECT_TRUE(test, smmu_id_ok(id0, id1, id2, 281 * SZ_4K, SZ_4K));

	KUNIT_EXPECT_EQ(test, smmu_id_size_to_bits(0), 32);
	KUNIT_EXPECT_EQ(test, smmu_id_size_to_bits(1), 36);
	KUNIT_EXPECT_EQ(test, smmu_id_size_to_bits(5), 48);
	KUNIT_EXPECT_EQ(test, smmu_id_size_to_bits(7), 48);
}

static void arm_smmu_pkvm_test_rev(struct kunit *test)
{
#define ID7(major, minor)	(FIELD_PREP(ARM_SMMU_ID7_MAJOR, (major)) |	\
				 FIELD_PREP(ARM_SMMU_ID7_MINOR, (minor)))
	/* Erratum 841119 is fixed in r2p2 */
	KUNIT_EXPECT_FALSE(test, smmu_rev_ok(ID7(0, 0)));
	KUNIT_EXPECT_FALSE(test, smmu_rev_ok(ID7(1, 0)));
	KUNIT_EXPECT_FALSE(test, smmu_rev_ok(ID7(1, 2)));
	KUNIT_EXPECT_FALSE(test, smmu_rev_ok(ID7(2, 1)));
	KUNIT_EXPECT_TRUE(test, smmu_rev_ok(ID7(2, 2)));
	KUNIT_EXPECT_TRUE(test, smmu_rev_ok(ID7(2, 4)));
	KUNIT_EXPECT_TRUE(test, smmu_rev_ok(ID7(3, 0)));
#undef ID7
}

/* The decision the kernel makes before registering: each check declines */
static void arm_smmu_pkvm_test_ids_ok(struct kunit *test)
{
	u32 id0 = ARM_SMMU_ID0_SMS | ARM_SMMU_ID0_S2TS | ARM_SMMU_ID0_NTS |
		  ARM_SMMU_ID0_CTTW | ARM_SMMU_ID0_ATOSNS |
		  FIELD_PREP(ARM_SMMU_ID0_NUMSMRG, 24);
	u32 id1 = FIELD_PREP(ARM_SMMU_ID1_NUMPAGENDXB, 7) |
		  FIELD_PREP(ARM_SMMU_ID1_NUMCB, 25);
	u32 id2 = ARM_SMMU_ID2_PTFS_4K;
	u32 r2p2 = FIELD_PREP(ARM_SMMU_ID7_MAJOR, 2) | FIELD_PREP(ARM_SMMU_ID7_MINOR, 2);
	u32 r2p1 = FIELD_PREP(ARM_SMMU_ID7_MAJOR, 2) | FIELD_PREP(ARM_SMMU_ID7_MINOR, 1);
	u64 size = 512 * SZ_4K;

	KUNIT_EXPECT_TRUE(test, smmu_ids_ok(id0, id1, id2, r2p2, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_ids_ok(id0, id1 | ARM_SMMU_ID1_PAGESIZE, id2, r2p2,
					     size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_ids_ok(id0 & ~ARM_SMMU_ID0_CTTW, id1, id2, r2p2,
					     size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_ids_ok(id0, id1, id2, r2p1, size, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_ids_ok(id0, id1, id2, r2p2, 280 * SZ_4K, SZ_4K));
}

static void arm_smmu_pkvm_test_shadow_bits(struct kunit *test)
{
	unsigned int ias = 48, oas = 48;

	/* IAS 48 bits, OAS 40: an identity map needs no more than 40 */
	smmu_shadow_bits(FIELD_PREP(ARM_SMMU_ID2_IAS, 5) |
			 FIELD_PREP(ARM_SMMU_ID2_OAS, 2), &ias, &oas);
	KUNIT_EXPECT_EQ(test, oas, 40);
	KUNIT_EXPECT_EQ(test, ias, 40);
	/* Lowered by each instance, never raised */
	smmu_shadow_bits(FIELD_PREP(ARM_SMMU_ID2_IAS, 1) |
			 FIELD_PREP(ARM_SMMU_ID2_OAS, 5), &ias, &oas);
	KUNIT_EXPECT_EQ(test, ias, 36);
	KUNIT_EXPECT_EQ(test, oas, 40);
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
	s[1].size = SZ_64K + SZ_2K;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 2, SZ_4K), -EINVAL);
	s[1].size = SZ_64K;
	s[1].base = 0;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 2, SZ_4K), -EINVAL);
	/* A range that wraps */
	s[1].base = -(u64)SZ_64K + SZ_4K;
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
	/* More banks than an SMMU can have, in a space that would hold them */
	s->size = SZ_4M;
	s->nr_cb = 257;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->size = SZ_256K;
	s->nr_cb = 25;
	/* Halves of whole pages */
	s->size = 5 * SZ_64K + SZ_4K;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->size = SZ_256K;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), 0);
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
	u32 blocks = ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG;

	/* Parked: left alone, invalidated when next armed */
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(false, false, true, 0), SMMU_FLUSH_NONE);
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(false, false, false, 0), SMMU_FLUSH_NONE);
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(true, true, false, 0), SMMU_FLUSH_INVAL);
	/* Blocked: nothing translates while the block holds */
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(true, false, true, blocks), SMMU_FLUSH_NONE);
	/* A held block lost to a reset or a power loss is blocked again */
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(true, false, true, ARM_SMMU_sCR0_CLIENTPD),
			SMMU_FLUSH_BLOCK);
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(true, false, true, 0), SMMU_FLUSH_BLOCK);
	/* A block that did not take is tried again, and fails the change */
	KUNIT_EXPECT_EQ(test, smmu_gated_flush_act(true, false, false, blocks), SMMU_FLUSH_BLOCK);
}

static void arm_smmu_pkvm_test_gated_parked(struct kunit *test)
{
	/* Parked: reads and fault clears leave it parked */
	KUNIT_EXPECT_TRUE(test, smmu_gated_parked_access(true, false, false, ARM_SMMU_GR0_sCR0));
	KUNIT_EXPECT_TRUE(test, smmu_gated_parked_access(true, false, false, ARM_SMMU_GR0_sGFSR));
	KUNIT_EXPECT_TRUE(test, smmu_gated_parked_access(true, false, true, ARM_SMMU_GR0_sGFSR));
	/* The host programs it again */
	KUNIT_EXPECT_FALSE(test, smmu_gated_parked_access(true, false, true, ARM_SMMU_GR0_SMR(0)));
	KUNIT_EXPECT_FALSE(test, smmu_gated_parked_access(true, false, true, ARM_SMMU_GR0_sCR0));
	/* In use, as after a block that did not take, or never armed */
	KUNIT_EXPECT_FALSE(test, smmu_gated_parked_access(true, true, false, ARM_SMMU_GR0_sCR0));
	KUNIT_EXPECT_FALSE(test, smmu_gated_parked_access(false, false, false, ARM_SMMU_GR0_ID0));
}

static void arm_smmu_pkvm_test_block_held(struct kunit *test)
{
	u32 blocks = ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG;

	KUNIT_EXPECT_TRUE(test, smmu_block_held(0, 25, 0, blocks, true));
	/* An SMMU that does not answer */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 0, 0, 0, true));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(-ETIMEDOUT, 25, 0, blocks, true));
	/* No stream match registers to block with */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 0, 0, blocks, true));
	/* A group still matches */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, ARM_SMMU_SMR_VALID, blocks, true));
	/* Reset: translation off, or unmatched streams bypass */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, ARM_SMMU_sCR0_CLIENTPD, true));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, blocks | ARM_SMMU_sCR0_CLIENTPD, true));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, ARM_SMMU_sCR0_SMCFCFG, true));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, ARM_SMMU_sCR0_USFCFG, true));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, ~0U, true));
	/* Faults still reported */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, blocks | ARM_SMMU_sCR0_GFRE, true));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, blocks | ARM_SMMU_sCR0_GFIE, true));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, blocks | ARM_SMMU_sCR0_GCFGFRE, true));
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, blocks | ARM_SMMU_sCR0_GCFGFIE, true));
	/* The shadow bank did not take the empty table */
	KUNIT_EXPECT_FALSE(test, smmu_block_held(0, 25, 0, blocks, false));

	/* Stream indexing: no group to block with */
	KUNIT_EXPECT_EQ(test, smmu_block_groups(ARM_SMMU_ID0_SMS |
						FIELD_PREP(ARM_SMMU_ID0_NUMSMRG, 25)), 25);
	KUNIT_EXPECT_EQ(test, smmu_block_groups(FIELD_PREP(ARM_SMMU_ID0_NUMSMRG, 25)), 0);
}

static void arm_smmu_pkvm_test_gated_id(struct kunit *test)
{
	u32 id1 = FIELD_PREP(ARM_SMMU_ID1_NUMPAGENDXB, 4) | FIELD_PREP(ARM_SMMU_ID1_NUMCB, 25);

	/* 32 global pages and 25 banks in a 256 KiB space */
	KUNIT_EXPECT_TRUE(test, smmu_gated_id_ok(id1, SZ_256K, 25, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_gated_id_ok(id1, SZ_256K, 24, SZ_4K));
	KUNIT_EXPECT_FALSE(test, smmu_gated_id_ok(id1, SZ_512K, 25, SZ_4K));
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
	KUNIT_CASE(arm_smmu_pkvm_test_host_copy),
	KUNIT_CASE(arm_smmu_pkvm_test_id),
	KUNIT_CASE(arm_smmu_pkvm_test_id_ok),
	KUNIT_CASE(arm_smmu_pkvm_test_ids_ok),
	KUNIT_CASE(arm_smmu_pkvm_test_rev),
	KUNIT_CASE(arm_smmu_pkvm_test_shadow_bits),
	KUNIT_CASE(arm_smmu_pkvm_test_instances),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_instance),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_boot),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_flush),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_parked),
	KUNIT_CASE(arm_smmu_pkvm_test_block_held),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_id),
	{}
};

static struct kunit_suite arm_smmu_pkvm_test_suite = {
	.name = "arm_smmu_pkvm",
	.test_cases = arm_smmu_pkvm_test_cases,
};

kunit_test_suite(arm_smmu_pkvm_test_suite);

MODULE_DESCRIPTION("KUnit tests for the pKVM MMU-500 driver");
MODULE_LICENSE("GPL");
