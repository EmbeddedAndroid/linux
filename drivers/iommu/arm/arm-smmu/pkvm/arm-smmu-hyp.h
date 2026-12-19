/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * State of the pKVM MMU-500 driver, shared with its kernel side, and its
 * register rules, pure functions of register values that KUnit tests.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#ifndef __ARM_SMMU_HYP_H
#define __ARM_SMMU_HYP_H

#include <linux/arm-smccc.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/wordpart.h>

#include <asm/kvm_asm.h>

#include "../arm-smmu.h"

#define ARM_SMMU_PKVM_MAX_SMMUS		8
/* NUMSMRG and NUMCB are 8-bit fields */
#define SMMU_MAX_ENTRIES		256
#define SMMU_NR_VMIDS			256

/* The instances, filled by the kernel and taken by the hypervisor at init */
extern size_t kvm_nvhe_sym(kvm_hyp_arm_smmu_pkvm_count);
#define kvm_hyp_arm_smmu_pkvm_count kvm_nvhe_sym(kvm_hyp_arm_smmu_pkvm_count)

extern struct arm_smmu_pkvm_smmu *kvm_nvhe_sym(kvm_hyp_arm_smmu_pkvm_smmus);
#define kvm_hyp_arm_smmu_pkvm_smmus kvm_nvhe_sym(kvm_hyp_arm_smmu_pkvm_smmus)

extern struct pkvm_iommu_ops kvm_nvhe_sym(arm_smmu_pkvm_ops);

/*
 * Which stream match groups, context banks and VMIDs belong to whom: the
 * host has the groups and the banks below the shadow bank, the top bank,
 * which translates with the top VMID. Host stage-2 banks keep VMIDs below
 * it.
 */
struct smmu_layout {
	u32	smr_host;
	u32	cb_host;
	u32	cb_shadow;
	u32	vmid_shadow;
	u32	host_vmids;
};

/*
 * The registers that power, reset and clock a power-gated instance, all
 * 32-bit: in the Qualcomm GPU clock controller, the vote for the SMMU clock
 * and, in another page, the GDSC control and status registers and the
 * block reset register.
 */
struct arm_smmu_pkvm_power {
	phys_addr_t		vote;
	u32			vote_bit;
	phys_addr_t		gdscr;
	phys_addr_t		gds_hw_ctrl;
	phys_addr_t		bcr;
};

/*
 * One MMU-500 that the hypervisor takes. The kernel fills in the first
 * fields in an array that the hypervisor takes at init; the rest belongs
 * to the hypervisor.
 */
struct arm_smmu_pkvm_smmu {
	phys_addr_t		base;
	size_t			size;
	/*
	 * A power-gated instance (power.vote set) can only be read once the
	 * host powered it up: the kernel gives the number of context banks.
	 */
	struct arm_smmu_pkvm_power power;
	u32			nr_cb;

	void __iomem		*gr0;
	void __iomem		*gr1;
	void __iomem		*cb;		/* the shadow bank */
	u32			nr_global;	/* pages of global registers */
	struct smmu_layout	l;
	u32			cbar[SMMU_MAX_ENTRIES];	/* as the host wrote them */
	u32			s2cr[SMMU_MAX_ENTRIES];
	u32			smr[SMMU_MAX_ENTRIES];
	u32			scr0;		/* as the host wrote it */

	/* Power-gated instances */
	void __iomem		*vote;		/* the page of the vote register */
	void __iomem		*gdsc;		/* the page of the GDSC and BCR */
	bool			armed;		/* programmed, and so far intact */
	bool			blocked;	/* refused: every stream faults */
	bool			stale;		/* unreachable since a shadow change */
	bool			host_reset;	/* the host holds the block in reset */
	bool			hyp_reset;	/* the hypervisor holds the block in reset */
};

static inline bool smmu_power_gated(const struct arm_smmu_pkvm_smmu *smmu)
{
	return smmu->power.vote;
}

static inline int smmu_layout_init(u32 nr_smr, u32 nr_cb, struct smmu_layout *l)
{
	memset(l, 0, sizeof(*l));
	if (nr_smr > SMMU_MAX_ENTRIES || nr_cb > SMMU_MAX_ENTRIES)
		return -E2BIG;
	if (!nr_smr || nr_cb < 2)
		return -ENOSPC;
	l->smr_host = nr_smr;
	l->cb_shadow = nr_cb - 1;
	l->cb_host = l->cb_shadow;
	l->vmid_shadow = SMMU_NR_VMIDS - 1;
	l->host_vmids = l->vmid_shadow;
	return 0;
}

/*
 * Whether firmware left a valid stream translating through the bank the
 * hypervisor takes: it cannot be nested and would lose its translation.
 */
static inline bool smmu_boot_uses_shadow(const struct smmu_layout *l,
					 const u32 *smr, const u32 *s2cr)
{
	u32 g;

	for (g = 0; g < l->smr_host; g++)
		if ((smr[g] & ARM_SMMU_SMR_VALID) &&
		    FIELD_GET(ARM_SMMU_S2CR_TYPE, s2cr[g]) == S2CR_TYPE_TRANS &&
		    FIELD_GET(ARM_SMMU_S2CR_CBNDX, s2cr[g]) >= l->cb_host)
			return true;
	return false;
}

/*
 * Whether the shadow bank holds what the hypervisor programmed: the secure
 * world may own the top banks, and then the writes are ignored, and a
 * power-gated instance loses its state while unpowered.
 */
static inline bool smmu_shadow_intact(const struct smmu_layout *l, u32 cbar,
				      u64 ttbr0, u64 vttbr)
{
	return FIELD_GET(ARM_SMMU_CBAR_TYPE, cbar) == CBAR_TYPE_S2_TRANS &&
	       FIELD_GET(ARM_SMMU_CBAR_VMID, cbar) == l->vmid_shadow &&
	       ttbr0 == vttbr;
}

enum smmu_gr1_reg {
	SMMU_GR1_NONE,		/* not the host's */
	SMMU_GR1_CBAR,		/* emulated */
	SMMU_GR1_BANK,		/* another register of a host bank */
};

/* The GR1 register at @off, and the host bank @n it belongs to */
static inline enum smmu_gr1_reg smmu_gr1_decode(const struct smmu_layout *l,
						u32 off, u32 *n)
{
	if (off >= ARM_SMMU_GR1_CBA2R(SMMU_MAX_ENTRIES))
		return SMMU_GR1_NONE;
	*n = (off % SZ_1K) / 4;
	if (*n >= l->cb_host)
		return SMMU_GR1_NONE;
	return off < ARM_SMMU_GR1_CBFRSYNRA(0) ? SMMU_GR1_CBAR : SMMU_GR1_BANK;
}

enum smmu_restage {
	SMMU_RESTAGE_NONE,
	SMMU_RESTAGE_BEFORE,	/* the streams fault before the CBAR changes */
	SMMU_RESTAGE_AFTER,	/* the streams are nested once it changed */
};

/*
 * A bank that changes between stage 1 and stage 2 takes its streams with
 * it, in the order that never lets them translate through a host stage-2
 * bank.
 */
static inline enum smmu_restage smmu_cbar_restage(u32 old, u32 new)
{
	bool was_s2 = FIELD_GET(ARM_SMMU_CBAR_TYPE, old) == CBAR_TYPE_S2_TRANS;
	bool is_s2 = FIELD_GET(ARM_SMMU_CBAR_TYPE, new) == CBAR_TYPE_S2_TRANS;

	if (was_s2 == is_s2)
		return SMMU_RESTAGE_NONE;
	return is_s2 ? SMMU_RESTAGE_BEFORE : SMMU_RESTAGE_AFTER;
}

/*
 * The CBAR the hardware gets for a host CBAR. A stage-1 bank is nested on
 * the shadow bank. A host stage-2 bank cannot be nested, so it only ever
 * gets fault streams (smmu_filter_s2cr()), but its VMID must not alias the
 * shadow's in the TLBs.
 */
static inline u32 smmu_filter_cbar(const struct smmu_layout *l, u32 val)
{
	switch (FIELD_GET(ARM_SMMU_CBAR_TYPE, val)) {
	case CBAR_TYPE_S1_TRANS_S2_BYPASS:
	case CBAR_TYPE_S1_TRANS_S2_FAULT:
	case CBAR_TYPE_S1_TRANS_S2_TRANS:
		return (val & ARM_SMMU_CBAR_IRPTNDX) |
		       FIELD_PREP(ARM_SMMU_CBAR_TYPE, CBAR_TYPE_S1_TRANS_S2_TRANS) |
		       FIELD_PREP(ARM_SMMU_CBAR_S2CBNDX, l->cb_shadow);
	default:
		return u32_replace_bits(val,
					FIELD_GET(ARM_SMMU_CBAR_VMID, val) % l->host_vmids,
					ARM_SMMU_CBAR_VMID);
	}
}

/*
 * The S2CR the hardware gets for a host S2CR, given the CBARs the host
 * wrote: bypass becomes translation through the shadow bank, translation
 * through a host stage-1 bank stays, anything else faults.
 */
static inline u32 smmu_filter_s2cr(const struct smmu_layout *l,
				   const u32 *host_cbar, u32 val)
{
	u32 cb = FIELD_GET(ARM_SMMU_S2CR_CBNDX, val);

	switch (FIELD_GET(ARM_SMMU_S2CR_TYPE, val)) {
	case S2CR_TYPE_BYPASS:
		return FIELD_PREP(ARM_SMMU_S2CR_TYPE, S2CR_TYPE_TRANS) |
		       FIELD_PREP(ARM_SMMU_S2CR_CBNDX, l->cb_shadow);
	case S2CR_TYPE_TRANS:
		if (cb < l->cb_host &&
		    FIELD_GET(ARM_SMMU_CBAR_TYPE, host_cbar[cb]) != CBAR_TYPE_S2_TRANS)
			return val;
		fallthrough;
	default:
		return FIELD_PREP(ARM_SMMU_S2CR_TYPE, S2CR_TYPE_FAULT);
	}
}

/*
 * The sCR0 the hardware gets: the host cannot disable translation, use
 * 16-bit VMIDs or extended stream IDs, and a stream that no group or two
 * groups match faults.
 */
static inline u32 smmu_filter_scr0(u32 val)
{
	val &= ~(ARM_SMMU_sCR0_CLIENTPD | ARM_SMMU_sCR0_VMID16EN |
		 ARM_SMMU_sCR0_EXIDENABLE);
	return val | ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG;
}

/*
 * The other GR0 registers the host may write, those arm-smmu writes: the
 * fault status, the auxiliary control, TLB invalidation and its sync.
 */
static inline bool smmu_gr0_host_write(u32 off)
{
	switch (off) {
	case ARM_SMMU_GR0_sACR:
	case ARM_SMMU_GR0_sGFSR:
	case ARM_SMMU_GR0_TLBIVMID:
	case ARM_SMMU_GR0_TLBIALLNSNH:
	case ARM_SMMU_GR0_TLBIALLH:
	case ARM_SMMU_GR0_sTLBGSYNC:
		return true;
	default:
		return false;
	}
}

/*
 * The ID registers the host reads: the groups and banks it has, without
 * 16-bit VMIDs.
 */
static inline u32 smmu_filter_id(const struct smmu_layout *l, u32 off, u32 val)
{
	switch (off) {
	case ARM_SMMU_GR0_ID0:
		return u32_replace_bits(val, l->smr_host, ARM_SMMU_ID0_NUMSMRG);
	case ARM_SMMU_GR0_ID1:
		val = u32_replace_bits(val, l->cb_host, ARM_SMMU_ID1_NUMCB);
		return u32_replace_bits(val, min_t(u32, l->cb_host,
						   FIELD_GET(ARM_SMMU_ID1_NUMS2CB, val)),
					ARM_SMMU_ID1_NUMS2CB);
	case ARM_SMMU_GR0_ID2:
		return val & ~ARM_SMMU_ID2_VMID16;
	default:
		return val;
	}
}

/*
 * Whether an SMMU can walk the shadow stage 2: AArch64 4K granule,
 * coherent walks (the hypervisor does not clean its tables), stream
 * matching, without the security extensions' secure-only accesses, and
 * with a register space of @size bytes that holds every bank ID1 describes.
 */
static inline bool smmu_id_ok(u32 id0, u32 id1, u32 id2, u64 size, u64 page)
{
	u32 numpage = 1 << (FIELD_GET(ARM_SMMU_ID1_NUMPAGENDXB, id1) + 1);

	return !(id1 & ARM_SMMU_ID1_PAGESIZE) && !(id0 & ARM_SMMU_ID0_EXIDS) &&
	       (id0 & ARM_SMMU_ID0_SMS) && (id0 & ARM_SMMU_ID0_NTS) &&
	       (id0 & ARM_SMMU_ID0_CTTW) &&
	       (id2 & ARM_SMMU_ID2_PTFS_4K) &&
	       (u64)(numpage + FIELD_GET(ARM_SMMU_ID1_NUMCB, id1)) * page <= size;
}

/* ID2.IAS and ID2.OAS in bits */
static inline unsigned int smmu_id_size_to_bits(u32 size)
{
	static const u8 bits[] = { 32, 36, 40, 42, 44, 48 };

	return size < ARRAY_SIZE(bits) ? bits[size] : 48;
}

/*
 * The instances the kernel described: page aligned, room for the two
 * global register pages and at least two banks, none overlapping another.
 * The power controls of a power-gated instance are 32-bit aligned, the
 * GDSC and the block reset in one page, apart from the vote's and outside
 * every SMMU, and its banks fit the upper half of its space.
 */
static inline int smmu_check_instances(const struct arm_smmu_pkvm_smmu *smmus,
				       size_t nr, u64 page)
{
	size_t i, j;

	if (!nr || nr > ARM_SMMU_PKVM_MAX_SMMUS)
		return -EINVAL;
	for (i = 0; i < nr; i++) {
		const struct arm_smmu_pkvm_smmu *a = &smmus[i];
		const struct arm_smmu_pkvm_power *p = &a->power;

		if (!a->base || ((a->base | a->size) & (page - 1)) ||
		    a->size < 4 * page || a->base + a->size < a->base)
			return -EINVAL;
		if (smmu_power_gated(a) &&
		    (((p->vote | p->gdscr | p->gds_hw_ctrl | p->bcr) & 3) ||
		     p->vote_bit > 30 || !p->gdscr || !p->gds_hw_ctrl || !p->bcr ||
		     (p->gdscr & ~(page - 1)) != (p->bcr & ~(page - 1)) ||
		     (p->gdscr & ~(page - 1)) != (p->gds_hw_ctrl & ~(page - 1)) ||
		     (p->gdscr & ~(page - 1)) == (p->vote & ~(page - 1)) ||
		     ((a->size / 2) & (page - 1)) ||
		     a->nr_cb < 2 || a->nr_cb > SMMU_MAX_ENTRIES ||
		     (u64)a->nr_cb * page > a->size / 2))
			return -EINVAL;
		for (j = 0; j < nr; j++) {
			const struct arm_smmu_pkvm_smmu *b = &smmus[j];

			if (smmu_power_gated(a) &&
			    ((p->vote >= b->base && p->vote - b->base < b->size) ||
			     (p->gdscr >= b->base && p->gdscr - b->base < b->size)))
				return -EINVAL;
			if (j < i && a->base < b->base + b->size &&
			    b->base < a->base + a->size)
				return -EINVAL;
		}
	}
	return 0;
}

/* The instance whose global register pages hold @addr */
static inline struct arm_smmu_pkvm_smmu *
smmu_for_addr(struct arm_smmu_pkvm_smmu *smmus, size_t nr, u64 addr, u64 page)
{
	size_t i;

	for (i = 0; i < nr; i++)
		if (addr >= smmus[i].base &&
		    addr - smmus[i].base < (u64)smmus[i].nr_global * page)
			return &smmus[i];
	return NULL;
}

/*
 * A power-gated instance's ID1 must describe the banks the kernel gave,
 * in the upper half of the space.
 */
static inline bool smmu_gated_id_ok(u32 id1, u64 size, u32 nr_cb, u64 page)
{
	u32 numpage = 1 << (FIELD_GET(ARM_SMMU_ID1_NUMPAGENDXB, id1) + 1);

	return FIELD_GET(ARM_SMMU_ID1_NUMCB, id1) == nr_cb &&
	       (u64)numpage * page * 2 == size;
}

/* The Qualcomm GPU clock controller registers of a power-gated instance */
#define SMMU_GDS_HW_CTRL_PWR_ON		BIT(31)
#define SMMU_GDSCR_SW_COLLAPSE		BIT(0)
#define SMMU_GDSCR_HW_CONTROL		BIT(1)
#define SMMU_GDSCR_SW_OVERRIDE		BIT(2)
#define SMMU_GDSCR_RETAIN_FF		BIT(11)
#define SMMU_GDSCR_HOST			(SMMU_GDSCR_SW_COLLAPSE | SMMU_GDSCR_RETAIN_FF)
#define SMMU_BCR_BLK_ARES		BIT(0)
#define SMMU_VOTE_CLK_OFF		BIT(31)

/* Powered and out of reset */
static inline bool smmu_gated_powered(u32 gds_hw_ctrl, u32 bcr)
{
	return (gds_hw_ctrl & SMMU_GDS_HW_CTRL_PWR_ON) && !(bcr & SMMU_BCR_BLK_ARES);
}

/* ...and clocked */
static inline bool smmu_gated_reachable(u32 gds_hw_ctrl, u32 bcr, u32 vote)
{
	return smmu_gated_powered(gds_hw_ctrl, bcr) && !(vote & SMMU_VOTE_CLK_OFF);
}

/*
 * A host GDSCR write collapses or powers up the domain and sets its
 * retention, nothing else: it cannot hand the GDSC to hardware control or
 * its power switches to software, nor stretch a collapse with its waits.
 */
static inline u32 smmu_gdscr_filter(u32 hw, u32 host)
{
	return (hw & ~(SMMU_GDSCR_HOST | SMMU_GDSCR_HW_CONTROL | SMMU_GDSCR_SW_OVERRIDE)) |
	       (host & SMMU_GDSCR_HOST);
}

/* A host read of the block reset shows the host's own, not the hypervisor's */
static inline u32 smmu_bcr_filter(u32 hw, bool host_reset)
{
	return (hw & ~SMMU_BCR_BLK_ARES) | (host_reset ? SMMU_BCR_BLK_ARES : 0);
}

/* A host write to the vote register changes the SMMU's vote only */
static inline u32 smmu_vote_filter(u32 hw, u32 host, u32 bit)
{
	return (hw & ~BIT(bit)) | (host & BIT(bit));
}

/*
 * The Qualcomm SCM call that opens the GPU command processor's aperture
 * onto a context bank of the Adreno SMMU, with its arguments as
 * qcom_scm_set_gpu_smmu_aperture passes them: x1 the argument info, x2
 * the bank and x3-x5 unused.
 */
#define SMMU_SCM_CP_APERTURE		0x0c1b
#define SMMU_SCM_CP_APERTURE_ARGINFO	4
#define SMMU_SCM_CP_APERTURE_CB		GENMASK(7, 0)
#define SMMU_SCM_CP_APERTURE_ARG	0xffff0000
#define SMMU_SCM_CP_APERTURE_UNUSED	0xffffffff
#define SMMU_SCM_EINVAL_ARG		-2

/*
 * Whether a host SMC may go to firmware: the aperture only onto a host
 * bank, in that form. @x holds the host's x0-x5.
 */
static inline bool smmu_scm_allowed(const struct smmu_layout *l, u64 func_id,
				    const u64 *x)
{
	u64 a[5];
	int i;

	if (ARM_SMCCC_OWNER_NUM(func_id) != ARM_SMCCC_OWNER_SIP ||
	    ARM_SMCCC_FUNC_NUM(func_id) != SMMU_SCM_CP_APERTURE)
		return true;
	for (i = 0; i < ARRAY_SIZE(a); i++)
		a[i] = ARM_SMCCC_IS_64(func_id) ? x[i + 1] : lower_32_bits(x[i + 1]);
	return a[0] == SMMU_SCM_CP_APERTURE_ARGINFO &&
	       (a[1] & ~SMMU_SCM_CP_APERTURE_CB) == SMMU_SCM_CP_APERTURE_ARG &&
	       FIELD_GET(SMMU_SCM_CP_APERTURE_CB, a[1]) < l->cb_host &&
	       a[2] == SMMU_SCM_CP_APERTURE_UNUSED &&
	       a[3] == SMMU_SCM_CP_APERTURE_UNUSED &&
	       a[4] == SMMU_SCM_CP_APERTURE_UNUSED;
}

enum smmu_settle_act {
	SMMU_SETTLE_NONE,
	SMMU_SETTLE_ARM,	/* arm it, or check it is still armed */
	SMMU_SETTLE_RELEASE,	/* lift the hypervisor's reset and arm it */
};

/*
 * What a power-gated instance needs after a change to its power, reset or
 * clock, so that while it is powered and out of reset it is armed or
 * blocked. The SMMU is in reset while the GDSC is off or someone holds the
 * block reset. While the domain is on, the hypervisor lifts its own only to
 * arm it, and only while the host asks for neither the reset nor the power
 * off (@host_off), as another voter may hold the domain on. @known:
 * armed with nothing to invalidate, or blocked. @retry: a power-up, after
 * which it is checked anyway.
 */
static inline enum smmu_settle_act smmu_settle_decide(bool gds_on, bool host_off,
						      bool hyp_reset, bool known,
						      bool retry)
{
	if (!gds_on || host_off)
		return SMMU_SETTLE_NONE;
	if (hyp_reset)
		return SMMU_SETTLE_RELEASE;
	return retry || !known ? SMMU_SETTLE_ARM : SMMU_SETTLE_NONE;
}

/*
 * Whether a host power-up lifts the reset the hypervisor holds first: the
 * domain does not power up with the block held in reset. Unless the host
 * holds it too, or the domain is already on and the SMMU still to arm.
 */
static inline bool smmu_powerup_release(bool gds_on, bool hyp_reset,
					bool host_reset)
{
	return !gds_on && hyp_reset && !host_reset;
}

/*
 * Whether a host power-up is pending under the hypervisor's reset: the host
 * is out of its own reset with the domain requested on (@collapse clear)
 * but still off. The hypervisor then lifts its reset for the power-up, on a
 * host write of the block reset or a host read of the power status.
 */
static inline bool smmu_powerup_pending(bool gds_on, bool hyp_reset,
				    bool host_reset, bool collapse)
{
	return smmu_powerup_release(gds_on, hyp_reset, host_reset) && !collapse;
}

enum smmu_flush_act {
	SMMU_FLUSH_DONE,
	SMMU_FLUSH_DEFER,	/* when the SMMU is next armed */
	SMMU_FLUSH_RESET,	/* hold the GPU in reset */
};

/*
 * A shadow change on a power-gated instance, from whether the
 * hypervisor holds the block in reset, the power status, the result of
 * the invalidation it then tried (which also fails if the SMMU lost its
 * state), and the power status after a failed one. A failure is deferred
 * only if the power went away meanwhile; while it is on, the GPU is held
 * in reset.
 */
static inline enum smmu_flush_act smmu_flush_decide(bool hyp_reset, bool powered,
						    int inval, bool powered_after)
{
	if (hyp_reset || !powered)
		return SMMU_FLUSH_DEFER;
	if (!inval)
		return SMMU_FLUSH_DONE;
	return powered_after ? SMMU_FLUSH_RESET : SMMU_FLUSH_DEFER;
}

#endif /* __ARM_SMMU_HYP_H */
