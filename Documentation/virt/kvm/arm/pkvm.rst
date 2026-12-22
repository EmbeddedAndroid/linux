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
running at EL2 from the rest of the host running at EL1/0. pKVM supports
GICv3 only: GICv2 is not supported in protected mode, and neither are
GICv5-based guests.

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

pKVM relies on a number of mechanisms to isolate pVMs from the host:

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

* Memslots cannot be moved or deleted once the pVM has started running
  (``-EPERM``).
* Read-only memslots and dirty logging are not supported (``-EPERM``).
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
  from the ``KVM_RUN`` ioctl().

CPU state isolation
-------------------

Status: CPU register state of protected vCPUs is managed entirely at EL2.

pKVM performs the complete context switch for protected vCPUs within the
hypervisor. The hypervisor sets a protected vCPU's initial state, not the
host, and only what each exit needs is synchronised back.

The user-visible consequences are described under `API behaviour for
protected VMs`_.

DMA isolation using an IOMMU
----------------------------

Status: Supported for devices behind SMMUv3 supporting dual stages
of translation, or behind the Arm MMU-500 under the conditions below, but
not both on one system. On the MMU-500, isolation also rests on firmware
(see "Firmware requirements" below). DMA through an IOMMU that pKVM does
not take is not isolated.

With ``CONFIG_ARM_SMMU_V3_PKVM``, the hypervisor will take over the SMMUs
on the system and provide an architectural emulation to the kernel SMMUv3
driver, unless the MMU-500 driver registers (below).

If some devices are not behind an IOMMU or behind another IOMMU architecture,
DMA isolation is not supported, as a driver must be provided for that.

DMA isolation is enforced by dual stages of translation; similar to the CPU
where a driver can register their ops through ``pkvm_iommu_register_driver``
and implement ``host_stage2_idmap`` to shadow the CPU page table. Only one
driver can register.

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
(SMMUv2) instances described by the device tree. The MMU-500 selects the
translation of a stream through registers: a stream match group picks a
context bank, and the bank's attributes pick its stages; the tables are
in memory. The hypervisor takes the global register pages and the last
context bank of each instance, or the one below the banks of reserved
streams (below), which it programs as a stage-2 bank walking one mirror
of the host stage-2 shared by every instance::

  context bank   0 ... N-R-2               N-R-1                N-R ... N-1
  owner          host                      hypervisor           secure world
  translation    stage 1, nested on N-R-1  stage 2, the mirror  firmware's

where R is the number of banks of reserved streams, 0 without them.

Host accesses to GR0 and GR1 are emulated, the other global register
pages read as zero and ignore writes:

- the host sees one context bank less, and none of the groups and banks
  of reserved streams, stage 1 only, no 16-bit VMIDs and address sizes no
  wider than the mirror translates;
- stage-1 context banks are nested on the hypervisor's bank, with its
  VMID;
- bypass streams translate through the hypervisor's bank;
- a host stage-2 bank becomes a stage-1 bank with stage 2 faulting, and
  its streams fault, as do those of banks that only do stage 2 and
  unmatched streams;
- sCR0.CLIENTPD is never passed on: an always-on instance keeps
  translating, and on a power-gated one the write asks the hypervisor to
  block the SMMU (below). Unmatched streams that firmware left bypassing
  through sCR0 (CLIENTPD set, or USFCFG clear) fault from pKVM
  initialisation on, as do streams firmware left translating through a
  stage-2 bank, while those of groups with a bypass S2CR translate
  through the hypervisor's bank; ``arm-smmu.disable_bypass=0`` has no
  effect;
- GR0 writes pass only to the registers arm-smmu writes; sCR0, sACR,
  S2CR and CBA2R keep only the fields arm-smmu sets, and CBFRSYNRA
  ignores writes. GR0 reads reach the hardware, but for S2CR, which
  gives what the host wrote, and the ID registers, which describe the
  host's share;
- while the hypervisor cannot program an instance (below), host reads
  give zero, but for sCR0 of a parked one, and host writes are dropped,
  also from the copies it programs the instance from later;
- the PRR registers of the Adreno SMMU are in a page the hypervisor
  owns, so arm-smmu does not use partially resident regions there.

The hypervisor emulates aligned 32-bit loads and stores to the global
register pages it traps. Any other host access to them (another size,
unaligned, or one without a valid syndrome, such as a load pair), and
any host access to the pages of the context banks it takes, is injected
back into the host as a data abort, as for any page the hypervisor owns.

The mirror's tables come from the "kvm-arm.iommu_pgt_mem" pool above.
Registration checks that it holds page mappings of all memory and 1GB of
MMIO; the MMIO the host maps beyond that takes tables from it as well.
The mirror maps memory with 4KB pages only, so that a change of owner
never splits a block, which io-pgtable-arm cannot do. Every DMA through
a taken instance therefore also walks a 4KB stage 2; its throughput cost
has not been measured. The mirror covers the smallest input and output
address size of the instances taken at initialisation; DMA above that
faults, and the shadow bank reports no fault.

Each removal from the mirror invalidates every taken instance with
TLBIALLNSNH, which also drops the cached translations of the host's
other masters. Every instance starts its invalidation before the
hypervisor waits for the first, and each wait is bounded by 2ms, under
the host stage-2 lock and one lock for every instance, which the host's
accesses to GR0 and GR1 take too. An instance that has to be programmed
again or blocked (below) adds up to three more such waits, one instance
after another. Each change of owner of memory away from the host is one
removal, so each 4KB page donated to a protected guest costs one such
invalidation; memory that goes back to the host is only mapped.

The host keeps direct access to the pages of its own context banks,
which the hypervisor does not mediate: their translation is nested on
the hypervisor's bank. The arm-smmu driver defers its probe of an
instance the hypervisor takes until pKVM has initialised, or failed to,
in which case the host drives the SMMU and DMA is not isolated; the
driver core retries the probe from late_initcall.

Firmware requirements
^^^^^^^^^^^^^^^^^^^^^

DMA isolation on the MMU-500 also needs firmware to:

- not program a taken SMMU for the host, through a register access
  service (SCM) or another master, such as a GPU command processor with
  an aperture onto the SMMU;
- restore the SMMU, or hold off DMA, across a power loss the host can
  cause, and for the Adreno SMMU from its power-up until the hypervisor
  first programs it;
- keep the SMMU powered, clocked and its interconnect voted while the
  hypervisor may access it, which for the Adreno SMMU the hypervisor
  cannot check (below);
- leave every MMU-500 the host can reach available in the device tree;
- leave the context bank pages of reserved streams readable to the
  hypervisor, which reads their SCTLR at initialisation and at each
  programming and block;
- on the Adreno SMMU, leave the stream match groups of reserved streams
  writable to the hypervisor, and give their banks 8-bit VMIDs other
  than 255, which the hypervisor's bank there uses as it cannot read the
  secure world's VMIDs at initialisation.

Streams of masters that the device tree marks ``iommu-protected`` are
reserved for the secure world. The hypervisor makes invalid any host
stream match group that could match a reserved stream, so a reserved
stream that firmware did not program faults. One that firmware left
matched by a valid stream match group keeps it: such groups must be the
top groups of the instance and translate through enabled stage-2
context banks, possibly shared, that are, counted once each, the top
banks, and no other group may translate through those or the bank
below. The hypervisor takes that bank as its own, with the highest 8-bit
VMID none of the reserved banks uses, hides the kept groups and banks
from the host and takes their register pages, which must stay readable
to it. A device tree with marks therefore also works with firmware that
programs none of them. With sCR0.VMID16EN set at initialisation, the
CBA2R.VMID16 of each kept bank must equal its CBAR.VMID. pKVM fails to
initialise if two marks could match one stream on the ID bits the
instance implements (marks that overlap on all fifteen bits decline
registration, below), a mark sets ID or mask bits the SMMU does not
implement, a stream is matched by two groups, a valid group could match
a reserved stream without matching it exactly, or a kept group or bank
breaks the rules above. An instance takes up to sixteen reserved
streams.

The Adreno SMMU loses its registers at each power-off, so what firmware
programmed there cannot be read at initialisation. Each of its reserved
streams takes one of its top stream match groups and one of its top
context banks, hidden from the host, with the hypervisor's bank below
them. At each programming and each block, also with the GPU still
powered, the hypervisor makes those groups invalid, and their streams
fault until the secure world programs them again; the kernel warns for
each such master. The secure world is expected to program them after
the host resumed the SMMU, for instance from the GPU's zap shader call,
and not while sCR0.CLIENTPD reads set. Keeping them across a power-off
is not supported.

The hypervisor does not restore the secure world's entries. When it
programs or blocks an instance, it compares the SMR and S2CR of each
reserved group and the CBAR of its bank with what it read at
initialisation, and checks that the bank translates (SCTLR.M); it checks
neither the bank's other registers nor its tables, and only then, not
continuously. A reserved group that differs is made invalid, and its
stream faults; if it does not read back invalid, the instance is neither
programmed nor counted as blocked. Firmware stays responsible for the
secure tables, for which devices can issue the reserved stream IDs, and
for any other path to the reserved registers. When the host drives an
instance, without pKVM or when pKVM leaves it to the host, the host can
rewrite those entries: nothing enforces the property there, a host that
drives the IOMMU must not attach a marked master to it, and drivers
must not offer a secure use case on its streams.

Registration and initialisation
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Registration is declined, the host drives every MMU-500 and DMA is not
isolated, and the kernel warns, if:

- an available MMU-500 is not coherent;
- an available MMU-500 is in a power domain or has clocks, as it may be
  off when pKVM initialises, unless it is the Adreno GPU's
  (qcom,adreno-smmu), which is programmed at the first host access
  instead (below);
- an available Adreno SMMU has no power domain or no context interrupts
  in the device tree, or CONFIG_PM_GENERIC_DOMAINS_OF is disabled;
- there is an available NVIDIA (nvidia,smmu-500) or Marvell AP806
  (marvell,ap806-smmu-500) MMU-500, or more than eight MMU-500;
- their register ranges are misaligned or overlap, are smaller than four
  pages, or an Adreno SMMU's context banks do not fit the upper half of
  its range, or are fewer than its reserved streams plus two;
- a master marked ``iommu-protected`` lacks a single well-formed
  "iommus" entry, two marks on one instance can match the same stream
  ID, or an instance has more than sixteen reserved streams;
- "kvm-arm.iommu_pgt_mem" is too small for a mirror of the host stage-2.

An MMU-500 node that is not available is neither taken nor reported:
firmware must keep the host from programming it. Once the MMU-500 driver
is registered, an SMMUv3 on the same system is left to the host, as is
any other SMMU (MMU-400, MMU-401, SMMUv1 or v2); the kernel warns about
each, and DMA through them is not isolated.

pKVM fails to initialise, and the host drives every MMU-500, if an
instance taken at initialisation:

- does not support the AArch64 4KB stage-2 granule, coherent table
  walks, stream matching or nested translation, or supports extended
  stream IDs or 64KB register pages;
- has fewer than two context banks, or more than its register range
  holds, or no stream match groups;
- has a stream that firmware left translating through the bank the
  hypervisor takes or a bank above it, directly or as the stage 2 of a
  nested bank, or the secure world owns that bank;
- does not read back sCR0 and that bank as programmed, or a TLB sync
  does not complete within 2ms;
- fails a check of its reserved streams (above).

If a later instance fails, the ones already taken get back the sCR0,
host stream match groups and bank attributes firmware left, with the
shadow bank off, before pKVM fails to initialise. Reserved groups stay
as they are.

Power-gated Adreno SMMU
^^^^^^^^^^^^^^^^^^^^^^^

The Adreno SMMU is checked at each programming instead: as above, except
that a host group which could match a reserved stream is made invalid
instead of failing the check, and that its ID1 describes the context
banks of the device tree and a global register space of half its
register range, where the hypervisor took its bank page, and that its
address sizes cover the mirror. Until its first programming, DMA through
it is not isolated: in its reset state it bypasses, and firmware must
hold off its DMA until then, as across any power loss the host can
cause. An Adreno SMMU whose address sizes are narrower than the mirror
is never programmed, and stays blocked. The kernel counts its context
banks from the context interrupts of the device tree node, so a node
with more of those than the SMMU has banks also stays blocked, and on an
SoC where the Adreno SMMU is the only MMU-500 the mirror covers the
CPU's physical address size, which a narrower Adreno SMMU does not.

Blocks and state loss
^^^^^^^^^^^^^^^^^^^^^

If a check fails, the hypervisor blocks the instance: every host stream
match group is made invalid, as is a reserved one found changed, or on
the Adreno SMMU every reserved one, and unmatched streams fault. A block
is silent: it also turns off global fault reporting, so the masters' DMA
faults without a fault interrupt, and a host fault handler does not make
the hypervisor try to program the instance for each transaction.
Programming an instance turns fault reporting on only once it has
completed, so a programming that fails and ends in a block reports
nothing either.
A block counts as holding only if the SMMU reads it back. An instance
refused for a stream on the bank the hypervisor takes stays blocked, as
does one blocked after a failed check before the hypervisor read what
firmware left.

At runtime suspend, at shutdown and when its probe fails after the first
register access, the host writes sCR0.CLIENTPD to the Adreno SMMU, which
the hypervisor turns into a block; if it is the first access, the
instance is programmed before it is blocked. arm-smmu also writes it
once during its probe (arm_smmu_rmr_install_bypass_smr()), so a probe
blocks the SMMU and programs it again at the next access. After a block
that held, the instance is parked: sCR0 reads back CLIENTPD, and the
hypervisor leaves it alone and does not invalidate it until the host
programs it again. Host reads and clears of the global fault status do
not end that, so a fault handler that runs after the write does not undo
it. After a block that did not hold, also after an earlier one held, the
instance stays in use: the read back of sCR0 programs it again, or
blocks it again if it cannot be programmed, so sCR0 does not read back
CLIENTPD and runtime suspend fails, keeping the SMMU powered, and
shutdown leaves its clocks on. System suspend runtime suspends the SMMU
first, so it fails too. A parked SMMU that is powered up again bypasses
until the host programs it, as before its first programming.

An instance that loses its state while pKVM runs (a reset, a power loss)
is programmed again from the host's copies at the next host access to
GR0 or GR1, or blocked as above if it cannot be. One the host uses is
also programmed again, or blocked, at the next removal from the mirror,
if that comes first, and when invalidating it does not complete within
2ms, but for a power-gated instance that is parked, as it may be off, or
blocked with a block that held, which the hypervisor leaves until the
next host access to GR0 or GR1. Until then it is in its reset state,
which bypasses: firmware must restore its state, or hold off DMA, across
a power loss the host can cause, system suspend included.
Only sCR0, the shadow bank and the host's SMR, S2CR and CBAR entries
are programmed again, and sACR.CACHE_LOCK is cleared on MMU-500 r2p0
and later with CONFIG_ARM_SMMU_MMU_500_CPRE_ERRATA, to turn off the
shadow bank's prefetcher; CBA2R, the rest of sACR and the host's own
context bank pages are not, and stay in their reset state until the
host programs them.

A removal from the mirror fails if such a block does not hold, and a
failed removal panics the hypervisor. A block that does not hold also
ends an earlier one that held, so with an invalidation that never
completes the next removal panics the hypervisor. The hypervisor bounds
its waits on an SMMU only while the SMMU answers reads. It accesses the
Adreno SMMU only while the host uses it, as above, but cannot see its
power: if the host removes its power or clocks although runtime suspend
failed or the block at a failed probe did not hold, or after it
programmed the SMMU again following its last CLIENTPD write, or drops
its interconnect vote, the next removal from the mirror accesses an SMMU
that may be off, which can hang the CPU or panic the hypervisor.

Proxying of Trustzone services
------------------------------

Status: FF-A and PSCI calls from the host are proxied by the pKVM
hypervisor.

The FF-A proxy ensures that the host cannot share pVM or hypervisor
memory with Trustzone as part of a "confused deputy" attack.

The PSCI proxy ensures that CPUs always have the stage-2 identity map
installed when they are executing in the host. This proxy is distinct
from the PSCI handling provided to protected guests, which is described
under `API behaviour for protected VMs`_.

Protected VM firmware (pvmfw)
-----------------------------

Status: **Unimplemented.**

API behaviour for protected VMs
===============================

Protected vCPU state is owned by EL2 (see `CPU state isolation`_). The VMM
configures a vCPU before its first ``KVM_RUN``; afterwards the state is
private to the guest and the ioctls that access it return ``-EPERM``. The
vCPU ioctls' errors follow one rule: ``-EPERM`` means the host asked for
state that the guest owns, ``-EINVAL`` means the request is not valid for a
protected VM, and a feature pKVM doesn't support for protected VMs is
rejected the way KVM rejects one that isn't implemented (``-ENXIO`` from
``KVM_ARM_VCPU_PVTIME_CTRL``, for example). The ioctls themselves are
described in Documentation/virt/kvm/api.rst.

Boot
----

A protected VM boots from a single primary vCPU. Before the first
``KVM_RUN``, the VMM prepares the boot state:

* Set ``KVM_MP_STATE_RUNNABLE`` on the primary vCPU and
  ``KVM_MP_STATE_STOPPED`` on every other vCPU. EL2 allows only one
  RUNNABLE primary per protected VM. A second RUNNABLE vCPU fails at its
  first ``KVM_RUN``.
* Set the primary vCPU's boot state with ``KVM_SET_ONE_REG``: the kernel
  entry address in ``PC`` and the DTB pointer in ``x0``.

``PC``, ``x0`` and the SVE vector lengths (``KVM_REG_ARM64_SVE_VLS``) are
the only registers EL2 takes from the host. Other pre-run writes are
accepted, but the guest starts from the state the hypervisor resets it to.

Secondary vCPUs are started by the guest itself through PSCI ``CPU_ON``
(see `Power state`_), which supplies their entry point and context ID.
The VMM cannot choose where they boot.

vCPU state
----------

* ``KVM_GET_ONE_REG`` and ``KVM_SET_ONE_REG`` return ``-EPERM`` once the
  vCPU has run. Before that, they access the host-side copy from which
  EL2 builds the guest's boot state (see `Boot`_).
* ``KVM_ARM_VCPU_INIT`` accepts only the vCPU features that a protected
  guest supports and returns ``-EINVAL`` otherwise.
  ``KVM_ARM_VCPU_PSCI_0_2`` is required, as EL2 implements PSCI 1.1 for
  the guest (see `Power state`_). ``KVM_ARM_VCPU_EL1_32BIT`` is not
  supported: protected guests run in AArch64 only and see no AArch32
  support in ``ID_AA64PFR0_EL1``. Once the vCPU has run,
  ``KVM_ARM_VCPU_INIT`` returns ``-EPERM``, as re-initialising it would
  reset the host-side copy alone.
* ``KVM_SET_VCPU_EVENTS`` returns ``-EPERM`` for external-abort injection
  (``ext_dabt_pending``), and ``KVM_CAP_ARM_INJECT_EXT_DABT`` is not
  advertised to a protected VM. SError injection is unaffected.
* ``KVM_SET_GUEST_DEBUG`` returns ``-EPERM``, and ``KVM_CAP_SET_GUEST_DEBUG``
  is not advertised to a protected VM (see `Debug`_).

Power state
-----------

EL2 implements PSCI 1.1 for a protected guest. The calls that move a
vCPU's power state, ``CPU_ON`` and ``CPU_OFF``, are handled at EL2, and
the host cannot change the outcome: for ``CPU_ON`` the host only
schedules the target, which EL2 has already reset to the entry point
the guest chose, and for ``CPU_OFF`` it only stops scheduling it.
``AFFINITY_INFO`` is handled by the host, which returns ``OFF`` once
it has stopped scheduling every vCPU the query covers, as for a
non-protected VM. A vCPU becomes a valid ``CPU_ON`` target at its first
``KVM_RUN``, and before that EL2 returns ``INVALID_PARAMETERS``. The
platform calls, ``CPU_SUSPEND``, ``SYSTEM_OFF``, ``SYSTEM_RESET`` and
``SYSTEM_RESET2``, are forwarded to the host and behave as for a
non-protected VM, with the ``SYSTEM_*`` calls exiting to the VMM as
``KVM_EXIT_SYSTEM_EVENT``; the ``SYSTEM_RESET2`` reset type and cookie
are in the guest's registers, which ``KVM_GET_ONE_REG`` rejects once
the vCPU has run. Any other function returns ``NOT_SUPPORTED``, and
``PSCI_FEATURES`` reports the same set. Because the host handles those
forwarded calls, ``KVM_SET_ONE_REG`` on ``KVM_REG_ARM_PSCI_VERSION``
returns ``-EINVAL`` for a version below 1.1.

Once a vCPU has run, its power state follows the guest's PSCI calls, not
the VMM's. A vCPU that the guest has powered off with ``CPU_OFF``, or has
not yet brought online with ``CPU_ON``, reads as
``KVM_MP_STATE_UNINITIALIZED``, and only an in-guest ``CPU_ON`` can power
it on: ``KVM_SET_MP_STATE`` returns ``-EPERM`` for ``KVM_MP_STATE_RUNNABLE``
and ``KVM_MP_STATE_SUSPENDED`` on it, accepts ``KVM_MP_STATE_STOPPED`` and
leaves it as it is, and never takes ``KVM_MP_STATE_UNINITIALIZED`` from
the VMM. ``KVM_MP_STATE_STOPPED`` still stops a vCPU EL2 has powered on,
and ``KVM_MP_STATE_RUNNABLE`` resumes it, so the VMM can pause it.

Other interface differences
---------------------------

* ``KVM_CHECK_EXTENSION`` reports only the arm64 capabilities that pKVM
  supports for protected guests, and ``KVM_ENABLE_CAP`` accepts only
  those. Query them on the VM file descriptor: the system file descriptor
  has no VM to filter against. The capabilities the generic KVM code
  answers itself (``KVM_CAP_SYNC_MMU`` or ``KVM_CAP_DEVICE_CTRL``, for
  example) are reported as for any VM, and don't mean the feature works
  for a protected one. The filter does not cover every interface either:
  device-fd configuration (for example the VGIC after
  ``KVM_CREATE_DEVICE``) and vCPU attributes are unfiltered, so a feature
  the filter excludes is rejected by the attribute itself.
  ``KVM_ARM_VCPU_PVTIME_CTRL`` returns ``-ENXIO``, for example, as it does
  where steal time isn't implemented.
* The vGIC of a protected VM remains host-managed: device creation,
  configuration and interrupt injection all work as they do for a
  non-protected VM.
* ``KVM_ARM_SET_COUNTER_OFFSET`` and ``KVM_ARM_GET_REG_WRITABLE_MASKS``
  return ``-EINVAL``: their capabilities are not advertised to a protected
  VM, whose counter offset and ID registers are set by EL2. A protected
  guest sees the physical timebase.
* A protected guest's first access to each page of memory exits to the
  host, since the hypervisor cannot tell memory from a device before the
  page is mapped. For a store, the host sees the value of the register
  the syndrome names, clamped to the access width, and nothing else from
  the register file. For a load, the register the syndrome names takes
  the value the host returns, as for any emulated access.
* A protected guest that uses a feature it was not given, or executes an
  ``SMC``, takes an undefined instruction exception from the hypervisor;
  the host is not involved.
* Apart from PSCI, the hypervisor handles a protected guest's SMCCC
  calls itself and does not involve the host. A function it does not
  implement returns ``NOT_SUPPORTED``, and the host's SMCCC filter does
  not apply: the VM device attribute ioctls (``KVM_ARM_VM_SMCCC_CTRL``)
  return ``-EINVAL`` for a protected VM.
* The hypervisor can decode a trapped guest access only from the CPU's
  instruction syndrome, which is provided only for a load or store of a
  single general-purpose register. An access without one (for example a
  load/store pair or a SIMD/FP access) cannot be decoded. For a
  non-protected VM it can exit to the VMM as ``KVM_EXIT_ARM_NISV``. For a
  protected VM it cannot be emulated by the VMM, so the guest takes a
  synchronous external abort instead.

Debug
-----

A protected guest can use self-hosted debug (breakpoints, watchpoints and
single-step) as a non-protected guest can. ``KVM_SET_GUEST_DEBUG`` returns
``-EPERM`` for a protected VM.

Resources
=========

Quentin Perret's KVM Forum 2022 talk entitled "Protected KVM on arm64: A
technical deep dive" remains a good resource for learning more about
pKVM, despite some of the details having changed in the meantime:

https://www.youtube.com/watch?v=9npebeVFbFw
