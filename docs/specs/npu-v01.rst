.. SPDX-License-Identifier: GPL-2.0-or-later

NPU v0.1 functional accelerator
===============================

Overview
--------

The NPU v0.1 device is an experimental, functional accelerator on the Arm
``virt`` machine. It executes a small, deterministic operation stream for
testing accelerator software interfaces. It is not a model of a specific
physical NPU and does not provide timing-accurate execution.

The device is disabled by default. A supported configuration is::

  qemu-system-aarch64 \
    -machine virt,gic-version=3,iommu=smmuv3,acpi=off,npu-v01=on \
    -cpu max -m 512M

``npu-v01=on`` requires the machine-wide SMMUv3 and device tree mode. It is
incompatible with ``msi=gicv2m`` because the NPU uses SPIs in the GICv2m
range. The device requires an AArch64 CPU and is not included in ACPI tables.

Platform resources
------------------

The ``virt`` machine exposes the following fixed resources when the device is
enabled:

* 64 KiB MMIO region at ``0x0b000000``
* GIC SPI 80 for completion and SPI 81 for faults, both level-high
* SMMUv3 Stream ID ``0x100``
* 2 MiB of device-local scratchpad memory (SPM), not directly mapped into the
  guest address space

The device tree node has compatible string ``qemu,npu-v0.1``, interrupt
names ``completion`` and ``fault``, an ``iommus`` reference containing Stream
ID ``0x100``, and the ``dma-coherent`` property.

DMA and SMMUv3
--------------

Every device access to guest memory, including package, launch context,
binding table, input, and output accesses, uses the address space associated
with SMMUv3 Stream ID ``0x100``. The NPU has no direct system-memory fallback;
SMMUv3 disabled and bypass behavior remains defined by the SMMUv3 model.
When translation is enabled, guest software must install mappings for every
IOVA used by a launch. An unmapped transaction terminates the launch with a
DMA translation fault, while a write to a read-only mapping terminates it with
a DMA permission fault.

Stream ID ``0x100`` shares the SMMUv3 namespace with PCI requester IDs. QEMU
rejects collisions visible when a PCI device is realized. Guest PCI bus
renumbering can create an alias later, so deployments enabling the NPU must
reserve requester ID/Stream ID ``0x100``.

MMIO interface
--------------

Registers are little-endian and accept aligned 32-bit accesses only.

.. list-table:: Register map
   :header-rows: 1
   :widths: 18 12 12 58

   * - Name
     - Offset
     - Access
     - Description
   * - ``DEVICE_ID``
     - ``0x0000``
     - RO
     - ``0x00010001``
   * - ``CAP0``
     - ``0x0004``
     - RO
     - Bits 7:0 report two harts; bits 8 and 9 advertise RVV256 and IME.
   * - ``CAP1``
     - ``0x0008``
     - RO
     - Bits 7:0 report 2 MiB SPM, bits 15:8 report three DMA channels,
       and bits 23:16 report eight barriers.
   * - ``CONTROL``
     - ``0x0010``
     - RW
     - Bit 0 enables launches. Writing bit 1 resets the device; writing bit 2
       aborts a busy launch. Only the enable bit is retained.
   * - ``STATUS``
     - ``0x0014``
     - RO
     - Bit 0 ``IDLE``, bit 1 ``BUSY``, bit 2 ``DONE``, bit 3 ``FAULT``.
   * - ``KERNEL_IOVA_LO/HI``
     - ``0x0020/0x0024``
     - RW
     - IOVA of the package header.
   * - ``KERNEL_BYTES``
     - ``0x0028``
     - RW
     - Available package bytes, from 28 bytes through 1 MiB.
   * - ``CONTEXT_IOVA_LO/HI``
     - ``0x0030/0x0034``
     - RW
     - IOVA of the 40-byte launch context.
   * - ``HART_MASK``
     - ``0x0038``
     - RW
     - Nonzero subset of ``0x3``. Reset value is ``0x3``.
   * - ``DOORBELL``
     - ``0x0040``
     - WO
     - Writing bit 0 starts a launch.
   * - ``IRQ_STATUS``
     - ``0x0050``
     - RW1C
     - Bit 0 completion, bit 1 fault. Clearing this register does not clear
       ``STATUS``.
   * - ``IRQ_MASK``
     - ``0x0054``
     - RW
     - Enables the corresponding interrupt lines; only bits 1:0 are used.
   * - ``FAULT_CODE``
     - ``0x0060``
     - RO
     - Fault reason described below.
   * - ``FAULT_IOVA_LO/HI``
     - ``0x0068/0x006c``
     - RO
     - IOVA associated with the fault, when available.
   * - ``PERF_CYCLES_LO/HI``
     - ``0x0100/0x0104``
     - RO
     - Functional-model cycle estimate.
   * - ``PERF_DMA_BYTES_LO/HI``
     - ``0x0108/0x010c``
     - RO
     - Bytes transferred by completed DMA operations.
   * - ``PERF_IME_OPS_LO/HI``
     - ``0x0110/0x0114``
     - RO
     - Integer multiply-accumulate count.
   * - ``PERF_STALLS_LO/HI``
     - ``0x0118/0x011c``
     - RO
     - Number of faults observed by the model.

Reset clears the programmed IOVAs, status, interrupts, faults, SPM, and
performance counters. A successful launch finishes in ``IDLE | DONE``. A
failed launch finishes in ``IDLE | FAULT``. A doorbell while busy records a
busy fault without cancelling the in-flight launch; successful completion then
sets both ``DONE`` and ``FAULT``.

Fault codes
~~~~~~~~~~~

.. list-table:: Fault codes
   :header-rows: 1
   :widths: 16 32 52

   * - Value
     - Name
     - Meaning
   * - 0
     - ``NONE``
     - No fault.
   * - 1
     - ``DISABLED``
     - Doorbell written while ``CONTROL.ENABLE`` is clear.
   * - 2
     - ``BUSY``
     - Doorbell written while a launch is active.
   * - 3
     - ``BAD_PACKAGE``
     - Invalid package header, variant table, or operation stream.
   * - 4
     - ``BAD_CONTEXT``
     - Invalid launch context, binding, hart mask, or binding range.
   * - 5
     - ``BAD_OPCODE``
     - Unsupported opcode or invalid operation fields.
   * - 6
     - ``SPM_RANGE``
     - An operation exceeds the 2 MiB SPM.
   * - 7
     - ``DMA_TRANSLATION``
     - SMMUv3 DMA transaction failed.
   * - 8
     - ``DMA_PERMISSION``
     - SMMUv3 rejected a DMA transaction because of its access permissions.
   * - 9
     - ``ABORTED``
     - An active launch was aborted through ``CONTROL``.
   * - 10
     - ``RESOURCE_LIMIT``
     - A launch exceeded an operation, DMA, page-touch, or multiply-accumulate
       limit.

Package format
--------------

All package structures are packed and little-endian. The fixed 28-byte header
has the following layout:

.. list-table:: Package header
   :header-rows: 1
   :widths: 12 12 20 56

   * - Offset
     - Size
     - Field
     - Constraint
   * - 0
     - 4
     - ``magic``
     - ``0x474b504e`` (the bytes ``NPKG`` in memory).
   * - 4
     - 2
     - ``abi_major``
     - Must be 1.
   * - 6
     - 2
     - ``abi_minor``
     - Must be no greater than 0.
   * - 8
     - 4
     - ``flags``
     - Must be zero.
   * - 12
     - 4
     - ``variant_count``
     - From 1 through 64.
   * - 16
     - 4
     - ``variant_table_offset``
     - Byte offset of the variant table.
   * - 20
     - 4
     - ``metadata_offset``
     - Zero or an in-package offset. Metadata is not interpreted.
   * - 24
     - 4
     - ``total_bytes``
     - Package extent, no larger than ``KERNEL_BYTES``.

Each variant-table entry is 32 bytes:

.. list-table:: Package variant
   :header-rows: 1
   :widths: 12 12 24 52

   * - Offset
     - Size
     - Field
     - Description
   * - 0
     - 4
     - ``kind``
     - Kind 1 is the functional operation stream.
   * - 4
     - 4
     - ``required_features``
     - Bit 0 requires DMA; bit 1 requires IME I8. Other bits are unsupported.
   * - 8
     - 4
     - ``offset``
     - Offset of this variant's payload.
   * - 12
     - 4
     - ``bytes``
     - Size of the payload.
   * - 16
     - 4
     - ``entry``
     - Entry offset within the payload.
   * - 20
     - 12
     - ``reserved``
     - Must be zero.

The model selects the first kind-1 variant whose required features are a
subset of DMA and IME I8. The bytes from ``offset + entry`` to the end of the
variant must contain one or more complete 32-byte operations. Other variant
kinds are not executed.

Launch context and bindings
---------------------------

The fixed 40-byte, little-endian launch context is:

.. list-table:: Launch context
   :header-rows: 1
   :widths: 12 12 24 52

   * - Offset
     - Size
     - Field
     - Constraint
   * - 0
     - 2
     - ``abi_major``
     - Must be 2. Context ABI 1 is rejected because it did not define binding
       access permissions.
   * - 2
     - 2
     - ``abi_minor``
     - Must be no greater than 0.
   * - 4
     - 2
     - ``binding_count``
     - At most 256.
   * - 6
     - 2
     - ``scalar_count``
     - Must be zero.
   * - 8
     - 8
     - ``bindings_iova``
     - IOVA of the binding table.
   * - 16
     - 8
     - ``scalars_iova``
     - Ignored because scalar bindings are unsupported.
   * - 24
     - 12
     - ``workgroup_x/y/z``
     - Accepted but do not alter functional execution.
   * - 36
     - 4
     - ``flags``
     - Must be zero.

Each binding is a packed 16-byte descriptor containing a 64-bit IOVA at
offset 0, a 32-bit byte extent at offset 8, and 32-bit flags at offset 12.
Bit 0 grants the NPU read access and bit 1 grants the NPU write access. At
least one access bit must be set and all other bits must be zero. The IOVA is
the first byte of the binding view and the byte extent is the size of that
view; an operating-system driver may therefore expose a subrange of a larger
buffer by adding the view offset to the buffer IOVA. DMA operations are
checked against both the access flags and binding extent before SMMUv3
translation. Invalid descriptor flags are a bad-context fault.

Functional operation stream
---------------------------

Each operation is 32 bytes: 16-bit ``opcode`` and ``flags`` fields followed
by the seven 32-bit fields ``dst``, ``src0``, ``src1``, and ``arg0`` through
``arg3``. ``flags`` and ``arg3`` must be zero for every operation.

.. list-table:: Functional operations
   :header-rows: 1
   :widths: 12 24 64

   * - Opcode
     - Name
     - Fields
   * - 0
     - ``END``
     - All remaining fields must be zero. Execution stops at this operation.
   * - 1
     - ``DMA_LOAD``
     - ``dst`` is an SPM byte offset, ``src0`` is a binding index,
       ``src1`` is a binding byte offset, and ``arg0`` is the byte count.
       ``arg1`` and ``arg2`` must be zero. The binding must grant read access.
   * - 2
     - ``DMA_STORE``
     - ``dst`` is a binding index, ``src0`` is an SPM byte offset,
       ``src1`` is a binding byte offset, and ``arg0`` is the byte count.
       ``arg1`` and ``arg2`` must be zero. The binding must grant write
       access.
   * - 3
     - ``IME_MMA_I8``
     - ``dst``, ``src0``, and ``src1`` are SPM byte offsets. ``arg0``,
       ``arg1``, and ``arg2`` are M, N, and K.

``IME_MMA_I8`` reads row-major signed-int8 matrices A (M by K) and B (K by
N), accumulates their products, and writes a row-major M-by-N matrix of
little-endian signed-int32 values. M, N, and K must be nonzero, all SPM ranges
must be valid, and a launch is limited to 16 Mi multiply-accumulate
operations. An operation stream must reach ``END``; falling off its end is a
bad-package fault.

The backend limits one launch to 4096 operations, 64 MiB of operation DMA,
32768 touched 4 KiB DMA pages, and 16 Mi multiply-accumulates. It executes at
most 64 operations per bottom-half turn. DMA and multiply-accumulate work is
split into at most 64 KiB-equivalent chunks per turn and resumed by a virtual
timer, so a large launch cannot monopolize the QEMU main loop. Opcodes 4
through 7 are reserved for the conceptual SPM, RVV, and barrier operations in
the project plan, but have no stable v0.1 field encoding and are rejected by
this model.

Functional-model limitations
----------------------------

* The NPU device is unmigratable.
* The model is device-tree-only and requires ``acpi=off``.
* Execution uses bounded QEMU bottom-half and virtual-timer turns and reports
  functional counter estimates; it does not model latency, concurrency, DMA
  channels, barriers, RVV execution, or hart-level parallelism.
* Only the functional operation variant and the four operations above are
  implemented. RV32 ELF and RTL metadata variants are not executed.
* Scalar bindings and nonzero package, context, or operation flags are
  unsupported. Binding flags only define read and write access.
* QEMU does not provide a guest driver, compiler integration, or RTL/Verilator
  model for this experimental interface.
