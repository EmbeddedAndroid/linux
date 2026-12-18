// SPDX-License-Identifier: GPL-2.0-only
/*
 * Kernel side of the pKVM MMU-500 driver: describe the MMU-500 instances to
 * the hypervisor before KVM initialises, and hold the arm-smmu probe of an
 * instance back until the hypervisor took it over.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/gfp.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>

#include <asm/kvm_mmu.h>
#include <asm/kvm_pkvm.h>

#include "arm-smmu.h"
#include "pkvm/arm-smmu-hyp.h"

/* The bases of the instances given to the hypervisor */
static phys_addr_t arm_smmu_pkvm_bases[ARM_SMMU_PKVM_MAX_SMMUS];
static unsigned int arm_smmu_pkvm_nr;
/* The hypervisor took them, with the host stage-2 on every CPU, or never will */
static bool arm_smmu_pkvm_final;

bool arm_smmu_pkvm_may_probe(phys_addr_t base)
{
	unsigned int i;

	if (READ_ONCE(arm_smmu_pkvm_final))
		return true;
	for (i = 0; i < arm_smmu_pkvm_nr; i++)
		if (base == arm_smmu_pkvm_bases[i])
			return false;
	return true;
}

/* Whether the hypervisor owns the global register pages of the instance */
bool arm_smmu_pkvm_owns(phys_addr_t base)
{
	unsigned int i;

	if (!is_pkvm_initialized())
		return false;
	for (i = 0; i < arm_smmu_pkvm_nr; i++)
		if (base == arm_smmu_pkvm_bases[i])
			return true;
	return false;
}

/*
 * The Adreno SMMU is in the GPU's power domain. The hypervisor takes it
 * where it knows the GPU clock controller registers that power, reset and
 * clock it.
 */
static const struct {
	const char	*compatible;	/* of the GPU clock controller */
	u32		vote;		/* GPU_CC_HLOS1_VOTE_GPU_SMMU_CLK */
	u32		vote_bit;
	u32		gdscr;		/* GPU_CC_CX_GDSC */
	u32		gds_hw_ctrl;
	u32		bcr;		/* GPU_CC_CX_BCR */
} arm_smmu_pkvm_gpucc[] = {
	{ "qcom,eliza-gpucc", 0x7000, 0, 0x9110, 0x9124, 0x910c },
};

static int __init arm_smmu_pkvm_gpucc_regs(struct device_node *np,
					   struct arm_smmu_pkvm_power *p)
{
	struct device_node *cc;
	struct resource res;
	unsigned int i;
	int ret = -ENODEV;

	/* The hypervisor only votes for the SMMU clock */
	if (of_count_phandle_with_args(np, "clocks", "#clock-cells") != 1 ||
	    of_property_match_string(np, "clock-names", "hlos"))
		return -ENODEV;
	cc = of_parse_phandle(np, "clocks", 0);
	if (!cc)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(arm_smmu_pkvm_gpucc); i++) {
		typeof(arm_smmu_pkvm_gpucc[0]) *r = &arm_smmu_pkvm_gpucc[i];

		if (!of_device_is_compatible(cc, r->compatible))
			continue;
		ret = of_address_to_resource(cc, 0, &res);
		if (!ret && max3(r->vote, r->gds_hw_ctrl, max(r->gdscr, r->bcr)) + 4 >
			    resource_size(&res))
			ret = -EINVAL;
		if (!ret && p) {
			p->vote = res.start + r->vote;
			p->vote_bit = r->vote_bit;
			p->gdscr = res.start + r->gdscr;
			p->gds_hw_ctrl = res.start + r->gds_hw_ctrl;
			p->bcr = res.start + r->bcr;
		}
		break;
	}
	of_node_put(cc);
	return ret;
}

/* The bindings give the Adreno SMMU one context interrupt per bank */
static int __init arm_smmu_pkvm_nr_cb(struct device_node *np)
{
	u32 nr_global;
	int nr_irq;

	if (of_property_read_u32(np, "#global-interrupts", &nr_global))
		return -EINVAL;
	nr_irq = of_irq_count(np);
	return nr_irq > (int)nr_global ? nr_irq - nr_global : -EINVAL;
}

/*
 * The hypervisor reads an SMMU when KVM initialises, so it cannot take one
 * in a power domain or with clocks that the kernel may have turned off by
 * then, but for the Adreno SMMU, which it programs whenever the host powers
 * it up. It does not clean its page tables either.
 */
static bool __init arm_smmu_pkvm_supported(struct device_node *np)
{
	if (!of_dma_is_coherent(np))
		return false;
	if (of_device_is_compatible(np, "qcom,adreno-smmu"))
		return !arm_smmu_pkvm_gpucc_regs(np, NULL) &&
		       arm_smmu_pkvm_nr_cb(np) > 0;
	return !of_property_present(np, "power-domains") &&
	       !of_property_present(np, "clocks");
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
	if (!of_device_is_compatible(np, "qcom,adreno-smmu"))
		return 0;

	ret = arm_smmu_pkvm_nr_cb(np);
	if (ret < 0)
		return ret;
	smmu->nr_cb = ret;
	return arm_smmu_pkvm_gpucc_regs(np, &smmu->power);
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

	/* Instances programmed in lockstep, which the driver cannot describe */
	for_each_compatible_node(np, NULL, "nvidia,smmu-500")
		if (of_device_is_available(np))
			goto unsupported;

	/* As for the SMMUv3, DMA is isolated through all instances or none */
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

	/* The shadow maps all memory with pages, like the host stage-2 */
	ret = pkvm_iommu_register_driver(&kvm_nvhe_sym(arm_smmu_pkvm_ops),
					 host_s2_pgtable_pages());
	if (ret)
		goto out_free;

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
 * After finalize_pkvm(), linked first at this level, has installed the host
 * stage-2 on every CPU, and before deferred probes are retried. Without
 * pKVM, the host driver owns the SMMUs as usual.
 */
static int __init arm_smmu_pkvm_finalize(void)
{
	if (arm_smmu_pkvm_nr && !is_pkvm_initialized())
		pr_err("pKVM not initialised, %u MMU-500 left to the host\n",
		       arm_smmu_pkvm_nr);
	WRITE_ONCE(arm_smmu_pkvm_final, true);
	return 0;
}
device_initcall_sync(arm_smmu_pkvm_finalize);
