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
	{}
};

static struct kunit_suite arm_smmu_pkvm_test_suite = {
	.name = "arm-smmu-pkvm",
	.test_cases = arm_smmu_pkvm_test_cases,
};

kunit_test_suite(arm_smmu_pkvm_test_suite);

MODULE_DESCRIPTION("KUnit tests for the pKVM MMU-500 driver");
MODULE_LICENSE("GPL");
