Zena CSS integrated development machine (``zena-css-full``)
===========================================================

This local TCG machine combines AP Cortex-A720AE CPUs, five Safety Island
Cortex-R82AE CPUs and one RSE Cortex-M55 in one AArch64 QEMU process.
The currently implemented ``integrated-runtime`` profile loads independent
development firmware images. It does not implement the reference RSE ROM
authenticated boot chain; requesting ``boot-mode=rse-rom`` is an error.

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
RSE its own NVIC. The UART order is AP, SI CL0, SI CL1, RSE.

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
not change this machine's boot profile or connect the external RSE/SCP/SI
boot handshakes. The standalone RSE flash and host-UART exports are not added
to the combined machine.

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

AP starts directly in Linux; RSE and CL0 are independently host-loaded.
This profile does not establish RSE-controlled SCP/AP release, TF-A/OP-TEE/
Trusted Services/U-Boot boot, provisioning, verified image loading or
firmware-controlled AP power management. Physical lockstep, CHI coherence
and timing or functional safety certification are outside this functional
development model. See the standalone machine documentation for the CPU
and peripheral limitations inherited by each domain.
