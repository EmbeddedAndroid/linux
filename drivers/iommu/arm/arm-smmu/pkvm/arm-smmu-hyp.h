/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * State of the pKVM MMU-500 driver, shared with its kernel side, and its
 * rules, pure functions that KUnit tests.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#ifndef __ARM_SMMU_HYP_H
#define __ARM_SMMU_HYP_H

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/types.h>

#include <asm/kvm_asm.h>

#include "../arm-smmu.h"

#define ARM_SMMU_PKVM_MAX_SMMUS		8
/* NUMSMRG and NUMCB are 8-bit fields */
#define SMMU_MAX_ENTRIES		256
#define SMMU_NR_VMIDS			256
/* Streams of the secure world per instance */
#define ARM_SMMU_PKVM_MAX_SECURE	16
/* The bits of an SMR that a stream is matched against, and their mask */
#define SMMU_SMR_ID			GENMASK(14, 0)
#define SMMU_SMR_STREAM			((ARM_SMMU_SMR_MASK & ~ARM_SMMU_SMR_VALID) | SMMU_SMR_ID)

/* The instances, filled by the kernel and taken by the hypervisor at init */
extern size_t kvm_nvhe_sym(kvm_hyp_arm_smmu_pkvm_count);
#define kvm_hyp_arm_smmu_pkvm_count kvm_nvhe_sym(kvm_hyp_arm_smmu_pkvm_count)

extern struct arm_smmu_pkvm_smmu *kvm_nvhe_sym(kvm_hyp_arm_smmu_pkvm_smmus);
#define kvm_hyp_arm_smmu_pkvm_smmus kvm_nvhe_sym(kvm_hyp_arm_smmu_pkvm_smmus)

extern struct pkvm_iommu_ops kvm_nvhe_sym(arm_smmu_pkvm_ops);

/*
 * Which stream match groups and context banks belong to whom: the secure
 * world has the top groups and banks that firmware gave its streams, if
 * any, the hypervisor the bank below them, the shadow bank, which
 * translates with a VMID the secure world does not use, and the host the
 * groups and banks below. The banks below cb_s1 only do stage 2.
 */
struct smmu_layout {
	u32	smr_host;
	u32	cb_host;
	u32	cb_shadow;
	u32	cb_s1;
	u32	vmid_shadow;
	u32	shadow_ias;	/* bits the shadow translates */
	u32	sid_mask;
	u32	smr_sec;	/* groups of the secure world, above the host's */
};

/* Pages of registers donated to the hypervisor, at @va there */
struct smmu_mmio {
	u64		pfn;
	u64		nr_pages;
	unsigned long	va;
};

/* What a shadow change does to an instance */
enum smmu_flush_act {
	SMMU_FLUSH_NONE,	/* not in use, or a block holds */
	SMMU_FLUSH_INVAL,	/* invalidate, and block if that fails */
	SMMU_FLUSH_BLOCK,	/* block, as an earlier one did not take */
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
	/*
	 * The streams the device tree reserves for the secure world, SMR
	 * values without the valid bit and with the masked ID bits clear.
	 * One that firmware programmed keeps its group (smmu_layout_secure()).
	 */
	u32			nr_secure;
	u32			secure[ARM_SMMU_PKVM_MAX_SECURE];

	/* Register pages taken at init, given back if it fails */
	struct smmu_mmio	mmio[3];
	u32			nr_mmio;

	void __iomem		*gr0;
	void __iomem		*gr1;
	void __iomem		*cb;		/* the shadow bank, then the secure banks */
	u32			nr_global;	/* pages of global registers */
	struct smmu_layout	l;
	u32			cbar[SMMU_MAX_ENTRIES];	/* as the host wrote them */
	u32			s2cr[SMMU_MAX_ENTRIES];
	u32			smr[SMMU_MAX_ENTRIES];
	u32			scr0;		/* as the host wrote it */
	bool			armed;		/* fully programmed, and so far intact */
	bool			held;		/* blocked, which the SMMU took */
	enum smmu_flush_act	flush;		/* in smmu_tlb_inv_shadow() */

	/* Power-gated instances */
	bool			in_use;		/* accessed since the host disabled it */
	bool			snapped;	/* boot state read */
	bool			refused;	/* firmware on the shadow bank, or blocked unread */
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
	l->shadow_ias = 48;
	l->sid_mask = SMMU_SMR_ID;
	return 0;
}

/* The SMR.ID bits a stream can set: those above ID0.NUMSIDB do not match */
static inline u32 smmu_id_sid_mask(u32 id0)
{
	u32 bits = FIELD_GET(ARM_SMMU_ID0_NUMSIDB, id0);

	return bits ? GENMASK(bits - 1, 0) : 0;
}

/* An SMR value with the ID bits its mask covers clear, which may not read back */
static inline u32 smmu_smr_norm(u32 val)
{
	return val & ~FIELD_GET(ARM_SMMU_SMR_MASK, val & SMMU_SMR_STREAM);
}

/*
 * The SMR value of a stream from the @nr cells of its "iommus" entry, as
 * arm_smmu_of_xlate() makes it: the ID, then the mask, or else the SMMU's
 * stream-match-mask @smm.
 */
static inline int smmu_secure_stream(const u32 *args, int nr, u32 smm, u32 *val)
{
	u32 mask = nr > 1 ? args[1] : smm;

	if (nr < 1 || nr > 2 || args[0] > FIELD_MAX(SMMU_SMR_ID) ||
	    mask > FIELD_MAX(SMMU_SMR_ID))
		return -EINVAL;
	*val = smmu_smr_norm(FIELD_PREP(ARM_SMMU_SMR_ID, args[0]) |
			     FIELD_PREP(ARM_SMMU_SMR_MASK, mask));
	return 0;
}

/*
 * Whether a group of the secure world still holds what firmware left: its
 * SMR, normalised, its S2CR and its bank's CBAR as read at init, and
 * translation on in the bank. Only those: not the bank's other registers,
 * nor the tables it walks. A reset leaves them UNKNOWN.
 */
static inline bool smmu_secure_kept(u32 smr, u32 s2cr, u32 cbar,
				    u32 hw_smr, u32 hw_s2cr, u32 hw_cbar, u32 hw_sctlr)
{
	return smmu_smr_norm(hw_smr) == smmu_smr_norm(smr) &&
	       hw_s2cr == s2cr && hw_cbar == cbar && (hw_sctlr & ARM_SMMU_SCTLR_M);
}

/*
 * Whether a secure bank keeps its VMID once the hypervisor clears
 * sCR0.VMID16EN: with it set, the bank's VMID is CBA2R.VMID16.
 */
static inline bool smmu_secure_vmid_ok(u32 scr0, u32 cbar, u32 cba2r)
{
	return !(scr0 & ARM_SMMU_sCR0_VMID16EN) ||
	       FIELD_GET(ARM_SMMU_CBA2R_VMID16, cba2r) == FIELD_GET(ARM_SMMU_CBAR_VMID, cbar);
}

/*
 * True if any StreamID within @sid_mask matches both SMRs (equal on all
 * implemented ID bits that neither SMR masks).
 */
static inline bool smmu_smr_overlap(u32 a, u32 b, u32 sid_mask)
{
	u32 mask = FIELD_GET(ARM_SMMU_SMR_MASK, (a | b) & SMMU_SMR_STREAM);

	return !((a ^ b) & sid_mask & ~mask);
}

/*
 * -EINVAL if one of the secure world's streams @sec sets an ID or mask bit
 * outside @sid_mask, or two of them could match the same stream.
 */
static inline int smmu_secure_marks_ok(const u32 *sec, u32 nr_sec, u32 sid_mask)
{
	u32 i, j;

	if (!sid_mask)
		return -EINVAL;
	for (i = 0; i < nr_sec; i++) {
		if ((sec[i] & SMMU_SMR_ID & ~sid_mask) ||
		    (FIELD_GET(ARM_SMMU_SMR_MASK, sec[i]) & ~sid_mask))
			return -EINVAL;
		for (j = 0; j < i; j++)
			if (smmu_smr_overlap(sec[j], sec[i], sid_mask))
				return -EINVAL;
	}
	return 0;
}

/*
 * The layout for the secure world's streams @sec, at most
 * ARM_SMMU_PKVM_MAX_SECURE, from the groups, S2CRs and CBARs firmware left.
 * A stream matched by one valid group, compared with its mask applied,
 * keeps it; that group must translate through a stage-2 bank. Those groups
 * are the top ones, a contiguous suffix, and the distinct banks they use,
 * which streams may share, are the top banks. The shadow bank is the bank
 * below them, with the highest 8-bit VMID none of them uses. A stream no
 * valid group matches keeps no group: it is only kept from the host's
 * groups (smmu_filter_smr()), so it faults. Streams are compared on the ID
 * bits of @sid_mask only. -EINVAL if two of them could match the same
 * stream or one sets an ID or mask bit outside @sid_mask, -EBUSY if a
 * valid group could match one without matching it exactly, as the
 * stream's owner is then unknown, or firmware left a kept group otherwise.
 */
static inline int smmu_layout_secure(struct smmu_layout *l, u32 nr_smr, u32 nr_cb,
				     u32 sid_mask, const u32 *sec, u32 nr_sec,
				     const u32 *smr, const u32 *s2cr, const u32 *cbar)
{
	u32 grp[ARM_SMMU_PKVM_MAX_SECURE], cb[ARM_SMMU_PKVM_MAX_SECURE];
	u32 i, j, g, nr_grp = 0, nr_bank = 0, vmid;
	int ret;

	ret = smmu_layout_init(nr_smr, nr_cb, l);
	if (ret || !nr_sec)
		return ret;
	if (nr_sec > ARM_SMMU_PKVM_MAX_SECURE)
		return -ENOSPC;
	ret = smmu_secure_marks_ok(sec, nr_sec, sid_mask);
	if (ret)
		return ret;
	l->sid_mask = sid_mask;

	for (i = 0; i < nr_sec; i++) {
		u32 found = nr_smr;

		for (g = 0; g < nr_smr; g++) {
			if (!(smr[g] & ARM_SMMU_SMR_VALID) ||
			    !smmu_smr_overlap(smr[g], sec[i], sid_mask))
				continue;
			if (smmu_smr_norm(smr[g]) != (ARM_SMMU_SMR_VALID | smmu_smr_norm(sec[i])) ||
			    found != nr_smr)
				return -EBUSY;
			found = g;
		}
		if (found == nr_smr)
			continue;
		if (FIELD_GET(ARM_SMMU_S2CR_TYPE, s2cr[found]) != S2CR_TYPE_TRANS)
			return -EBUSY;
		cb[nr_grp] = FIELD_GET(ARM_SMMU_S2CR_CBNDX, s2cr[found]);
		if (cb[nr_grp] >= nr_cb ||
		    FIELD_GET(ARM_SMMU_CBAR_TYPE, cbar[cb[nr_grp]]) != CBAR_TYPE_S2_TRANS)
			return -EBUSY;
		for (j = 0; j < nr_grp && cb[j] != cb[nr_grp]; j++)
			;
		if (j == nr_grp)
			nr_bank++;
		grp[nr_grp++] = found;
	}
	if (!nr_grp)
		return 0;
	if (nr_grp >= nr_smr || nr_cb < nr_bank + 2)
		return -ENOSPC;
	for (i = 0; i < nr_grp; i++)
		if (grp[i] < nr_smr - nr_grp || cb[i] < nr_cb - nr_bank)
			return -EBUSY;

	for (vmid = SMMU_NR_VMIDS - 1; vmid; vmid--) {
		for (i = 0; i < nr_grp; i++)
			if (FIELD_GET(ARM_SMMU_CBAR_VMID, cbar[cb[i]]) == vmid)
				break;
		if (i == nr_grp)
			break;
	}

	l->smr_host = nr_smr - nr_grp;
	l->smr_sec = nr_grp;
	l->cb_shadow = nr_cb - nr_bank - 1;
	l->cb_host = l->cb_shadow;
	l->vmid_shadow = vmid;
	return 0;
}

/*
 * The layout of a power-gated instance with @nr_sec secure streams. What
 * firmware programmed for them is lost at each power-off and cannot be
 * read at init, so each keeps one of the top groups and one of the top
 * banks, which the host never sees; the shadow bank is below them.
 */
static inline int smmu_layout_gated(struct smmu_layout *l, u32 nr_smr, u32 nr_cb,
				    u32 nr_sec)
{
	int ret;

	ret = smmu_layout_init(nr_smr, nr_cb, l);
	if (ret || !nr_sec)
		return ret;
	if (nr_sec > ARM_SMMU_PKVM_MAX_SECURE || nr_sec >= nr_smr ||
	    nr_cb < nr_sec + 2)
		return -ENOSPC;
	l->smr_host = nr_smr - nr_sec;
	l->cb_shadow = nr_cb - nr_sec - 1;
	l->cb_host = l->cb_shadow;
	return 0;
}

/* The first host bank that may do stage 1, from ID1.NUMS2CB */
static inline u32 smmu_cb_s1(const struct smmu_layout *l, u32 id1)
{
	return min_t(u32, FIELD_GET(ARM_SMMU_ID1_NUMS2CB, id1), l->cb_host);
}

/*
 * Whether firmware left a valid stream translating through the bank the
 * hypervisor takes or one above it, directly or as the stage 2 of a
 * nested bank: it cannot be nested and would lose its translation.
 */
static inline bool smmu_boot_uses_shadow(const struct smmu_layout *l,
					 const u32 *smr, const u32 *s2cr,
					 const u32 *cbar)
{
	u32 g, cb;

	for (g = 0; g < l->smr_host; g++) {
		if (!(smr[g] & ARM_SMMU_SMR_VALID) ||
		    FIELD_GET(ARM_SMMU_S2CR_TYPE, s2cr[g]) != S2CR_TYPE_TRANS)
			continue;
		cb = FIELD_GET(ARM_SMMU_S2CR_CBNDX, s2cr[g]);
		if (cb >= l->cb_host ||
		    (FIELD_GET(ARM_SMMU_CBAR_TYPE, cbar[cb]) == CBAR_TYPE_S1_TRANS_S2_TRANS &&
		     FIELD_GET(ARM_SMMU_CBAR_S2CBNDX, cbar[cb]) >= l->cb_host))
			return true;
	}
	return false;
}

/* The shadow bank's registers as read back */
struct smmu_shadow_regs {
	u64	ttbr0;
	u32	cbar;
	u32	cba2r;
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
	       (r->cba2r & ARM_SMMU_CBA2R_VA64) && r->ttbr0 == vttbr &&
	       !((r->tcr ^ vtcr) & ~ARM_SMMU_VTCR_RES1) &&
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
	SMMU_GR1_BANK,		/* CBFRSYNRA of a host bank, only the SMMU writes it */
	SMMU_GR1_CBA2R,		/* filtered */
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
	if (off < ARM_SMMU_GR1_CBFRSYNRA(0))
		return SMMU_GR1_CBAR;
	return off < ARM_SMMU_GR1_CBA2R(0) ? SMMU_GR1_BANK : SMMU_GR1_CBA2R;
}

/* The CBA2R the hardware gets: the host bank's format, nothing else */
static inline u32 smmu_filter_cba2r(u32 val)
{
	return val & ARM_SMMU_CBA2R_VA64;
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
 * Whether the hardware gets the host's CBAR of bank @n. A bank below cb_s1
 * only does stage 2, so it takes no stage-1 type, and no stream reaches it
 * (smmu_filter_s2cr()): it keeps what firmware left.
 */
static inline bool smmu_cbar_written(const struct smmu_layout *l, u32 n)
{
	return n >= l->cb_s1 && n < l->cb_host;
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
 * The SMR the hardware gets for a host SMR, at each host write and each
 * take: one that could match a stream of the secure world is invalid, so
 * the host can neither take that stream to its own bank nor make it match
 * two groups. A host read gives the hardware value; the copy replayed at
 * a take keeps what the host wrote.
 */
static inline u32 smmu_filter_smr(const u32 *sec, u32 nr_sec, u32 sid_mask, u32 val)
{
	u32 i;

	if (!(val & ARM_SMMU_SMR_VALID))
		return val;
	for (i = 0; i < nr_sec; i++)
		if (smmu_smr_overlap(val, sec[i], sid_mask))
			return val & ~ARM_SMMU_SMR_VALID;
	return val;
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
 * The sCR0 the hardware gets: only the fields arm-smmu sets, and a stream
 * that no group or two groups match faults. The host cannot disable
 * translation, stall every stream on a fault or override the attributes
 * of transactions.
 */
#define SMMU_SCR0_HOST	(ARM_SMMU_sCR0_GFRE | ARM_SMMU_sCR0_GFIE |	\
			 ARM_SMMU_sCR0_GCFGFRE | ARM_SMMU_sCR0_GCFGFIE | \
			 ARM_SMMU_sCR0_VMIDPNE | ARM_SMMU_sCR0_PTM)

static inline u32 smmu_filter_scr0(u32 val)
{
	return (val & SMMU_SCR0_HOST) | ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG;
}

#define SMMU_SCR0_REPORT	(ARM_SMMU_sCR0_GFRE | ARM_SMMU_sCR0_GFIE |	\
				 ARM_SMMU_sCR0_GCFGFRE | ARM_SMMU_sCR0_GCFGFIE)

/*
 * The other GR0 registers the host may write unfiltered, those arm-smmu
 * writes: the fault status, TLB invalidation and its sync.
 */
static inline bool smmu_gr0_host_write(u32 off)
{
	switch (off) {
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

/* ID2.IAS and ID2.OAS in bits */
static inline unsigned int smmu_id_size_to_bits(u32 size)
{
	static const u8 bits[] = { 32, 36, 40, 42, 44, 48 };

	return size < ARRAY_SIZE(bits) ? bits[size] : 48;
}

/* An ID2.IAS or ID2.OAS field no wider than @bits */
static inline u32 smmu_id_size_clamp(u32 size, unsigned int bits)
{
	while (size && smmu_id_size_to_bits(size) > bits)
		size--;
	return size;
}

/*
 * The ID registers the host reads: the groups and banks it has, stage 1
 * only (its stage-2 banks are never stage-2 banks in the SMMU), without
 * 16-bit VMIDs, and addresses no wider than the shadow translates, as the
 * output of a host stage-1 bank is the shadow's input.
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
		val = u32_replace_bits(val, smmu_id_size_clamp(FIELD_GET(ARM_SMMU_ID2_IAS, val),
							       l->shadow_ias),
				       ARM_SMMU_ID2_IAS);
		val = u32_replace_bits(val, smmu_id_size_clamp(FIELD_GET(ARM_SMMU_ID2_OAS, val),
							       l->shadow_ias),
				       ARM_SMMU_ID2_OAS);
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
	       (id0 & ARM_SMMU_ID0_SMS) && (id0 & ARM_SMMU_ID0_S2TS) &&
	       (id0 & ARM_SMMU_ID0_NTS) &&
	       (id0 & ARM_SMMU_ID0_CTTW) &&
	       (id2 & ARM_SMMU_ID2_PTFS_4K) &&
	       (u64)(numpage + FIELD_GET(ARM_SMMU_ID1_NUMCB, id1)) * page <= size;
}

/*
 * The mirror's address sizes once an instance with @id2 walks it. It maps
 * addresses to themselves, so its input is no wider than its output.
 */
static inline void smmu_shadow_bits(u32 id2, unsigned int *ias, unsigned int *oas)
{
	*oas = min(*oas, smmu_id_size_to_bits(FIELD_GET(ARM_SMMU_ID2_OAS, id2)));
	*ias = min3(*ias, *oas, smmu_id_size_to_bits(FIELD_GET(ARM_SMMU_ID2_IAS, id2)));
}

/*
 * The instances the kernel described: page aligned, room for the two
 * global register pages and at least two banks, none overlapping another.
 * The banks of a power-gated instance fit the upper half of its space, with
 * one for each of its secure streams and two more.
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
		if (a->nr_secure > ARM_SMMU_PKVM_MAX_SECURE)
			return -EINVAL;
		for (j = 0; j < a->nr_secure; j++)
			if (a->secure[j] & ~SMMU_SMR_STREAM)
				return -EINVAL;
		if (smmu_power_gated(a) &&
		    (((a->size / 2) & (page - 1)) ||
		     a->nr_cb < a->nr_secure + 2 || a->nr_cb > SMMU_MAX_ENTRIES ||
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
 * The groups a block makes invalid. Without stream matching, which every
 * MMU-500 implements, that blocks nothing: none count, so no block holds.
 */
static inline u32 smmu_block_groups(u32 id0)
{
	return id0 & ARM_SMMU_ID0_SMS ? FIELD_GET(ARM_SMMU_ID0_NUMSMRG, id0) : 0;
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

/*
 * Whether a host access to a parked power-gated instance (blocked after
 * its boot state was read, not in use since) leaves it parked: a read,
 * where sCR0 reads back CLIENTPD, and a clear of the global fault status.
 * A fault handler that runs after the park then cannot arm it again
 * before the power-off; the host's programming does.
 */
static inline bool smmu_gated_parked_access(bool snapped, bool in_use, bool write,
					    u32 off)
{
	return snapped && !in_use && (!write || off == ARM_SMMU_GR0_sGFSR);
}

/* What a shadow change does to a power-gated instance, from its state */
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
