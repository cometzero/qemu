Zena RSE reference firmware execution
=====================================

``tests/qtest/zena-rse-boot.py`` runs a supplied, unmodified firmware image
and requires named execution checkpoints. It is a standalone diagnostic,
not a Meson qtest: reference images and matching ELF symbols are external
inputs. It requires ``gdb-multiarch`` with Python support and ``nm``.

The runner launches a private QEMU instance, resolves checkpoint addresses
from the supplied ELF files and observes execution with debugger
breakpoints. It does not change the image, registers, program counter,
provisioning decisions or cryptographic results. On completion or timeout
it records the UART, guest errors, CPU state and Secure fault registers,
then terminates its QEMU instance.

Reference image selection
-------------------------

For the Yocto ``fvp-rd-aspen`` build, use the artifacts from the
``trusted-firmware-m`` work directory, under ``build/bin``:

================= ============ ============ =================================
ELF               Vector       Entry        Role
================= ============ ============ =================================
``bl1_1.elf``     0x11000000   0x110004f5   RSE ROM bootloader
``bl1_2.elf``     0x10004000   0x100047d9   RSE OTP-resident bootloader
``bl2.elf``       0x3101cd00   0x3101d811   RSE MCUboot image loader
``tfm_s.elf``     0x3103fc00   0x31049719   TF-M Secure runtime
================= ============ ============ =================================

These addresses describe the reference build examined during development;
resolve symbols again for a different build. In particular, the deployed
``bl2.elf`` in the image deploy directory is the AP TF-A image and must not
be substituted for the RSE ``build/bin/bl2.elf``.

The deployed ``rse-rom-image.img`` contains ``bl1_1.bin`` at offset zero
and ``rom_dma_ics.bin`` at offset ``0x1f000``. The initial
``rse-otp-image.img`` is empty. The reference FVP loads
``combined_provisioning_message.bin`` into SRAM1 at offset ``0x20000``;
with 256 KiB VM banks this is Secure address ``0x31060000``.
The RSE flash image has a GPT and primary image slots at these offsets:

* ``0x7000``: ``bl2_signed.bin`` (128 KiB).
* ``0x27000``: ``tfm_s_signed.bin`` (256 KiB).
* ``0x67000``: signed SI CL0 image (1 MiB).
* ``0x167000``: signed SI CL1 image (1 MiB).

The reference FVP holds the CPU in reset while the ROM DMA command stream
sets up the subsystem, then releases CPUWAIT. ROM execution, direct TF-M
execution and DMA bootstrap are distinct validation targets.

Direct TF-M diagnostic
----------------------

Set ``QEMU`` to the executable, ``TFM_BIN`` to the reference
``trusted-firmware-m/.../build/bin`` directory, and ``RSE_FLASH`` to the
deployed RSE flash image. For a diagnostic using previously provisioned
state, set ``RSE_OTP`` and ``RSE_RETAINED`` to the OTP and retained SRAM
snapshots from the same boot. The latter is the 2 KiB region starting at
``0x3107f800``; it includes the actual boot measurement TLVs::

  python3 tests/qtest/zena-rse-boot.py \
    --qemu "$QEMU" \
    --boot-mode runtime --image "$TFM_BIN/tfm_s.elf" \
    --init-svtor 0x3103fc00 \
    --flash "$RSE_FLASH" --otp "$RSE_OTP" --retained "$RSE_RETAINED" \
    --symbols "tfm=$TFM_BIN/tfm_s.elf" \
    --expect-symbol tfm:main \
    --expect-symbol tfm:tfm_spm_init \
    --expect-symbol tfm:tfm_spm_partition_psa_wait \
    --expect-uart 'Booting TF-M' \
    --timeout 30 --settle-time 5 --output /tmp/zena-rse-runtime

``main`` proves that the vector and startup copying worked.
``tfm_spm_init`` follows core hardware and provisioning initialization.
``tfm_spm_partition_psa_wait`` establishes that execution reached a
partition service wait. Reaching only ``main`` or printing the boot banner
does not satisfy the example's complete checkpoint set. This diagnostic
does not prove that ROM or BL2 authenticated and loaded the runtime.
Reaching one partition's wait does not prove that every partition has
initialized or that a client request succeeds.

Omit the OTP and retained SRAM arguments when investigating initialization
from an empty state, and identify that choice in the evidence. TF-M's
runtime provisioning functions are stubs in this reference build; a
direct runtime launch cannot provision the device. Loading retained data
is useful for initialization diagnostics, but does not replace execution
of the bootloaders that produced it. The ``--retained`` option records its
SHA-256 and loads it at ``0x3107f800``.

ROM checkpoints
---------------

Use ``--boot-mode rom --image rse-rom-image.img`` to select the machine's
ROM boot path. ``--flash`` and ``--otp`` supply input images;
``--provisioning`` loads the reference provisioning message at
``0x31060000``. ``--otp-output`` selects a separate output file for live
OTP state. The following example stops at entry into the external Safety
Island power-up sequence. It deliberately uses ``--settle-time 0`` to
measure that boundary; continuation requires external devices described
below. Preserve the original input files and use a new output path::

  python3 tests/qtest/zena-rse-boot.py \
    --qemu "$QEMU" --boot-mode rom --image "$RSE_ROM" \
    --flash "$RSE_FLASH" --provisioning "$RSE_PROVISIONING" \
    --otp-output /tmp/zena-rse-provisioned-otp.bin \
    --symbols "bl1=$TFM_BIN/bl1_1.elf" \
    --symbols "bl12=$TFM_BIN/bl1_2.elf" \
    --symbols "bl2=$TFM_BIN/bl2.elf" \
    --expect-symbol bl1:main \
    --expect-symbol bl1:boot_platform_start_next_image \
    --expect-symbol bl12:main \
    --expect-symbol bl2:main \
    --expect-symbol bl2:boot_platform_si_pre_load \
    --timeout 60 --settle-time 0 --output /tmp/zena-rse-rom

Each ``--symbols LABEL=ELF`` adds a symbol namespace. For example,
``--symbols bl1=bl1_1.elf --expect-symbol bl1:main`` observes entry into
BL1_1. Adding ``bl1:boot_platform_start_next_image`` checks that BL1_1
actually reaches its handoff path after initialization and validation.
Symbols for BL1_2, RSE BL2 and TF-M can be required together to observe a
complete boot chain. Symbols describe the binary being executed; they
must not be taken from a different firmware build.

Reset and OTP state
-------------------

The standalone ROM profile releases the RSE CPU at the ROM vector. It
does not execute the FVP's DMA command stream before CPU release.
Consequently, reaching a ROM checkpoint does not establish DMA auto-boot
equivalence. The SYSCTRL DMA auto-boot enable operation remains outside
this profile.

Guest ``SYSRESETREQ`` resets the RSE CPU, NVIC and its registered
peripherals while retaining RSE SRAM and OTP. SYSCTRL software reset and
LCM provisioning reset also report their reset syndrome to the next
firmware entry. In the integrated development machine, an RSE domain
reset does not restart AP or SI execution. This is a functional reset
contract; it does not reproduce every power-on, warm-reset and retention
domain of the hardware.

The reference ROM itself clears ``[0x31000000, 0x31060000)`` during
startup. Its provisioning message at ``0x31060000`` and persistent data
at ``0x3107f800`` are outside that interval. Retention by the model does
not prevent subsequent firmware from erasing or replacing SRAM contents.

``--otp`` loads at most 64 KiB once when the device is created. With no
input image the OTP starts blank; reset does not reload the file or
discard values programmed by the guest. OTP writes are monotonic and
subject to modeled lifecycle and lock checks. KMU key loads read the
live OTP state. These rules are functional emulation, not physical fuse
or key-isolation guarantees.

``--otp-output`` saves the complete 64 KiB live OTP on normal QEMU exit.
The output must differ from the input, including hard-link aliases.
Without an output path, a new QEMU process has no access to the previous
process's programmed OTP. Guest-visible OTP reads in the secured
lifecycle mask secret key words and expose status at some command
offsets, so a guest memory dump is not a complete replacement for this
host snapshot. Preserve the matching SRAM measurement snapshot separately.

Reference flash behavior
------------------------

The RSE flash is a 64 MiB device at system physical address
``0x8000060000000`` and direct RSE address ``0xb0000000``. It holds the
RSE image slots and runtime storage: protected storage starts at offset
``0x03000000`` and occupies 1 MiB; internal trusted storage starts at
``0x03100000`` and occupies 256 KiB. The AP flash at system physical
address ``0x38000000`` is a separate device and image.

The reference CMSIS flash driver advertises 4 KiB sectors, 256-byte
pages and a one-byte programming unit. Its initialization does not query
the CFI geometry. Runtime programming uses byte transactions with Intel
StrataFlash commands: clear status (``0x50``), program (``0x40``), poll
status (``0x70``, ready bit ``0x80``), and return to array mode (``0xff``).
Plain writable RAM does not supply this command/status behavior.
The standalone machine uses QEMU's native ``pflash_cfi01`` with 16,384
4 KiB sectors, byte-wide accesses, device width one, and maximum device
width four. This matches the reference software's byte command path and
query stride. It is not a statement about a physical flash package.

The CFI backend is accessed through a stable MMIO window in both the
standalone and combined ROM machines. Its raw ROMD region is disabled and
unmapped; reads and writes dispatch to the original CFI command engine.
This preserves command/status behavior, storage and reset while avoiding
whole-machine memory-map rebuilds on each byte-program command. Direct
RSE and ATU accesses share the same command state and Secure-only storage.
Eight-byte reads split into supported four-byte accesses. The window does
not provide ROMD/XIP acceleration; reference firmware copies executable
images into RAM.

This removes the host-side mapping cost that made blank ITS/PS formatting
take hundreds of seconds in the combined model. It does not change the
firmware's erase algorithm or establish physical flash timing. Flash data
survives system reset, while command state returns to array mode; changes
are not written back to the input image.

There is a separate limitation in the reference firmware's
``spi_strataflashj3_flash_lib.c``: its sector erase entry point programs
256 bytes of ``0xff`` instead of issuing a block-erase command for the
advertised 4 KiB sector. First initialization of an erased flash image
therefore does not validate later storage reuse. The existing QBox
backend has a compatibility extension for this behavior; upstream QEMU's
CFI device does not have that extension. Storage erase/reuse semantics
must be checked separately from reaching TF-M's first partition wait.

External firmware boundary
--------------------------

The CSS-Aspen ``bl2/ext/mcuboot/bl2_main.c`` loads images in descending
ID order: SI CL1 (4), SI CL0/SCP (3), AP BL2 (2), and TF-M (0); the absent
Nonsecure image (1) is skipped. The platform's
``css-aspen/bl2/boot_hal_bl2.c`` first calls
``boot_platform_si_pre_load`` while deciding whether to load SI CL1.
That function programs RSE ATU region 12 to map logical ``0x7540a000``
to physical ``0x400002a600000``, the SI SYSTOP PPU within the SI Power
Integration Kit. Its first external operation requests FULL_RET before
the firmware's LBIST delay. The observed QEMU continuation faults on the
PWPR read at offset zero because this external device is absent.

Entry into ``boot_platform_si_pre_load`` (instruction address
``0x31021cb0`` in the examined build) therefore provides a boundary
before external SI accesses. It precedes ``boot_platform_pre_load_si_cl1``
and does not prove that either SI image was loaded. Later, BL2 releases
SI CL0 after its image has been validated. Entry into
``boot_platform_pre_load_ap_bl2`` marks completion of that load and
release sequence.

At that point BL2 requests the SCMI power-domain protocol version from
SCP and aborts after three unsuccessful attempts. Before entering TF-M,
``boot_platform_finish`` also requires SCP responses for AP power-domain
attributes, state setting, and state reading. A standalone RSE machine
cannot complete this reference chain without these external services.

The reference pair is ``si0_ramfw.elf`` (entry ``0x120000000``) and
``zephyr-demos-cl1.elf`` (entry ``0x14000647c``). Its communication uses
MHUv3 doorbell channel 0, bit 1, and a 256-byte SCMI mailbox in SI SRAM.
The SI CL0 receive/send frames are ``0x38140000``/``0x38100000`` with
receive INTID 105. RSE reaches those links through its SI MHU window and
the shared SRAM at system physical address ``0x4000040000000``.
The existing ``zena-css-full`` development profile does not yet implement
this reference RSE-controlled release and external boot contract.

Observed FVP baseline
---------------------

On 2026-10-25, isolated FVP Zena CSS Cfg2 runs using the deployed reference
ROM, flash and provisioning message reached all eight instruction
checkpoints. The addresses below are instruction addresses with the
Thumb state bit removed:

.. list-table:: Observed reference checkpoints
   :header-rows: 1

   * - Image
     - Symbol
     - PC
   * - BL1_1
     - ``main``
     - ``0x11000298``
   * - BL1_1
     - ``boot_platform_start_next_image``
     - ``0x110026b0``
   * - BL1_2
     - ``main``
     - ``0x10004560``
   * - RSE BL2
     - ``main``
     - ``0x3101d52c``
   * - RSE BL2
     - ``boot_platform_pre_load_ap_bl2``
     - ``0x31021ffc``
   * - TF-M
     - ``main``
     - ``0x10000084``
   * - TF-M
     - ``tfm_spm_init``
     - ``0x10000bf0``
   * - TF-M
     - ``tfm_spm_partition_psa_wait``
     - ``0x10001794``

The first run started with an empty OTP image; the second cold-started
with a copy of the OTP produced by the first. Both reported image 0 key
hash matching, successful SCP AP power-on, and the TF-M boot banner.
At the final breakpoint in the second run, CFSR, HFSR and SFSR were zero.
A further provisioned run resumed for one second after the last
checkpoint and also had zero fault status. Its UART reported creation
of the ITS and protected-storage flash layouts; the final RSE PC was in
the CFI NOR driver. These observations do not assert that all runtime
services or AP software completed initialization.

Evidence was recorded under
``build/zena/rse-reference-boot-20261025/fvp-virgin-reference`` and
``fvp-provisioned-reference`` in the enclosing workspace; the additional
settled run is in ``fvp-provisioned-settled``. Each directory
contains the complete FVP command, input hashes, execution checkpoints,
UART files and process cleanup result. The original inputs remained
unchanged. The 64 KiB provisioned OTP had SHA-256
``80fe3ba5186d29cfd46c5baa841f46db5ddf7cf043f61bdf8f8a1d38e00cb213``.
The second run's 2 KiB ``retained.bin`` had SHA-256
``7c0f546dcefef825e0a3ad353941e3765eb86be298a58bc6e577ecf58c3e2059``.
These are local diagnostic artifacts, not files distributed with QEMU.

Observed QEMU checkpoint boundary
---------------------------------

The ``rom-reference-boundary`` run started with blank OTP, executed the
reference provisioning message, and completed the CM-to-DM-to-SE
lifecycle transitions. BL1_2 reported successful BL2 decryption and
validation. The ``rom-provisioned-boundary`` run started with a saved
QEMU OTP image and reached the same point without provisioning again.
Both reported ``PASS`` for these five checkpoints, with zero CFSR,
HFSR and SFSR:

* BL1_1 ``main`` at ``0x11000298``.
* BL1_1 ``boot_platform_start_next_image`` at ``0x110026b0``.
* BL1_2 ``main`` at ``0x10004560``.
* BL2 ``main`` at ``0x3101d52c``.
* BL2 ``boot_platform_si_pre_load`` at ``0x31021cb0``.

These two runs used ``--settle-time 0`` and remained stopped at the last
checkpoint. They prove execution to the SI power-up boundary, not
execution of the external power-up operation.

The local ``runtime-reference-final`` run loaded the unmodified reference
``tfm_s.elf`` with the FVP OTP and retained measurements identified above.
It reached ``main``, ``tfm_spm_init`` and
``tfm_spm_partition_psa_wait``, then continued for five seconds. The
diagnostic reported ``PASS`` with zero CFSR, HFSR and SFSR. Its UART
reported creation of the ITS flash layout, and the final PC was in flash
programming. This establishes bounded execution of the supplied runtime;
it does not establish completion of storage initialization or client
service calls.

The FVP result is one continuous eight-checkpoint ROM-to-runtime chain.
The QEMU results are a five-checkpoint ROM prefix and a separate
three-checkpoint direct runtime launch. They must not be combined into
a claim that QEMU completed the reference boot chain.

The ``rom-controls-8`` run continued beyond BL2 initialization and
reported ``FAIL`` with CFSR ``0x8200``, HFSR ``0x40000000`` and BFAR
``0x7540a000``. That is the external SI PIK access described above.
Reaching that point does not complete the reference ROM-to-runtime chain.

The ``rom-tampered-bl2`` negative test changed one bit at flash offset
``0x7800``. BL1_2 reported signature-validation failure and a fatal boot
error; ``bl2:main`` was not reached. Its checkpoint runner reports
``FAIL`` because the requested BL2 entry was correctly absent. This is
evidence of rejection of that modified image, not a boot pass or a
complete security evaluation.

The existing development profiles were checked separately:
``runtime-overlay-delivery`` passed three RSE runtime cycles, and
``full-delivery`` passed one AP16 integrated-runtime cycle with AP
Linux, SI SCP/Zephyr and RSE TF-M. The latter retained the three known
AP console warnings. Native tests in ``native-delivery`` passed 24
AP, 11 SI and 10 full-machine cases. These tests use development images
and do not establish the reference external boot contract.

Evidence interpretation
-----------------------

The output directory contains:

* ``result.json``: command, image and executable SHA-256, checkpoint
  addresses, reached and missing checkpoints, UART assertions, fault
  status, lifecycle state, exit status and elapsed time.
* ``uart.log``: the RSE UART output.
* ``guest.log``: QEMU unimplemented-access and guest-error diagnostics.
* ``qemu.log``: emulator startup and process diagnostics.
* ``gdb.log``, ``checkpoints.gdb`` and ``faults.gdb.log``: observed
  checkpoints, debugger commands, and CPU-bank fault-register reads.

``PASS`` requires every requested checkpoint and UART marker, successful
debugger completion, and zero CFSR, HFSR and SFSR. A live process or an
elapsed timeout is never a boot pass. ``FAIL`` means execution did not
satisfy these conditions; ``ERROR`` denotes a launcher or observation
failure. Existing result directories are rejected to preserve evidence.
After reaching all checkpoints, the runner resumes execution for
``--settle-time`` seconds (default one) before reading faults, so a later
initialization fault is not hidden by the last breakpoint.

The initial direct-runtime observation reached ``main``, then encountered
an unimplemented SACFG write at offset ``0xd0`` and a Secure HardFault,
before SPM initialization. The required changes therefore extend beyond
the reset vector or UART mapping. Full reference boot also exercises
SYSCTRL, ATU, SAM, LCM/OTP, KMU and cryptographic accelerators, as well as
the DMA bootstrap. None of these outcomes establishes physical key
isolation, production entropy, timing or safety qualification.
