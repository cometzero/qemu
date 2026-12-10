.. SPDX-License-Identifier: GPL-2.0-or-later

=============
UFS Emulation
=============

QEMU emulates a Universal Flash Storage (UFS) host controller and the
logical units behind it. The host controller follows the UFSHCI
register interface. The host and device default to version 4.1.

Two devices are involved:

``ufs``
  The host controller on the PCI bus. A ``sysbus-ufs`` variant exists
  for boards that place the controller on the system bus; it cannot be
  created with ``-device``.

``ufs-lu``
  A logical unit attached to a host controller through ``bus=``. Each
  logical unit is backed by a block device.

The host creates the REPORT LUNS, UFS Device, Boot and RPMB well-known
logical units. Boot media are selected by device configuration. Normal
RPMB data access requires its own backing store.

Adding a UFS Device
===================

The following adds a host controller with MCQ enabled and one logical
unit backed by ``ufs.img``:

.. code-block:: console

    -drive file=ufs.img,if=none,id=lu0,format=raw \
    -device ufs,id=ufs0,serial=0001,mcq=on \
    -device ufs-lu,drive=lu0,bus=ufs0,lun=0

Add more ``ufs-lu`` devices with different ``lun`` values to create
more logical units. On top of the architecture defconfig, a Linux
guest needs ``CONFIG_SCSI_UFSHCD``, ``CONFIG_SCSI_UFSHCD_PCI`` and
``CONFIG_BLK_DEV_SD``; each logical unit then appears as a SCSI disk.

Host Controller Properties
==========================

``spec-version`` (default 0x410)
  Select ``0x400`` for UFS 4.0 or ``0x410`` for UFS 4.1. This sets
  both the UFSHCI version register and the Device Descriptor's
  ``wSpecVersion``. Both profiles support legacy queues, MCQ and shared
  WriteBooster. In 4.0 the host identifies MCQ completions by command
  descriptor address. Host-initiated defragmentation and extended
  WriteBooster queries (resize, pinning and partial flush) require 4.1.

``device-init-delay-ms`` (SysBus only, default 0)
  A positive delay enables staged initialization. After a device reset the
  host can send NOP and read a configured Boot W-LU. An early Device
  Descriptor read requires ``bDescrAccessEn=1``. The Configuration Descriptor
  and ordinary LUs become available when initialization completes.
  SET FLAG on ``fDeviceInit`` starts a virtual-clock timer. READ FLAG returns
  one until the timer expires. Repeating SET during initialization preserves
  its deadline. Reprobing a ready device leaves it ready. Completion applies
  ``bInitPowerMode`` (0 for Sleep, 1 for Active). HCE disable, LU reset and
  Hibern8 preserve the initialization phase; the Zena AP reset starts over.
  At zero, initialization completes immediately and early accesses retain
  their previous behavior. The delay is a simulation parameter.

``serial``
  UTF-8 serial number returned in the UTF-16BE String Descriptor.
  Set a distinct serial for each device used with the Linux RPMB framework.

``lu-config``
  Optional writable 4096-byte block backend for configuration and Boot LU
  selection. Start with a new zero-filled file. Reuse it with the same LU
  images to retain the mapping, selection and descriptor lock across QEMU
  restarts. An omitted backend keeps these settings for the running device.

``rpmb``
  Optional writable 263168-byte block backend for normal RPMB region 0.
  A new zero-filled file exposes 512 authenticated 256-byte data blocks,
  one write-once key and a write counter. The backing file contains key
  material. Anyone with host access to it can copy or roll back the store.

``case-temperature``
  Simulated case temperature in UFS units (degrees Celsius plus 80).
  The default 120 represents 40 degrees Celsius. QMP ``qom-set`` can
  change this value during operation to exercise threshold notifications.

``nutrs`` (default 32, maximum 32)
  Number of UTP transfer request slots.

``nutmrs`` (default 8, maximum 8)
  Number of UTP task management request slots advertised to the guest.

``mcq`` (default off)
  Advertise Multi-Circular Queue (MCQ) support. When off, the guest
  uses the single doorbell transfer request list.

``mcq-maxq`` (default 2, maximum 31)
  Number of MCQ submission and completion queue pairs.

``wb-max-size``, ``wb-min-size``
  Maximum and minimum shared WriteBooster size in 4 MiB allocation units.
  PCI defaults to 0x400 and 0x100, SysBus to 8 and 2. The functional
  link profile limits the advertised units to the attached media capacity.
  ``wb-min-size`` must not exceed ``wb-max-size``.

Logical Unit Properties
=======================

``drive``
  Backing block device.

``lun`` (default 0)
  Logical unit number, 0 to 31. A host controller accepts up to 32
  logical units.

Boot LU provisioning
====================

Attach the ordinary LU images before starting the guest. Read Configuration
Descriptor 1, index 0, set ``bBootEnable`` and set ``bBootLunID`` to 1 (A)
or 2 (B) on the desired enabled units. Use the Device Descriptor's
``bUD0BaseOffset`` and ``bUDConfigPLength`` to locate each unit entry.
Keep the other bytes from the read descriptor. Write the configuration
with WRITE DESCRIPTOR, then use WRITE ATTRIBUTE ``bBootLunEn`` (IDN 0)
to select A or B. Value 0 disables the alias. READ(6/10/16) on Boot
W-LU 0xb0 reads the selected ordinary LU. Populate it through that
ordinary LU. The boot alias is read-only.

Each descriptor index covers eight LUs. For an update spanning indexes,
start at index 0, set ``bConfDescContinue`` on every non-final page and
send consecutive indexes. The final page commits the change. A duplicate
boot ID or an enabled LU without an attached image is rejected. Media
capacity and block size come from the backing image. Writing 1 to
``bConfigDescrLock`` (IDN 0x0b) locks subsequent descriptor writes.
``bBootLunEn`` can still switch between the configured images. Descriptor
index 0 also configures ``bDescrAccessEn`` and ``bInitPowerMode``.
Existing configuration backends retain their Boot selection and lock, and
default to descriptor access disabled and Active initial power mode.

Limitations
===========

* By default the controller returns fixed UniPro attributes and completes
  UIC link startup, power-mode and hibernation commands immediately.
  A board can enable a functional ``sysbus-ufs`` link with ``model-link=on``.
  The default ``unipro-version=0x200`` profile models one HS-G5 lane and
  M-PHY 5.0. Select ``0x180`` for UniPro 1.8, M-PHY 4.1 and HS-G4.
  Both start in single-lane PWM-G1 SLOWAUTO. The UniPro 2.0 profile
  supports PWM-G1 and the UniPro 1.8 profile supports PWM-G1 through G4.
  With UniPro 2.0, set ``hs-lss=on`` to start both ends in HS-G1 Rate A.
  DME SET stages the PA gear, lane, termination, HS series and Adapt.
  DME GET reports active settings. A successful PA_PWRMODE request
  raises UCCS, then commits the settings and raises UPMS after one
  virtual microsecond. Legacy and MCQ submissions wait during this
  interval and Hibern8. HCE and device reset cancel the transition.
  Electrical signalling and physical link throughput are outside its scope.
* The UTP task management functions include ``QUERY TASK``, ``ABORT TASK``
  and ``LOGICAL UNIT RESET``. The Device W-LU supports the Active, Sleep
  and PowerDown conditions of START STOP UNIT. HCE disable preserves the
  device power mode. On Zena, the SCP AP reset signal resets both the
  controller and the device. The default initial power mode is Active.
  Boot configuration and lock, LU contents and provisioned RPMB state
  survive this reset.
* Normal RPMB supports key programming, counter retrieval, authenticated
  reads and writes and result retrieval. Advanced RPMB and authenticated
  vendor commands are outside this profile.
* The device cannot be migrated.
