Zena CSS DMA-350 functional model
=================================

The RSE domain instantiates a four-channel ``arm-dma350`` at ``0x50002000``
with an alias at ``0x40002000``. Secure, Non-secure and security-violation
interrupts connect to NVIC inputs 24, 25 and 26. ``SYS_CONFIG2.DMA_TYPE``
reports DMA-350. The SI domain has a one-channel instance at ``0x08000000``
with 64-bit addresses and combined interrupts at INTID 138 (SPI 106).
Both instances have a 64-bit data path; RSE addresses are 32-bit.

The register contract follows `Arm DMA-350 TRM 102482_0000_04_en
<https://documentation-service.arm.com/static/63ebf4d18e13d11599a936f2>`__,
sections 5 and 6.4--6.5. Addresses and IRQ routing follow the Zena CSS
Developer Guide chapter 9 and reference TF-M ``device_cfg.h`` and
``platform_irq.h`` under ``platform/ext/target/arm/rse/common`` in
``/srv/arm/arm-auto-solutions``. The local Linux ``drivers/dma/arm-dma350.c``
and TF-M ``drivers/dma/dma350`` are register consumers.

Implemented behavior
--------------------

* 8/16/32/64-bit transfers with fixed or signed source/destination increments,
  source/destination bus errors and size-dependent address alignment.
  Transfer counts are 32-bit. Disabled-X commands perform no data accesses.
* 1D and 2D commands, separate row counts and signed strides, reshape,
  source wrapping and fill values, and source/destination template patterns.
* Memory-resident command linking with register selection and REGCLEAR,
  automatic finite/infinite restart, configurable register reload and
  done-pause. Descriptor fetches use the channel's security and privilege.
* Software source/destination command triggers and output acknowledgement,
  including wait status and interrupts. RSE additionally exposes six Secure
  hardware command-trigger inputs and five persistent GPO bits per channel.
  The board connects LCM mode, SAM configuration validation and the Integrity
  Checker success output through the ILCU trigger mux. GPO values appear in
  DCSU STATUS8. Failed integrity checks do not release a waiting command.
* DMA-driven 1D flow control with equal source/destination counts: SINGLE
  and BLOCK requests limit transfers to their quota. Source and destination
  may use independent trigger inputs. ACK is asserted only after successful
  transfers, carries LAST OKAY for the final (possibly short) block, and
  remains asserted until REQ falls. Completion waits for handshake idle.
  Port ownership lasts for the command; stop preserves outstanding ACK,
  pause preserves pending requests, and device reset clears ACK state.
* ``SCFG_TRIGINSEC0`` selects each input's Secure/Non-secure owner, respects
  ``SEC_CFG_LCK`` and refuses changes while selected or acknowledging.
  Hardware channel/trigger security must match. Software SINGLE/BLOCK
  injection can substitute for a waiting hardware flow-control request.
* Memory and peripheral accesses through the owning domain's address space.
  UART loopback exercises both fixed-destination TX and fixed-source RX.
  A channel may program another channel, as used by ROM ICS. Accesses to
  its own channel or the unit control frames return a bus error.
* Per-channel enable, clear, pause, resume, stop and disable; unit-wide
  Secure/Non-secure pause, stop, idle status and interrupt controls;
  initial/line working-register views. Enabled transfer configuration is
  read-only. Done/error events latch independently of later IRQ masking.
* Secure ownership, security lock, privileged-channel control, security
  violation status/IRQ, and selectable RAZ/WI or bus-error response.
  Non-secure channels cannot issue Secure transactions. DMA observes
  RSE MPC/ATU/security filters and SI's own memory map.
* Device and RSE-local reset cancel scheduled transfers. The device also
  exposes individual channel IRQ outputs; RSE wires combined outputs.

DMA-350 applies intrinsic TrustZone checks; its reference aperture is not
PPC gated. Qtest debug accesses have unspecified transaction attributes and
bypass DMA register permissions. Real transfer attributes still apply to
all DMA accesses, and the TCG security probe checks CPU access restrictions.

Unimplemented and qualification boundaries
------------------------------------------

Peripheral-driven unknown-length flow control, flow-controlled 2D/reshape,
hardware output-trigger handshakes, AXI4-Stream and retention remain absent.
Unsupported trigger modes produce configuration errors. Flow-controlled reads
and writes progress as paired beats; no internal FIFO prefetch or bus timing
is modeled. The existing ICS command-level input retains its level-triggered
behavior rather than gaining a four-phase command ACK requirement.

The generic GPIO interface adds ``trigger-type`` (two bits per input),
``trigger-ack`` (one bit per input) and ``trigger-ack-type`` (two bits per
input), alongside the existing ``trigger`` REQ inputs. Request qualifiers
must be set before REQ rises. Type encoding follows the TRM: SINGLE=0,
LAST SINGLE=1, BLOCK=2, LAST BLOCK=3; DMA-driven length uses the programmed
count. ACK types are OKAY=0 and LAST OKAY=2. No board UART/MHU peripheral
request mapping is invented: current RSE wiring still supplies the known
ICS command triggers only. A future peripheral connection must supply its
actual trigger index, request qualifier, ACK consumption and reset contract.

The RSE ``zena-rse-bootctrl.dma-boot`` property enables real channel-0
bootstrap from ``0x1101f000`` after device reset. CPUWAIT holds the CPU until
a successful guest write clears bit 0; DMA completion alone does not release
it. A descriptor or bus error leaves the CPU held. The default remains the
existing CPU-release development profile.

Reference FVP ICS also requires two explicit board-profile settings:
``zena-rse-bootctrl.fvp-secure-unprivileged=on`` permits the observed FVP
Secure unprivileged accesses to SYSCTRL, LCM, SAM and integration registers;
``zena-rse-bootctrl.sam-event-counters=4`` excludes unimplemented SAMEC4..7
from SAM integrity validation. The former deliberately differs from the
CRSAS Secure-privileged-only SYSCTRL contract. Neither option grants
Non-secure access or bypasses integrity checks. See the full-board
instructions for an end-to-end ROM boot command.

Each timer callback handles at most 256 transfer units and reschedules after
one virtual nanosecond. This bounds host work; it does not model bus timing,
arbitration, cache coherency or bandwidth. Migration is unsupported. These
limitations preclude claiming full DMA-350/FVP or silicon equivalence.

Validation
----------

``tests/qtest/arm-dma350-test.c`` covers all channels and
transfer widths, interrupts, errors, secure-MPC rejection, pause/stop/reset,
signed increments, linking, fill, reshape, wrap, autorepeat, software
triggers, UART TX/RX, template packing, working registers and unit controls.
The SI qtest additionally transfers data above 4 GiB and checks INTID 138.

Two Cortex-M55 guests provide separate functional and CPU-security evidence.
Build either probe from the QEMU source directory with Clang and LLD::

  clang --target=arm-none-eabi -mcpu=cortex-m55 -mthumb \
    -mfloat-abi=soft -Os -g -Wall -Wextra -Werror -ffreestanding \
    -fno-builtin -fno-stack-protector -nostdlib -fuse-ld=lld \
    -Wl,-T,tests/tcg/arm/system/zena-dma350-security.ld \
    tests/tcg/arm/system/zena-dma350-functional.c \
    -o /tmp/dma350-functional.elf
  timeout 15 ../build/qemu/qemu-system-aarch64 \
    -M zena-css-rse -accel tcg -display none -serial stdio -monitor none \
    -semihosting-config enable=on,target=native \
    -kernel /tmp/dma350-functional.elf

Success requires exit zero and ``DMA350_FUNCTIONAL_PASS``. Replace the C
source/output name with ``zena-dma350-security.c``/``dma350-security.elf``
for the security guest, which must print ``DMA350_SECURITY_PASS``. It checks
Secure/Non-secure and privileged/unprivileged register accesses, protected
state preservation, permitted Non-secure transfers, security violation IRQ
26 pending, and W1C. It does not exercise guest fault recovery for the
optional bus-error security response.

The identical functional ELF was executed on FVP Zena CSS Cfg2 through Iris:
2D reshape, wrapping, autorepeat, linked fill and software input/output
triggers all completed, producing result ``0x35000000`` and case bitmap
``0x1f`` on both models. The reproducible FVP runner is::

  python3 tests/qtest/zena-dma350-fvp.py \
    --iris-sdk /path/to/fvp/Iris/Python --iris-port 17330 \
    --elf /tmp/dma350-functional.elf --output /tmp/dma350-fvp.json

Use a dedicated halted FVP with disposable writable images: the runner
resets it, disables other CPUs, stops boot DMA and replaces RSE SRAM. It
leaves the instance halted. Synchronous Iris stepping avoids restarting
reference bootstrap DMA over the injected executable. The JSON records the
ELF hash, result, completed cases and CPU fault status. This comparison
establishes those five command sequences only, not complete firmware boot
or the unimplemented trigger/stream/retention features.
