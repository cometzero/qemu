Zena CSS RSE domain (``zena-css-rse``)
======================================

This machine supports local experiments with a TF-M Secure runtime and a
Non-secure application on the Zena CSS RSE domain. It models one Cortex-M55
execution core with TrustZone-M and 192 external NVIC interrupts. The DCLS
checker is not a second execution core. AP, SI and SCP domains are absent.

This is a functional runtime model. It does not boot an unmodified CSS-Aspen
firmware image or authenticate the initial ELF images.

Supported devices
-----------------

* Cortex-M55 with its default MPU, SAU, FPU and MVE configuration; three
  implemented NVIC priority bits.
* Two 256 KiB VM banks, each behind a TrustZone memory protection controller.
* 32 KiB ITCM and 32 KiB DTCM, restricted to Secure transactions by fixed
  filters. These filters do not implement ITGU/DTGU registers or locks.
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
  DMA-350 present and cryptographic acceleration absent.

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
UART                   0x58101000    --            4 KiB
=====================  ============  ============  ===================

TIMERn uses the listed base plus ``n * 0x1000``. Both VM aliases pass through
one MPC per bank; they are not independent RAM allocations. MPC reset assigns
all blocks to Secure transactions. Firmware must assign Non-secure blocks
before entering the Non-secure image. ROM and TCM security violations return
bus errors. Fixed filters also prevent Non-secure access to the UART,
MPC control frames and counter read frame. CPU-local external TCM windows
are not mapped.

The RSE SACFG subset implements offsets ``0x000`` (SPCSECCTRL, RAZ/W1S),
``0x010`` (SECRESPCFG), ``0x014`` (NSCCFG), ``0x01c`` (MPC IRQ status),
``0x020/0x024/0x028`` (PPC IRQ status/clear/enable), ``0x070/0x0b0``
(timer security/Secure privilege), and ``0x080/0x0c0`` (counter-control
security/privilege). NSACFG implements ``0x0b0`` (timer Non-secure privilege).
Only timer port bits 0, 1, 2 and 5, and counter-control privilege bit 9,
are implemented. Counter-control security is fixed Secure. SPCSECCTRL locks
NSCCFG and implemented Secure PPC configuration until system reset. It does
not lock CPU SAU, MPU or VTOR registers. Unsupported SACFG offsets return
transaction errors instead of simulating successful device initialization.

PPC IRQ status bits 0 and 4 aggregate into NVIC IRQ 10; the per-bank MPC
outputs aggregate into IRQ 9. PPC status follows its enabled interrupt output.
PPC clear is a level: write the bit to clear, then write zero to release it.
NSCCFG bit 1 allows the SAU to designate an NSC veneer in region 3. This does
not make all Secure VM callable: the SAU must still identify the NSC region.

Loading firmware
----------------

Only ``boot-mode=runtime`` is supported. Supply a little-endian 32-bit Arm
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
this map. ROM boot, raw ``-kernel`` binaries, ``-bios``, ``-dtb``, ``-initrd``
and ``-append`` are rejected. RAM is fixed at 576 KiB (``-m 576K``), excluding
the ROM; only ``-smp 1`` and ``-cpu cortex-m55`` are accepted.

Limits
------

A system reset or CPU SYSRESETREQ resets the modeled devices and restarts the
Secure vector. It does not model the hardware's separate warm/cold reset
fanouts, AON retention, power states or clock switching. Migration is blocked.

SYSCTRL, CPU security/power controls, ATU, MHUv3, LCM/OTP, KMU, SAM,
cryptographic accelerators, provisioning and BL1/BL2 are not implemented.
Runtime software must use a dedicated platform with matching memory,
interrupt and console settings, software crypto and explicit development
entropy. Successful PSA or TrustZone tests are not evidence of authenticated
boot, physical key isolation, production entropy, DCLS or safety compliance.
