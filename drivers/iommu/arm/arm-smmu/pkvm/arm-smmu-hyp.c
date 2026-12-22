// SPDX-License-Identifier: GPL-2.0-only
/*
 * pKVM hypervisor driver for the Arm MMU-500: DMA isolation by trap and
 * emulate.
 *
 * An MMU-500 selects the translation of a stream through registers: a
 * stream match group (SMR and S2CR, in GR0) picks a context bank, whose
 * attributes (CBAR, in GR1) pick its stages; the tables are in memory. The
 * hypervisor takes the last context bank of each instance, or the one
 * below the banks of reserved streams (below), as a stage-2 bank walking
 * the shadow, one io-pgtable-arm mirror of the host stage-2 shared by
 * every instance, and takes the global register pages and the
 * shadow bank page from the host. It emulates aligned 32-bit host accesses
 * to GR0 and GR1: host stage-1 banks are nested on the shadow bank, a
 * bypass stream translates through it, and unmatched streams and those of
 * a host stage-2 bank fault. The other global register pages read as zero
 * and ignore writes. The host keeps direct access to the pages of its own
 * banks, which the hypervisor does not mediate.
 *
 * The hypervisor trusts the boot kernel, the device tree and firmware up
 * to pKVM initialisation, and must tolerate an untrusted host after it.
 * For streams routed through this SMMU, it completes invalidation before
 * returning ownership changes to the core. That relies on firmware keeping
 * the stream routing and the SMMU state intact: this driver adds no SCM
 * filter.
 *
 * Streams that the device tree reserves for the secure world keep the top
 * groups firmware programmed for them, and the top banks those translate
 * through, possibly shared. The shadow bank is the one below, the
 * hypervisor takes the reserved banks' pages too, and a host group that
 * could match such a stream is never valid.
 *
 * The MMU-500 of the Adreno GPU is in the GPU's power domain and can only
 * be accessed while the host keeps it powered and clocked, which it does
 * for every access to its registers. The hypervisor programs ("arms") it
 * at the first host access after the host stopped using it, or after it
 * lost its state, and invalidates shadow changes only while the host uses
 * it. Before runtime suspend the host writes sCR0.CLIENTPD, which the
 * hypervisor turns into a block. Only a block that reads back lets it skip
 * the invalidations until the next arming; after a failed one the instance
 * stays in use. The SMMU bypasses from a power-up until it is armed,
 * unless firmware restores its state.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/io-pgtable.h>
#include <linux/wordpart.h>

#include <asm/kvm_hyp.h>
#include <asm/kvm_mmu.h>

#include <nvhe/iommu.h>
#include <nvhe/mem_protect.h>
#include <nvhe/spinlock.h>

#include "../../../io-pgtable-arm.h"
#include "arm-smmu-hyp.h"

size_t __ro_after_init kvm_hyp_arm_smmu_pkvm_count;
struct arm_smmu_pkvm_smmu *kvm_hyp_arm_smmu_pkvm_smmus;

#define for_each_smmu(smmu)						\
	for ((smmu) = kvm_hyp_arm_smmu_pkvm_smmus;			\
	     (smmu) != &kvm_hyp_arm_smmu_pkvm_smmus[kvm_hyp_arm_smmu_pkvm_count]; \
	     (smmu)++)

/* Bounds a wait under smmu_lock, but only while the SMMU answers reads */
#define SMMU_POLL_TIMEOUT_US		2000

/* Wait until @cond holds, for SMMU_POLL_TIMEOUT_US at most */
#define smmu_poll(cond)							\
({									\
	u64 __start = __arch_counter_get_cntvct();			\
	int __ret = 0;							\
									\
	while (!(cond)) {						\
		if (__arch_counter_get_cntvct() - __start > poll_ticks) { \
			__ret = (cond) ? 0 : -ETIMEDOUT;		\
			break;						\
		}							\
		cpu_relax();						\
	}								\
	__ret;								\
})

/* The shadow stage-2, walked by every instance. Under host_mmu.lock. */
static struct io_pgtable *shadow_pgt;

/* The registers of every instance and the host's view of them */
static hyp_spinlock_t smmu_lock;
static bool smmus_ready;
static u64 poll_ticks;

static void smmu_tlb_sync_start(struct arm_smmu_pkvm_smmu *smmu)
{
	writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_sTLBGSYNC);
}

static int smmu_tlb_sync_wait(struct arm_smmu_pkvm_smmu *smmu)
{
	int ret;

	ret = smmu_poll(!(readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sTLBGSTATUS) &
			  ARM_SMMU_sTLBGSTATUS_GSACTIVE));
	/* No load from a page the sync fenced off goes before its end */
	rmb();
	return ret;
}

static int smmu_tlb_sync(struct arm_smmu_pkvm_smmu *smmu)
{
	smmu_tlb_sync_start(smmu);
	return smmu_tlb_sync_wait(smmu);
}

static bool smmu_block(struct arm_smmu_pkvm_smmu *smmu);
static bool smmu_intact(struct arm_smmu_pkvm_smmu *smmu);
static int smmu_restore(struct arm_smmu_pkvm_smmu *smmu);

/*
 * What a shadow change does to an instance: a power-gated one the host does
 * not use, and one whose confirmed block still holds, are left alone, as no
 * stream matches there, and are invalidated when next programmed.
 */
static enum smmu_flush_act smmu_inv_act(struct arm_smmu_pkvm_smmu *smmu)
{
	if (smmu_power_gated(smmu))
		return smmu_gated_flush_act(smmu->in_use, smmu->armed, smmu->held);
	if (!smmu->armed && smmu->held &&
	    smmu_scr0_intact(readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sCR0)))
		return SMMU_FLUSH_NONE;
	return SMMU_FLUSH_INVAL;
}

/*
 * The shadow changed. Called with host_mmu.lock held, it takes smmu_lock,
 * the only order in which the two nest. TLBIALLNSNH drops every non-secure
 * non-hypervisor entry whatever its VMID, so also the combined entries of
 * the host banks nested on the shadow. Every instance invalidates and
 * starts its sync before the first sync is waited for, so the wait is the
 * slowest instance's. One that lost its state or whose sync timed out is
 * programmed again, or blocked, one after another, each with waits of its
 * own; only a block that does not take fails the change.
 */
static int smmu_tlb_inv_shadow(void)
{
	struct arm_smmu_pkvm_smmu *smmu;
	int ret = 0;

	/* The table updates are visible to the walkers before the TLBI */
	wmb();
	hyp_spin_lock(&smmu_lock);
	for_each_smmu(smmu) {
		smmu->flush = smmu_inv_act(smmu);
		if (smmu->flush != SMMU_FLUSH_INVAL)
			continue;
		writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
		smmu_tlb_sync_start(smmu);
	}
	for_each_smmu(smmu) {
		switch (smmu->flush) {
		case SMMU_FLUSH_NONE:
			break;
		case SMMU_FLUSH_INVAL:
			if ((smmu_tlb_sync_wait(smmu) ||
			     !(smmu->armed && smmu_intact(smmu))) &&
			    smmu_restore(smmu) == -EIO)
				ret = -EIO;
			break;
		case SMMU_FLUSH_BLOCK:
			if (!smmu_block(smmu))
				ret = -EIO;
			break;
		}
	}
	hyp_spin_unlock(&smmu_lock);
	return ret;
}

/* Unmaps are invalidated once per host_stage2_idmap call */
static void smmu_tlb_flush_walk(unsigned long iova, size_t size,
				size_t granule, void *cookie)
{
}

static void smmu_tlb_add_page(struct iommu_iotlb_gather *gather,
			      unsigned long iova, size_t granule, void *cookie)
{
}

static const struct iommu_flush_ops smmu_tlb_ops = {
	.tlb_flush_walk	= smmu_tlb_flush_walk,
	.tlb_add_page	= smmu_tlb_add_page,
};

static size_t smmu_pgsize_idmap(size_t size, u64 paddr, size_t pgsize_bitmap)
{
	size_t pgsizes = pgsize_bitmap & GENMASK_ULL(__fls(size), 0);

	if (paddr)
		pgsizes &= GENMASK_ULL(__ffs(paddr), 0);
	WARN_ON(!pgsizes);
	return BIT(__fls(pgsizes));
}

/*
 * Memory is mapped with pages so that an ownership change never splits a
 * block; MMIO with the largest blocks that fit, as pKVM takes none from
 * the host after initialisation (io-pgtable-arm cannot split a block).
 * So an unmap that removes nothing found no page there, and the walk moves
 * on by a page; were MMIO to change owner after initialisation, an absent
 * page would have to be told apart from one inside a mapped block.
 */
static int smmu_idmap(phys_addr_t start, phys_addr_t end, int prot, bool *inval)
{
	struct io_pgtable *pgt = shadow_pgt;
	size_t pgsize = PAGE_SIZE, size, done, n;
	bool one = false;
	int ret = 0;

	end = min_t(phys_addr_t, end, BIT_ULL(min(pgt->cfg.ias, pgt->cfg.oas)));
	if (start >= end)
		return 0;
	size = end - start;

	if (!prot) {
		struct iommu_iotlb_gather gather;

		while (size) {
			iommu_iotlb_gather_init(&gather);
			done = pgt->ops.unmap_pages(&pgt->ops, start, pgsize,
						    size / pgsize, &gather);
			if (done)
				*inval = true;
			else
				done = pgsize;
			size -= min(done, size);
			start += done;
		}
		return 0;
	}

	if (!(prot & IOMMU_MMIO))
		prot |= IOMMU_CACHE;
	while (size) {
		if (prot & IOMMU_MMIO)
			pgsize = smmu_pgsize_idmap(size, start, pgt->cfg.pgsize_bitmap);
		n = one ? 1 : size / pgsize;
		done = 0;
		ret = pgt->ops.map_pages(&pgt->ops, start, start, pgsize, n,
					 prot, 0, &done);
		size -= done;
		start += done;
		/*
		 * Already mapped: the core maps a range again with the same
		 * prot. -EEXIST names no page, so go on page by page.
		 */
		if (ret == -EEXIST) {
			ret = 0;
			if (n == 1) {
				size -= pgsize;
				start += pgsize;
			}
			one = true;
			continue;
		}
		if (ret || !done)
			break;
	}
	if (!ret && WARN_ON(size))
		ret = -EINVAL;
	return ret;
}

static int smmu_host_stage2_idmap(phys_addr_t start, phys_addr_t end, int prot)
{
	bool inval = false;
	int ret;

	ret = smmu_idmap(start, end, prot, &inval);
	if (inval && smmus_ready && smmu_tlb_inv_shadow())
		ret = ret ?: -EIO;
	return ret;
}

static u32 smmu_host_cbar(struct arm_smmu_pkvm_smmu *smmu, u32 val)
{
	return smmu_filter_cbar(&smmu->l, val);
}

static u32 smmu_host_smr(struct arm_smmu_pkvm_smmu *smmu, u32 val)
{
	return smmu_filter_smr(smmu->secure, smmu->nr_secure, smmu->l.sid_mask, val);
}

static u32 smmu_host_s2cr(struct arm_smmu_pkvm_smmu *smmu, u32 val)
{
	return smmu_filter_s2cr(&smmu->l, smmu->cbar, val);
}

static bool smmu_reg_in(u32 off, u32 first, u32 nr, u32 *n)
{
	if (off < first || off >= first + nr * 4)
		return false;
	*n = (off - first) / 4;
	return true;
}

/*
 * S2CR reads give what the host wrote, the ID registers the host's share
 * and groups the host does not have zero; other reads reach the hardware.
 */
static u32 smmu_gr0_read(struct arm_smmu_pkvm_smmu *smmu, u32 off)
{
	u32 n;

	if (smmu_reg_in(off, ARM_SMMU_GR0_S2CR(0), SMMU_MAX_ENTRIES, &n))
		return n < smmu->l.smr_host ? smmu->s2cr[n] : 0;
	if (smmu_reg_in(off, ARM_SMMU_GR0_SMR(0), SMMU_MAX_ENTRIES, &n) &&
	    n >= smmu->l.smr_host)
		return 0;
	return smmu_filter_id(&smmu->l, off, readl_relaxed(smmu->gr0 + off));
}

static void smmu_gr0_write(struct arm_smmu_pkvm_smmu *smmu, u32 off, u32 val)
{
	u32 n;

	if (off == ARM_SMMU_GR0_sCR0) {
		smmu->scr0 = val;
		val = smmu_filter_scr0(val);
	} else if (smmu_reg_in(off, ARM_SMMU_GR0_SMR(0), SMMU_MAX_ENTRIES, &n)) {
		if (n >= smmu->l.smr_host)
			return;
		smmu->smr[n] = val;
		val = smmu_host_smr(smmu, val);
	} else if (smmu_reg_in(off, ARM_SMMU_GR0_S2CR(0), SMMU_MAX_ENTRIES, &n)) {
		if (n >= smmu->l.smr_host)
			return;
		smmu->s2cr[n] = val;
		val = smmu_host_s2cr(smmu, val);
	} else if (off == ARM_SMMU_GR0_sACR) {
		val = smmu_filter_sacr(readl_relaxed(smmu->gr0 + off), val);
	} else if (!smmu_gr0_host_write(off)) {
		return;
	}
	writel_relaxed(val, smmu->gr0 + off);
}

static u32 smmu_gr1_read(struct arm_smmu_pkvm_smmu *smmu, u32 off)
{
	u32 n;

	switch (smmu_gr1_decode(&smmu->l, off, &n)) {
	case SMMU_GR1_CBAR:
		return smmu->cbar[n];
	case SMMU_GR1_BANK:
	case SMMU_GR1_CBA2R:
		return readl_relaxed(smmu->gr1 + off);
	default:
		return 0;
	}
}

static void smmu_bank_s2crs(struct arm_smmu_pkvm_smmu *smmu, u32 n)
{
	u32 g;

	for (g = 0; g < smmu->l.smr_host; g++)
		if (FIELD_GET(ARM_SMMU_S2CR_CBNDX, smmu->s2cr[g]) == n)
			writel_relaxed(smmu_host_s2cr(smmu, smmu->s2cr[g]),
				       smmu->gr0 + ARM_SMMU_GR0_S2CR(g));
}

static void smmu_gr1_write(struct arm_smmu_pkvm_smmu *smmu, u32 off, u32 val)
{
	enum smmu_restage restage;
	u32 n;

	switch (smmu_gr1_decode(&smmu->l, off, &n)) {
	case SMMU_GR1_NONE:
	case SMMU_GR1_BANK:
		return;
	case SMMU_GR1_CBA2R:
		writel_relaxed(smmu_filter_cba2r(val), smmu->gr1 + off);
		return;
	case SMMU_GR1_CBAR:
		break;
	}

	restage = smmu_cbar_restage(smmu->cbar[n], val);
	smmu->cbar[n] = val;
	if (!smmu_cbar_written(&smmu->l, n))
		return;
	if (restage == SMMU_RESTAGE_BEFORE)
		smmu_bank_s2crs(smmu, n);
	writel_relaxed(smmu_host_cbar(smmu, val), smmu->gr1 + off);
	if (restage == SMMU_RESTAGE_AFTER)
		smmu_bank_s2crs(smmu, n);
}

static bool smmu_access(struct arm_smmu_pkvm_smmu *smmu);
static bool smmu_gated_access(struct arm_smmu_pkvm_smmu *smmu);
static void smmu_gated_park(struct arm_smmu_pkvm_smmu *smmu);

static bool smmu_dabt_handler(struct user_pt_regs *regs, u64 esr, u64 addr)
{
	u32 rt = FIELD_GET(ESR_ELx_SRT_MASK, esr);
	struct arm_smmu_pkvm_smmu *smmu;
	bool gated, parked, reach;
	u64 off, val;

	if (!smmus_ready)
		return false;
	smmu = smmu_for_addr(kvm_hyp_arm_smmu_pkvm_smmus,
			     kvm_hyp_arm_smmu_pkvm_count, addr, PAGE_SIZE);
	if (!smmu)
		return false;
	off = addr - smmu->base;

	/* arm-smmu only makes 32-bit accesses to the global registers */
	if (FIELD_GET(ESR_ELx_SAS, esr) != 2 || (off & 3))
		return false;

	hyp_spin_lock(&smmu_lock);
	gated = smmu_power_gated(smmu);
	val = rt == 31 ? 0 : lower_32_bits(regs->regs[rt]);
	if (gated && (esr & ESR_ELx_WNR) && off == ARM_SMMU_GR0_sCR0 &&
	    (val & ARM_SMMU_sCR0_CLIENTPD)) {
		smmu_gated_park(smmu);
		hyp_spin_unlock(&smmu_lock);
		return true;
	}
	parked = gated && smmu_gated_parked_access(smmu->snapped, smmu->in_use,
						   esr & ESR_ELx_WNR, off);
	/* Past GR1, or refused: reads as 0 */
	if (parked)
		reach = off < 2 * PAGE_SIZE && !smmu->refused;
	else if (gated)
		reach = off < 2 * PAGE_SIZE && smmu_gated_access(smmu);
	else
		reach = off < 2 * PAGE_SIZE && smmu_access(smmu);
	if (esr & ESR_ELx_WNR) {
		if (reach && off < PAGE_SIZE)
			smmu_gr0_write(smmu, off, val);
		else if (reach)
			smmu_gr1_write(smmu, off - PAGE_SIZE, val);
	} else {
		val = 0;
		if (parked && off == ARM_SMMU_GR0_sCR0)
			val = ARM_SMMU_sCR0_CLIENTPD;
		else if (reach && off < PAGE_SIZE)
			val = smmu_gr0_read(smmu, off);
		else if (reach)
			val = smmu_gr1_read(smmu, off - PAGE_SIZE);
		if (esr & ESR_ELx_SSE)
			val = (u64)(s64)(s32)val;
		if (!(esr & ESR_ELx_SF))
			val = lower_32_bits(val);
		if (rt != 31)
			regs->regs[rt] = val;
	}
	hyp_spin_unlock(&smmu_lock);
	return true;
}

static int smmu_donate_mmio(struct arm_smmu_pkvm_smmu *smmu, phys_addr_t pa,
			    u64 nr_pages, void __iomem **va)
{
	struct smmu_mmio *m = &smmu->mmio[smmu->nr_mmio];
	unsigned long haddr;
	int ret;

	if (WARN_ON(smmu->nr_mmio == ARRAY_SIZE(smmu->mmio)))
		return -EINVAL;
	ret = __pkvm_host_donate_hyp_mmio(hyp_phys_to_pfn(pa), nr_pages, &haddr);
	if (ret)
		return ret;
	m->pfn = hyp_phys_to_pfn(pa);
	m->nr_pages = nr_pages;
	m->va = haddr;
	smmu->nr_mmio++;
	*va = (void __iomem *)haddr;
	return 0;
}

/* At a failed init: give the host back what smmu_donate_mmio() took */
static void smmu_reclaim_mmio(struct arm_smmu_pkvm_smmu *smmu)
{
	struct smmu_mmio *m;

	while (smmu->nr_mmio) {
		m = &smmu->mmio[--smmu->nr_mmio];
		WARN_ON(__pkvm_hyp_donate_host_mmio(m->pfn, m->nr_pages, m->va));
	}
}

/* The page of the bank secure group @g translates through */
static void __iomem *smmu_secure_bank(struct arm_smmu_pkvm_smmu *smmu, u32 g)
{
	return smmu->cb + (FIELD_GET(ARM_SMMU_S2CR_CBNDX, smmu->s2cr[g]) -
			   smmu->l.cb_shadow) * PAGE_SIZE;
}

/*
 * While the host is still trusted, before any instance is programmed: take
 * the global register pages, check the SMMU and decide the layout.
 */
static int smmu_probe_device(struct arm_smmu_pkvm_smmu *smmu, struct io_pgtable_cfg *cfg)
{
	u32 id0, id1, id2, numpage, nr_smr, nr_cb, g;
	void __iomem *va;
	int ret;

	ret = smmu_donate_mmio(smmu, smmu->base, 2, &smmu->gr0);
	if (ret)
		return ret;
	smmu->gr1 = smmu->gr0 + PAGE_SIZE;

	id0 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID0);
	id1 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID1);
	id2 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID2);
	if (!smmu_id_ok(id0, id1, id2, smmu->size, PAGE_SIZE))
		return -EINVAL;
	nr_smr = FIELD_GET(ARM_SMMU_ID0_NUMSMRG, id0);
	nr_cb = FIELD_GET(ARM_SMMU_ID1_NUMCB, id1);

	/*
	 * What firmware programmed: the secure world's entries, and those the
	 * host driver takes over.
	 */
	for (g = 0; g < nr_smr; g++) {
		smmu->smr[g] = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_SMR(g));
		smmu->s2cr[g] = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_S2CR(g));
	}
	for (g = 0; g < nr_cb; g++)
		smmu->cbar[g] = readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBAR(g));
	ret = smmu_layout_secure(&smmu->l, nr_smr, nr_cb, smmu_id_sid_mask(id0),
				 smmu->secure, smmu->nr_secure, smmu->smr, smmu->s2cr,
				 smmu->cbar);
	if (ret)
		return ret;
	smmu->l.cb_s1 = smmu_cb_s1(&smmu->l, id1);
	smmu->scr0 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sCR0);
	for (g = smmu->l.smr_host; g < smmu->l.smr_host + smmu->l.smr_sec; g++) {
		u32 cb = FIELD_GET(ARM_SMMU_S2CR_CBNDX, smmu->s2cr[g]);

		if (!smmu_secure_vmid_ok(smmu->scr0, smmu->cbar[cb],
					 readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBA2R(cb))))
			return -EBUSY;
	}
	if (smmu_boot_uses_shadow(&smmu->l, smmu->smr, smmu->s2cr, smmu->cbar))
		return -EBUSY;

	smmu_shadow_bits(id2, &cfg->ias, &cfg->oas);

	numpage = 1 << (FIELD_GET(ARM_SMMU_ID1_NUMPAGENDXB, id1) + 1);
	if (numpage > 2) {
		ret = smmu_donate_mmio(smmu, smmu->base + 2 * PAGE_SIZE, numpage - 2, &va);
		if (ret)
			return ret;
	}
	smmu->nr_global = numpage;
	ret = smmu_donate_mmio(smmu, smmu->base + (u64)(numpage + smmu->l.cb_shadow) * PAGE_SIZE,
			       nr_cb - smmu->l.cb_shadow, &smmu->cb);
	if (ret)
		return ret;
	for (g = smmu->l.smr_host; g < smmu->l.smr_host + smmu->l.smr_sec; g++)
		if (!(readl_relaxed(smmu_secure_bank(smmu, g) + ARM_SMMU_CB_SCTLR) &
		      ARM_SMMU_SCTLR_M))
			return -EBUSY;
	return 0;
}

/* The next-page prefetcher is off, as arm_mmu500_reset() has it for the host */
static void smmu_shadow_cpre_off(struct arm_smmu_pkvm_smmu *smmu)
{
	u32 reg;

	if (!IS_ENABLED(CONFIG_ARM_SMMU_MMU_500_CPRE_ERRATA))
		return;
	/* From r2p0, ACTLR writes stick only with the lock clear */
	reg = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID7);
	if (FIELD_GET(ARM_SMMU_ID7_MAJOR, reg) >= 2) {
		reg = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sACR);
		writel_relaxed(reg & ~ARM_MMU500_ACR_CACHE_LOCK,
			       smmu->gr0 + ARM_SMMU_GR0_sACR);
	}
	reg = readl_relaxed(smmu->cb + ARM_SMMU_CB_ACTLR);
	writel_relaxed(reg & ~ARM_MMU500_ACTLR_CPRE, smmu->cb + ARM_SMMU_CB_ACTLR);
}

/*
 * The shadow bank. A fault aborts the transaction without an interrupt
 * and, with every host bank nested here, must not stall the other
 * masters' transactions either (HUPCF).
 */
static void smmu_program_shadow(struct arm_smmu_pkvm_smmu *smmu)
{
	struct io_pgtable_cfg *cfg = &shadow_pgt->cfg;
	u32 cb = smmu->l.cb_shadow;

	writel_relaxed(0, smmu->cb + ARM_SMMU_CB_SCTLR);
	smmu_shadow_cpre_off(smmu);
	writel_relaxed(ARM_SMMU_CBA2R_VA64, smmu->gr1 + ARM_SMMU_GR1_CBA2R(cb));
	writel_relaxed(FIELD_PREP(ARM_SMMU_CBAR_TYPE, CBAR_TYPE_S2_TRANS) |
		       FIELD_PREP(ARM_SMMU_CBAR_VMID, smmu->l.vmid_shadow),
		       smmu->gr1 + ARM_SMMU_GR1_CBAR(cb));
	writeq_relaxed(cfg->arm_lpae_s2_cfg.vttbr, smmu->cb + ARM_SMMU_CB_TTBR0);
	writel_relaxed(arm_smmu_lpae_vtcr(cfg), smmu->cb + ARM_SMMU_CB_TCR);
	writel_relaxed(ARM_SMMU_CB_FSR_FAULT, smmu->cb + ARM_SMMU_CB_FSR);
	/* The bank is configured before translation is enabled */
	wmb();
	writel_relaxed(ARM_SMMU_SCTLR_HUPCF | ARM_SMMU_SCTLR_CFRE |
		       ARM_SMMU_SCTLR_AFE | ARM_SMMU_SCTLR_TRE | ARM_SMMU_SCTLR_M,
		       smmu->cb + ARM_SMMU_CB_SCTLR);
}

static bool smmu_shadow_ok(struct arm_smmu_pkvm_smmu *smmu)
{
	struct io_pgtable_cfg *cfg = &shadow_pgt->cfg;
	struct smmu_shadow_regs r = {
		.ttbr0	= readq_relaxed(smmu->cb + ARM_SMMU_CB_TTBR0),
		.cbar	= readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBAR(smmu->l.cb_shadow)),
		.cba2r	= readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBA2R(smmu->l.cb_shadow)),
		.tcr	= readl_relaxed(smmu->cb + ARM_SMMU_CB_TCR),
		.sctlr	= readl_relaxed(smmu->cb + ARM_SMMU_CB_SCTLR),
	};

	return smmu_shadow_intact(&smmu->l, &r, cfg->arm_lpae_s2_cfg.vttbr,
				  arm_smmu_lpae_vtcr(cfg));
}

/*
 * At each take and block, not continuously: a group of the secure world
 * that fails smmu_secure_kept(), as after a reset, could match any stream.
 * It is made invalid, and its stream faults. Returns whether every such
 * group reads back invalid. Firmware still keeps the secure tables, which
 * devices issue those stream IDs and any other path to these registers.
 */
static bool smmu_fence_secure(struct arm_smmu_pkvm_smmu *smmu)
{
	bool fenced = true;
	u32 g, cb;

	for (g = smmu->l.smr_host; g < smmu->l.smr_host + smmu->l.smr_sec; g++) {
		cb = FIELD_GET(ARM_SMMU_S2CR_CBNDX, smmu->s2cr[g]);
		if (smmu_secure_kept(smmu->smr[g], smmu->s2cr[g], smmu->cbar[cb],
				     readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_SMR(g)),
				     readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_S2CR(g)),
				     readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBAR(cb)),
				     readl_relaxed(smmu_secure_bank(smmu, g) + ARM_SMMU_CB_SCTLR)))
			continue;
		writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_SMR(g));
		if (readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_SMR(g)) & ARM_SMMU_SMR_VALID)
			fenced = false;
	}
	return fenced;
}

/*
 * The groups of the secure streams of a power-gated instance hold what its
 * last power-up left: made invalid, so that only the secure world programs
 * them, and its streams fault until it does.
 */
static bool smmu_fence_gated(struct arm_smmu_pkvm_smmu *smmu)
{
	bool fenced = true;
	u32 g;

	if (!smmu_power_gated(smmu))
		return true;
	for (g = smmu->l.smr_host; g < smmu->l.smr_host + smmu->nr_secure; g++) {
		writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_SMR(g));
		if (readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_SMR(g)) & ARM_SMMU_SMR_VALID)
			fenced = false;
	}
	return fenced;
}

/*
 * Program the shadow bank, nest the host's entries on it from its copies
 * and invalidate what the SMMU cached.
 */
static int smmu_take_device(struct arm_smmu_pkvm_smmu *smmu)
{
	u32 g, scr0 = smmu_filter_scr0(smmu->scr0);
	int ret;

	/* The shadow and sCR0 alone can read back intact: trusted once done */
	smmu->armed = false;
	/* Host banks may still be nested on an intact shadow: keep it on */
	if (!smmu_shadow_ok(smmu))
		smmu_program_shadow(smmu);
	if (!smmu_shadow_ok(smmu))
		return -EBUSY;
	/*
	 * Unmatched streams fault and what the SMMU cached is gone before the
	 * entries are rewritten. Faults are reported once it is armed, so a
	 * failed programming that ends in a block reports none.
	 */
	writel_relaxed(scr0 & ~SMMU_SCR0_REPORT, smmu->gr0 + ARM_SMMU_GR0_sCR0);
	/* After sCR0: a group made invalid then makes its stream fault */
	if (!smmu_fence_secure(smmu) || !smmu_fence_gated(smmu))
		return -EIO;
	writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
	ret = smmu_tlb_sync(smmu);
	if (ret)
		return ret;
	for (g = smmu->l.cb_s1; g < smmu->l.cb_host; g++)
		writel_relaxed(smmu_host_cbar(smmu, smmu->cbar[g]),
			       smmu->gr1 + ARM_SMMU_GR1_CBAR(g));
	for (g = 0; g < smmu->l.smr_host; g++) {
		writel_relaxed(smmu_host_s2cr(smmu, smmu->s2cr[g]),
			       smmu->gr0 + ARM_SMMU_GR0_S2CR(g));
		writel_relaxed(smmu_host_smr(smmu, smmu->smr[g]),
			       smmu->gr0 + ARM_SMMU_GR0_SMR(g));
	}
	writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
	ret = smmu_tlb_sync(smmu);
	/* Firmware may ignore the writes, as it may for the shadow bank */
	if (!ret && !smmu_intact(smmu))
		ret = -EIO;
	if (!ret)
		writel_relaxed(scr0, smmu->gr0 + ARM_SMMU_GR0_sCR0);
	smmu->armed = !ret;
	if (!ret)
		smmu->held = false;
	return ret;
}

/*
 * Power-gated instances. The host only accesses the registers with the
 * SMMU powered and clocked; the hypervisor touches it only then, or while
 * the host uses it.
 */

/*
 * Make every stream but the secure world's fault, so that nothing the host
 * programs reaches memory. Returns whether the SMMU took it ("held").
 */
static bool smmu_block(struct arm_smmu_pkvm_smmu *smmu)
{
	u32 g, smr_any = 0;
	u32 nr = smmu_block_groups(readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID0));
	bool fenced, id_kept = true;
	int sync;

	smmu->armed = false;
	/* The host's groups as found at init; an ID0 that disagrees confirms no block */
	if (smmu->l.smr_sec) {
		id_kept = nr == smmu->l.smr_host + smmu->l.smr_sec;
		nr = smmu->l.smr_host;
	}
	writel_relaxed(ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG,
		       smmu->gr0 + ARM_SMMU_GR0_sCR0);
	fenced = smmu_fence_secure(smmu);
	for (g = 0; g < nr; g++)
		writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_SMR(g));
	writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
	sync = smmu_tlb_sync(smmu);
	for (g = 0; g < nr; g++)
		smr_any |= readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_SMR(g));
	smmu->held = id_kept && fenced && smmu_block_held(sync, nr, smr_any,
					       readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sCR0));
	return smmu->held;
}

/*
 * Check the SMMU and program it from the host's copies. The state the host
 * takes over is read at the first arming whose ID checks pass; @scr0 is
 * sCR0 as the SMMU had it before that arming's first write.
 */
static int smmu_arm(struct arm_smmu_pkvm_smmu *smmu, u32 scr0)
{
	u32 id0, id1, id2, g;
	struct smmu_layout l;
	int ret;

	id0 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID0);
	id1 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID1);
	id2 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID2);
	if (!smmu_id_ok(id0, id1, id2, smmu->size, PAGE_SIZE) ||
	    !smmu_gated_id_ok(id1, smmu->size, smmu->nr_cb, PAGE_SIZE) ||
	    smmu_id_size_to_bits(FIELD_GET(ARM_SMMU_ID2_IAS, id2)) < shadow_pgt->cfg.ias ||
	    smmu_id_size_to_bits(FIELD_GET(ARM_SMMU_ID2_OAS, id2)) < shadow_pgt->cfg.oas)
		return -EINVAL;
	ret = smmu_layout_gated(&l, FIELD_GET(ARM_SMMU_ID0_NUMSMRG, id0), smmu->nr_cb,
				smmu->nr_secure);
	if (ret)
		return ret;
	if (smmu->nr_secure) {
		l.sid_mask = smmu_id_sid_mask(id0);
		ret = smmu_secure_marks_ok(smmu->secure, smmu->nr_secure, l.sid_mask);
		if (ret)
			return ret;
	}
	l.cb_s1 = smmu_cb_s1(&l, id1);

	switch (smmu_gated_boot_act(smmu->snapped, smmu->refused)) {
	case SMMU_BOOT_REFUSE:
		return -EBUSY;
	case SMMU_BOOT_READ:
		for (g = 0; g < l.smr_host; g++) {
			smmu->smr[g] = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_SMR(g));
			smmu->s2cr[g] = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_S2CR(g));
		}
		for (g = 0; g < l.cb_host; g++)
			smmu->cbar[g] = readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBAR(g));
		smmu->scr0 = scr0;
		/* Only the groups and stage-2 banks change, the rest is set at init */
		smmu->l.smr_host = l.smr_host;
		smmu->l.cb_s1 = l.cb_s1;
		smmu->l.sid_mask = l.sid_mask;
		smmu->snapped = true;
		smmu->refused = smmu_boot_uses_shadow(&l, smmu->smr, smmu->s2cr, smmu->cbar);
		if (smmu->refused)
			return -EBUSY;
		break;
	case SMMU_BOOT_KEEP:
		if (l.smr_host != smmu->l.smr_host || l.cb_s1 != smmu->l.cb_s1 ||
		    l.sid_mask != smmu->l.sid_mask)
			return -EINVAL;
		break;
	}

	return smmu_take_device(smmu);
}

/*
 * Whether the SMMU kept what the hypervisor programmed, which a reset or a
 * power loss undoes.
 */
static bool smmu_intact(struct arm_smmu_pkvm_smmu *smmu)
{
	return smmu_scr0_intact(readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sCR0)) &&
	       smmu_shadow_ok(smmu);
}

/*
 * An instance that lost its state (a reset, a power loss) or whose
 * invalidation timed out is programmed again from the host's copies, or
 * blocked if it cannot be. -EIO if the block did not take either. A
 * power-gated one is checked as at each arming.
 */
static int smmu_restore(struct arm_smmu_pkvm_smmu *smmu)
{
	int ret;

	if (smmu_power_gated(smmu))
		ret = smmu_arm(smmu, readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sCR0));
	else
		ret = smmu_take_device(smmu);
	if (!ret)
		return 0;
	return smmu_block(smmu) ? -EBUSY : -EIO;
}

/* Before a host access to an always-on instance: whether it may go on */
static bool smmu_access(struct arm_smmu_pkvm_smmu *smmu)
{
	return (smmu->armed && smmu_intact(smmu)) || !smmu_restore(smmu);
}

/*
 * Before a host access to the global registers, which the host makes with
 * the SMMU powered and clocked: whether it may go on. Before programming
 * the SMMU, the hypervisor's own sCR0 write makes unmatched streams fault;
 * it cannot cover the time since the power-up. A block follows if the SMMU
 * cannot be programmed.
 */
static bool smmu_gated_access(struct arm_smmu_pkvm_smmu *smmu)
{
	u32 scr0;

	/* In use since the host last disabled it, and still as programmed */
	if (smmu->in_use && smmu->armed && smmu_intact(smmu))
		return true;
	smmu->in_use = true;
	smmu->armed = false;
	scr0 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sCR0);
	writel_relaxed(ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG,
		       smmu->gr0 + ARM_SMMU_GR0_sCR0);
	if (smmu_arm(smmu, scr0)) {
		/* The block clears the groups before their boot state was read */
		if (!smmu->snapped) {
			smmu->snapped = true;
			smmu->refused = true;
		}
		smmu_block(smmu);
	}
	return smmu->armed;
}

/*
 * The host disables the SMMU before it powers it off: every stream faults
 * and the hypervisor leaves it alone until the host programs it again
 * (smmu_gated_parked_access()). If the block does not take, the SMMU stays
 * in use and sCR0 does not read back CLIENTPD, so the host keeps it
 * powered. A first access that disables it arms it first, as the block
 * clears the groups the boot state is read from.
 */
static void smmu_gated_park(struct arm_smmu_pkvm_smmu *smmu)
{
	if (!smmu->snapped)
		smmu_gated_access(smmu);
	smmu->in_use = !smmu_block(smmu);
}

/*
 * A power-gated instance at init: take its global register pages and the
 * pages of its shadow bank and of the banks reserved above it, without
 * touching the SMMU, which may be off. The groups are known once it is
 * armed.
 */
static int smmu_probe_gated(struct arm_smmu_pkvm_smmu *smmu)
{
	int ret;

	/* The group count is read at the first programming */
	ret = smmu_layout_gated(&smmu->l, smmu->nr_secure + 1, smmu->nr_cb,
				smmu->nr_secure);
	if (ret)
		return ret;
	smmu->l.smr_host = 0;
	smmu->nr_global = smmu->size / 2 / PAGE_SIZE;
	ret = smmu_donate_mmio(smmu, smmu->base, smmu->nr_global, &smmu->gr0);
	if (ret)
		return ret;
	smmu->gr1 = smmu->gr0 + PAGE_SIZE;
	return smmu_donate_mmio(smmu, smmu->base + smmu->size / 2 + smmu->l.cb_shadow * PAGE_SIZE,
				smmu->nr_cb - smmu->l.cb_shadow, &smmu->cb);
}

/*
 * At pKVM initialisation, with the boot kernel still trusted. The kernel
 * filled a zeroed, page-aligned array of the instances; it is donated
 * before it is checked, so the host can neither change it after the checks
 * nor reach it afterwards. The checks of alignment, bounds and overlap do
 * not authenticate the device tree, and the array must list every MMU-500
 * the host can program. Every instance is checked before any is
 * programmed, a power-gated one only by its description: its ID registers
 * are read at each arming. An error fails pkvm_iommu_init(), and pKVM with
 * it, after the pages taken so far are given back.
 */
static int smmu_init(void)
{
	/* The mirror maps host physical addresses only */
	struct io_pgtable_cfg cfg = {
		.tlb		= &smmu_tlb_ops,
		.pgsize_bitmap	= SZ_4K | SZ_2M | SZ_1G,
		.ias		= min(48U, host_mmu.pgt.ia_bits),
		.oas		= min(48U, host_mmu.pgt.ia_bits),
		.coherent_walk	= true,
		.quirks		= IO_PGTABLE_QUIRK_NO_WARN,
	};
	struct arm_smmu_pkvm_smmu *smmu;
	struct io_pgtable_ops *ops;
	size_t size;
	int ret;

	if (!kvm_hyp_arm_smmu_pkvm_count ||
	    kvm_hyp_arm_smmu_pkvm_count > ARM_SMMU_PKVM_MAX_SMMUS ||
	    !PAGE_ALIGNED(kvm_hyp_arm_smmu_pkvm_smmus))
		return -EINVAL;
	poll_ticks = (u64)read_sysreg(cntfrq_el0) * SMMU_POLL_TIMEOUT_US / USEC_PER_SEC;
	if (!poll_ticks)
		return -EINVAL;

	size = PAGE_ALIGN(sizeof(*kvm_hyp_arm_smmu_pkvm_smmus) * kvm_hyp_arm_smmu_pkvm_count);
	kvm_hyp_arm_smmu_pkvm_smmus = kern_hyp_va(kvm_hyp_arm_smmu_pkvm_smmus);
	ret = __pkvm_host_donate_hyp(hyp_virt_to_pfn(kvm_hyp_arm_smmu_pkvm_smmus),
				     size >> PAGE_SHIFT);
	if (ret)
		return ret;
	ret = smmu_check_instances(kvm_hyp_arm_smmu_pkvm_smmus,
				   kvm_hyp_arm_smmu_pkvm_count, PAGE_SIZE);
	if (ret)
		goto out_reclaim;
	hyp_spin_lock_init(&smmu_lock);

	for_each_smmu(smmu) {
		ret = smmu_power_gated(smmu) ? smmu_probe_gated(smmu) :
					       smmu_probe_device(smmu, &cfg);
		if (ret)
			goto out_reclaim;
	}

	ops = pkvm_alloc_io_pgtable_ops(ARM_64_LPAE_S2, &cfg, NULL);
	if (!ops) {
		ret = -ENOMEM;
		goto out_reclaim;
	}
	shadow_pgt = io_pgtable_ops_to_pgtable(ops);
	return 0;

out_reclaim:
	for_each_smmu(smmu)
		smmu_reclaim_mmio(smmu);
	WARN_ON(__pkvm_hyp_donate_host(hyp_virt_to_pfn(kvm_hyp_arm_smmu_pkvm_smmus),
				       size >> PAGE_SHIFT));
	return ret;
}

/*
 * Undo a take at a failed initialisation: firmware's entries and sCR0 as
 * read at init, the shadow bank off, and nothing cached from the shadow.
 */
static void smmu_untake(struct arm_smmu_pkvm_smmu *smmu)
{
	u32 g;

	smmu->armed = false;
	for (g = 0; g < smmu->l.cb_host; g++)
		writel_relaxed(smmu->cbar[g], smmu->gr1 + ARM_SMMU_GR1_CBAR(g));
	for (g = 0; g < smmu->l.smr_host; g++) {
		writel_relaxed(smmu->s2cr[g], smmu->gr0 + ARM_SMMU_GR0_S2CR(g));
		writel_relaxed(smmu->smr[g], smmu->gr0 + ARM_SMMU_GR0_SMR(g));
	}
	writel_relaxed(smmu->scr0, smmu->gr0 + ARM_SMMU_GR0_sCR0);
	writel_relaxed(0, smmu->cb + ARM_SMMU_CB_SCTLR);
	writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
	smmu_tlb_sync(smmu);
}

/*
 * With the shadow mirroring the host stage-2: nest the host's entries on
 * it. An error fails pKVM, and the instances programmed so far get back
 * what firmware left, as nothing else would reset them before the arm-smmu
 * probe.
 */
static int smmu_enable(void)
{
	struct arm_smmu_pkvm_smmu *smmu, *done;
	int ret;

	/* A power-gated instance is armed at the first host access */
	for_each_smmu(smmu) {
		smmu->l.shadow_ias = shadow_pgt->cfg.ias;
		if (smmu_power_gated(smmu))
			continue;
		ret = smmu_take_device(smmu);
		if (ret)
			goto undo;
	}
	smmus_ready = true;
	return 0;

undo:
	/* Not a power-gated one: it was not touched, and may be off */
	for (done = kvm_hyp_arm_smmu_pkvm_smmus; done <= smmu; done++)
		if (!smmu_power_gated(done))
			smmu_untake(done);
	return ret;
}

struct pkvm_iommu_ops arm_smmu_pkvm_ops = {
	.init			= smmu_init,
	.enable			= smmu_enable,
	.host_stage2_idmap	= smmu_host_stage2_idmap,
	.dabt_handler		= smmu_dabt_handler,
};
