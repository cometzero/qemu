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
