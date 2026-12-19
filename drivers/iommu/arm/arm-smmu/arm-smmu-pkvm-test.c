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
	KUNIT_EXPECT_EQ(test, l.vmid_shadow, 255);
	KUNIT_EXPECT_EQ(test, l.host_vmids, 255);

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
	u32 cbar = CBAR(CBAR_TYPE_S2_TRANS, 255);
	struct smmu_layout l;

	smmu_layout(test, &l);
	KUNIT_EXPECT_TRUE(test, smmu_shadow_intact(&l, cbar, 0x81234000, 0x81234000));
	/* Ignored writes, or a bank that lost its state */
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, 0, 0, 0x81234000));
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, cbar, 0, 0x81234000));
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, CBAR(CBAR_TYPE_S2_TRANS, 1),
						    0x81234000, 0x81234000));
	KUNIT_EXPECT_FALSE(test, smmu_shadow_intact(&l, CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 255),
						    0x81234000, 0x81234000));
}

static void arm_smmu_pkvm_test_cbar(struct kunit *test)
{
	struct smmu_layout l;
	u32 irq = FIELD_PREP(ARM_SMMU_CBAR_IRPTNDX, 7);
	u32 nested = irq | FIELD_PREP(ARM_SMMU_CBAR_TYPE, CBAR_TYPE_S1_TRANS_S2_TRANS) |
		     FIELD_PREP(ARM_SMMU_CBAR_S2CBNDX, 24);

	smmu_layout(test, &l);
	/* Every stage-1 bank is nested on the shadow, its interrupt kept */
	KUNIT_EXPECT_EQ(test, smmu_filter_cbar(&l, irq | CBAR(CBAR_TYPE_S1_TRANS_S2_BYPASS, 0)),
			nested);
	KUNIT_EXPECT_EQ(test, smmu_filter_cbar(&l, irq | CBAR(CBAR_TYPE_S1_TRANS_S2_FAULT, 3)),
			nested);
	KUNIT_EXPECT_EQ(test, smmu_filter_cbar(&l, irq | CBAR(CBAR_TYPE_S1_TRANS_S2_TRANS, 3) |
						   FIELD_PREP(ARM_SMMU_CBAR_S2CBNDX, 5)),
			nested);

	/* A stage-2 bank keeps its VMID, but never the shadow's */
	KUNIT_EXPECT_EQ(test, smmu_filter_cbar(&l, CBAR(CBAR_TYPE_S2_TRANS, 5)),
			CBAR(CBAR_TYPE_S2_TRANS, 5));
	KUNIT_EXPECT_NE(test, FIELD_GET(ARM_SMMU_CBAR_VMID,
					smmu_filter_cbar(&l, CBAR(CBAR_TYPE_S2_TRANS, 255))),
			255);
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
	/* Host stage-2 banks cannot be nested */
	KUNIT_EXPECT_EQ(test, smmu_filter_s2cr(&l, cbar, S2CR(S2CR_TYPE_TRANS, 4)), fault);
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
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_sGFSR));
	KUNIT_EXPECT_TRUE(test, smmu_gr0_host_write(ARM_SMMU_GR0_sTLBGSYNC));
	/* Not sCR2, the NSCR0 alias or an ID register */
	KUNIT_EXPECT_FALSE(test, smmu_gr0_host_write(0x8));
	KUNIT_EXPECT_FALSE(test, smmu_gr0_host_write(0x400));
	KUNIT_EXPECT_FALSE(test, smmu_gr0_host_write(ARM_SMMU_GR0_ID0));
}

static void arm_smmu_pkvm_test_id(struct kunit *test)
{
	u32 id0 = ARM_SMMU_ID0_NTS | FIELD_PREP(ARM_SMMU_ID0_NUMSMRG, 24);
	u32 id1 = FIELD_PREP(ARM_SMMU_ID1_NUMCB, 25) | FIELD_PREP(ARM_SMMU_ID1_NUMS2CB, 25);
	struct smmu_layout l;

	smmu_layout(test, &l);
	KUNIT_EXPECT_EQ(test, smmu_filter_id(&l, ARM_SMMU_GR0_ID0, id0), id0);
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
	struct arm_smmu_pkvm_power *p;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	p = &s->power;
	/* The Eliza Adreno SMMU and GPU clock controller */
	s->base = 0x3da0000;
	s->size = SZ_256K;
	s->nr_cb = 25;
	p->vote = 0x3d97000;
	p->gdscr = 0x3d99110;
	p->gds_hw_ctrl = 0x3d99124;
	p->bcr = 0x3d9910c;
	KUNIT_EXPECT_TRUE(test, smmu_power_gated(s));
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), 0);

	/* Its banks must fit the upper half of its space */
	s->nr_cb = 33;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->nr_cb = 1;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->nr_cb = 25;
	/* The GDSC and block reset share a page, apart from the vote */
	p->bcr = 0x3d9a10c;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	p->bcr = 0x3d9910c;
	p->vote = 0x3d99000;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	p->vote = 0x3d97002;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	p->vote = 0x3d97000;
	p->vote_bit = 31;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	p->vote_bit = 0;
	/* Power controls inside an SMMU */
	p->vote = 0x3da2000;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	p->vote = 0x3d97000;
	/* Halves of whole pages */
	s->size = 5 * SZ_64K + SZ_4K;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), -EINVAL);
	s->size = SZ_256K;
	KUNIT_EXPECT_EQ(test, smmu_check_instances(s, 1, SZ_4K), 0);
}

static void arm_smmu_pkvm_test_gated_power(struct kunit *test)
{
	u32 on = SMMU_GDS_HW_CTRL_PWR_ON;

	KUNIT_EXPECT_TRUE(test, smmu_gated_powered(on, 0));
	KUNIT_EXPECT_FALSE(test, smmu_gated_powered(0, 0));
	KUNIT_EXPECT_FALSE(test, smmu_gated_powered(on, SMMU_BCR_BLK_ARES));
	KUNIT_EXPECT_TRUE(test, smmu_gated_reachable(on, 0, BIT(0)));
	KUNIT_EXPECT_FALSE(test, smmu_gated_reachable(on, 0, SMMU_VOTE_CLK_OFF | BIT(0)));
	KUNIT_EXPECT_FALSE(test, smmu_gated_reachable(0, 0, 0));

	/* The host cannot hand the GDSC to hardware or touch other votes */
	KUNIT_EXPECT_EQ(test, smmu_gdscr_filter(0, SMMU_GDSCR_HW_CONTROL | 0x00222801),
			0x00000801);
	KUNIT_EXPECT_EQ(test, smmu_gdscr_filter(0x00222ff8, 0x00fff001), 0x002227f9);
	KUNIT_EXPECT_EQ(test, smmu_gdscr_filter(SMMU_GDSCR_RETAIN_FF, 0), 0);
	KUNIT_EXPECT_EQ(test, smmu_gdscr_filter(0, SMMU_GDSCR_SW_OVERRIDE | 0xf0), 0);
	KUNIT_EXPECT_EQ(test, smmu_gdscr_filter(0x80000000 | SMMU_GDSCR_HW_CONTROL |
						SMMU_GDSCR_SW_OVERRIDE, 0x1),
			0x80000001);
	KUNIT_EXPECT_EQ(test, smmu_vote_filter(0x80000006, 0x1, 0), 0x80000007);
	KUNIT_EXPECT_EQ(test, smmu_vote_filter(0x7, 0x0, 0), 0x6);
	KUNIT_EXPECT_EQ(test, smmu_vote_filter(0x6, 0xffffffff, 1), 0x6);
	/* The hypervisor's reset is hidden, the host's shown, the rest kept */
	KUNIT_EXPECT_EQ(test, smmu_bcr_filter(0x5, false), 0x4);
	KUNIT_EXPECT_EQ(test, smmu_bcr_filter(0x4, true), 0x5);
	KUNIT_EXPECT_EQ(test, smmu_bcr_filter(0x1, true), 0x1);
}

static void arm_smmu_pkvm_test_gated_settle(struct kunit *test)
{
	/* In reset: nothing reaches memory through it */
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(false, false, false, false, true),
			SMMU_SETTLE_NONE);
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(true, true, false, false, true),
			SMMU_SETTLE_NONE);
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(true, true, true, false, true),
			SMMU_SETTLE_NONE);
	/* Powered off by the host, held on by another voter: the reset stays */
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(true, true, true, false, false),
			SMMU_SETTLE_NONE);
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(true, true, true, false, true),
			SMMU_SETTLE_NONE);

	/* Out of reset: armed, blocked or back in reset */
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(true, false, false, false, false),
			SMMU_SETTLE_ARM);
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(true, false, false, true, true),
			SMMU_SETTLE_ARM);
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(true, false, false, true, false),
			SMMU_SETTLE_NONE);

	/* The host lifted its reset: the hypervisor's goes to arm it */
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(true, false, true, false, false),
			SMMU_SETTLE_RELEASE);
	KUNIT_EXPECT_EQ(test, smmu_settle_decide(true, false, true, true, true),
			SMMU_SETTLE_RELEASE);
}

static void arm_smmu_pkvm_test_gated_powerup(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, smmu_powerup_release(false, true, false));
	/* Armed under the hypervisor's clock vote instead */
	KUNIT_EXPECT_FALSE(test, smmu_powerup_release(true, true, false));
	/* The host's own reset stays, as on bare metal */
	KUNIT_EXPECT_FALSE(test, smmu_powerup_release(false, true, true));
	KUNIT_EXPECT_FALSE(test, smmu_powerup_release(false, false, false));
}

static void arm_smmu_pkvm_test_gated_pending(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, smmu_powerup_pending(false, true, false, false));
	/* The host asked the domain off */
	KUNIT_EXPECT_FALSE(test, smmu_powerup_pending(false, true, false, true));
	/* The host keeps its reset */
	KUNIT_EXPECT_FALSE(test, smmu_powerup_pending(false, true, true, false));
	/* Already on: armed by smmu_gated_settle() */
	KUNIT_EXPECT_FALSE(test, smmu_powerup_pending(true, true, false, false));
	KUNIT_EXPECT_FALSE(test, smmu_powerup_pending(false, false, false, false));
}

static void arm_smmu_pkvm_test_gated_flush(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, smmu_flush_decide(false, true, 0, true), SMMU_FLUSH_DONE);
	KUNIT_EXPECT_EQ(test, smmu_flush_decide(false, false, 0, false), SMMU_FLUSH_DEFER);
	KUNIT_EXPECT_EQ(test, smmu_flush_decide(true, true, 0, true), SMMU_FLUSH_DEFER);
	/* A failed invalidation while the GPU stays powered stops the GPU */
	KUNIT_EXPECT_EQ(test, smmu_flush_decide(false, true, -ETIMEDOUT, true),
			SMMU_FLUSH_RESET);
	KUNIT_EXPECT_EQ(test, smmu_flush_decide(false, true, -ETIMEDOUT, false),
			SMMU_FLUSH_DEFER);
	/* So does one that finds the SMMU lost its state */
	KUNIT_EXPECT_EQ(test, smmu_flush_decide(false, true, -ENODEV, true),
			SMMU_FLUSH_RESET);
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
		/* SMC32: the upper halves are not arguments */
		KUNIT_EXPECT_TRUE(test, smmu_scm_allowed(&l, aperture32, x));
		x[i] ^= BIT_ULL(32);
	}
	/* Whatever the call type and convention */
	KUNIT_EXPECT_FALSE(test, smmu_scm(&l, aperture32, 0xffff0018));
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, aperture32, 0x1ffff0017));
	/* Other calls go to firmware, those of other owners too */
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, oem, 0xffff0018));
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, other, 0xffff0018));
	KUNIT_EXPECT_TRUE(test, smmu_scm(&l, PSCI_0_2_FN64_CPU_ON, 0x18));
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
	KUNIT_CASE(arm_smmu_pkvm_test_gated_power),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_settle),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_powerup),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_pending),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_flush),
	KUNIT_CASE(arm_smmu_pkvm_test_gated_id),
	KUNIT_CASE(arm_smmu_pkvm_test_scm),
	{}
};

static struct kunit_suite arm_smmu_pkvm_test_suite = {
	.name = "arm-smmu-pkvm",
	.test_cases = arm_smmu_pkvm_test_cases,
};

kunit_test_suite(arm_smmu_pkvm_test_suite);

MODULE_DESCRIPTION("KUnit tests for the pKVM MMU-500 driver");
MODULE_LICENSE("GPL");
