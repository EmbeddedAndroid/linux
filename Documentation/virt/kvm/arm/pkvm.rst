.. SPDX-License-Identifier: GPL-2.0

====================
Protected KVM (pKVM)
====================

**NOTE**: pKVM is currently an experimental, development feature and
subject to breaking changes as new isolation features are implemented.
Please reach out to the developers at kvmarm@lists.linux.dev if you have
any questions.

Overview
========

Booting a host kernel with '``kvm-arm.mode=protected``' enables
"Protected KVM" (pKVM). During boot, pKVM installs a stage-2 identity
map page-table for the host and uses it to isolate the hypervisor
running at EL2 from the rest of the host running at EL1/0.

pKVM permits creation of protected virtual machines (pVMs) by passing
the ``KVM_VM_TYPE_ARM_PROTECTED`` machine type identifier to the
``KVM_CREATE_VM`` ioctl(). The hypervisor isolates pVMs from the host by
unmapping pages from the stage-2 identity map as they are accessed by a
pVM. Hypercalls are provided for a pVM to share specific regions of its
IPA space back with the host, allowing for communication with the VMM.
A Linux guest must be configured with ``CONFIG_ARM_PKVM_GUEST=y`` in
order to issue these hypercalls.

See hypercalls.rst for more details.

Isolation mechanisms
====================

pKVM relies on a number of mechanisms to isolate PVMs from the host:

CPU memory isolation
--------------------

Status: Isolation of anonymous memory and metadata pages.

Metadata pages (e.g. page-table pages and '``struct kvm_vcpu``' pages)
are donated from the host to the hypervisor during pVM creation and
are consequently unmapped from the stage-2 identity map until the pVM is
destroyed.

Similarly to regular KVM, pages are lazily mapped into the guest in
response to stage-2 page faults handled by the host. However, when
running a pVM, these pages are first pinned and then unmapped from the
stage-2 identity map as part of the donation procedure. This gives rise
to some user-visible differences when compared to non-protected VMs,
largely due to the lack of MMU notifiers:

* Memslots cannot be moved or deleted once the pVM has started running.
* Read-only memslots and dirty logging are not supported.
* With the exception of swap, file-backed pages cannot be mapped into a
  pVM.
* Donated pages are accounted against ``RLIMIT_MLOCK`` and so the VMM
  must have a sufficient resource limit or be granted ``CAP_IPC_LOCK``.
  The lack of a runtime reclaim mechanism means that memory locked for
  a pVM will remain locked until the pVM is destroyed.
* Changes to the VMM address space (e.g. a ``MAP_FIXED`` mmap() over a
  mapping associated with a memslot) are not reflected in the guest and
  may lead to loss of coherency.
* Accessing pVM memory that has not been shared back will result in the
  delivery of a SIGSEGV.
* If a system call accesses pVM memory that has not been shared back
  then it will either return ``-EFAULT`` or forcefully reclaim the
  memory pages. Reclaimed memory is zeroed by the hypervisor and a
  subsequent attempt to access it in the pVM will return ``-EFAULT``
  from the ``VCPU_RUN`` ioctl().

CPU state isolation
-------------------

Status: **Unimplemented.**

DMA isolation using an IOMMU
----------------------------

Status: Supported for devices behind SMMUv3 supporting dual stages
of translation, and behind the Arm MMU-500 (below).

With ``CONFIG_ARM_SMMU_V3_PKVM``, the hypervisor will take over the SMMUs
on the system and provide an architectural emulation to the kernel SMMUv3
driver.

If some devices are not behind an IOMMU or behind another IOMMU architecture,
DMA isolation is not supported, as a driver must be provided for that.

DMA isolation is enforced by dual stages of translation; similar to the CPU
where a driver can register their ops through ``kvm_iommu_register_driver``
and implement ``host_stage2_idmap`` to shadow the CPU page table.

The page tables for the stage-2 SMMUv3 will be allocated from a pool created
at boot with size configured from the command line "kvm-arm.iommu_pgt_mem"
The size must cover the worst case scenario for leaf mappings of system memory.

This implementation trusts the system firmware not to allow the untrusted
host kernel to bypass the SMMUv3.
For example, by resetting the power. In that case, it is the firmware's
responsibility to save/restore the SMMUv3 state.

MMU-500
~~~~~~~

With ``CONFIG_ARM_SMMU_PKVM``, the hypervisor takes the Arm MMU-500
(SMMUv2) instances described by the device tree. The MMU-500 keeps its
configuration in registers rather than in memory: the hypervisor takes
the global register pages and the top context bank, which it programs
as a stage-2 bank walking a mirror of the host stage-2. Host accesses
to GR0 and GR1 are emulated, the other global register pages read as
zero and ignore writes:

- the host sees one context bank less and no 16-bit VMIDs;
- stage-1 context banks are nested on the hypervisor's bank;
- bypass streams translate through the hypervisor's bank;
- streams of host stage-2 banks fault, and so do unmatched streams;
- translation cannot be disabled (sCR0.CLIENTPD);
- writes to GR0 registers that arm-smmu does not write are ignored.

The hypervisor emulates aligned 32-bit loads and stores to the pages it
traps, here and below. Any other host access to them (another size,
unaligned, or one without a valid syndrome, such as a load pair) is
injected back into the host as a data abort, as for any page the
hypervisor owns.

The host keeps the pages of its own context banks. The arm-smmu driver
defers its probe of an instance until pKVM is initialised.

Every MMU-500 is left to the host, and DMA is not isolated, if one of
them is not coherent, is in a power domain or has clocks (which cannot
be read when pKVM initialises), if there is an NVIDIA MMU-500
(nvidia,smmu-500) or more than eight, if their register ranges are
misaligned or overlap, or if the description of the Adreno SMMU (below:
its power controls and number of context banks) is not one the driver
supports. pKVM fails to initialise if an instance it takes does not
support the AArch64 4KB stage-2 granule, coherent table walks, stream
matching or the non-secure state, or uses extended stream IDs, if it has
fewer than two context banks or more banks than its register range
holds, if firmware left a stream on the top context bank, or if the
secure world owns that bank. A power-gated instance (below) is blocked
instead, every stream faulting, until it next leaves reset.

An instance must keep its state while pKVM runs: the hypervisor does
not program the top context bank again after a power loss it is not
told about, such as a system suspend.

The MMU-500 of the Qualcomm Adreno GPU is the exception to the power
domain rule where the driver knows the GPU clock controller (Eliza), and
the SMMU has no clock but the GPU_CC_HLOS1_VOTE_GPU_SMMU_CLK vote. The
hypervisor also takes the GPU clock controller registers that power,
reset and clock it. When the host powers the GPU up or lifts its reset,
the hypervisor makes every stream fault and programs the SMMU, holding
the GPU in reset if it cannot. If the domain is not on 2 ms after the
power-up, the GPU is held in reset too, and while the host still asks
for the domain on and holds no reset of its own, its next read of the
power status or the reset retries the power-up. When the host powers it
off, the hypervisor holds it in reset until the host powers it up again.
A change to the mirror made while the GPU is off is invalidated then.
The host reads its own block reset, not the hypervisor's. Between the
power-up or the end of the reset and that first write, the SMMU is in
its reset state, which bypasses. The other registers in those pages are
not filtered: a clock or reset of the SMMU changed through them is not
covered, and a power-up or reset by another voter that the hypervisor
does not see is only noticed at the next change to the mirror or host
access to the global registers, or at a host read of the power status or
the reset while the hypervisor holds the reset. The partially resident
region (PRR) of the Adreno SMMU, in a global register page, is not
available to the host, and the hypervisor passes the firmware call that
opens the GPU command processor's aperture onto a context bank only when
its bank argument names a host bank in the form
qcom_scm_set_gpu_smmu_aperture builds.

Proxying of Trustzone services
------------------------------

Status: FF-A and PSCI calls from the host are proxied by the pKVM
hypervisor.

The FF-A proxy ensures that the host cannot share pVM or hypervisor
memory with Trustzone as part of a "confused deputy" attack.

The PSCI proxy ensures that CPUs always have the stage-2 identity map
installed when they are executing in the host.

Protected VM firmware (pvmfw)
-----------------------------

Status: **Unimplemented.**

Resources
=========

Quentin Perret's KVM Forum 2022 talk entitled "Protected KVM on arm64: A
technical deep dive" remains a good resource for learning more about
pKVM, despite some of the details having changed in the meantime:

https://www.youtube.com/watch?v=9npebeVFbFw
