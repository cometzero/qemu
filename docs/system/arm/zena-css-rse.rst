Zena CSS RSE domain (``zena-css-rse``)
======================================

This machine supports local experiments with a TF-M Secure runtime and a
Non-secure application on the Zena CSS RSE domain. It models one Cortex-M55
execution core with TrustZone-M and 192 external NVIC interrupts. The DCLS
checker is not a second execution core. AP, SI and SCP domains are absent.

This functional model supports direct ELF execution and a ROM entry mode for
CSS-Aspen RSE firmware. Direct ELF execution does not authenticate the initial
image. ROM execution uses the firmware's own provisioning and authentication
code; the standalone machine does not provide the external SCP/SI domains
needed to complete the stock system boot sequence.

.. toctree::
   :maxdepth: 1

   zena-css-rse-boot

Supported devices
-----------------

* Cortex-M55 with its default MPU, SAU, FPU and MVE configuration; three
  implemented NVIC priority bits.
* Two 256 KiB VM banks, each behind a TrustZone memory protection controller.
* 32 KiB ITCM and 32 KiB DTCM, restricted to Secure transactions by fixed
  filters. ITGU/DTGU attribution is fixed Secure; programmable TGU regions
  are not implemented.
* A 128 KiB read-only ROM window, also restricted to Secure transactions.
* Integration PL011 UART, external IRQ 137, with a 100 MHz input clock.
* One SSE system counter and four SSE system timers, external IRQs 3, 4,
  5 and 27. CPU, SysTick reference and counter inputs are fixed at 100 MHz;
  this frequency and the priority width are choices of the runtime profile.
* A restricted RSE SACFG/NSACFG implementation controlling the timer PPC,
  the counter-control privilege gate, and IDAU NSC permission.
* Four-channel DMA-350 with linked, 1D/2D and peripheral transfers,
  combined Secure/Non-secure and security-violation IRQs 24, 25 and 26.
  See ``zena-dma350.rst`` for register behavior and remaining restrictions.
* SYSINFO reporting the implemented memory and CPU configuration, with
  DMA-350 and cryptographic acceleration present.

* SYSCTRL and CPU security controls, including reset vectors and write-once
  Secure VTOR/AIRCR, SAU and MPU locks.
* LCM lifecycle, OTP programming/count checks, secure provisioning reset,
  ILCU/OTP-wrapper/DCSU registers, and SAM event status/interrupt routing.
* CryptoCell SHA-224/256, AES/GHASH, ChaCha20 and TRNG register paths, a bounded
  2048-bit PKA, KMU hardware/software key export, TRAM key registers and
  Integrity Checker zero-bit counting. Unsupported crypto operations return
  errors.
* In the standalone machine, an RSE ATU and 64 MiB CFI NOR flash, with a host
  UART export at the physical address used by the reference firmware.

Memory map
----------

=====================  ============  ============  ===================
Resource               Secure        Non-secure    Size
=====================  ============  ============  ===================
ITCM                   0x10000000    0x00000000    32 KiB, NS blocked
ROM                    0x11000000    --            128 KiB
DTCM                   0x30000000    0x20000000    32 KiB, NS blocked
VM0                    0x31000000    0x21000000    256 KiB
VM1                    0x31040000    0x21040000    256 KiB
DMA-350                0x50002000    0x40002000    8 KiB
MPC0 registers         0x50083000    --            4 KiB
MPC1 registers         0x50084000    --            4 KiB
SACFG / NSACFG         0x50080000    0x40080000    4 KiB each
Counter control        0x5015a000    --            4 KiB
Counter read           0x5015b000    --            4 KiB
TIMER0..3              0x58000000    0x48000000    4 KiB per timer
SYSINFO                0x58020000    0x48020000    4 KiB
SYSCTRL                0x58021000    --            4 KiB
Integration SYSCTRL    0x58100000    --            4 KiB
CPUCTRL                0x50010000    --            64 KiB
KMU                    0x5009e000    --            4 KiB
SAM                    0x5009f000    --            4 KiB
LCM / OTP              0x500a0000    --            68 KiB
CryptoCell             0x50154000    --            8 KiB
Integrity Checker      0x5015c000    --            4 KiB
TRAM                   0x5015d000    --            4 KiB
ILCU / OTPW / DCSU     0x58110000    --            12 KiB
CFI flash              0xb0000000    --            64 MiB
UART                   0x58101000    --            4 KiB
=====================  ============  ============  ===================

TIMERn uses the listed base plus ``n * 0x1000``. Both VM aliases pass through
one MPC per bank; they are not independent RAM allocations. MPC reset assigns
all blocks to Secure transactions. Firmware must assign Non-secure blocks
before entering the Non-secure image. ROM and TCM security violations return
bus errors. Fixed filters also prevent Non-secure access to the UART,
MPC control frames and counter read frame. CPU-local external ITCM and DTCM windows at ``0x1a000000`` and
``0x34000000`` alias the same Secure-only TCM backing. The direct flash window
is Secure-only; ATU exports apply their own physical security attributes.

The RSE SACFG subset implements offsets ``0x000`` (SPCSECCTRL, RAZ/W1S),
``0x010`` (SECRESPCFG), ``0x014`` (NSCCFG), ``0x01c`` (MPC IRQ status),
``0x020/0x024/0x028`` (PPC IRQ status/clear/enable), ``0x070/0x0b0``
(timer security/Secure privilege), and ``0x080/0x0c0`` (counter-control
security/privilege). NSACFG implements ``0x0b0`` (timer Non-secure privilege).
Only timer port bits 0, 1, 2 and 5, and counter-control privilege bit 9,
are implemented. Counter-control security is fixed Secure. SPCSECCTRL locks
NSCCFG and implemented Secure PPC configuration until system reset. It does
not lock CPU SAU, MPU or VTOR registers; CPUSECCFG supplies those locks.
NSMSCEXP at ``0x0d0`` accepts zero (all Secure masters) only. Unsupported SACFG offsets return
transaction errors instead of simulating successful device initialization.

PPC IRQ status bits 0 and 4 aggregate into NVIC IRQ 10; the per-bank MPC
outputs aggregate into IRQ 9. PPC status follows its enabled interrupt output.
PPC clear is a level: write the bit to clear, then write zero to release it.
NSCCFG bit 1 allows the SAU to designate an NSC veneer in region 3. This does
not make all Secure VM callable: the SAU must still identify the NSC region.

CryptoCell AES-GCM
------------------

The shared hash selector at offset ``0x6a4`` selects GHASH when programmed
to 2. GHASH has a write-only subkey at ``0x960``, a readable/writable field
state at ``0x970``, idle status at ``0x980`` and initialization at ``0x984``.
Initialization preserves the separately programmed field state. Engine 7
processes padded GHASH blocks; engine 10 encrypts with AES-CTR and hashes
the ciphertext while writing it to memory; engine 3 hashes the input
ciphertext while decrypting it. In-place operation is supported.

The reference TF-M driver supplies padded associated data and the final
length block. A partial final cipher block requires the matching
AES_REMAIN value; only its actual bytes are written to memory, and its
GHASH contribution is padded with zeros. GCTR increments the low 32 bits
of the counter. Firmware calculates the tag by running the final GHASH
state through AES-CTR with its saved initial counter, and performs tag
comparison itself. The model does not bypass authentication or fabricate
successful verification.

The supported combined routes require AES-CTR and GHASH selection. Other
combined routes, non-block-aligned standalone GHASH input and mismatched
tail lengths produce DMA errors. Existing DMA bounds, transaction-error
and security checks remain active. Native tests cover standard AES-GCM
ciphertext and tag vectors, encryption/decryption, associated data,
partial tails, altered ciphertext, state restoration and reset. FVP DMA
comparison covers a full-block AES-GCM vector and register discovery;
this is functional evidence, not hardware cryptographic qualification.

CryptoCell ChaCha20
-------------------

The ChaCha engine uses the CC3XX register layout at CryptoCell offsets
``0x380`` through ``0x3e8`` and the shared memory DMA interface with engine
selection 16. It implements 20 rounds, a 256-bit key, 64-bit or 96-bit nonces,
stream continuation across DMA transfers, and readable counter/nonce state.
The 64-bit nonce configuration carries into the high counter word; in the
96-bit configuration that word is part of the nonce and remains unchanged.
The INIT control bit starts a new stream from the programmed state.

Key registers are write-only. Software reset clears the ChaCha key, stream
state and generated Poly1305 key registers. The Poly1305-key control bit
captures the first 32 bytes of counter-zero output; authentication itself
is performed by firmware using the PKA interface. DMA completion, output
bounds, memory transaction errors and Secure/Non-secure attributes use the
same paths as the other modeled CryptoCell engines.

Salsa, 128-bit keys, reduced-round variants and nonzero byte/word-order
configuration are unsupported and produce a DMA error.
There is no claim of complete CryptoCell coverage, hardware timing or
side-channel equivalence. The focused crypto qtests include the independent
ChaCha block and cipher vectors from RFC 8439, segmented transfers,
counter carry, reset and rejected configurations.

Loading firmware
----------------

For ``boot-mode=runtime`` (the default), supply a little-endian 32-bit Arm
Secure ELF with ``-kernel``. Load the Non-secure ELF with a generic loader
without ``cpu-num`` so that it does not change the Secure CPU entry state::

  qemu-system-arm -M zena-css-rse,boot-mode=runtime -accel tcg \
    -kernel tfm_s.elf -device loader,file=tfm_ns.elf \
    -display none -serial stdio -monitor none

The Secure vector table defaults to ``0x31000000``. An alternate
``-M zena-css-rse,init-svtor=ADDRESS`` must be 128-byte aligned in Secure VM,
or equal ``0x10000000`` for an ITCM vector. The vector's initial MSP and Thumb
reset handler govern CPU reset; the ELF entry point does not replace them.
Firmware's ELF physical load addresses and its startup copy tables must match
this map. Raw ``-kernel`` binaries, ``-dtb``, ``-initrd`` and ``-append`` are
rejected. RAM is fixed at 576 KiB (``-m 576K``), excluding the ROM and flash;
only ``-smp 1`` and ``-cpu cortex-m55`` are accepted.

For ``boot-mode=rom``, use ``-bios rse-rom-image.img`` instead of ``-kernel``.
The ROM vector is fixed at ``0x11000000``. ``flash-image=PATH`` loads a copy of
the NOR image, ``otp-image=PATH`` supplies initial OTP data, and
``otp-output=PATH`` writes the resulting OTP state on orderly exit. The output
must be distinct from the input. Input ROM, flash and OTP files are not modified.
See the boot guide for the provisioning blob, retained BL2 handoff and execution
checkpoint commands.

Limits
------

A system reset or CPU SYSRESETREQ resets modeled devices and reloads the Secure
vector. The model implements the provisioning reset needed by the reference
ROM, but not every hardware reset fanout, power state, clock transition or
retention policy. ROM mode starts after CPU release; the pre-CPU DMA ICS engine
and complete boot gating are not modeled. Migration is blocked.

The standalone ATU exports RSE flash and the host UART only. It does not supply
SCP power responses, SI boot/reset handshakes, AP flash or a full CSS boot flow.
The combined ``zena-css-full`` machine also provides an RSE ROM entry mode;
see its board documentation for the external domains and boot contract.
CFI storage is volatile across process exits and retained across system
resets. The reference driver's 256-byte simulated erase does not establish
correct 4 KiB sector reuse.

Cryptographic operations execute functional software algorithms with host
entropy. They are not constant-time hardware, physical key isolation,
production entropy or a safety model. Successful firmware execution does not
qualify DCLS, physical attacks, side channels or hardware certification.
