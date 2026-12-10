Zena CSS integrated development machine (``zena-css-full``)
===========================================================

This local TCG machine combines AP Cortex-A720AE CPUs, five Safety Island
Cortex-R82AE CPUs and one RSE Cortex-M55 in one AArch64 QEMU process.
The currently implemented ``integrated-runtime`` profile loads independent
development firmware images. The experimental ``rse-rom`` profile starts
the RSE at its ROM vector and has booted the deployed reference firmware
through Linux's multi-user target.

Topology and boot
-----------------

``-smp`` counts all execution CPUs: use 10 for AP4 or 22 for AP16 (default).
Each AP cluster contains four CPUs. Global CPU indices are AP first, then
SI CL0, SI CL1's four cores, and RSE last. Hardware affinities remain local
to their domains and may overlap. Symmetric topology parameters, CPU and
RAM hotplug, KVM and migration are unsupported.

The AP keeps the system memory and DMA address space. SI and RSE have
private address spaces. AP direct Linux boot, GIC initialization and PSCI
target lookup are restricted to AP CPUs/devices. SI keeps its own GIC and
RSE its own NVIC. The UART order is AP, SI CL0, SI CL1, RSE, followed by the AP secure
UART in the ROM profile.

Example (all paths refer to separately built development images)::

  qemu-system-aarch64 \
    -M zena-css-full,boot-mode=integrated-runtime,scp-firmware=scp.elf,zephyr-firmware=zephyr.elf,rse-firmware=tfm_s.elf,rse-ns-firmware=tfm_ns.elf \
    -accel tcg -smp 22 -m 2G -display none -monitor none \
    -kernel Image -initrd rootfs.cpio.gz \
    -append 'console=ttyAMA0 earlycon=pl011,0x1a400000 rdinit=/bin/sh' \
    -serial stdio -serial file:cl0.log -serial file:cl1.log -serial file:rse.log

The supplied TF-M test application also requires semihosting with its
``--hold`` argument to remain alive after completing its self-tests. Firmware
is loaded into the owning domain; the RSE nonsecure ELF does not change the
secure reset PC or stack. CL0 SCP releases CL1 through its local PPUs.
RSE ``SYSRESETREQ`` resets only the RSE CPU, its runtime peripherals and
its ATU, while preserving RSE RAM and AP/SI execution. This development
reset contract does not establish physical warm-reset retention behavior.

The shared RSE domain includes SYSCTRL/CPU security locks, LCM/OTP, KMU,
SAM, CryptoCell and Integrity Checker register models described in
:doc:`zena-css-rse`. They use the RSE private address space. Their presence does
not by itself complete the reference boot chain. The ROM profile adds
RSE/SCP links, firmware-controlled SI/AP release, RSE flash and host-UART
exports as described below.

Optional AP UFS data controller
-------------------------------

Both boot profiles accept ``-M zena-css-full,ap-ufs=on``. The default is
``off``. Attach a writable raw data image as LU0 with the following options::

  -drive if=none,id=ufsdata,format=raw,file=ufs-data.raw \
  -device ufs-lu,bus=ufs0,lun=0,drive=ufsdata

The AP decodes an 8 KiB UFSHCI aperture at ``0x09000000`` and receives
level-high SPI 284 (INTID 316). These are development model assignments.
The controller defaults to legacy transfer lists. Select MCQ with
``-global sysbus-ufs.mcq=on``. Both use coherent AP system memory and
the shared SPI. Select UFSHCI and device version 4.0 with
``-global sysbus-ufs.spec-version=0x400``. The default is 4.1.
Both versions default to UniPro 2.0 and M-PHY 5.0.
Its single modeled lane negotiates up to HS-G5. The UniPro 1.8 / HS-G4
profile is available with ``-global sysbus-ufs.unipro-version=0x180``.
For LU provisioning, Boot A/B and optional RPMB media see
:doc:`../devices/ufs`.

Direct boot advertises ``qemu,ufs-hci`` in the AP device tree. ROM deployments
need a matching authenticated ``HW_CONFIG`` and an SCP image assigning INTID
316 to AP GIC View 1.

In the UFS-enabled ROM profile SCP drives the host's active-high reset
through a model-specific 32-bit word in its secure SMD expansion window.
SCP accesses ``0xd001ff00`` (fabric ``0x20000d801ff00``). Writing 1
stops host DMA and holds the controller in reset. A read returns 1 when
that action has completed. SCP holds the line from the last AP core's
power-off acknowledgement through the RSE image reload and writes 0 before
releasing the primary AP. Individual core power transitions and local RSE
resets preserve the line. System reset releases it.

Development communication
-------------------------

Two MHUv3 doorbell links connect AP and SI CL0. Sender and receiver frames
share channel state, with receiver masking, write-one clear and sender
acknowledgement interrupts. Doorbells are advertised by default; optional
32-bit fast channels can be enabled with
``-global arm-mhuv3.num-fast-channels=32``. See :doc:`zena-mhu320` for the
implemented contract. FIFO, MHU DMA, TZE and RAS are not implemented.

======================= ========== ========== ================
Link                    AP frame   SI frame   Interrupts
======================= ========== ========== ================
AP sender / SI receiver 0x40020000 0x38040000 AP SPI112 / SI97
SI sender / AP receiver 0x40050000 0x38000000 AP SPI113 / SI96
======================= ========== ========== ================

AP ``0x180000`` aliases the first 4 KiB of SI SRAM at ``0x40000000``.
These development apertures are statically mapped; they do not implement
the reference AP ATU/APU programming sequence. A test firmware protocol
uses actual SCP interrupts and framework events to validate shared payloads;
it is not an SCMI service implementation.

The RSE ATU at ``0x50150000`` implements 32 regions of 8 KiB granularity.
Logical windows are ``0x12000000`` (16 MiB code), ``0x60000000`` and
``0x70000000`` (256 MiB data each). A bounded 52-bit development fabric
exports AP DRAM, SI LLRAM/SRAM and CL0 UART. Live mapping changes invalidate
IOMMU translations; output security and privilege attributes select distinct
downstream views. The export allowlist is not an NI-710AE APU model. Root/
Realm output and overlapping regions are rejected in this profile.

Limitations
-----------

In the integrated-runtime profile AP starts directly in Linux; RSE and CL0
are independently host-loaded.
This profile does not establish RSE-controlled SCP/AP release, TF-A/OP-TEE/
Trusted Services/U-Boot boot, provisioning, verified image loading or
firmware-controlled AP power management. Physical lockstep, CHI coherence
and timing or functional safety certification are outside this functional
development model. See the standalone machine documentation for the CPU
and peripheral limitations inherited by each domain.

Experimental ROM entry
----------------------

``boot-mode=rse-rom`` accepts ``-bios`` as the raw RSE ROM, ``rse-flash``
as its flash image, optional ``rse-otp`` as initial OTP, and optional
``rse-provisioning`` as the provisioning message loaded at ``0x31060000``.
ROM and provisioning loads use the private RSE address space. The RSE UART
is serial index 3. The legacy reference SCP requires AP16 (22 total CPUs).
Its deployed HW_CONFIG describes only the four AP CPUs in cluster 0; the
captured FVP Linux boot likewise activates four AP CPUs. Modeled CPU count
and firmware-enabled CPU count must therefore be reported separately. Each AP
redistributor is a separate 256 KiB discovery region in OS views, matching
the reference HW_CONFIG; the management view retains a contiguous list.
AP and SI CPUs start powered off, and host-loaded AP,
SCP, Zephyr and TF-M runtime images are rejected in this profile.

For example::

  qemu-system-aarch64 -M zena-css-full,boot-mode=rse-rom,ap-flash=ap-flash-image.img,rse-flash=rse-flash-image.img,rse-provisioning=combined_provisioning_message.bin \
    -smp 22 -bios rse-rom-image.img -display none -monitor none \
    -serial null -serial null -serial null -serial stdio

For Arm Automotive Solutions v2.3 cfg2, enable the machine property
``cfg2-v2-3=on`` with ``boot-mode=rse-rom``. Use ``-smp 10`` for the
four-AP image and ``-smp 22`` for the sixteen-AP image. The board enables
RSE DMA-350 ROM boot, the FVP Secure unprivileged boot-control accesses and
four SAM event counters. It maps a 2 GiB low DRAM bank at ``0x80000000``
and a 22 GiB high bank at ``0x880000000``. The machine's ``-m 2G`` setting
sizes the low bank.

The signed device tree describes one SMMU TCU performance monitor counter
group and five TBU groups. QEMU maps all six register pairs, implements the
32 writable 32-bit counter registers per group, and combines their overflow
signals on SPI 64. The TCU counts translations, TLB and configuration-cache
misses, configuration structure accesses and translation table accesses.
PCI traffic also feeds the TBU0 transaction and TLB miss counters. The other
four TBUs have no connected requester. The CMN DTC cycle counter advances
at 1 GHz of virtual time while enabled and signals overflow on SPI 17.
These counters describe emulator activity. PMCG counter capture and MSI
delivery and CMN interconnect/cache event counting are unimplemented.

Cfg2 exposes physical MPAM PARTIDs 0--63 and PMGs 0--1 on each AP, including
EL3 and EL2 access traps. One MSC per DSU accepts 8-bit cache portion masks.
The eight CMN SLC MSCs accept 16-bit portion masks and 7-bit capacity settings.
The SMMU TCU and five TBU MSCs accept 8-bit capacity settings for PARTIDs
0--511. Programming state is independent per MSC and PARTID. SLC and SMMU
occupancy monitors keep their filter and enable state and return zero usage,
as in the reference FVP demo. The model does not enforce cache allocation,
tag memory traffic or implement optional guest virtual PARTID remapping.

In a Cfg2 Xen control domain, ``xl psr-hwinfo --cmt`` lists the supported
monitors. Use ``xl psr-cat-show -t N`` to read domain settings for the SLC
(``0``), DSU L3 (``1``), SMMU TCU (``2``) or SMMU TBUs (``3``).

The v2.3 SCP firmware can inject GIC-720AE SGI, SPI, target SPI and RD0
PPI RAM errors in both domains, plus AP ITS cache errors. AP GICT reports
to SI INTIDs 348/349. SI GICT reports through System FMU4. CMN HN-S and
HN-I expose Secure and Non-secure error records and signal FMU1. The R82AE
external core and cluster records signal FMU3. Acknowledging a System FMU
input clears its summary while preserving its syndrome for SCP. SCP can
publish GIC and Non-secure CMN reports to Linux and write R82AE processor
records to shared SRAM. These are software-injected faults. Simultaneous
SI GIC fault and error interrupts can produce a second SCP notification
after the first handler clears the record.

From the contribution workspace, point the launcher at the Yocto image
deployment. It reads ``PC_CPUS_COUNT`` from the ``aas-image`` or BSP
``core-image-minimal`` test data. It attaches the OS disk and, when listed,
the capsule disk from the matching FVP configuration in snapshot mode.
The launcher uses single-thread TCG with fixed icount for the stock
images. Their RSE BL2 waits for SCMI using instruction-counted polling loops.
With multi-thread TCG the first request can precede SCP mailbox setup.
Start a stock image with the following command::

  ZENA_DEPLOY_DIR=/path/to/build/tmp/deploy/images/fvp-rd-aspen \
    ./scripts/zena/run_zena_full.sh

The ROM profile exports the SI SYSTOP PPU at host address
``0x400002a600000``, SCR at ``0x400002a6b0000``, and the CL0/CL1 cluster
safety and PPU register pages through the RSE fabric. SYSTOP PWPR/PWSR
support OFF (0), FULL_RET (5), and ON (8) before any SI CPU is released;
power removal from a running CPU is rejected. These transitions complete
synchronously. CL0/CL1 cluster/core PPU writes require the corresponding
CLUSTERSAFETY write key (``0xba`` at offset ``0x60``) in this profile.
A key is consumed by the next PPU write; writes without a key are ignored.
Cluster/core PPUs implement static OFF/ON, dynamic minimum-OFF retaining an
active core ON, cluster operating modes, lock/unlock status, event masks and
W1C status. DEVACTIVE follows modeled power state; WFI-driven transitions,
retention and removal of power from a running SI core are unsupported. PPU
interrupt output routing remains unconnected. The development runtime keeps
its existing PPU programming contract. Other Utility Bus registers and their
write-key invalidation behavior are not implemented.

SI SCR MEMPROTCTLR at offset ``0x500`` implements the Cfg2 reset and writable
mask ``0x133``. This uses the guide's reset value and the reference TF-M
driver's LM0/LM1/SH1/SH2 definitions (the guide's field table lists only
LM0/SH1/ROM). BL2 can disable LM0/SH1 protection, initialize RAM and restore
the control value. RAM is error-free in this functional profile; ECC error
injection, detection and reporting are not implemented. These control bits
do not grant memory access or change the fabric security allowlist.

The SMD SYSTOP PIK at host address ``0x20000d0200000`` implements SISYSCLK
force bit 27: status at ``0xa00``, write-one set at ``0xa04`` and write-one
clear at ``0xa08``. The write-only aliases read as zero. Other clock controls
are rejected. The model uses fixed clocks and does not simulate dynamic
gating latency. Full system reset clears the force bit; local RSE reset
preserves the SMD state.

The adjacent SMD SYSTOP PPU page at host ``0x20000d0201000`` provides a
bounded ON-only boot subset: PWPR/PWSR report ON (8), IMR stores bits 5:0
(reset ``0x3a``), ISR is empty with W1C writes, and IESR accepts zero to
keep input edges masked. Only a static ON policy is accepted; power-off,
retention, dynamic policies and edge enabling return a transaction error.
No transition or interrupt is generated by this subset. Register offsets
and masks follow `PPU architecture v1.1, DEN0051E
<https://documentation-service.arm.com/static/5f873177f86e16515cdb6d99>`_.

The PPU permits both privileged and unprivileged Secure accesses: reference
TF-M programs SI ATU output attributes to ``0xaaaa`` (including AxPROT[0]=0).
Non-secure accesses are rejected. Clock-force registers retain their
privileged-only restriction. This explicit boot export does not model the
NI-710AE APU's requester allowlist or its firmware reconfiguration. Local
RSE reset preserves IMR; full system reset restores the PPU boot state.

The SI PCMA ATU configuration at ``0x31000000`` is exported to RSE at
``0x4000031000000``. It reuses the RSE ATU register and translation engine:
32 regions, 8 KiB pages, 32-bit input and 52-bit output. SI accesses at
``0x80000000..0xffffffff`` use these translations. Disabled, overlapping or
invalid-attribute mappings fail closed; live changes invalidate translations.
The AP CMN configuration at host ``0x100000000`` is an additional secure
fabric target. Other unexported targets still fault even if BL2 programs
their mappings. SI PCPA and SI ATU error interrupt routing are not modeled;
PCMA mismatch status/address and W1C are available. Local RSE reset preserves
SI ATU state, while full system reset disables its regions.

SI CL0 release now requires SYSTOP, cluster and core PPUs ON and CPUHALT
deasserted. SCR CPUHALT uses bit 0 for CL0 and bits 8..11 for Cfg2 CL1, as in
the reference TF-M driver. Reasserting CPUHALT does not stop a running core.
The default CL0 reset vector is ``0x120000000``. The existing development
runtime's release policy is unchanged.

CL0 has 32 KiB ITCM at private ``0x100000000`` and 32 KiB DTCM at
``0x100100000`` in the ROM profile, with global aliases at ``0x110000000``
and ``0x110100000``. SCR CL0_C0_CONFIG_0/1 report the actual base pins and
CFGITCMEN (``0x01000001``/``0x01001000``). The region registers report size
encoding 6; ITCM resets enabled at EL2, while DTCM resets disabled. The
existing TCM permission and DTCM execute-never checks apply. These static
configuration fields are read-only in this model. Standalone CL1 retains
its existing 128 KiB profile and reset behavior.

Two ROM-profile MHUv3 links connect RSE and CL0 using the existing doorbell
transport, with eight 32-bit doorbell channels per direction:

==================  ===============  ==========  =====================
Direction           RSE host frame   SI frame    Interrupts
==================  ===============  ==========  =====================
RSE sender / SI RX  0x400003c000000  0x38140000  RSE138 ACK / SI105 RX
SI sender / RSE RX  0x400003c020000  0x38100000  SI104 ACK / RSE139 RX
==================  ===============  ==========  =====================

Each implemented frame is 64 KiB within its 128 KiB hardware slot. RSE
accesses the secure fabric exports through its ATU; shared SRAM at host
``0x4000040000000`` is the payload storage. Receive masking, W1C, ACK and
interrupts are real device state. OP_REQ controls the local operational
request and is not a remote firmware-ready handshake. No synthetic SCMI
response is generated.
Full system reset clears both links. These shared links are not reset by
RSE-local SYSRESETREQ; this does not establish hardware warm-reset behavior.
Per-channel TrustZone and MHU safety extensions remain unsupported.

The ROM profile also includes the FVP system-control expansion at host
``0x20000d8000000``: PLL period/lock registers and RoS clock controls used
by SCP. SI ATU translates ``0xd0000004`` to ``0x20000d8000004``; the earlier
interpretation as host ``0x20000d0000004`` was incorrect. PLL acknowledgement
is immediate; clock rates are not changed by these programming registers.

SI NI-710AE primary, secondary and MHU discovery records match the captured
FVP Cfg2 topology. ASNI/AMNI APUs enforce Secure and Non-secure read/write
permissions on SI core, DMA and shared SRAM traffic. Enabled permission faults
are reported to the primary NI-local FMU. See :doc:`zena-css-si` for the
modeled endpoints and entity-ID handling.

With ``cfg2-v2-3=on``, the RSE also discovers the SMD, system-control,
peripheral and DSU NIs. The system-control GIC and peripheral ASNI windows
check the direct AP requester. Transactions from the RSE, SI PCMA, AP and
SMD expansion ATUs carry fixed requester IDs (62, 32, 0 and 16) and the
programmed output security attribute. Their mapped SMD AP expansion, SRAM
and SMB expansion windows enforce the SMD policy before downstream checks.
DSU NIs provide discovery. The exported windows and requester IDs define
the modeled topology.

The ROM profile connects SBSA generic watchdogs with Non-secure control at
``0x1a420000`` and refresh at ``0x1a430000``, and Secure control at
``0x1a460000`` and refresh at ``0x1a470000``. Non-secure accesses to the
Secure watchdog are RAZ/WI, matching the installed FVP. Both watchdogs use
the shared SMD counter: counter stop/restart, value changes and increment
changes reschedule their deadlines, and WCV stores counter ticks. The fixed
125 MHz reference clock is independent of CPU PLL programming.

Non-secure WS0/WS1 connect to AP SPI50/51 and SI INTID320/321. Secure WS0
connects to AP SPI47, and Secure WS0/WS1 connect to SI INTID322/323. WS1
does not directly invoke QEMU's global watchdog reset action; firmware owns
the response to these interrupts. Refresh, control disable and system reset
clear both stages. Native qtests cover counter gating, increment8, refresh,
WS0/WS1 status and AP interrupt routing; a real EL3-to-Non-secure-EL1 guest
checks Secure RAZ/WI and Non-secure programming. These are functional device
checks, not watchdog-driven firmware recovery or silicon timing proof.

The A720AE CPU implements TRFCR_EL1/EL2 filter programming state, including
VHE aliases and architectural access traps. IMP_CPUECTLR_EL1 retains its
TRM reset value, masks reserved fields and caps L2 way partitions at eight;
IMP_CPUPWRCTLR_EL1 retains retention controls and CORE_PWRDN_EN, with ACTLR
write-enable gates. These controls do not generate ETE trace packets or
model cache allocation and retention timing. Writing CORE_PWRDN_EN alone
does not switch off a CPU.

The SMD system counter at host ``0x20000d0100000`` has control and read
frames. The model uses a 125 MHz reference clock and shares its counter
with AP/SI CPU generic timers and the AP memory-mapped timer frames. Like
the observed reference FVP boot, 64-bit stores to the 32-bit CNTENCR/CNTINCR
extensions are ignored, so SCP's initialization leaves the counter advancing
at 125 MHz. A supported 32-bit CNTINCR write changes the increment; CNTFID0
is frequency metadata and does not change the reference clock. These are
functional counter semantics, not CPU throughput or cycle-accurate timing.
The adjacent synchronization frame provides disabled, single-chip state and
FVP identification; cross-chip synchronization is unsupported.
Five SMCF MGIs support manual/periodic sampling, DMA through the AP/SMD ATUs,
interrupts and W1C. Cfg2 v2.3 supplies twelve 8-bit test values per sample.
The reference SCP firmware computes the telemetry maximum and average and
publishes them to Linux. Explicit valid monitor inputs override the test
source. Other profiles require explicit inputs. Physical sensor response and
CPU AMU sampling are outside the model.

AP Cluster Utility Bus controls provide keyed PPU ON/OFF, reset-vector
programming, firmware-owned CPU release and SI interrupts 260..279. Dynamic
minimum-OFF policy retains an active CPU ON. A static OFF request remains
pending until the A720AE core executes WFI with CORE_PWRDN_EN set; the same
handshake permits a dynamic minimum-OFF transition. This lets firmware finish
its PSCI bookkeeping before power removal. Merely setting CORE_PWRDN_EN or
executing WFE does not acknowledge powerdown. Completion updates PWSR,
DEVACTIVE and PPU events, then schedules CPU reset/power-off. Readiness is
valid only while the CPU remains halted in WFI. Full reset cancels pending
requests. GIC-720AE has a separate per-core WakeRequest output: an eligible
targeted interrupt while GICR_WAKER.ProcessorSleep is set latches the request
independently of ICC enables and priority masking. It remains asserted after
the interrupt is cleared, until software clears ProcessorSleep or the GIC
is reset. CPU-only reset does not clear this request.

A dynamic OFF core restarts at RVBAR when its parent cluster is ON and a
wake request is held. Requests arriving during the sleep handshake are
evaluated after powerdown completes. Static OFF and LOCKED OFF do not wake
automatically; UNLK re-evaluates a held request without immediately relocking
an idle OFF core. A later static OFF also cancels an ON operation that is
queued but has not run on the CPU yet. DEVACTIVE edge events follow the
modeled activity input. ``-trace enable=zena_ap_ppu*,file=ppu.trace`` records
policy writes, WakeRequest, WFI and queued CPU work for ordering diagnostics.
With dynamic minimum-OFF on the cluster PPU, the parent powers down after
the last actual CPU OFF completes, provided no eligible core demand or
captured IMP_CLUSTERPWRDN PWRDN/MEMRET advice inhibits it. An eligible core
wake powers the dynamic parent ON before starting the core. Parent and core
static-OFF and LOCK/UNLK controls remain independent. A core ON request may
be programmed before its parent; the transition waits for parent power.
Ordinary WFI without CORE_PWRDN_EN cannot power down the core or its cluster.
PWRDN advice is captured at powerdown and cleared at core restart or full
reset. MEMRET conservatively keeps the parent ON; retention, slice state,
CHI drain, 1-of-N wake and hardware timing are unsupported. The reference
SCP configuration uses explicit static parent power policies, so stock
firmware boot does not exercise the automatic parent path.
The host-driven ``tests/qtest/zena-ap-ppu-wake.py`` exercises real TCG WFI
with a targeted Group0 SPI; it is not a physical power or latency test.
The existing
DSU-120AE cluster-control and shared RAS register banks are exposed at CUB
offsets ``0x01000000`` and ``0x01020000``; their Non-secure views are RAZ/WI.
The reserved aperture at offsets ``0x01400000..0x01ffffff`` reads zero,
including the endpoint used by SCP ATU verification; writes are rejected.
DSU register behavior retains the existing model's identification values
and does not establish cache/coherency or power-gating equivalence to FVP.

AP SBIST fault-injection compatibility
------------------------------------

Each configured AP core has a Secure SBIST window at cluster CUB base plus
``0x00100000 + core * 0x10000``. The implemented subset follows reference
TF-A PFDI_ERROR and observed FVP Cfg2 behavior: an aligned 64-bit store of
``4`` to FCTLR generates one ERR_IN event at SI FMU1 record ``210 + cpu``.
Repeated stores generate repeated events without requiring a clear. The
existing FMU enable, severity, acknowledgement and interrupt routing apply;
the device does not fabricate SCP messages or PFDI return values.

FCTLR resets to ``160 << 32``, SIDR reads ``0x41000000`` and FPIR/FFMIR/SOR
read zero, matching paused cold-reset FVP observations on cluster 0. Only
aligned Secure 64-bit accesses to these five words are supported (QEMU debug
accesses with unspecified attributes are also accepted). Other commands,
offsets and widths fail; FCTLR readback records the last accepted command.
The active SCP configuration supplies the 16-core FMU record assignment;
FVP runtime observations cover cluster 0 only. SBIST execution, deadlock
watchdogs, E_CPU_CSR mirrors, undocumented commands and physical safety
behavior remain unsupported.

The reference TF-A image links a weak placeholder ``cpu_self_test_run``
which returns success without executing diagnostic algorithms. Its advertised
41 test IDs do not establish SBIST execution or diagnostic coverage. A real
STL backend and its controller programming contract are required to extend
this fault-injection subset into algorithm execution support.

RSE monitor communication
-------------------------

RSE monitor MHU0 has 16 doorbell channels at Secure ``0x50160000`` (PBX)
and ``0x50170000`` (MBX), with NVIC interrupts 40/41. The opposite endpoints
have no monitor firmware service: sender requests remain pending until a
real receiver clears them, and no acknowledgement or response is fabricated.
RSE-local reset clears these local endpoint models.

``ap-flash`` loads the reference AP image into 128 MiB CFI flash at
``0x38000000`` without writing back to the source file. ROM mode also provides
2 MiB AP SRAM and 1 MiB SMD SRAM, plus the legacy high DRAM bank of 2 GiB
at ``0x20000000000`` in addition to the existing low 2 GiB. The AP secure
UART is serial index 4 at ``0x1a410000``. Both AP UARTs and the RoS RTC
repeat their native 4 KiB register banks across the reference 64 KiB windows,
including the peripheral IDs used by Linux AMBA enumeration. AP and SMD
expansion ATUs reuse the
bounded translation engine; unexported destinations fail closed. These fabric
checks do not enforce AP TrustZone isolation for directly mapped SRAM, SMD RAM,
boot flash or the secure UART; that separate protection boundary remains
unsupported. In particular, exporting boot flash as Secure does not restrict
Non-secure AP accesses to its direct ``0x38000000`` mapping.
The RoS NV counter is Secure read-only with FVP reset values 31/223 matching
the deployed TF-A certificates; persistent rollback-counter updates are absent.

Persistent working images
-------------------------

ROM mode optionally accepts ``ap-flash-drive`` and ``rse-flash-drive`` naming
QEMU block backends instead of ``ap-flash`` and ``rse-flash`` image loaders.
The corresponding image and drive properties are mutually exclusive. Use
separate working copies sized to the complete flash capacity (AP 128 MiB,
RSE 64 MiB), with erased padding set to 0xff where needed. For example::

  -drive if=none,id=apflash,format=raw,file=work/ap-flash.img
  -drive if=none,id=rseflash,format=raw,file=work/rse-flash.img
  -M zena-css-full,boot-mode=rse-rom,ap-flash-drive=apflash,rse-flash-drive=rseflash

CFI program/erase operations update these backends using the native flash
model. Block-layer read-only and snapshot options retain their usual meaning;
do not attach reference deploy files writable. The ordinary image properties
initialize the AP and RSE flash arrays once at machine creation. In this
mode an update survives a system reset, and a new process starts from the
supplied factory images. Cfg2 v2.3 dispatches AP flash reads through the
CFI device to avoid rebuilding the NI address maps on each command.

``rse-otp-output`` exports the OTP state on orderly process exit. It must
refer to a different path/inode from ``rse-otp``. Feed this exported file back
through ``rse-otp`` on the next invocation, selecting a new output path.
This exit snapshot does not provide crash-consistent OTP persistence or make
the fixed RoS NV counters writable. Flash/OTP persistence alone does not
establish capsule update, rollback protection, or AP warm-reset correctness.

Captured QEMU and FVP runs both complete RSE, SCP, Zephyr, TF-A, U-Boot and
Linux's multi-user target using the deployed reference firmware. QEMU
register tests and the AP16 integrated-runtime run remain separate evidence.
The workspace wrapper
``scripts/zena/run_zena_full_boot.sh --check-boot`` requires all five UART
milestones and an actual reached multi-user target or login prompt; a queued
target is insufficient. It rejects fatal exceptions, PFDI monitor errors and
SMMU command-queue timeouts, with a default 600-second timeout. Plain
invocation streams RSE UART continuously. The wrapper attaches the reference
OS and capsule disks in snapshot mode, plus virtio network and RNG devices.
For native bundles the default accelerator is ``-accel tcg,thread=multi``. Set
``ZENA_TCG_THREAD=single`` for ``-icount shift=0,sleep=off`` with the
standard TCG round-robin kick period of 100 ms in virtual time.

An intermittent SI PFDI timeout was observed with the earlier 100 ms
scheduling profile. A separate trace delivered 88 online
events per SI core but left as little as 0.240 ms before the firmware's
60 ms deadline; interrupt loss was not established. A separate repeat also
hit an SCP exception while restoring its FIQ stack; a later trace through
60 seconds of guest counter time did not reproduce it. A separate forced
timer interrupt after the firmware restored ELR reproduced return-address
loss and repeated stack pops. This injected case is not proof of the
natural failure's cause and is not counted as boot evidence. Passing boot runs
do not establish repeat-run stability or qualify that timing margin.
The integrated-runtime profile remains
available for the existing development firmware.

A separately built SCP variant preserves the previous DAIF.F mask across
critical sections. Its signed/encrypted SI0 primary slot was tested through
the same RSE ROM flow: three QEMU cold boots and one FVP run reached Linux
multi-user, with at least 30 host seconds of additional observation each.
These runs did not change QEMU IRQ delivery, counter rate or firmware PFDI
deadlines. Select this RSE flash explicitly; the wrapper's default still
uses the original deployment. ``--settle-time`` adds post-boot observation
within the total ``--timeout`` budget. This is bounded firmware-fix evidence,
not general timing or long-run stability qualification.

RSE DMA initialization command stream
------------------------------------

The CPU-release profile remains the default. To execute the ROM DMA ICS
before RSE CPU boot, use these additional QEMU arguments with the workspace
launcher::

  ZENA_DEPLOY_DIR=/path/to/verified/image-bundle \
    ./scripts/zena/run_zena_full_boot.sh --check-boot --timeout 600 -- \
    -global zena-rse-bootctrl.dma-boot=on \
    -global zena-rse-bootctrl.fvp-secure-unprivileged=on \
    -global zena-rse-bootctrl.sam-event-counters=4

These settings run the real ROM descriptor at ``0x1101f000``, channel-to-channel
programming, LCM trigger selection and the OTP ICS integrity checks. CPUWAIT
is released by the descriptor's SYSCTRL write, not by a model completion
shortcut. Descriptor faults and failed integrity checks retain the hold.
The final image bundle used for validation includes the separately built
firmware fixes; the launcher does not modify its inputs.

The Secure unprivileged option matches an observed FVP 11.31.25 behavior in
SYSCTRL, LCM, SAM and integration frames. CRSAS specifies privileged-only
access for SYSCTRL, so the stricter default is retained. CPU-local controls
and Non-secure access restrictions remain enforced. Four event counters
match FVP ``NUM_SAMNEC=3`` and the reference OTP's ``SAMICV=0x1ce``; the
existing default eight-counter profile is available for development tests.

RSE Secure and Non-secure timestamp watchdogs consume the local counter,
including its clock gate. The independent SLOWCLK watchdog uses the CMSDK
32-bit model at a nominal 32 kHz. NS WS0/WS1 route to NVIC1/NVIC0; Secure
and slow-clock first stages contribute to the NMI OR. Second stages request
RSE reset through SYSCTRL, with the NS source controlled by RESET_MASK.
AP NS WS0/WS1 also reach SI INTID320/321. These are functional interrupt and
reset paths; reset-domain retention, physical clock switching and watchdog
safety timing are not qualified.
