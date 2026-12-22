// SPDX-License-Identifier: GPL-2.0-only
/*
 * Kernel side of the pKVM MMU-500 driver: describe the MMU-500 instances to
 * the hypervisor before KVM initialises, and hold the arm-smmu probe of an
 * instance back until the hypervisor took it over.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#define pr_fmt(fmt) "arm-smmu: " fmt

#include <linux/export.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>

#include <asm/kvm_mmu.h>
#include <asm/kvm_pkvm.h>

#include <kunit/visibility.h>

#include "arm-smmu.h"
#include "pkvm/arm-smmu-hyp.h"

/* The bases of the instances given to the hypervisor */
static phys_addr_t arm_smmu_pkvm_bases[ARM_SMMU_PKVM_MAX_SMMUS];
static unsigned int arm_smmu_pkvm_nr;
/* Set once finalize_pkvm() has run: the hypervisor took them, or never will */
static bool arm_smmu_pkvm_final;

static bool arm_smmu_pkvm_given(phys_addr_t base)
{
	unsigned int i;

	for (i = 0; i < arm_smmu_pkvm_nr; i++)
		if (base == arm_smmu_pkvm_bases[i])
			return true;
	return false;
}

bool arm_smmu_pkvm_may_probe(phys_addr_t base)
{
	return READ_ONCE(arm_smmu_pkvm_final) || !arm_smmu_pkvm_given(base);
}

/* Whether the hypervisor owns the global register pages of the instance */
bool arm_smmu_pkvm_owns(phys_addr_t base)
{
	return is_pkvm_initialized() && arm_smmu_pkvm_given(base);
}

/*
 * The bindings give the Adreno SMMU one context interrupt per bank after
 * the global ones. The SMMU may be off here, so the hypervisor checks the
 * count against ID1 at each arming, and blocks the SMMU if they differ.
 */
static int __init arm_smmu_pkvm_nr_cb(struct device_node *np)
{
	u32 nr_global;
	int nr_irq;

	if (of_property_read_u32(np, "#global-interrupts", &nr_global))
		return -EINVAL;
	nr_irq = of_irq_count(np);
	return nr_irq > 0 && (u32)nr_irq > nr_global ? nr_irq - nr_global : -EINVAL;
}

/*
 * The hypervisor reads an SMMU when KVM initialises, so it cannot take one
 * in a power domain or with clocks that the kernel may have turned off by
 * then, but for the Adreno SMMU, which it programs at the first host access
 * once the host powered it up and blocks when runtime PM suspends it: that
 * needs its power domain under genpd, as arm-smmu only uses runtime PM,
 * which writes sCR0.CLIENTPD before a power-off, with one. It does not
 * clean its page tables either.
 */
static bool __init arm_smmu_pkvm_supported(struct device_node *np)
{
	if (!of_dma_is_coherent(np))
		return false;
	if (of_device_is_compatible(np, "qcom,adreno-smmu"))
		return IS_ENABLED(CONFIG_PM_GENERIC_DOMAINS_OF) &&
		       of_property_present(np, "power-domains") &&
		       arm_smmu_pkvm_nr_cb(np) > 0;
	return !of_property_present(np, "power-domains") &&
	       !of_property_present(np, "clocks");
}

/*
 * Parse the single "iommus" entry of master @m marked "iommu-protected":
 * returns 1 with args->args populated (and args->np cleared) if it targets
 * @np, 0 if it targets another IOMMU, or -EINVAL if "iommus" is missing,
 * unparsable, or has multiple entries.
 */
VISIBLE_IF_KUNIT int arm_smmu_pkvm_secure_entry(struct device_node *m,
						struct device_node *np,
						struct of_phandle_args *args)
{
	bool match;

	if (of_count_phandle_with_args(m, "iommus", "#iommu-cells") != 1 ||
	    of_parse_phandle_with_args(m, "iommus", "#iommu-cells", 0, args))
		return -EINVAL;
	match = args->np == np;
	of_node_put(args->np);
	args->np = NULL;
	return match;
}
EXPORT_SYMBOL_IF_KUNIT(arm_smmu_pkvm_secure_entry);

/*
 * Whether firmware left a valid group matching exactly the secure stream
 * @sec among the @nr groups at @gr0, as pKVM keeps it.
 */
static bool __init arm_smmu_pkvm_secure_programmed(void __iomem *gr0, u32 nr, u32 sec)
{
	u32 g;

	for (g = 0; g < nr; g++)
		if (smmu_smr_norm(readl_relaxed(gr0 + ARM_SMMU_GR0_SMR(g))) ==
		    (ARM_SMMU_SMR_VALID | smmu_smr_norm(sec)))
			return true;
	return false;
}

/*
 * Once the driver is registered, name the masters whose protected stream
 * faults: on the GPU SMMU until the secure world programs it after each
 * power-up, elsewhere if firmware did not program it. Only for the log:
 * the hypervisor decides again at init, and fails it on an SMMU without
 * stream matching.
 */
static void __init arm_smmu_pkvm_warn_secure(struct device_node *np,
					     const struct arm_smmu_pkvm_smmu *smmu)
{
	struct of_phandle_args args;
	void __iomem *gr0 = NULL;
	struct device_node *m;
	u32 id0, nr = 0, smm, sec;

	if (!smmu->nr_secure)
		return;
	if (!smmu_power_gated(smmu)) {
		gr0 = ioremap(smmu->base, SZ_4K);
		if (!gr0)
			return;
		id0 = readl_relaxed(gr0 + ARM_SMMU_GR0_ID0);
		if (id0 & ARM_SMMU_ID0_SMS)
			nr = FIELD_GET(ARM_SMMU_ID0_NUMSMRG, id0);
	}
	if (of_property_read_u32(np, "stream-match-mask", &smm))
		smm = 0;
	for_each_node_with_property(m, "iommu-protected") {
		if (arm_smmu_pkvm_secure_entry(m, np, &args) != 1 ||
		    smmu_secure_stream(args.args, args.args_count, smm, &sec))
			continue;
		if (!gr0)
			pr_warn("%pOF: protected stream faults after each GPU power-up until the secure world programs it again\n",
				m);
		else if (nr && !arm_smmu_pkvm_secure_programmed(gr0, nr, sec))
			pr_warn("%pOF: protected stream not programmed by firmware, it faults\n",
				m);
	}
	if (gr0)
		iounmap(gr0);
}

/*
 * The streams of the secure world on @np: those of the masters marked
 * "iommu-protected", disabled ones included, as arm_smmu_of_xlate() reads
 * them. A malformed mark or two marks that can match one stream decline
 * the driver, as the device tree then does not say which streams are
 * reserved. Marks that overlap only on ID bits the SMMU does not implement
 * are found at pKVM initialisation.
 */
static int __init arm_smmu_pkvm_add_secure(struct device_node *np,
					   struct arm_smmu_pkvm_smmu *smmu)
{
	struct of_phandle_args args;
	struct device_node *m;
	u32 smm, i, *sec;
	int ret;

	if (of_property_read_u32(np, "stream-match-mask", &smm))
		smm = 0;
	for_each_node_with_property(m, "iommu-protected") {
		ret = arm_smmu_pkvm_secure_entry(m, np, &args);
		if (!ret)
			continue;
		sec = &smmu->secure[smmu->nr_secure];
		if (ret < 0 || smmu->nr_secure == ARM_SMMU_PKVM_MAX_SECURE ||
		    smmu_secure_stream(args.args, args.args_count, smm, sec))
			goto bad;
		for (i = 0; i < smmu->nr_secure; i++)
			if (smmu_smr_overlap(smmu->secure[i], *sec, SMMU_SMR_ID))
				goto bad;
		smmu->nr_secure++;
	}
	return 0;

bad:
	pr_warn("%pOF: iommu-protected stream not supported, every MMU-500 left to the host\n", m);
	of_node_put(m);
	return -EOPNOTSUPP;
}

static int __init arm_smmu_pkvm_add(struct device_node *np,
				    struct arm_smmu_pkvm_smmu *smmu)
{
	struct resource res;
	int ret;

	ret = of_address_to_resource(np, 0, &res);
	if (ret)
		return ret;
	smmu->base = res.start;
	smmu->size = resource_size(&res);
	ret = arm_smmu_pkvm_add_secure(np, smmu);
	if (ret)
		return ret;
	if (!of_device_is_compatible(np, "qcom,adreno-smmu"))
		return 0;

	ret = arm_smmu_pkvm_nr_cb(np);
	if (ret < 0)
		return ret;
	smmu->nr_cb = ret;
	return 0;
}

/*
 * Instances programmed in lockstep, which the driver cannot describe, and
 * instances that cannot take the 64-bit accesses of the hypervisor.
 */
static const char * const arm_smmu_pkvm_unsupported[] __initconst = {
	"marvell,ap806-smmu-500",
	"nvidia,smmu-500",
};

/*
 * Other SMMUs the hypervisor does not take, as far as these compatibles
 * name them: the pKVM IOMMU core takes one driver, so not an SMMUv3 either.
 * An MMU-500 may also claim arm,smmu-v2.
 */
static const struct of_device_id arm_smmu_pkvm_others[] __initconst = {
	{ .compatible = "arm,mmu-400" },
	{ .compatible = "arm,mmu-401" },
	{ .compatible = "arm,smmu-v1" },
	{ .compatible = "arm,smmu-v2" },
	{ .compatible = "arm,smmu-v3" },
	{ .compatible = "cavium,smmu-v2" },
	{ .compatible = "qcom,msm-iommu-v1" },
	{ .compatible = "qcom,msm-iommu-v2" },
	{ .compatible = "qcom,smmu-v2" },
	{ }
};

static void __init arm_smmu_pkvm_warn_others(void)
{
	struct device_node *np;

	for_each_matching_node(np, arm_smmu_pkvm_others)
		if (of_device_is_available(np) &&
		    !of_device_is_compatible(np, "arm,mmu-500"))
			pr_warn("%pOF: left to the host, DMA not isolated\n", np);
}

static int __init arm_smmu_pkvm_register(void)
{
	struct arm_smmu_pkvm_smmu *smmus;
	struct device_node *np;
	unsigned int n = 0, i;
	size_t size;
	int ret;

	if (!is_protected_kvm_enabled())
		return 0;

	for (i = 0; i < ARRAY_SIZE(arm_smmu_pkvm_unsupported); i++)
		for_each_compatible_node(np, NULL, arm_smmu_pkvm_unsupported[i])
			if (of_device_is_available(np))
				goto unsupported;

	/* Register all available MMU-500 nodes as one driver */
	for_each_compatible_node(np, NULL, "arm,mmu-500") {
		if (!of_device_is_available(np))
			continue;
		if (!arm_smmu_pkvm_supported(np))
			goto unsupported;
		n++;
	}
	if (!n)
		return 0;
	if (n > ARM_SMMU_PKVM_MAX_SMMUS) {
		pr_warn("%u MMU-500 instances, every MMU-500 left to the host\n", n);
		return 0;
	}

	size = PAGE_ALIGN(n * sizeof(*smmus));
	smmus = alloc_pages_exact(size, GFP_KERNEL | __GFP_ZERO);
	if (!smmus)
		return -ENOMEM;

	i = 0;
	for_each_compatible_node(np, NULL, "arm,mmu-500") {
		if (!of_device_is_available(np))
			continue;
		ret = arm_smmu_pkvm_add(np, &smmus[i]);
		if (ret) {
			of_node_put(np);
			if (ret == -EOPNOTSUPP) {
				free_pages_exact(smmus, size);
				return 0;
			}
			goto out_free;
		}
		arm_smmu_pkvm_bases[i] = smmus[i].base;
		i++;
	}
	if (smmu_check_instances(smmus, n, PAGE_SIZE)) {
		pr_warn("MMU-500 layout not supported, every MMU-500 left to the host\n");
		free_pages_exact(smmus, size);
		return 0;
	}

	/* The shadow maps all memory with pages: size the pool for that */
	ret = pkvm_iommu_register_driver(&kvm_nvhe_sym(arm_smmu_pkvm_ops),
					 host_s2_pgtable_pages());
	if (ret)
		goto out_free;
	arm_smmu_pkvm_warn_others();
	i = 0;
	for_each_compatible_node(np, NULL, "arm,mmu-500")
		if (of_device_is_available(np))
			arm_smmu_pkvm_warn_secure(np, &smmus[i++]);

	/* The array belongs to the hypervisor once KVM is initialised */
	kvm_hyp_arm_smmu_pkvm_smmus = smmus;
	kvm_hyp_arm_smmu_pkvm_count = n;
	arm_smmu_pkvm_nr = n;
	return 0;

out_free:
	free_pages_exact(smmus, size);
	pr_err("pKVM MMU-500 driver not registered: %d\n", ret);
	return ret;

unsupported:
	pr_warn("%pOF: not supported, every MMU-500 left to the host\n", np);
	of_node_put(np);
	return 0;
}
subsys_initcall(arm_smmu_pkvm_register);

/*
 * After finalize_pkvm(), linked first at this level, and before deferred
 * probes are retried. Only that order is relied on: is_pkvm_initialized()
 * turns true before the host stage-2 is installed on each CPU and stays
 * true if that fails, which finalize_pkvm() only logs. Without pKVM, the
 * host driver owns the SMMUs as usual.
 */
static int __init arm_smmu_pkvm_finalize(void)
{
	/*
	 * The array stays allocated: whether the hypervisor took it before
	 * the failure is not known here.
	 */
	if (arm_smmu_pkvm_nr && !is_pkvm_initialized())
		pr_err("pKVM not initialised, %u MMU-500 left to the host\n",
		       arm_smmu_pkvm_nr);
	WRITE_ONCE(arm_smmu_pkvm_final, true);
	return 0;
}
device_initcall_sync(arm_smmu_pkvm_finalize);
