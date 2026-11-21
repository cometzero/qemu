RD-Aspen CMN S3(AE) model
=========================

``arm-cmn-s3`` provides the RD-Aspen 6 by 4 discovery tree at the AP GPV
aperture ``0x100000000`` and independent SAM state for each RN.
The containing aperture is 1 GiB. Its 106 nodes include 24 XPs, 21 RN SAMs,
eight HN-S nodes and nine SBSX nodes. The tree, node IDs, child pointers,
port connectivity and unit information were checked against a running
``FVP_Zena_CSS_Cfg2`` debug server, Fast Models 11.31.25 (February 25, 2026).
The custom topology is ``rd_asd_cmn_cyprus.yml`` version ``r2p3-00eac0``.

Discovery describes the reference hardware configuration; it does not imply
that every advertised hardware function is emulated. HN-S caches, snoop
filters and CHI protocol state are absent. Non-SAM nodes currently provide
read-only discovery and unit information, not their complete programming
interfaces. The reference SCP configuration can program the implemented
non-hashed IO regions and local hashed system-cache group used for DRAM.

Implemented register contract
-----------------------------

RN SAM unit information reports the configured 32 non-hashed regions and
4 MiB range-comparison granularity. Each of the 21 RN SAMs has independent
state for:

* Non-hashed descriptors 0..23 at ``0xc00`` and 24..31 at ``0x20c0``.
* Corresponding end-address descriptors at ``0xcc0`` and ``0x24c0``.
* Packed non-hashed target-node IDs at ``0xd80..0xdb8``.
* Primary hashed descriptors 0..7 at ``0xe00..0xe38`` and end addresses at
  ``0x3100..0x3138``, using the same 4 MiB range granularity.
* Eight HN counts at ``0xea0``, 128 packed HN target IDs at ``0xf00..0xff8``,
  and the address hash mask at ``0xe80``.
* Hash controls at ``0x3400..0x3438`` and CAL controls at ``0x1120..0x1128``.
  Their programming state is retained; unsupported modes reject requests.
* ``rnsam_status`` at ``0x1100`` and the memory-range access overrides
  ``SCR``/``RCR`` at ``0x980``/``0x988``.

Aligned 32-bit and 64-bit programming accesses, reserved-bit masks, reset
and migration are implemented. Unknown registers are RAZ/WI. Immutable
configuration cannot be changed by writes. Reset selects default HN-D 4
and stalls each requester, except the explicit board direct-boot policy
below. The register access model fixes ``LEGACY_TZ_EN``: Secure transactions
own Root programming registers; both memory-range override bits permit
Non-secure range programming. Target IDs and status stay privileged.
Unspecified qtest/debugger transactions can inspect programming state.
The existing version-2 migration payload is unchanged. Hashed state uses
an additional subsection; loading an older stream leaves hashed routes reset
and invalid.

Functional requester path
-------------------------

A board can link ``downstream`` to its memory map and select an RN input
with ``arm_cmn_s3_requester()``. Requests through that input consult its SAM:

* Clearing ``nstall_req`` rejects transactions.
* ``use_default_node`` selects the programmed default target.
* Otherwise the first valid non-hashed base/end region overlapping the
  transaction selects its packed target ID and target type. The complete
  transaction must fit in that region: a partial overlap returns an error
  instead of falling through to a lower-priority region or hashed route.
  Empty/reversed ranges are ignored. Boundaries have 4 MiB granularity.
* If no non-hashed region matches, the first matching primary hashed region
  selects an HN-F target. Local power-of-two groups of 1..128 table entries
  are supported. The address mask is applied before the TRM XOR hash, and
  preceding group counts determine the target-table base. The selected ID
  must identify an HN-S in the discovery topology. The same complete-fit
  rule applies to overlapping primary hashed groups.
* Unknown targets, unsupported target types, reserved trust encoding and
  unmapped addresses return a transaction error.
* Accepted requests retain their original address and security attributes
  when forwarded. Downstream memory performs its own access checks.

This is functional routing to the board memory map. It does not model
separate per-target buses, CHI packets or queued hardware backpressure.
In particular, a stalled transaction returns an error synchronously;
there is no pending request to resume later. The region trust field is
retained; trusted-device attribute transformations are not implemented.
HN-S to memory-controller address selection, cache lookup and coherency are
not modeled: an accepted local HN-F route reaches the shared board map using
the original physical address. This is sufficient for actual SMMU command
queue and table-walk memory transactions without bypassing the RN SAM.

The Zena board connects its PCI/SMMU validation path through RN 344 and
calls ``arm_cmn_s3_boot_default()`` so direct Linux boot can use HN-D 4
without SCP programming. That policy survives system reset. The node exists
in the measured reference topology, but the PCI-to-RN wiring is an explicit
QEMU integration choice and has not been established as the FVP connection.
AP CPU traffic continues to use the board memory map directly. Firmware
experiments can omit the direct-boot helper and program the requester SAM.

Reproducing the FVP comparison
------------------------------

``tests/qtest/zena-fvp-probe.py`` uses the same read/write sequence with an
Iris backend or a QEMU qtest backend. It requires a caller-owned, halted FVP
and never launches, resets or boots a shared model. ``--mode cmn`` traverses
and records discovery, while ``--mode cmn-exercise`` writes and restores
selected RN-F 72 SAM registers. ``--mode devices --domain ap|si|rse`` reads
GIC, System FMU, SMMU, DMA and MHU identification/configuration registers.
System FMU accesses are 32-bit: the FVP rejects 64-bit accesses.

``--mode smmu-cmdq`` submits an illegal command and repairs it with
``CMD_SYNC``. The queue buffer uses the Non-secure physical memory space;
the FVP returns different data for Secure and Non-secure accesses to the
same queue address. Peripheral events advance with CPU execution disabled,
and original execution states, queue registers and buffer contents are
restored. qtest uses unspecified attributes, so this is a command-processing
comparison rather than validation of QEMU transaction security attributes.

The illegal-command error and recovered consumer index agree between FVP
and QEMU. Raw ``CMDQ_CONS.ERR`` after recovery differs: the FVP clears it
while QEMU retains the previous error. This is permitted because the field
is UNKNOWN when ``GERROR.CMDQ_ERR`` is inactive; see section 6.3.26 of the
`SMMUv3 architecture specification, IHI 0070C
<https://documentation-service.arm.com/static/608145045e70d934bc69f149>`__.
The comparison retains the raw values and separately records the defined
consumer index and pending-error state.

For example, from the workspace root::

  python3 qemu/tests/qtest/zena-fvp-probe.py \
    --backend iris --iris-python /path/to/Iris/Python --port 17330 \
    --mode cmn --output fvp-cmn.json
  python3 qemu/tests/qtest/zena-fvp-probe.py \
    --backend qtest --qemu build/qemu/qemu-system-aarch64 \
    --mode cmn --output qemu-cmn.json
  diff -u fvp-cmn.json qemu-cmn.json

The local run artifacts are under
``build/zena/fvp-comparison-20261025/`` in the containing workspace.
``isolated/command.json`` records the actual reference launch. Flash-write
and OTP paths are copied into that directory; disk images and networking
are disabled. ``reset.json`` contains the complete measured tree.
``devices-reset-32.json`` contains the corrected 32-bit System FMU sweep.

Observed FVP register differences
---------------------------------

The FVP's CMN model and TRM 107858 revision 0001 do not agree on all
programming details. The common write probe records these differences
instead of reporting complete equivalence:

* FVP non-hashed descriptors reset to zero; the QEMU model follows the
  TRM reset value ``0x80`` (invalid, untrusted).
* FVP end-address registers retain low bits ``0x1b`` on an all-ones write;
  those bits are reserved by the available TRM and QEMU discards them.
* FVP permits readback of region 32 although unit information advertises
  32 regions; QEMU implements the configured range 0..31.
* A Secure Iris write to FVP ``RCR`` reads back zero; the QEMU Legacy TZ
  profile permits privileged writes. Root/Realm bus attributes have not
  been validated against the FVP.

Reference hashed configuration
------------------------------

The deployed RD-Aspen SCP configures group 0 over the 48-bit physical
address space, with eight HN targets (76, 140, 204, 268, 84, 148, 212, 276)
and hash mask ``0x1c0``. Fresh FVP reads after SCP initialization confirmed
these values. The previous QEMU model discarded these registers, so Linux
SMMUv3 command queues allocated in high DRAM failed with ``CERROR_ABT``.
The implemented route now accepts that programmed configuration.

The comparison and live queue snapshot are recorded under
``build/zena/full-boot-20261029/fvp-cmn-hashed/`` and ``cmn-live.log``.
``cmn-hashed-qtest.log`` records the native command-queue routing checks.
These artifacts are in the containing workspace.

Remaining implementation
------------------------

Secondary hashed ranges, HTGs beyond 7, CAL, hierarchical/non-power-of-two
hashing, HTG non-hashed selection, HN SAM configuration, caches/directory state, DVM,
CHI ordering, multichip CML, MPAM, PMU, QoS timing and CMN AE fault/RAS
machinery remain unimplemented. These require functional models beyond
the measured discovery and implemented local routing.

``tests/qtest/arm-cmn-s3-test.c`` checks tree traversal, per-RN state,
read-only fields, region banks, masks, split writes and reset. Its hashed-DMA
case fetches real SMMUv3 CMD_SYNC commands through all eight reference HN
targets. It checks invalid selected targets, hash-mask selection, reset,
range bounds, stall, empty/non-power-of-two groups, reserved trust encoding,
unsupported modes and non-hashed match priority. The board's
SMMU/PCI test exercises a real DMA requester with SAM stall/release and
non-hashed routing. These checks are model evidence, not cache-coherence,
hardware qualification. Reference ROM boot is a separate machine-level check.

Register definitions come from the
`CMN S3(AE) TRM 107858, revision 0001
<https://developer.arm.com/documentation/107858/0001>`__, sections 7.2,
7.3 and 7.4.16. The firmware consumers are
``module/cmn_cyprus`` and
``product/automotive-rd/rdaspen/si0_ramfw/config_cmn_cyprus.c`` in the
reference SCP firmware checkout.

Range-boundary and requester regression
--------------------------------------

A native PCI DMA regression found that an unaligned eight-byte transaction
crossing a four-MiB non-hashed range boundary could skip that range's invalid
target and reach memory through a broad hashed fallback. The routing check
now rejects partially overlapping transactions before fallback. This is a
conservative functional transaction-boundary rule, not a model of physical
CHI burst splitting or delayed backpressure. Larger DMA operations can still
be split by the caller; rejection does not promise operation-wide atomicity.

``zena-smmu-test`` checks both ends of non-hashed and primary hashed ranges,
valid/invalid targets, untouched destination bytes on rejection, and
recovery through invalidated or empty ranges. It uses a stage-2 block so
page splitting does not hide the range-crossing transaction. Another case
confirms that RN72 register changes do not affect the wired RN344 PCI path,
then stalls and releases RN344 without changing RN72 state. It does not
prove concurrent traffic through two wired RNs; only RN344 is connected to
this DMA validation path. No new CPU requester wiring or trust/CAL/secondary
hash behavior is introduced by these regressions.
