MHU-320AE functional interfaces in Zena CSS
===========================================

``arm-mhuv3`` pairs a postbox and mailbox in ``zena-css-full``. Existing
AP/SI link addresses, doorbells and combined IRQ routing remain compatible.
It implements the following software interfaces from the MHU-320AE TRM;
it does not implement every Automotive Enhanced feature.

Doorbell and fast channels
--------------------------

Doorbells support 1..128 channels, shared status, receiver masks/W1C, sender
acknowledgement and per-channel combined interrupt controls.

``num-fast-channels`` defaults to zero, preserving doorbell-only discovery.
It supports up to 1024 32-bit or 512 64-bit channels; select the latter with
``fast-channel-width=64``. There are up to 32 groups of 32 channels.
``FCH_CFG0`` reports actual count, width, group count and group IRQ support.
For example::

  -M zena-css-full -smp 10 \
    -global arm-mhuv3.num-fast-channels=64 \
    -global arm-mhuv3.fast-channel-width=64

Postbox payload writes at ``0x3000 + channel * word_bytes`` update the
mailbox payload and mark a transfer pending. Subsequent writes replace the
value. Mailbox reads acknowledge the transfer; postbox reads do not.
Mailbox writes change only its local payload and generate no transfer.
64-bit payloads accept atomic 64-bit and individual 32-bit word accesses;
software should use atomic accesses, as recommended by the TRM.

``MBX_FCH_CTRL`` controls fast-channel interrupts and ``MBX_FCG_INT_EN``
selects groups contributing to the combined IRQ. ``0x470`` is the masked
group summary; ``0x480 + 4 * group`` retains underlying pending channels.
Named ``fast-irq`` outputs expose group interrupts before combined masking.
Zena wires combined IRQs. Reset clears pending transfers and chooses zero
for architecturally unknown payload contents.

FIFO channels
-------------

Optional FIFO properties are ``num-fifo-channels`` (0..64, default zero),
``fifo-depth`` (4..1024 bytes, default 32), and ``fifo-64bit`` (default false).
With FIFO enabled, FEAT_SPT0 advertises FE and FFCH_CFG0 reports the configured
byte capacity minus one and supported access sizes. A minimal example is::

  -M zena-css-full -smp 10 \
    -global arm-mhuv3.num-fifo-channels=2 \
    -global arm-mhuv3.fifo-depth=32 \
    -global arm-mhuv3.fifo-64bit=on

Each window at ``0x2000 + 64 * channel`` contains a real bounded byte FIFO
with per-byte SOT/EOT/ACK flags. Supported behavior includes:

* Atomic 32-bit pushes, optional 64-bit pushes, FIFO full rejection and
  previous-push-error status. No partial push occurs on insufficient space.
* Receiver peek, read-to-pop, explicit FIFO_POP and payload-write pop;
  least/most-significant-byte-first ordering and flag history.
* Future-transfer auto-buffering: a receiver read stops at the first EOT,
  leaving later transfer bytes queued.
* Manual, partial and automatic transfer delineation, transfer and
  acknowledgement events, a read-to-clear acknowledgement counter with
  overflow, and independently programmable sender/receiver tidemarks.
* Event W1C, event enable, combined IRQ selection and named
  ``fifo-tx-irq``/``fifo-rx-irq`` outputs. IRQ summaries are at ``0x410``.
* Sender- or receiver-requested FIFO flush, data/flag cleanup and flush
  event/status. Both always-powered endpoints complete a flush immediately.

Reset clears FIFO contents, flags, counters and pending events. Invalid
payload bytes return zero. Unsupported FIFO_POP values are no-ops, an
implementation-defined option in the TRM. The device accepts 4/8-byte
accesses as advertised; it does not emulate byte/halfword FIFO pushes.

Optional VMState subsections carry fast/FIFO state and validate matching
configuration and queue bounds. Existing doorbell-only migration layout is
unchanged. Zena CSS machines themselves continue to reject migration.

Evidence and remaining differences
----------------------------------

``tests/qtest/arm-mhuv3-test.c`` has ten tests covering doorbells, fast
channels including boundary channels and 64-bit payloads, FIFO
push/full/peek/pop, flags, acknowledgement, tidemarks, partial delineation,
flush/reset, receiver byte order and 64-bit reads with auto-buffering.
These tests exercise actual model data queues and IRQ lines.

Live FVP Zena CSS Cfg2 observations distinguish the RSE generic
``MessageHandlingUnitV3`` instance from SI's ``MHU320AE``. The SI sender at
``0x38000000`` (``si.cmu1.local_to_host``) demonstrated a four-byte FIFO:
status changed from four free bytes to zero after a 32-bit push, a second
push set the previous-push-error flag without growing the receiver FIFO,
and FIFO_POP=3 emptied it. Receiver state was inspected through Iris
register resources because the peer is in another protection domain.
This is a capacity/overflow/pop comparison, not a byte-for-byte mailbox
MMIO or interrupt comparison.

Two observed FVP behaviors differ from this TRM contract: FFCH_CFG0 depth
field 4 describes five bytes according to the TRM, while the FVP status
reports four; FVP postbox payload reads return zero, whereas the TRM
requires free-space/previous-push-error fields. QEMU uses the TRM encoding
and read behavior. The debugger's receiver PAY64 resource also returned a
single byte; this is not sufficient evidence about ordinary PAY32 MMIO.
These differences must remain visible in comparisons.

Live sampled FEAT_SPT0 did not advertise TrustZone, Realm or RAS extensions.
Those features remain absent in QEMU too: no MHU security-control frames,
RAS/FMU records, ECC injection, scrubbing or power-domain handshakes are
implemented. FIFO/fast GPIO interrupts exist, but a DMA request/acknowledge
handshake fabric is not connected. Default Zena links remain doorbell-only;
optional interfaces require explicit properties and platform/consumer
configuration. Enabling FCE alone does not create an SCMI fast-channel
service. Physical timing, lockstep and safety mechanisms are outside this
functional software model's claims.

The reference Zephyr consumer is
``arm-zena-css/components/safety_island/zephyr/src/drivers/mbox/mbox_mhuv3.c``
in ``/srv/arm/arm-auto-solutions``. Register references are the
`MHU-320AE TRM 107612 revision 0001
<https://developer.arm.com/documentation/107612/0001>`__, specifically
PBX/MBX discovery, PFFCW/MFFCW and PFCW/MFCW chapters. Local extracted
chapters are in ``/build/arm/arm-auto-solutions/doc/mhu-320ae``;
the official `TRM PDF
<https://documentation-service.arm.com/static/666872a5d72aaf32efecd88b>`__
is also available.
