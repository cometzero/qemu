Zena CSS primary compute domain (``zena-css``)
==============================================

This local development machine provides the application-processor environment
needed to boot Linux directly. It reuses the Cortex-A720AE, DSU-120AE and
GIC-720AE functional models, with the AP-visible RD-Aspen addresses and CPU
affinities. It does not execute the Zena CSS secure firmware boot chain.

Supported configuration
-----------------------

* AArch64 TCG with four or sixteen Cortex-A720AE CPUs (four by default).
* Four cores per DSU-120AE cluster: one cluster or four clusters.
* MPIDR affinity ``(cluster << 16) | (core << 8)``; one thread per core.
* Exactly 2 GiB of RAM at ``0x80000000``.
* GIC-720AE with GICv4.1, 480 SPIs and one ITS.
* A 125 MHz architectural counter and timer.
* AP PL011 UART at ``0x1a400000``, SPI 52 (INTID 84).
* RoS PL031 RTC at ``0x300d0000``, SPI 268 (INTID 300).
* Three modern virtio-mmio transports at the FVP RoS addresses below.

.. list-table:: Virtio transports
   :header-rows: 1

   * - Bus name
     - Address
     - SPI / INTID
   * - ``zena-virtio-blk0.0``
     - ``0x30020000``
     - 257 / 289
   * - ``zena-virtio-net0.0``
     - ``0x30060000``
     - 261 / 293
   * - ``zena-virtio-rng0.0``
     - ``0x30080000``
     - 263 / 295

The machine creates the transports. Attach devices explicitly to these buses.
The RTC and virtio devices are FVP RoS extensions, not physical CSS IP blocks.
The generated DT describes actual MMIO register sizes, which can be smaller
than the corresponding hardware apertures.

CPU configuration
-----------------

Use ``-smp 4`` for one cluster or ``-smp 16`` for four clusters. Omitting
``-smp`` selects four CPUs. Each cluster has its own DSU-120AE and four cores.
The sixteen-CPU configuration can also be specified explicitly::

  -smp 16,sockets=1,clusters=4,cores=4,threads=1

The board supplies omitted topology fields, and rejects incompatible explicit
values. One, eight or twelve CPUs, a single sixteen-core cluster, multiple
sockets, SMT and CPU device hotplug are not supported. The initial one-CPU
diagnostic configuration has been replaced by the four/sixteen-CPU contract.

Cluster 0 has MPIDRs ``0x0..0x300`` in steps of ``0x100``. Clusters 1, 2 and 3
start at ``0x10000``, ``0x20000`` and ``0x30000``. CPU indices, QMP topology,
the DT CPU map and GIC redistributor affinities use the same mapping. RAM
remains 2 GiB with either CPU count.

Booting Linux
-------------

Linux enters Non-secure EL2 with QEMU's SMC-based PSCI implementation. QEMU
initializes the GIC's Non-secure interrupt groups and redistributors through
the normal direct Linux boot interface. CPU EL3 capability remains present;
no guest EL3 firmware runs.

For an initramfs boot::

  qemu-system-aarch64 -M zena-css -accel tcg -m 2G \
    -smp 4,sockets=1,clusters=1,cores=4,threads=1 \
    -display none -serial stdio -monitor none \
    -kernel Image -initrd rootfs.cpio.gz \
    -append 'console=ttyAMA0 earlycon=pl011,0x1a400000 rdinit=/init'

For a block-backed root filesystem, remove ``-initrd`` and replace the
``-append`` argument above with ``console=ttyAMA0 root=/dev/vda rootwait rw``.
Add the disk with::

  -drive if=none,id=rootfs,file=rootfs.ext4,format=raw,snapshot=on \
  -device virtio-blk-device,drive=rootfs,bus=zena-virtio-blk0.0

Use ``root=/dev/vda`` for a filesystem image, or the appropriate partition
(for example ``root=/dev/vda2 rootwait``) for a partitioned disk. Add network
and random-number devices with::

  -netdev user,id=net0 \
  -device virtio-net-device,netdev=net0,bus=zena-virtio-net0.0 \
  -object rng-random,id=rng0,filename=/dev/urandom \
  -device virtio-rng-device,rng=rng0,bus=zena-virtio-rng0.0

Use ``-M zena-css,dumpdtb=zena.dtb`` to inspect the generated DT. External
DTBs and ``-bios`` are rejected: FVP firmware and its DT require services
that this machine does not implement. Boot requires an AArch64 Linux Image;
the machine has no reset ROM when no kernel is supplied.

Limitations
-----------

There is no RSE, Safety Island, SCMI server, FF-A service, OP-TEE, PFDI, PCIe,
SMMU, high DRAM bank, hardware CPU hotplug or migration support. Linux CPU
online/offline through PSCI is distinct from adding CPU devices.

The existing CPU model reports a 1 MiB L2 cache and the functional DSU does
not implement a physical L3 cache. The DT does not invent an L3 cache.
CMN/CHI timing, physical coherence, lockstep, safety, PPU sequencing, deep
suspend and warm-reset retention are outside the model. PSCI reboot and
poweroff test QEMU execution control, not the physical reset/power network.

The AP-only DT deliberately omits the reference firmware's secure carveouts,
SCMI clocks/idle states, remoteproc and unsupported devices. All 2 GiB of
low RAM is available to Linux. Timer PPI flags use QEMU's level-high logical
interrupt convention rather than the FVP DT's level-low pin description.
