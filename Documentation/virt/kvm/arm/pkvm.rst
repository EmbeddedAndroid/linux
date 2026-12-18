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
of translation, or behind the Arm MMU-500 within the limits below, but
not both on one system.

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

- the host sees one context bank less, stage 1 only and no 16-bit VMIDs;
- stage-1 context banks are nested on the hypervisor's bank, with its
  VMID;
- bypass streams translate through the hypervisor's bank;
- a host stage-2 bank becomes a stage-1 bank with stage 2 faulting, and
  its streams fault, as do those of banks that only do stage 2 and
  unmatched streams;
- translation cannot be disabled (sCR0.CLIENTPD);
- writes to GR0 registers that arm-smmu does not write are ignored, and
  of those it writes, sACR and S2CR keep only the fields arm-smmu sets.

The firmware calls that read or write a register for the host
(Qualcomm SCM IO) are refused for an address in an MMU-500 the
hypervisor took. Other addresses pass, such as the power controller of
the Adreno GPU (below). Other firmware calls are not filtered, except
the GPU aperture call (below).

The hypervisor emulates aligned 32-bit loads and stores to the pages it
traps, here and below. Any other host access to them (another size,
unaligned, or one without a valid syndrome, such as a load pair) is
injected back into the host as a data abort, as for any page the
hypervisor owns.

The mirror's tables come from the "kvm-arm.iommu_pgt_mem" pool above,
which must hold page mappings of all memory.

The host keeps the pages of its own context banks. The arm-smmu driver
defers its probe of an instance the hypervisor takes until pKVM has
initialised, or failed to, in which case the host drives the SMMU and
DMA is not isolated.

Every MMU-500 is left to the host, and DMA is not isolated, if one of
them is not coherent, is in a power domain or has clocks (which cannot
be read when pKVM initialises), if there is an NVIDIA (nvidia,smmu-500)
or Marvell AP806 (marvell,ap806-smmu-500) MMU-500 or more than eight,
if their register ranges are misaligned or overlap, if the description
of the Adreno SMMU (below) is not one the driver supports, or if
"kvm-arm.iommu_pgt_mem" is too small for a mirror of the host stage-2.
The hypervisor takes one IOMMU driver, so once the MMU-500 driver is
registered, an SMMUv3 on the same system is left to the host, as is any
other SMMU (MMU-400, MMU-401, SMMUv1 or v2); the kernel warns about each.
pKVM fails to initialise if an instance it takes does not support the
AArch64 4KB stage-2 granule, coherent table walks, stream matching or
nested translation, or supports extended stream IDs, if it has fewer
than two context banks or more banks than its register range holds, if
firmware left a stream on the top context bank, or if the secure world
owns that bank. A power-gated instance (below) is blocked at its first
host access instead, every stream faulting, and stays blocked; its host
driver fails to probe.

An instance that loses its state while pKVM runs (a system suspend, a
reset) is programmed again from the host's copies at the next host
access to its global registers or the next removal from the mirror,
whichever comes first, or blocked if it cannot be. Until then it is in
its reset state, which bypasses: like the Adreno SMMU below, keeping the
state across a power loss the host can cause is left to firmware.

The MMU-500 of the Qualcomm Adreno GPU is the exception to the power
domain rule. It is in the GPU's power domain, and arm-smmu only accesses
its registers with it powered and clocked, so the hypervisor programs it
at the first host access to its global registers after it was disabled
(sCR0.CLIENTPD), or after it lost its state, writing sCR0 first so that
unmatched streams fault. The number of context banks comes from the
device tree, one context interrupt per bank, and must match ID1, and the
address sizes in ID2 must cover the mirror, which is sized when pKVM
initialises; otherwise it is blocked as above. arm-smmu disables the
SMMU before its runtime suspend: every stream then faults, and the
hypervisor does not touch it until the next host access, at which a
removal from the mirror made meanwhile is invalidated. While the host
uses it, a removal from the mirror is invalidated at once; if that
fails, the SMMU is blocked until the next host access. A block that does
not take (an SMMU that does not answer) fails the change, or the next
one if the block came from a host access, stopping the hypervisor.

The hypervisor does not see the GPU's power or reset: from a power-up
or a reset to the next host access, the SMMU is in its reset state,
which bypasses. A host that powers it up without accessing it can
therefore use the GPU for DMA past the mirror, and one that powers it
off while using it can hang the hypervisor's next invalidation.
Closing the first needs firmware and a GPU power driver that this
driver does not provide: an access control that keeps the GPU's power
and reset controls and the SMMU's global register page out of the
host's reach, the host powering the GPU up and down through the
Qualcomm SCM IO write call, and EL3 saving the SMMU's global state
before a power collapse and restoring all of it, sCR0 last, before
returning from a power-up. Restoring only sCR0 and the shadow context
bank would hide the loss of the rest, as the hypervisor checks only
those. The second stays open; firmware could refuse a power-down while
the SMMU is enabled.

The partially resident region (PRR) of the Adreno SMMU, in a global
register page, is not available to the host. The hypervisor passes the
firmware call that opens the GPU command processor's aperture onto a
context bank only with the arguments qcom_scm_set_gpu_smmu_aperture
passes, and a bank argument that names a host bank.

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
