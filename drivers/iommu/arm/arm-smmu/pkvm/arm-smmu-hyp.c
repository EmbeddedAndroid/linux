// SPDX-License-Identifier: GPL-2.0-only
/*
 * pKVM hypervisor driver for the Arm MMU-500: DMA isolation by trap and
 * emulate.
 *
 * An MMU-500 keeps its whole configuration in registers: the stream match
 * groups and the context bank attributes in the global register pages GR0
 * and GR1, and each context bank in a page of its own. The hypervisor takes
 * the top context bank as a stage-2 bank that shadows the host stage-2, and
 * takes the global register pages and the shadow bank page away from the
 * host. It emulates the host's accesses to GR0 and GR1 so that the host's
 * stage-1 banks are nested on the shadow, a bypass stream translates
 * through the shadow, every other stream faults and translation cannot be
 * disabled. The other global register pages read as zero and ignore
 * writes. The host keeps the pages of its own banks.
 *
 * Memory that leaves the host stage-2 leaves the shadow before the
 * transition completes, so no device the host programs can reach it.
 *
 * The MMU-500 of the Adreno GPU is in the GPU's power domain and can only
 * be accessed while the domain is on, out of reset and the SMMU clock
 * runs. The hypervisor also takes the GPU clock controller pages that
 * change this (the clock vote, the GDSC and the block reset), so that the
 * host powers, resets and clocks that SMMU only through the hypervisor.
 * The hypervisor programs ("arms") it whenever it powers up, and holds the
 * block in reset when it cannot. A shadow change is invalidated at once
 * under the hypervisor's own clock vote, or when the SMMU is next armed.
 * The firmware call that opens the GPU command processor's aperture onto a
 * context bank cannot open it onto the shadow bank.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/io-pgtable.h>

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

/* As long as the GDSC driver waits for a power change */
#define SMMU_POLL_TIMEOUT_US		2000
/* Tries for a released SMMU to take a write: it may bypass meanwhile */
#define SMMU_CLAMP_TRIES		16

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

static int smmu_tlb_sync(struct arm_smmu_pkvm_smmu *smmu)
{
	writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_sTLBGSYNC);
	return smmu_poll(!(readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sTLBGSTATUS) &
			   ARM_SMMU_sTLBGSTATUS_GSACTIVE));
}

static void smmu_gated_flush(struct arm_smmu_pkvm_smmu *smmu);

/*
 * The shadow changed: every instance drops what it cached of it, nested
 * entries too, which may be tagged with the VMID of the host's stage-1 bank.
 */
static int smmu_tlb_inv_shadow(void)
{
	struct arm_smmu_pkvm_smmu *smmu;
	int ret = 0;

	/* The table updates are visible to the walkers before the TLBI */
	wmb();
	hyp_spin_lock(&smmu_lock);
	for_each_smmu(smmu) {
		if (smmu_power_gated(smmu)) {
			smmu_gated_flush(smmu);
			continue;
		}
		writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
		if (smmu_tlb_sync(smmu))
			ret = -ETIMEDOUT;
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
 * block; MMIO with the largest blocks that fit, as it never changes owner.
 * Unmapping a page of such a block fails rather than leave it mapped.
 */
static int smmu_idmap(phys_addr_t start, phys_addr_t end, int prot, bool *inval)
{
	struct io_pgtable *pgt = shadow_pgt;
	size_t pgsize = PAGE_SIZE, size, done;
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
			if (!done && pgt->ops.iova_to_phys(&pgt->ops, start))
				return -EINVAL;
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
		done = 0;
		ret = pgt->ops.map_pages(&pgt->ops, start, start, pgsize,
					 size / pgsize, prot, 0, &done);
		size -= done;
		start += done;
		/* Already mapped: the core maps a range again with the same prot */
		if (ret == -EEXIST) {
			ret = 0;
			size -= pgsize;
			start += pgsize;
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
	} else if (smmu_reg_in(off, ARM_SMMU_GR0_S2CR(0), SMMU_MAX_ENTRIES, &n)) {
		if (n >= smmu->l.smr_host)
			return;
		smmu->s2cr[n] = val;
		val = smmu_host_s2cr(smmu, val);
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
		return;
	case SMMU_GR1_BANK:
		writel_relaxed(val, smmu->gr1 + off);
		return;
	case SMMU_GR1_CBAR:
		break;
	}

	restage = smmu_cbar_restage(smmu->cbar[n], val);
	smmu->cbar[n] = val;
	if (restage == SMMU_RESTAGE_BEFORE)
		smmu_bank_s2crs(smmu, n);
	writel_relaxed(smmu_host_cbar(smmu, val), smmu->gr1 + off);
	if (restage == SMMU_RESTAGE_AFTER)
		smmu_bank_s2crs(smmu, n);
}

static bool smmu_gated_arm(struct arm_smmu_pkvm_smmu *smmu, u32 *old);
static void smmu_clock_put(struct arm_smmu_pkvm_smmu *smmu, u32 old);
static bool smmu_power_access(struct user_pt_regs *regs, u64 esr, u64 addr);

static bool smmu_dabt_handler(struct user_pt_regs *regs, u64 esr, u64 addr)
{
	u32 rt = FIELD_GET(ESR_ELx_SRT_MASK, esr);
	struct arm_smmu_pkvm_smmu *smmu;
	bool gated, reach;
	u32 old = ~0U;
	u64 off, val;

	if (!smmus_ready)
		return false;
	smmu = smmu_for_addr(kvm_hyp_arm_smmu_pkvm_smmus,
			     kvm_hyp_arm_smmu_pkvm_count, addr, PAGE_SIZE);
	if (!smmu)
		return smmu_power_access(regs, esr, addr);
	off = addr - smmu->base;

	/* arm-smmu only makes 32-bit accesses to the global registers */
	if (FIELD_GET(ESR_ELx_SAS, esr) != 2 || (off & 3))
		return false;

	hyp_spin_lock(&smmu_lock);
	/* Past GR1, or unreachable or refused if power-gated: reads as 0 */
	gated = smmu_power_gated(smmu);
	reach = off < 2 * PAGE_SIZE && (!gated || smmu_gated_arm(smmu, &old));
	if (esr & ESR_ELx_WNR) {
		val = rt == 31 ? 0 : lower_32_bits(regs->regs[rt]);
		if (reach && off < PAGE_SIZE)
			smmu_gr0_write(smmu, off, val);
		else if (reach)
			smmu_gr1_write(smmu, off - PAGE_SIZE, val);
	} else {
		val = 0;
		if (reach && off < PAGE_SIZE)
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
	if (reach && gated)
		smmu_clock_put(smmu, old);
	hyp_spin_unlock(&smmu_lock);
	return true;
}

static int smmu_donate_mmio(phys_addr_t pa, u64 nr_pages, void __iomem **va)
{
	unsigned long haddr;
	int ret;

	ret = __pkvm_host_donate_hyp_mmio(hyp_phys_to_pfn(pa), nr_pages, &haddr);
	if (ret)
		return ret;
	*va = (void __iomem *)haddr;
	return 0;
}

/*
 * While the host is still trusted, before any instance is programmed: take
 * the global register pages, check the SMMU and decide the layout.
 */
static int smmu_probe_device(struct arm_smmu_pkvm_smmu *smmu, struct io_pgtable_cfg *cfg)
{
	u32 id0, id1, id2, numpage, g;
	void __iomem *va;
	int ret;

	ret = smmu_donate_mmio(smmu->base, 2, &smmu->gr0);
	if (ret)
		return ret;
	smmu->gr1 = smmu->gr0 + PAGE_SIZE;

	id0 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID0);
	id1 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID1);
	id2 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID2);
	if (!smmu_id_ok(id0, id1, id2, smmu->size, PAGE_SIZE))
		return -EINVAL;
	ret = smmu_layout_init(FIELD_GET(ARM_SMMU_ID0_NUMSMRG, id0),
			       FIELD_GET(ARM_SMMU_ID1_NUMCB, id1), &smmu->l);
	if (ret)
		return ret;

	/* What the bootloader programmed, which the host driver takes over */
	for (g = 0; g < smmu->l.smr_host; g++) {
		smmu->smr[g] = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_SMR(g));
		smmu->s2cr[g] = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_S2CR(g));
	}
	for (g = 0; g < smmu->l.cb_host; g++)
		smmu->cbar[g] = readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBAR(g));
	smmu->scr0 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sCR0);
	if (smmu_boot_uses_shadow(&smmu->l, smmu->smr, smmu->s2cr))
		return -EBUSY;

	cfg->ias = min(cfg->ias, smmu_id_size_to_bits(FIELD_GET(ARM_SMMU_ID2_IAS, id2)));
	cfg->oas = min(cfg->oas, smmu_id_size_to_bits(FIELD_GET(ARM_SMMU_ID2_OAS, id2)));

	numpage = 1 << (FIELD_GET(ARM_SMMU_ID1_NUMPAGENDXB, id1) + 1);
	if (numpage > 2) {
		ret = smmu_donate_mmio(smmu->base + 2 * PAGE_SIZE, numpage - 2, &va);
		if (ret)
			return ret;
	}
	smmu->nr_global = numpage;
	return smmu_donate_mmio(smmu->base + (u64)(numpage + smmu->l.cb_shadow) * PAGE_SIZE,
				1, &smmu->cb);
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
 * The shadow bank. A fault aborts the transaction without being reported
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

/*
 * Program the shadow bank, nest the host's entries on it from its copies
 * and invalidate what the SMMU cached.
 */
static int smmu_take_device(struct arm_smmu_pkvm_smmu *smmu)
{
	u32 g;

	smmu_program_shadow(smmu);
	if (!smmu_shadow_intact(&smmu->l,
				readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBAR(smmu->l.cb_shadow)),
				readq_relaxed(smmu->cb + ARM_SMMU_CB_TTBR0),
				shadow_pgt->cfg.arm_lpae_s2_cfg.vttbr))
		return -EBUSY;
	/* Unmatched streams fault before the entries are rewritten */
	smmu_gr0_write(smmu, ARM_SMMU_GR0_sCR0, smmu->scr0);
	for (g = 0; g < smmu->l.cb_host; g++)
		writel_relaxed(smmu_host_cbar(smmu, smmu->cbar[g]),
			       smmu->gr1 + ARM_SMMU_GR1_CBAR(g));
	for (g = 0; g < smmu->l.smr_host; g++) {
		writel_relaxed(smmu_host_s2cr(smmu, smmu->s2cr[g]),
			       smmu->gr0 + ARM_SMMU_GR0_S2CR(g));
		writel_relaxed(smmu->smr[g], smmu->gr0 + ARM_SMMU_GR0_SMR(g));
	}
	writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
	return smmu_tlb_sync(smmu);
}

/*
 * Power-gated instances. The host changes the power, reset and clock of
 * the SMMU only through the hypervisor, which reads the clock controller's
 * status to know whether the SMMU is reachable. Once the host powers it up
 * or lifts its reset, the SMMU is armed or blocked, or else the hypervisor
 * holds it in reset.
 */
static u32 smmu_power_read(void __iomem *page, phys_addr_t pa)
{
	return readl_relaxed(page + offset_in_page(pa));
}

static bool smmu_gds_on(struct arm_smmu_pkvm_smmu *smmu)
{
	return smmu_power_read(smmu->gdsc, smmu->power.gds_hw_ctrl) & SMMU_GDS_HW_CTRL_PWR_ON;
}

/*
 * As gdsc_toggle_logic() and gdsc_enable() wait: the status lags a request
 * by a few XO cycles, and the clocks wait for the memories to power up.
 */
static void smmu_gds_settle(void)
{
	u64 start = __arch_counter_get_cntvct();

	while (__arch_counter_get_cntvct() - start <= poll_ticks / SMMU_POLL_TIMEOUT_US)
		cpu_relax();
}

static bool smmu_gated_powered_now(struct arm_smmu_pkvm_smmu *smmu)
{
	struct arm_smmu_pkvm_power *p = &smmu->power;

	return smmu_gated_powered(smmu_power_read(smmu->gdsc, p->gds_hw_ctrl),
				  smmu_power_read(smmu->gdsc, p->bcr));
}

static bool smmu_gated_up(struct arm_smmu_pkvm_smmu *smmu)
{
	struct arm_smmu_pkvm_power *p = &smmu->power;

	return smmu_gated_reachable(smmu_power_read(smmu->gdsc, p->gds_hw_ctrl),
				    smmu_power_read(smmu->gdsc, p->bcr),
				    smmu_power_read(smmu->vote, p->vote));
}

/*
 * Clock a powered SMMU for the hypervisor, which votes itself since another
 * voter may drop the clock at any time. Returns the vote register value to
 * put back, or ~0 when the vote was already there.
 */
static u32 smmu_clock_get(struct arm_smmu_pkvm_smmu *smmu, int *ret)
{
	void __iomem *reg = smmu->vote + offset_in_page(smmu->power.vote);
	u32 bit = BIT(smmu->power.vote_bit), old = readl_relaxed(reg);

	if (!(old & bit))
		writel(old | bit, reg);
	*ret = smmu_poll(!(readl_relaxed(reg) & SMMU_VOTE_CLK_OFF));
	return old & bit ? ~0U : old;
}

static void smmu_clock_put(struct arm_smmu_pkvm_smmu *smmu, u32 old)
{
	if (old != ~0U)
		writel(old & ~SMMU_VOTE_CLK_OFF,
		       smmu->vote + offset_in_page(smmu->power.vote));
}

/* The SMMU was reset or lost its power */
static void smmu_gated_lost(struct arm_smmu_pkvm_smmu *smmu)
{
	smmu->armed = false;
	smmu->blocked = false;
}

/*
 * Hold the block in reset, which stops the GPU and resets the SMMU, until
 * the hypervisor arms it again or the host powers the domain up.
 */
static void smmu_hold_reset(struct arm_smmu_pkvm_smmu *smmu)
{
	struct arm_smmu_pkvm_power *p = &smmu->power;

	writel(smmu_power_read(smmu->gdsc, p->bcr) | SMMU_BCR_BLK_ARES,
	       smmu->gdsc + offset_in_page(p->bcr));
	/* In effect before a shadow change completes */
	readl(smmu->gdsc + offset_in_page(p->bcr));
	smmu->hyp_reset = true;
	smmu_gated_lost(smmu);
}

/* The SMMU then powers up or leaves reset unarmed: smmu_gated_settle() next */
static void smmu_release_reset(struct arm_smmu_pkvm_smmu *smmu)
{
	struct arm_smmu_pkvm_power *p = &smmu->power;

	writel(smmu_power_read(smmu->gdsc, p->bcr) & ~SMMU_BCR_BLK_ARES,
	       smmu->gdsc + offset_in_page(p->bcr));
	readl(smmu->gdsc + offset_in_page(p->bcr));
	smmu->hyp_reset = false;
	smmu_gated_lost(smmu);
}

/*
 * After a host power-up: a domain that is still off once the wait is over
 * may come on later, out of reset and unarmed, so hold the reset again.
 */
static void smmu_powerup_wait(struct arm_smmu_pkvm_smmu *smmu)
{
	smmu_gds_settle();
	if (smmu_poll(smmu_gds_on(smmu)))
		smmu_hold_reset(smmu);
	smmu_gds_settle();
}

/* Every stream faults: nothing that the host programs reaches memory */
static bool smmu_block(struct arm_smmu_pkvm_smmu *smmu)
{
	u32 g, nr = FIELD_GET(ARM_SMMU_ID0_NUMSMRG,
			      readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_ID0));

	for (g = 0; g < nr; g++)
		writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_SMR(g));
	writel_relaxed(ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG,
		       smmu->gr0 + ARM_SMMU_GR0_sCR0);
	writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
	smmu->blocked = !smmu_tlb_sync(smmu);
	return smmu->blocked;
}

/* With the SMMU clocked: check it and program it from the host's copies */
static int smmu_arm(struct arm_smmu_pkvm_smmu *smmu)
{
	bool first = !smmu->l.smr_host;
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
	ret = smmu_layout_init(FIELD_GET(ARM_SMMU_ID0_NUMSMRG, id0), smmu->nr_cb, &l);
	if (ret)
		return ret;

	if (first) {
		/* The state the host takes over, after a reset at the latest */
		smmu->l = l;
		for (g = 0; g < l.smr_host; g++) {
			smmu->smr[g] = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_SMR(g));
			smmu->s2cr[g] = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_S2CR(g));
		}
		for (g = 0; g < l.cb_host; g++)
			smmu->cbar[g] = readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBAR(g));
		smmu->scr0 = readl_relaxed(smmu->gr0 + ARM_SMMU_GR0_sCR0);
		if (smmu_boot_uses_shadow(&l, smmu->smr, smmu->s2cr))
			return -EBUSY;
	} else if (l.smr_host != smmu->l.smr_host) {
		return -EINVAL;
	}

	/* On a retry, a stream left on the shadow bank faults */
	ret = smmu_take_device(smmu);
	if (ret)
		return ret;
	smmu->armed = true;
	smmu->stale = false;
	return 0;
}

/* With the SMMU clocked: whether it kept the shadow bank */
static bool smmu_gated_intact(struct arm_smmu_pkvm_smmu *smmu)
{
	return smmu_shadow_intact(&smmu->l,
				  readl_relaxed(smmu->gr1 + ARM_SMMU_GR1_CBAR(smmu->l.cb_shadow)),
				  readq_relaxed(smmu->cb + ARM_SMMU_CB_TTBR0),
				  shadow_pgt->cfg.arm_lpae_s2_cfg.vttbr);
}

/* Unmatched streams fault and translation is on */
static bool smmu_scr0_faults(struct arm_smmu_pkvm_smmu *smmu)
{
	return (readl(smmu->gr0 + ARM_SMMU_GR0_sCR0) &
		(ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_CLIENTPD)) == ARM_SMMU_sCR0_USFCFG;
}

/* With the SMMU clocked: whether it is still armed, or blocked */
static bool smmu_gated_kept(struct arm_smmu_pkvm_smmu *smmu)
{
	if (smmu->armed)
		return smmu_gated_intact(smmu);
	return smmu->blocked && smmu_scr0_faults(smmu);
}

/*
 * With the SMMU clocked: arm it, or again if it lost its state, and
 * invalidate what it may have cached while it could not be reached. A
 * refused instance stays blocked until the host powers it up again
 * (@retry). Returns whether the SMMU is armed or blocked.
 */
static bool smmu_arm_check(struct arm_smmu_pkvm_smmu *smmu, bool retry)
{
	if (smmu->blocked && !retry && smmu_scr0_faults(smmu))
		return true;
	if (smmu->armed && smmu_gated_intact(smmu)) {
		if (!smmu->stale)
			return true;
		writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
		if (!smmu_tlb_sync(smmu)) {
			smmu->stale = false;
			return true;
		}
	}
	smmu_gated_lost(smmu);
	return !smmu_arm(smmu) || smmu_block(smmu);
}

/* Every stream faults; false if the SMMU did not take the write */
static bool smmu_clamp(struct arm_smmu_pkvm_smmu *smmu)
{
	writel_relaxed(ARM_SMMU_sCR0_USFCFG | ARM_SMMU_sCR0_SMCFCFG,
		       smmu->gr0 + ARM_SMMU_GR0_sCR0);
	return smmu_scr0_faults(smmu);
}

/* After a change to the power, reset or clock of a power-gated instance */
static void smmu_gated_settle(struct arm_smmu_pkvm_smmu *smmu, bool retry)
{
	struct arm_smmu_pkvm_power *p = &smmu->power;
	bool gds_on = smmu_gds_on(smmu), host_off;
	enum smmu_settle_act act;
	int ret, i;
	u32 old;

	if (!gds_on)
		smmu_gated_lost(smmu);
	host_off = smmu->host_reset ||
		   (smmu_power_read(smmu->gdsc, p->gdscr) & SMMU_GDSCR_SW_COLLAPSE);
	act = smmu_settle_decide(gds_on, host_off, smmu->hyp_reset,
				 (smmu->armed && !smmu->stale) || smmu->blocked, retry);
	if (act == SMMU_SETTLE_NONE)
		return;

	old = smmu_clock_get(smmu, &ret);
	if (!ret && act == SMMU_SETTLE_RELEASE)
		smmu_release_reset(smmu);
	/* Fresh out of reset or power-up it may bypass: every stream faults first */
	if (!ret && !smmu->armed && !smmu->blocked) {
		for (i = 0; i < SMMU_CLAMP_TRIES && !smmu_clamp(smmu); i++)
			;
		if (i == SMMU_CLAMP_TRIES)
			ret = -EIO;
	}
	if (ret || !smmu_arm_check(smmu, retry))
		smmu_hold_reset(smmu);
	smmu_clock_put(smmu, old);
}

/*
 * Before a host access to the global registers: whether it may go on, then
 * under the hypervisor's clock vote, @old for smmu_clock_put().
 */
static bool smmu_gated_arm(struct arm_smmu_pkvm_smmu *smmu, u32 *old)
{
	int ret;

	if (!smmu_gated_up(smmu))
		return false;
	*old = smmu_clock_get(smmu, &ret);
	if (ret || !smmu_arm_check(smmu, false))
		smmu_hold_reset(smmu);
	if (smmu->armed)
		return true;
	smmu_clock_put(smmu, *old);
	return false;
}

/*
 * A shadow change on a power-gated instance. One that cannot be
 * invalidated while the SMMU is in reset waits until it is armed again;
 * one that fails while it is powered holds it in reset.
 */
static void smmu_gated_flush(struct arm_smmu_pkvm_smmu *smmu)
{
	bool powered = !smmu->hyp_reset && smmu_gated_powered_now(smmu);
	int ret = 0;
	u32 old;

	if (powered) {
		old = smmu_clock_get(smmu, &ret);
		if (!ret) {
			writel_relaxed(0, smmu->gr0 + ARM_SMMU_GR0_TLBIALLNSNH);
			ret = smmu_tlb_sync(smmu);
		}
		/* Reset behind the hypervisor's back, it may bypass */
		if (!ret && !smmu_gated_kept(smmu))
			ret = -ENODEV;
		smmu_clock_put(smmu, old);
	}
	switch (smmu_flush_decide(smmu->hyp_reset, powered, ret,
				  ret && smmu_gated_powered_now(smmu))) {
	case SMMU_FLUSH_DONE:
		break;
	case SMMU_FLUSH_DEFER:
		smmu->stale = true;
		break;
	case SMMU_FLUSH_RESET:
		smmu_hold_reset(smmu);
		break;
	}
}

static bool smmu_same_page(phys_addr_t a, phys_addr_t b)
{
	return (a & PAGE_MASK) == (b & PAGE_MASK);
}

/*
 * Host accesses to the clock controller pages of a power-gated instance.
 * A read of the power status or the block reset first settles a power
 * change, and the block reset reads as the host's own. A write to the
 * vote register only changes the SMMU's vote, a GDSC write is filtered
 * and a reset the hypervisor holds stays, until the host powers the
 * domain up. The other registers of these pages go through as they are.
 */
static bool smmu_power_access(struct user_pt_regs *regs, u64 esr, u64 addr)
{
	u32 rt = FIELD_GET(ESR_ELx_SRT_MASK, esr);
	struct arm_smmu_pkvm_smmu *smmu;
	struct arm_smmu_pkvm_power *p;
	void __iomem *reg;
	u64 val;

	for_each_smmu(smmu)
		if (smmu_power_gated(smmu) &&
		    (smmu_same_page(addr, smmu->power.vote) ||
		     smmu_same_page(addr, smmu->power.gdscr)))
			break;
	if (smmu == &kvm_hyp_arm_smmu_pkvm_smmus[kvm_hyp_arm_smmu_pkvm_count] ||
	    FIELD_GET(ESR_ELx_SAS, esr) != 2 || (addr & 3))
		return false;
	p = &smmu->power;
	reg = (smmu_same_page(addr, p->vote) ? smmu->vote : smmu->gdsc) +
	      offset_in_page(addr);

	hyp_spin_lock(&smmu_lock);
	if (!(esr & ESR_ELx_WNR)) {
		/* The host polls a power change, which may have completed only now */
		if (addr == p->gds_hw_ctrl || addr == p->bcr) {
			/* Or not in time: the host's poll retries it */
			if (smmu_powerup_pending(smmu_gds_on(smmu), smmu->hyp_reset,
						 smmu->host_reset,
						 smmu_power_read(smmu->gdsc, p->gdscr) &
						 SMMU_GDSCR_SW_COLLAPSE)) {
				smmu_release_reset(smmu);
				smmu_powerup_wait(smmu);
			}
			smmu_gated_settle(smmu, false);
		}
		val = readl_relaxed(reg);
		/* On only now: armed, or held, before the host sees it on */
		if (addr == p->gds_hw_ctrl && (val & SMMU_GDS_HW_CTRL_PWR_ON) &&
		    smmu->hyp_reset)
			smmu_gated_settle(smmu, false);
		if (addr == p->bcr)
			val = smmu_bcr_filter(val, smmu->host_reset);
		if (esr & ESR_ELx_SSE)
			val = (u64)(s64)(s32)val;
		if (!(esr & ESR_ELx_SF))
			val = lower_32_bits(val);
		if (rt != 31)
			regs->regs[rt] = val;
		hyp_spin_unlock(&smmu_lock);
		return true;
	}

	val = rt == 31 ? 0 : lower_32_bits(regs->regs[rt]);
	if (addr == p->vote) {
		writel(smmu_vote_filter(readl_relaxed(reg), val, p->vote_bit), reg);
		smmu_gated_settle(smmu, false);
	} else if (addr == p->gdscr) {
		val = smmu_gdscr_filter(readl_relaxed(reg), val);
		if (val & SMMU_GDSCR_SW_COLLAPSE) {
			writel(val, reg);
			smmu_gds_settle();
			/*
			 * It stays in reset until the host powers it up again,
			 * also while another voter holds the domain on: a
			 * power cycle by that voter would not be seen.
			 */
			smmu_poll(!smmu_gds_on(smmu));
			smmu_hold_reset(smmu);
		} else {
			bool gds_on = smmu_gds_on(smmu);

			if (!gds_on)
				smmu_gated_lost(smmu);
			/* The domain does not power up with the block held in reset */
			if (smmu_powerup_release(gds_on, smmu->hyp_reset,
						 smmu->host_reset))
				smmu_release_reset(smmu);
			writel(val, reg);
			smmu_powerup_wait(smmu);
			smmu_gated_settle(smmu, true);
		}
	} else if (addr == p->bcr) {
		/* A power-up the host asked for under its own reset goes on now */
		bool up = smmu_powerup_pending(smmu_gds_on(smmu), smmu->hyp_reset,
					       val & SMMU_BCR_BLK_ARES,
					       smmu_power_read(smmu->gdsc, p->gdscr) &
					       SMMU_GDSCR_SW_COLLAPSE);

		smmu->host_reset = val & SMMU_BCR_BLK_ARES;
		if (up)
			smmu->hyp_reset = false;
		writel(smmu->hyp_reset ? val | SMMU_BCR_BLK_ARES : val, reg);
		if (up) {
			readl(reg);
			smmu_powerup_wait(smmu);
		}
		/* The hypervisor lifts the reset, to arm the SMMU at once */
		if (smmu->host_reset)
			smmu_hold_reset(smmu);
		else
			smmu_gated_settle(smmu, true);
	} else if (addr != p->gds_hw_ctrl) {
		/* The other clocks and resets of these pages */
		writel(val, reg);
	}
	hyp_spin_unlock(&smmu_lock);
	return true;
}

/*
 * The command processor of the GPU can write the context bank that the
 * aperture opens onto, which must not be the shadow bank.
 */
static bool smmu_host_smc_handler(struct user_pt_regs *regs, u64 func_id)
{
	struct arm_smmu_pkvm_smmu *smmu;

	if (!smmus_ready)
		return false;
	for_each_smmu(smmu) {
		if (smmu_power_gated(smmu) &&
		    !smmu_scm_allowed(&smmu->l, func_id, regs->regs)) {
			regs->regs[0] = SMMU_SCM_EINVAL_ARG;
			return true;
		}
	}
	return false;
}

/*
 * A power-gated instance at init: take its global register pages, its
 * shadow bank's page and its clock controller pages without touching the
 * SMMU, which may be off. The groups are known once it is armed.
 */
static int smmu_probe_gated(struct arm_smmu_pkvm_smmu *smmu)
{
	struct arm_smmu_pkvm_power *p = &smmu->power;
	void __iomem *page;
	int ret;

	ret = smmu_layout_init(1, smmu->nr_cb, &smmu->l);
	if (ret)
		return ret;
	smmu->l.smr_host = 0;
	smmu->nr_global = smmu->size / 2 / PAGE_SIZE;
	ret = smmu_donate_mmio(smmu->base, smmu->nr_global, &smmu->gr0);
	if (ret)
		return ret;
	smmu->gr1 = smmu->gr0 + PAGE_SIZE;
	ret = smmu_donate_mmio(smmu->base + smmu->size / 2 + smmu->l.cb_shadow * PAGE_SIZE,
			       1, &smmu->cb);
	if (ret)
		return ret;
	ret = smmu_donate_mmio(p->vote & PAGE_MASK, 1, &page);
	if (ret)
		return ret;
	smmu->vote = page;
	ret = smmu_donate_mmio(p->gdscr & PAGE_MASK, 1, &page);
	if (ret)
		return ret;
	smmu->gdsc = page;
	return 0;
}

/*
 * Every instance is checked before any is programmed. An error fails
 * pkvm_iommu_init(), and pKVM with it.
 */
static int smmu_init(void)
{
	size_t size = PAGE_ALIGN(sizeof(*kvm_hyp_arm_smmu_pkvm_smmus) *
				 kvm_hyp_arm_smmu_pkvm_count);
	struct io_pgtable_cfg cfg = {
		.tlb		= &smmu_tlb_ops,
		.pgsize_bitmap	= SZ_4K | SZ_2M | SZ_1G,
		.ias		= 48,
		.oas		= 48,
		.coherent_walk	= true,
		.quirks		= IO_PGTABLE_QUIRK_NO_WARN,
	};
	struct arm_smmu_pkvm_smmu *smmu;
	struct io_pgtable_ops *ops;
	int ret;

	if (!PAGE_ALIGNED(kvm_hyp_arm_smmu_pkvm_smmus))
		return -EINVAL;
	poll_ticks = (u64)read_sysreg(cntfrq_el0) * SMMU_POLL_TIMEOUT_US / USEC_PER_SEC;
	if (!poll_ticks)
		return -EINVAL;

	kvm_hyp_arm_smmu_pkvm_smmus = kern_hyp_va(kvm_hyp_arm_smmu_pkvm_smmus);
	ret = __pkvm_host_donate_hyp(hyp_virt_to_pfn(kvm_hyp_arm_smmu_pkvm_smmus),
				     size >> PAGE_SHIFT);
	if (ret)
		return ret;
	ret = smmu_check_instances(kvm_hyp_arm_smmu_pkvm_smmus,
				   kvm_hyp_arm_smmu_pkvm_count, PAGE_SIZE);
	if (ret)
		return ret;
	hyp_spin_lock_init(&smmu_lock);

	for_each_smmu(smmu) {
		ret = smmu_power_gated(smmu) ? smmu_probe_gated(smmu) :
					       smmu_probe_device(smmu, &cfg);
		if (ret)
			return ret;
	}

	ops = pkvm_alloc_io_pgtable_ops(ARM_64_LPAE_S2, &cfg, NULL);
	if (!ops)
		return -ENOMEM;
	shadow_pgt = io_pgtable_ops_to_pgtable(ops);
	return 0;
}

/* With the shadow mirroring the host stage-2: nest the host's entries on it */
static int smmu_enable(void)
{
	struct arm_smmu_pkvm_smmu *smmu;
	int ret;

	for_each_smmu(smmu) {
		if (smmu_power_gated(smmu))
			continue;
		ret = smmu_take_device(smmu);
		if (ret)
			return ret;
	}

	/* Last, as the host keeps them as they are if another fails */
	for_each_smmu(smmu) {
		struct arm_smmu_pkvm_power *p = &smmu->power;
		u32 gdscr;

		if (!smmu_power_gated(smmu))
			continue;
		gdscr = smmu_power_read(smmu->gdsc, p->gdscr);
		smmu->host_reset = smmu_power_read(smmu->gdsc, p->bcr) & SMMU_BCR_BLK_ARES;
		smmu_hold_reset(smmu);
		/* The GDSC follows the host's requests only */
		writel(smmu_gdscr_filter(gdscr, gdscr), smmu->gdsc + offset_in_page(p->gdscr));
		/* Left powered by the bootloader: armed now, from reset */
		smmu_gated_settle(smmu, true);
	}
	smmus_ready = true;
	return 0;
}

struct pkvm_iommu_ops arm_smmu_pkvm_ops = {
	.init			= smmu_init,
	.enable			= smmu_enable,
	.host_stage2_idmap	= smmu_host_stage2_idmap,
	.dabt_handler		= smmu_dabt_handler,
	.host_smc_handler	= smmu_host_smc_handler,
};
