Zena CSS standalone Safety Island (``zena-css-si``)
===================================================

This local development machine runs SCP-firmware on CL0 and four-core Zephyr
on CL1 in one AArch64 TCG process. CL1 follows the reference FVP Cfg2 extension.
The machine has five Cortex-R82AE execution CPUs; lockstep checker cores are
not separate execution CPUs. It does not instantiate the AP or RSE domain.

The CPU profile implements AArch64-only Secure EL2/EL1/EL0, 40-bit physical
addresses, and 32 PMSAv8-64 regions at each of EL1 and EL2. Optional EL1 VMSA,
TCM, PMU and RAS are not part of this profile. This is functional emulation,
not a lockstep, timing, cache coherence or functional safety model.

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

* One GIC-720AE backend, GICv3 single-security configuration, 512 INTIDs,
  with view 0/1/2 at ``0x30000000``/``0x30100000``/``0x30200000``.
  Redistributors have a 128 KiB stride, with no LPI or ITS support.
  CL0 accesses views 0/1; CL1 accesses view 2. View ownership filters SPI,
  redistributor and SGI access. IROUTER supports explicit affinity only.
* MPIDRs are ``0`` for CL0 and ``0x10000 + n * 0x100`` for CL1.
* PL011 UARTs at ``0x2a400000`` (INTID 40) and ``0x2a410000`` (INTID 39),
  clocked at 24 MHz. The CL0 UART also has an SPP alias at ``0x170400000``.
* CPU architectural timers and the CL0 MMIO physical timer share the fixed
  100 MHz QEMU virtual-time counter. MMIO control is at ``0x2a6f0000``;
  frame 0 is at ``0x2a720000``, with SPP alias ``0x170720000`` and INTID 34.
* A restricted SI system-control block at ``0x2a6b0000`` provides identity,
  CL0 RVBAR, debug access control and its reset-cleared lock.

System reset restores firmware contents and restarts the selected boot mode.
Runtime core power-off, retention, CL1-only restart, ATU, TCM, safety devices,
AP/RSE protocols and migration are not implemented. The supplied standalone
firmware ports explicitly exclude dependencies on these facilities.
