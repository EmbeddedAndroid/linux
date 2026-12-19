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

The hypervisor emulates aligned 32-bit loads and stores to the pages it
traps. Any other host access to them (another size, unaligned, or one
without a valid syndrome, such as a load pair) is injected back into
the host as a data abort, as for any page the hypervisor owns.

The mirror's tables come from the "kvm-arm.iommu_pgt_mem" pool above,
which must hold page mappings of all memory.

The host keeps the pages of its own context banks. The arm-smmu driver
defers its probe of an instance the hypervisor takes until pKVM has
initialised, or failed to, in which case the host drives the SMMU and
DMA is not isolated.

Streams of masters that the device tree marks ``iommu-protected`` belong
to the secure world. Firmware must leave each one matched by a stream
match group of its own that translates through an enabled stage-2
context bank, those groups and banks being the top ones of the instance,
before pKVM initialises. The hypervisor then takes the bank below them
as its own, with a VMID none of them uses, hides the secure groups and
banks from the host, takes their register pages, and never lets a host
stream match group that could match a secure stream be valid. If two
of the streams overlap or firmware left them otherwise, pKVM fails to
initialise. The hypervisor does not restore the secure world's entries
after an instance lost its state: a secure group that no longer holds
what firmware left is made invalid, and its stream faults. When the host
drives an instance, without pKVM or when pKVM leaves it to the host, the
host can rewrite those entries: nothing enforces the property there, and
drivers must not offer a secure use case on its streams.

Every MMU-500 is left to the host, and DMA is not isolated, if one of
them is not coherent, if one is in a power domain or has clocks (it may
be off when pKVM initialises) and the driver cannot program it at the
first host access instead, which needs CONFIG_PM, if there is an NVIDIA
(nvidia,smmu-500) or Marvell AP806 (marvell,ap806-smmu-500) MMU-500 or
more than eight, if their register ranges are misaligned or overlap, if
a marked master of an MMU-500 has more than one stream, if one instance
has more than sixteen secure streams or has any and is programmed at the
first host access, or if "kvm-arm.iommu_pgt_mem" is too small for a
mirror of the host stage-2.
The hypervisor takes one IOMMU driver, so once the MMU-500 driver is
registered, an SMMUv3 on the same system is left to the host, as is any
other SMMU (MMU-400, MMU-401, SMMUv1 or v2); the kernel warns about
each. pKVM fails to initialise if an instance it takes does not support
the AArch64 4KB stage-2 granule, coherent table walks, stream matching
or nested translation, or supports extended stream IDs or 64KB register
pages, if it has fewer than two context banks or more banks than its
register range holds, if firmware left a stream on the bank it takes,
or if the secure world owns that bank. An instance programmed at the
first host access is checked there instead, including that its address
sizes cover the mirror, and blocked, every stream faulting, if a check
fails; one refused for a stream on the bank it takes stays blocked. A
host write of sCR0.CLIENTPD to such an instance blocks it the same way
until the host next accesses its global registers.

An instance that loses its state while pKVM runs (a system suspend, a
reset) is programmed again from the host's copies at the next host
access to its global registers, or blocked, every stream faulting, if
it cannot be; one outside a power domain also at the next removal from
the mirror, if that comes first. Until then it is in its reset state,
which bypasses: keeping the state across a power loss the host can
cause is left to firmware.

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
