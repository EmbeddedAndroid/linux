/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * State of the pKVM MMU-500 driver, shared with its kernel side, and its
 * rules, pure functions that KUnit tests.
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
 * Which stream match groups and context banks belong to whom: the host has
 * the groups and the banks below the shadow bank, the top bank, which
 * translates with the top VMID. The banks below cb_s1 only do stage 2.
 */
struct smmu_layout {
	u32	smr_host;
	u32	cb_host;
	u32	cb_shadow;
	u32	cb_s1;
	u32	vmid_shadow;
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
	 * A power-gated instance (nr_cb set) can only be read while the host
	 * keeps it powered: the kernel gives the number of context banks.
	 */
	u32			nr_cb;
	bool			qcom_scm;	/* behind Qualcomm firmware */

	void __iomem		*gr0;
	void __iomem		*gr1;
	void __iomem		*cb;		/* the shadow bank */
	u32			nr_global;	/* pages of global registers */
	struct smmu_layout	l;
	u32			cbar[SMMU_MAX_ENTRIES];	/* as the host wrote them */
	u32			s2cr[SMMU_MAX_ENTRIES];
	u32			smr[SMMU_MAX_ENTRIES];
	u32			scr0;		/* as the host wrote it */
	bool			armed;		/* fully programmed, and so far intact */

	/* Power-gated instances */
	bool			in_use;		/* accessed since the host disabled it */
	bool			held;		/* blocked, which the SMMU took */
	bool			snapped;	/* boot state read */
	bool			refused;	/* firmware left a stream on the shadow bank */
};

static inline bool smmu_power_gated(const struct arm_smmu_pkvm_smmu *smmu)
{
	return smmu->nr_cb;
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

/* The shadow bank's registers as read back */
struct smmu_shadow_regs {
	u64	ttbr0;
	u32	cbar;
	u32	tcr;
	u32	sctlr;
};

/*
 * Whether the shadow bank holds what the hypervisor programmed, the
 * mirror's @vttbr and @vtcr: the secure world may own the top banks, and
 * then the writes are ignored, and an SMMU loses its state when it is
 * reset or unpowered.
 */
static inline bool smmu_shadow_intact(const struct smmu_layout *l,
				      const struct smmu_shadow_regs *r,
				      u64 vttbr, u32 vtcr)
{
	return FIELD_GET(ARM_SMMU_CBAR_TYPE, r->cbar) == CBAR_TYPE_S2_TRANS &&
	       FIELD_GET(ARM_SMMU_CBAR_VMID, r->cbar) == l->vmid_shadow &&
	       r->ttbr0 == vttbr && !((r->tcr ^ vtcr) & ~ARM_SMMU_VTCR_RES1) &&
	       (r->sctlr & ARM_SMMU_SCTLR_M);
}

/*
 * Whether sCR0 still has translation on and unmatched streams faulting, as
 * the hypervisor programs it: a reset brings it back to bypass.
 */
static inline bool smmu_scr0_intact(u32 scr0)
{
	return (scr0 & (ARM_SMMU_sCR0_CLIENTPD | ARM_SMMU_sCR0_USFCFG |
			ARM_SMMU_sCR0_SMCFCFG)) ==
	       (ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG);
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
 * it, in the order that never lets them reach a bank that faults them.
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
 * the shadow bank, with its VMID as nesting requires. A host stage-2 bank
 * cannot be nested and is never made one: it gets stage-1 translation with
 * stage 2 faulting, so a stream that still reaches it while its streams
 * are moved to fault (smmu_filter_s2cr()) does not translate either.
 */
static inline u32 smmu_filter_cbar(const struct smmu_layout *l, u32 val)
{
	u32 type = CBAR_TYPE_S1_TRANS_S2_FAULT, s2cb = 0;

	if (FIELD_GET(ARM_SMMU_CBAR_TYPE, val) != CBAR_TYPE_S2_TRANS) {
		type = CBAR_TYPE_S1_TRANS_S2_TRANS;
		s2cb = l->cb_shadow;
	}
	return (val & ARM_SMMU_CBAR_IRPTNDX) |
	       FIELD_PREP(ARM_SMMU_CBAR_TYPE, type) |
	       FIELD_PREP(ARM_SMMU_CBAR_S2CBNDX, s2cb) |
	       FIELD_PREP(ARM_SMMU_CBAR_VMID, l->vmid_shadow);
}

/*
 * The S2CR the hardware gets for a host S2CR, given the CBARs the host
 * wrote: bypass becomes translation through the shadow bank, translation
 * through a host stage-1 bank stays (with the fields arm-smmu writes),
 * anything else faults. A bank that only does stage 2 cannot be nested,
 * whatever the host wrote to its CBAR.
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
		if (cb >= l->cb_s1 && cb < l->cb_host &&
		    FIELD_GET(ARM_SMMU_CBAR_TYPE, host_cbar[cb]) != CBAR_TYPE_S2_TRANS)
			return val & (ARM_SMMU_S2CR_TYPE | ARM_SMMU_S2CR_CBNDX |
				      ARM_SMMU_S2CR_PRIVCFG);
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
 * The sACR the hardware gets: the host may only change what
 * arm_mmu500_reset() changes.
 */
#define SMMU_SACR_HOST	(ARM_MMU500_ACR_CACHE_LOCK | ARM_MMU500_ACR_S2CRB_TLBEN | \
			 ARM_MMU500_ACR_SMTNMB_TLBEN)

static inline u32 smmu_filter_sacr(u32 hw, u32 val)
{
	return (hw & ~SMMU_SACR_HOST) | (val & SMMU_SACR_HOST);
}

/*
 * The ID registers the host reads: the groups and banks it has, stage 1
 * only (its stage-2 banks are never stage-2 banks in the SMMU), without
 * 16-bit VMIDs.
 */
static inline u32 smmu_filter_id(const struct smmu_layout *l, u32 off, u32 val)
{
	switch (off) {
	case ARM_SMMU_GR0_ID0:
		val &= ~(ARM_SMMU_ID0_S2TS | ARM_SMMU_ID0_NTS);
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
 * matching, nested translation, no extended stream IDs, and a register
 * space of @size bytes that holds every bank ID1 describes.
 */
static inline bool smmu_id_ok(u32 id0, u32 id1, u32 id2, u64 size, u64 page)
{
	u32 numpage = 1 << (FIELD_GET(ARM_SMMU_ID1_NUMPAGENDXB, id1) + 1);

	return !(id1 & ARM_SMMU_ID1_PAGESIZE) && !(id0 & ARM_SMMU_ID0_EXIDS) &&
	       FIELD_GET(ARM_SMMU_ID1_NUMS2CB, id1) <= FIELD_GET(ARM_SMMU_ID1_NUMCB, id1) &&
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
 * The banks of a power-gated instance fit the upper half of its space.
 */
static inline int smmu_check_instances(const struct arm_smmu_pkvm_smmu *smmus,
				       size_t nr, u64 page)
{
	size_t i, j;

	if (!nr || nr > ARM_SMMU_PKVM_MAX_SMMUS)
		return -EINVAL;
	for (i = 0; i < nr; i++) {
		const struct arm_smmu_pkvm_smmu *a = &smmus[i];

		if (!a->base || ((a->base | a->size) & (page - 1)) ||
		    a->size < 4 * page || a->base + a->size < a->base)
			return -EINVAL;
		if (smmu_power_gated(a) &&
		    (((a->size / 2) & (page - 1)) ||
		     a->nr_cb < 2 || a->nr_cb > SMMU_MAX_ENTRIES ||
		     (u64)a->nr_cb * page > a->size / 2))
			return -EINVAL;
		for (j = 0; j < i; j++) {
			const struct arm_smmu_pkvm_smmu *b = &smmus[j];

			if (a->base < b->base + b->size && b->base < a->base + a->size)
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

/*
 * The Qualcomm SCM calls that read or write a register for the normal
 * world, x2 the address: never one of an SMMU the hypervisor took.
 */
#define SMMU_SCM_IO_READ		0x0501
#define SMMU_SCM_IO_WRITE		0x0502
#define SMMU_SCM_EINVAL_ARG		-2

/* Whether a 32-bit access at @addr, aligned or not, touches the SMMU */
static inline bool smmu_scm_io_hits(u64 addr, u64 base, u64 size)
{
	return addr - base < size || base - addr < sizeof(u32);
}

static inline bool smmu_scm_io_allowed(u64 func_id, const u64 *x, u64 base,
				       u64 size)
{
	if (ARM_SMCCC_OWNER_NUM(func_id) != ARM_SMCCC_OWNER_SIP ||
	    (ARM_SMCCC_FUNC_NUM(func_id) != SMMU_SCM_IO_READ &&
	     ARM_SMCCC_FUNC_NUM(func_id) != SMMU_SCM_IO_WRITE))
		return true;
	return !smmu_scm_io_hits(lower_32_bits(x[2]), base, size) &&
	       !smmu_scm_io_hits(x[2], base, size);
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

/*
 * Whether a host SMC may go to firmware: the aperture only onto a host
 * bank, in that form. @x holds the host's x0-x5. The whole registers are
 * compared for an SMC32 call too, as firmware may read them.
 */
static inline bool smmu_scm_allowed(const struct smmu_layout *l, u64 func_id,
				    const u64 *x)
{
	if (ARM_SMCCC_OWNER_NUM(func_id) != ARM_SMCCC_OWNER_SIP ||
	    ARM_SMCCC_FUNC_NUM(func_id) != SMMU_SCM_CP_APERTURE)
		return true;
	return x[1] == SMMU_SCM_CP_APERTURE_ARGINFO &&
	       (x[2] & ~(u64)SMMU_SCM_CP_APERTURE_CB) == SMMU_SCM_CP_APERTURE_ARG &&
	       FIELD_GET(SMMU_SCM_CP_APERTURE_CB, x[2]) < l->cb_host &&
	       x[3] == SMMU_SCM_CP_APERTURE_UNUSED &&
	       x[4] == SMMU_SCM_CP_APERTURE_UNUSED &&
	       x[5] == SMMU_SCM_CP_APERTURE_UNUSED;
}

/*
 * Whether a host access to a power-gated instance can go on as it is: the
 * host used the SMMU since it last disabled it, and the SMMU is armed with
 * the shadow bank intact. Otherwise it is armed first, also after a failed
 * attempt, as it may have been reset since.
 */
static inline bool smmu_gated_ready(bool in_use, bool armed, bool intact)
{
	return in_use && armed && intact;
}

/*
 * Whether a host sCR0 write disables a power-gated instance, as the host
 * does before it powers the SMMU off: the hypervisor leaves it blocked
 * instead of bypassing.
 */
static inline bool smmu_gated_parks(u32 scr0)
{
	return scr0 & ARM_SMMU_sCR0_CLIENTPD;
}

/*
 * Whether a block took, from its TLB sync, the number of groups, every
 * group read back ORed together, and sCR0 read back: no group matches and
 * unmatched streams fault. An SMMU that does not answer reads as zero.
 */
static inline bool smmu_block_held(int sync, u32 nr_smr, u32 smr_any, u32 scr0)
{
	return !sync && nr_smr && !(smr_any & ARM_SMMU_SMR_VALID) &&
	       smmu_scr0_intact(scr0);
}

enum smmu_boot_act {
	SMMU_BOOT_READ,		/* read the state the host takes over */
	SMMU_BOOT_KEEP,		/* use the copies read before */
	SMMU_BOOT_REFUSE,	/* firmware left a stream on the shadow bank */
};

/*
 * What an arming of a power-gated instance does with its boot state. It is
 * read once: later armings find the hypervisor's own writes, so a refusal
 * stands.
 */
static inline enum smmu_boot_act smmu_gated_boot_act(bool snapped, bool refused)
{
	if (refused)
		return SMMU_BOOT_REFUSE;
	return snapped ? SMMU_BOOT_KEEP : SMMU_BOOT_READ;
}

enum smmu_flush_act {
	SMMU_FLUSH_NONE,	/* not in use, or a block holds */
	SMMU_FLUSH_INVAL,	/* invalidate, and block if that fails */
	SMMU_FLUSH_BLOCK,	/* block, as an earlier one did not take */
};

/* What a shadow change does to a power-gated instance */
static inline enum smmu_flush_act
smmu_gated_flush_act(bool in_use, bool armed, bool held)
{
	if (!in_use)
		return SMMU_FLUSH_NONE;
	if (armed)
		return SMMU_FLUSH_INVAL;
	return held ? SMMU_FLUSH_NONE : SMMU_FLUSH_BLOCK;
}

#endif /* __ARM_SMMU_HYP_H */
