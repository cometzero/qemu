Zena CSS standalone Safety Island
=================================

This local development machine runs SCP-firmware on CL0 and four-core Zephyr
on CL1 in one AArch64 TCG process. CL1 follows the reference FVP Cfg2 extension.
The machine has five Cortex-R82AE execution CPUs; lockstep checker cores are
not separate execution CPUs. It does not instantiate the AP or RSE domain.

The ``zena-css-si`` CPU profile implements AArch64-only Secure EL2/EL1/EL0,
40-bit physical addresses, and 32 PMSAv8-64 regions at each of EL1 and EL2.
Optional EL1 VMSA, TCM, PMU and RAS are not part of this five-CPU profile.
The separate ``zena-css-si-cl1`` machine described below provides a CL1-only
runtime with private TCMs. Both machines provide functional emulation, not
a lockstep, timing, cache coherence or functional safety model.

Loading firmware
----------------

Two standalone ELF64 little-endian AArch64 images are required::

  qemu-system-aarch64 \
    -M zena-css-si,cl0-firmware=scp.elf,cl1-firmware=zephyr.elf \
    -accel tcg -smp 5 -display none -monitor none \
    -serial file:cl0.log -serial stdio

CL0 ELF load segments must fit within its 8 MiB LLRAM at ``0x120000000``;
CL1 segments must fit within its 8 MiB LLRAM at ``0x140000000``. Entry points
are taken from the ELF headers and must lie within executable segments.
Overlapping segments and different virtual/physical load addresses are
rejected. The two SRAM banks at ``0x40000000`` and ``0x48000000`` are 8 MiB
each. RAM size is fixed at 32 MiB. ``-kernel``, ``-bios``, ``-dtb`` and
``-initrd`` are not supported by this machine.

The default ``boot-mode=scp-release`` starts CL0 at EL2 and holds all four
CL1 CPUs powered off. SCP writes ON (8) to the cluster PPU at ``0x28810000``
and the core PPUs at ``0x28840000 + n * 0x100000`` to release CL1 at its ELF
entry. ``boot-mode=direct`` starts all five CPUs for development. The loader
establishes the runtime configuration normally provided by earlier firmware;
it does not emulate authenticated boot or the original safety boot CRC chain.

Runtime devices
---------------

* One GIC-720AE backend, GICv3 single-security configuration, 992 INTIDs,
  with view 0/1/2 at ``0x30000000``/``0x30100000``/``0x30200000``.
  Redistributors have a 128 KiB stride, with no LPI or ITS support.
  CL0 accesses views 0/1; CL1 accesses view 2. View ownership filters SPI,
  redistributor and SGI access. IROUTER supports explicit affinity only.
  ``PWRR`` and ``VIEWR`` are restricted to management view 0; the runtime
  loader powers the redistributors on before entering the loaded firmware.
* MPIDRs are ``0`` for CL0 and ``0x10000 + n * 0x100`` for CL1.
* PL011 UARTs at ``0x2a400000`` (INTID 40) and ``0x2a410000`` (INTID 39),
  clocked at 24 MHz. The CL0 UART also has an SPP alias at ``0x170400000``.
* CPU architectural timers and the CL0 MMIO physical timer share the fixed
  100 MHz QEMU virtual-time counter. MMIO control is at ``0x2a6f0000``;
  frame 0 is at ``0x2a720000``, with SPP alias ``0x170720000`` and INTID 34.
* A restricted SI system-control block at ``0x2a6b0000`` provides identity,
  CL0 RVBAR, debug access control and its reset-cleared lock.
* GIC FMU at ``0x32020000``, with software fault injection propagated through
  System FMU4 (``0x2a550000``, nodes 204/203), System FMU0 (``0x2a510000``,
  nodes 6/7), and SI INTIDs 128/129. See ``zena-gic-fmu.rst`` for the
  supported record subset and remaining reference-platform differences.

System reset restores firmware contents and restarts the selected boot mode.
The five-CPU ``zena-css-si`` profile does not implement runtime core power-off,
retention, CL1-only restart, ATU, TCM, the complete safety-device tree,
AP/RSE protocols or
migration. Its standalone firmware ports exclude these dependencies.

CL1-only runtime (``zena-css-si-cl1``)
--------------------------------------

This machine instantiates only the four Cortex-R82AE CL1 CPUs. It omits CL0,
its LLRAM and UART, the SCP release path, and the AP/RSE domains. One ELF64
little-endian AArch64 image is required::

  qemu-system-aarch64 \
    -M zena-css-si-cl1,cl1-firmware=zephyr.elf \
    -accel tcg -smp 4 -display none -monitor none -serial stdio

``boot-mode=direct`` is the default and the only supported boot mode. All
four CPUs enter the ELF entry at EL2; the guest performs its EL1 transition
and secondary-CPU handshake. ``cl0-firmware`` and other CPU counts are
rejected. This profile does not instantiate an idle or powered-off CL0 CPU.

The CL1 ELF load constraints are unchanged: all load segments must fit in
the 8 MiB LLRAM at ``0x140000000``. The two 8 MiB SRAM banks remain at
``0x40000000`` and ``0x48000000``, giving 24 MiB of fixed shared RAM.
The first serial backend is the CL1 PL011 at ``0x2a410000``, INTID 39.
CL1 affinity values remain ``0x10000 + n * 0x100``. Only GIC view 2 is
mapped; its distributor is at ``0x30200000`` and its first visible
redistributor at ``0x30260000``, with a 128 KiB stride. The 100 MHz
architectural counter and MMIO timer remain available; INTID 34 belongs
to CL1 in this profile. CL0 SPP aliases, system-control and PPU blocks
are absent.

Selecting this machine also enables an experimental private TCM profile:

* Each CPU has separate 128 KiB ITCM and 128 KiB DTCM backing memories,
  at CPU-local addresses ``0x100000000`` and ``0x100100000`` respectively.
  These are not shared aliases of the same RAM. Their capacity is an
  experimental configuration, not a claim about an actual CL1 integration.
* ``IMP_ITCMREGIONR_EL1`` and ``IMP_DTCMREGIONR_EL1`` expose the fixed
  base and size. EL2 can write ENABLEEL2 and ENABLEEL10; EL1 can write
  ENABLEEL10 only, subject to ``ACTLR_EL2.REGIONS`` and ``HCR_EL2.TIDCP``.
  Both enable bits reset to zero in this integration. Disabled accesses
  abort, MPU permissions still apply, and instruction fetches from DTCM
  are rejected even when the corresponding MPU region permits execution.
* TCM accesses are Normal Non-cacheable and Non-shareable. The model does
  not implement TCM bank timing, ECC, ACELS external access, or lockstep
  TCM sharing. Cache identification reports 64 KiB L1I/L1D and 512 KiB L2;
  QEMU does not simulate their performance.

The TCM extension is confined to ``zena-css-si-cl1``. It does not change
the CPU or TCM configuration used by ``zena-css-si`` or ``zena-css-full``.
System reset is supported; runtime power management, ATU, authenticated
boot, safety qualification and migration remain unsupported.

NI-710AE access control
----------------------

CL0 and CL1 memory requests pass through the primary interconnect ASNI APUs at
configuration offsets ``0x5000`` and ``0x8000``. Local TCM remains local to the
CPU. The filter implements the active reference SCP default-entity policy:
Secure/Non-secure read/write permissions, enabled regions, foreground priority,
same-type overlap rejection, sticky APU enable and region locks. Register
changes and reset invalidate cached CPU mappings. Denied writes leave RAM
unchanged; denied reads return zero unless synchronous error reporting is set.

Full read/write permissions preserve direct RAM access. Partial permissions use
per-transaction dispatch, including instruction fetch through TCG's slow path.
This is functional access control, not interconnect timing. Privilege attributes
are preserved; APU permission fields do not encode a separate privilege bit.
Explicit entity-ID rules fail closed because board APUID values are unconfirmed.

The SI DMA-350 uses primary ASNI7 (APU ``0x20000``), and shared SRAM SH1/SH2
use primary AMNI14/15 (APUs ``0x2e000``/``0x30000``). These completer filters
also cover accesses through the full board's fabric exports. They dispatch
transactions through a bounded leaf to preserve the original SI address and
attributes without exporting a recursive ATU/IOMMU path.

The primary NI-local FMU at ``0x32000000`` exposes the 45 records observed in
FVP Cfg2. Actual ASNI/AMNI permission failures report mechanism 10 when both
``APU_CTLR.fmu_error_en`` and the endpoint's FMU detection gate are enabled.
Reporting preserves the software injection selector. Masks, overflow, W1C and
reset apply to both injected and actual faults. The SI profile classifies APU
faults as noncritical and retains the first syndrome after acknowledging V,
matching the installed FVP; existing AP/SMD profiles keep their status protocol.
Its CRI/ERI/FHI outputs are
not yet connected to System FMU inputs: those integration routes remain
unconfirmed. Secondary/MHU NI FMUs and RSE requester-side filtering remain
outside this implementation.

ROM-profile core power control
------------------------------

The full machine's RSE-ROM profile supports bounded SI core OFF/ON control.
``IMP_CPUPWRCTLR_EL1.PWRDN`` (bit 0, reset zero) followed by WFI makes a
Cortex-R82AE core ready for OFF. Ordinary WFI keeps DEVACTIVE asserted and
can wake through the GIC. Powerdown WFI masks interrupt wake until reset,
including an interrupt already pending when WFI executes. WFIRET and WFERET
control dynamic full retention; FPURET remains RAZ/WI. EL1 writes trap because
ACTLR_EL2.POWER is not implemented; EL2 controls this register directly, and
HCR_EL2.TIDCP gates EL1 reads.

An OFF request waits for the core's powerdown WFI; it does not stop a busy
core. CPU-thread work resets/stops the CPU before reporting PWSR OFF.
ON resets the CPU after the parent cluster is ON. CPUHALT can still hold
the first fetch while PWSR reports ON; clearing CPUHALT releases RVBAR.
The execution engine uses its internal OFF state for this first-fetch hold,
separately from the powered PPU status. Later CPUHALT assertions do not halt
a running CPU, and repeated clears do not reset it.
Queued transitions are generation-checked so a later policy or system reset
cannot execute a stale start/stop. Reversing a pending OFF with ON resets the
powerdown-WFI core rather than leaving it asleep. PPU LOCK requires UNLK,
and each PPU write requires the cluster safety key in the ROM profile.

A cluster cannot enter OFF while a child is powered or has pending power work.
Local core and cluster transitions preserve shared RAM and other domains.
The existing standalone development profiles retain their ON-only policy.
PPU status remains polled: reference SCP SI1 PPU configuration uses
``FWK_INTERRUPT_NONE`` and no CPU interrupt destination was inferred.

``tests/qtest/zena-si-power.py`` runs actual CL0 controller and CL1 victim
EL2 code in the full board. It checks busy/ordinary-WFI/PWRDN distinctions,
GIC wake masking, reset reentry, sibling progress, key/LOCK, core-before-parent
ordering, and back-to-back OFF/ON. Bootstrap memory writes are debug loaders;
the tested policies and observations execute in the guest. This is not the
reference firmware or FVP power test.

Dynamic power and core full retention
-------------------------------------

With a dynamic OFF policy, the SI GIC's per-redistributor ``wake-request``
output drives the corresponding core's DEVACTIVE. A level wake is retained
through an in-progress OFF and brings the core back through cold reset.
Static OFF and LOCKED OFF suppress this wake; UNLK reevaluates an already
asserted request. A dynamic parent powers ON before a child and OFF after
the last child finishes OFF. Powered children, including FULL_RET and
CPUHALT-held cores, prevent parent removal. Existing AP wake behavior is
unchanged.

Dynamic core FULL_RET (policy ``0x105``) supports WFI and WFE. WFIRET[6:4]
and WFERET[9:7] select delays of 2, 8, 32, 64, 128, 256 or 512 architectural
counter ticks; zero disables that entry path. The full board uses the shared
counter source, including its stopped state, rather than writable CNTFRQ.
An OFF core first powers ON to satisfy this minimum policy. Retention leaves
CPU context intact, with PWSR reporting 5 and DISR reporting bit 5. Interrupts,
events and GIC WakeRequest return it to ON without CPU reset. Idle exit,
policy change and reset cancel the pending entry timer. Only dynamic
FULL_RET is advertised by IDR0; static FULL_RET is rejected.

The actual guest also checks PPI/SPI wake, simultaneous core wake, repeated
cluster OFF/ON, wake before powerdown WFI, a held wake through UNLK, and
policy rewriting while context resume is queued. Retention checks cover
GPR/FP/system-register preservation, WFI/WFE resume, the longest entry delay,
disabled entry, policy changes while retained, and cancellation while the
shared counter is stopped. The runner's debug writes stop/restart that counter;
retention programming and context checks execute in the guest.

Static FULL_RET, FUNC_RET, cluster MEM_RET, SYSTOP retention, coherent snoop
and debug-triggered transient power-up, physical cache flushing and power
timing remain outside this subset. Retained QEMU RAM is not proof of physical
cache retention. Migration remains unsupported for this machine.
