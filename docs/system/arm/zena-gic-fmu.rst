Zena CSS GIC and fault reporting profile
========================================

This is a local TCG functional development model. The reference contracts are
the Zena CSS Developer Guide section 9.5.1,
`Arm GIC-720AE TRM 102666/0201
<https://documentation-service.arm.com/static/681dc5f30aae2a5d8f0441dc>`_,
and the reference SCP ``product/automotive-rd/rdaspen/si0_ramfw/config_fmu.c``
and ``config_gicx00_multiview.c``. The workspace copies are under
``doc/arm_zena_css_dev_guide``, ``doc/gic-720ae``, and
``/srv/arm/arm-auto-solutions`` respectively.

Existing capabilities and changes
---------------------------------

AP uses the GIC-720AE profile with GICv4.1, an ITS and four views at
``0x20000000 + view * 0x800000``. View 0 is Secure management; the direct
Linux loader assigns all CPUs and SPIs to view 1 at ``0x20800000`` and
enables its master group mask. This preserves the Linux boot interface.
SI has three views at ``0x30000000 + view * 0x100000``. The observed FVP
Cfg2 does not map a fourth SI view. Both GICs now implement 960 SPIs, matching
the live FVP's ``GICD_TYPER.ITLinesNumber = 30``.

The AP frontend banks group enables, filters SPI register accesses by
ownership, filters redistributor windows by CPU assignment and checks SPI/SGI
delivery targets. Disabled SPIs can be reassigned with ``GICD_IVIEWR``.
Views 2 and 3 have no physical/virtual LPI registers or ITS control interface;
ITS collection/vPE mapping and move commands reject their redistributors.
The ITS translation doorbell remains available in every view. CPU interface
and interrupt state remain in the native GIC backend.

The SI frontend now retains the backend configuration fields when reporting
``GICD_CFGID.VIEW``, treats ``GICD_IVIEWR0/1`` as unimplemented (SGIs/PPIs
have no SPI ownership fields), and restricts ``GICR_PWRR`` and
``GICR_VIEWR`` to management view 0. The runtime loader powers the implemented
redistributors on during reset because operating-system views cannot perform
that management step. Hardware reset defaults before the firmware boot chain
are outside this runtime-loader profile.

SI fault reporting path
-----------------------

``zena-css-si`` and the SI domain of ``zena-css-full`` now instantiate:

.. list-table:: Implemented fault path
   :header-rows: 1

   * - Device
     - Local SI address
     - Implemented source records
     - Output
   * - GIC-720AE FMU
     - ``0x32020000``
     - GICD, Wake Request, SPI Collator, two GCIs, FMU; ITS absent
     - FMU4 critical node 204 / noncritical node 203
   * - SI System FMU1..4
     - ``0x2a520000`` .. ``0x2a550000``
     - Nodes 0..255 and internal node 383 in each FMU
     - FMU0 CR/NC pairs 0/1, 2/3, 4/5, 6/7 respectively
   * - SI System FMU0
     - ``0x2a510000``
     - Nodes 0..7 and internal node 383
     - SI INTID 128 / 129

The GIC FMU reuses the existing software-injection and error-record device.
Its absent ITS records are RAZ/WI. System FMUs implement their Cfg2 source
records and internal-error record, feature/control/status registers,
``ERRIMPDEF``, secure one-write ``SYS_KEY`` unlock, group status registers,
injection and clear pulses, noncritical event count and threshold escalation,
and critical/noncritical interrupts. Unsupported source records are RAZ/WI.
Every present record has a named GPIO input and supports register injection;
only the GIC leaf and four System FMU parent links currently have modeled
hardware producers. This does not imply that all 1024 peripheral fault
sources or their protection mechanisms have been implemented.
An injected error clear cannot acknowledge an asserted upstream source;
software must clear the leaf first and then acknowledge its ancestors.
The count saturates at 255. Escalation uses the guide's THR field rule:
``COUNT >= THRESHOLD`` before the new event. The contradictory inequality in
the guide's UE field prose is not used.

The CL1-only machine omits the CL0-owned FMU tree. No AP FMU address or direct
leaf-to-SPI shortcut is invented. The FMU path is not advertised as a Linux
driver interface: the Secure SI firmware owns these registers.

Live FVP comparison
-------------------

The isolated local ``FVP_Zena_CSS_Cfg2`` was executed with its Iris endpoint
halted. Secure, side-effecting 32-bit transactions read every System FMU
feature/control record and exercised error injection through FMU4 to FMU0.
The evidence is under workspace ``build/zena/fvp-comparison-20261025/gic``:
``fvp-fmu-ctl.json``, ``fvp-fmu-injection.json`` and ``fvp-multiview.json``.
The probe scripts beside these artifacts reproduce the accesses; their
backend is ``tests/qtest/zena-fvp-probe.py``. The separate reference firmware
boot uses a fresh FVP process, not the modified probe instance.

The observed FVP Cfg2 has a feature-register discrepancy: FMU4 record 203
returns FR ``0x800002``, but CTLR ``0x2019`` and injected STATUS
``0x60001001`` identify a noncritical record; record 204 returns FR
``0x800282``, CTLR ``0x2001`` and STATUS ``0x40081001`` for a critical record.
FMU0 propagates these to records 7 and 6 respectively. The FR FI/UE fields
therefore disagree with Developer Guide table 9-880 and the FVP's own control
behavior. QEMU retains the TRM-consistent FR values, while source types,
control resets and propagation match the observed functional behavior.
This difference is intentional and is not a bit-for-bit register parity claim.

The AP FVP probe assigns CPU1 and SPI40 to view 2, verifies ownership-filtered
enable/pending state, banked enables, cross-view clear rejection and absent
view-2 LPI/ITS control. Reset ownership differs: FVP starts in management
view 0, while the QEMU runtime loader preassigns view 1. Qtest management
transactions use debugger attributes and are translated to Secure accesses;
the comparison does not qualify actual Non-secure guest transactions.

``comparison.json`` records the paired observations: all exercised AP view
operations match; all 120 compared FMU control/status/implementation-defined
values match, with the 40 feature-register observations differing as above.

Verification and remaining differences
--------------------------------------

The ``zena-css-si-test`` qtests cover management-register visibility,
SPI ownership changes, simultaneous critical/noncritical GIC injections,
leaf-to-root record propagation, GIC pending bits, acknowledgement ordering,
threshold escalation, count saturation, detection gating, key errors,
all configured record windows and all four parent branches. AP qtests cover
view filtering, reassignment constraints, high SPI 990 and reset.
An ITS command-queue test rejects a MAPC target in view 2 and verifies a valid
view-1 table entry. The SI DMA test copies between addresses above 4 GiB and
checks INTID 138 assertion and acknowledgement through the SI GIC.
These are MMIO and interrupt-input observations; they do not prove a
reference SCP handler executed or that a physical protection mechanism fired.
qtest uses unspecified debugger transaction attributes, so these tests do not
qualify the Secure/Non-secure transaction checks against guest execution.

``GICD_CTLR.DS`` is read-only in GIC-720AE: each view samples its own
``gicd_ctlr_ds`` reset tie-off (TRM sections 4.5 and 5.2.1). The current
Zena profile uses DS=0 for every view. Software DS transitions are not a
missing feature. Mixed single/two-security-state reset configurations remain
unsupported and need a matching board configuration and CPU-interface model.

The AP frontend restricts ``GICD_TYPER2`` to views 0/1 and ``GICD_SAC`` to
management view 0, as specified by TRM table 5-3. The focused
``tests/qtest/zena-gic-multiview.py`` experiment executes real Secure EL3
and Non-secure EL1 loads/stores, checks these register visibility rules,
the read-only DS strap, view-banked enables, Non-secure enable aliases and
preservation of Secure group controls. It uses the existing PPU test harness
to release a small AP guest; qtest does not perform the GIC accesses under
test. This is separate from firmware boot and FVP access observations.

Remaining differences include mixed per-view security reset configurations,
full view-banked implementation-defined GIC registers, per-view error-record
and diagnostic RAM behavior, 1-of-N routing, NI-710AE/MHU/CMN/MMU fault inputs,
the SSU/ESM path, corrected-error sources, APB wire parity and physical
lockstep/ECC fault detection. The GIC FMU diagnostic pages and timed
AXI5-Stream command/timeout behavior remain unimplemented. Migration remains
unsupported for the Zena machines and System FMU device.

AP redistributor assignment is accepted while the master enables are clear
to support the runtime-loader experiments. The TRM requires assignment after
reset and treats later reassignment as unpredictable. Neither this convenience
nor observed register behavior establishes physical isolation, ECC coverage,
timing fidelity or safety qualification. The AP FMU remains unmapped: the
guide supplies an AP FMU region and an SMD NI ``FMU_GIC`` window, but an
unambiguous CPU-visible GIC leaf base and parent wiring were not established
from the checked Cfg2 firmware and live probes.
