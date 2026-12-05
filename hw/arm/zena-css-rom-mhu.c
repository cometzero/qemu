/*
 * Reference-firmware MHU routes for the local Zena ROM experiment.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/zena-css-rom-mhu.h"
#include "hw/misc/arm-mhuv3.h"

static SysBusDevice *rom_mhu(Object *parent, const char *name,
                             unsigned channels, bool tze)
{
    DeviceState *dev = qdev_new(TYPE_ARM_MHUV3);

    object_property_add_child(parent, name, OBJECT(dev));
    qdev_prop_set_uint32(dev, "num-channels", channels);
    qdev_prop_set_bit(dev, "trustzone", tze);
    qdev_prop_set_bit(dev, "fvp-tze-reset", tze);
    /* Cfg2 SI and RSE: one four-byte FIFO and one 32-bit fast channel. */
    qdev_prop_set_uint32(dev, "num-fifo-channels", 1);
    qdev_prop_set_uint32(dev, "fifo-depth", 4);
    qdev_prop_set_uint32(dev, "num-fast-channels", 1);
    qdev_prop_set_uint32(dev, "fast-channels-per-group", 1);
    qdev_prop_set_bit(dev, "fast-group-interrupts", false);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    return SYS_BUS_DEVICE(dev);
}

void zena_rom_mhu_create(Object *parent, MemoryRegion *si_root,
                         ZenaAPDomain *ap, ZenaSIDomain *si,
                         ZenaRSEDomain *rse, ZenaFabric *fabric, bool cfg2_v23)
{
    static const struct {
        const char *name;
        hwaddr host, local;
        unsigned ap_spi, si_irq, channels, access;
        bool ap_sender;
    } links[] = {
        { "ap-to-si0-ns", 0x3b000000, 0x38040000, 112, 97, 32,
          ZENA_FABRIC_NONSECURE, true },
        { "si0-to-ap-ns", 0x3b040000, 0x38000000, 113, 96, 32,
          ZENA_FABRIC_NONSECURE, false },
        { "ap-to-si0-psci", 0x3b080000, 0x380c0000, 114, 99, 32,
          ZENA_FABRIC_SECURE, true },
        { "si0-to-ap-psci", 0x3b0c0000, 0x38080000, 115, 98, 32,
          ZENA_FABRIC_SECURE, false },
        { "ap-to-si0-pfdi", 0x3b380000, 0x383c0000, 118, 103, 32,
          ZENA_FABRIC_SECURE, true },
        { "si0-to-ap-pfdi", 0x3b3c0000, 0x38380000, 119, 102, 32,
          ZENA_FABRIC_SECURE, false },
        { "ap-to-si1-ns", 0x3b100000, 0x39040000, 120, 73, 32,
          ZENA_FABRIC_NONSECURE, true },
        { "si1-to-ap-ns", 0x3b140000, 0x39000000, 121, 72, 32,
          ZENA_FABRIC_NONSECURE, false },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(links); i++) {
        bool tze = cfg2_v23 && links[i].access == ZENA_FABRIC_NONSECURE;
        unsigned access = links[i].access | (tze ? ZENA_FABRIC_SECURE : 0);
        SysBusDevice *bus = rom_mhu(parent, links[i].name,
                                    links[i].channels, tze);
        unsigned frame = links[i].ap_sender ? 0 : 1;

        memory_region_add_subregion(si_root, links[i].host,
                                    sysbus_mmio_get_region(bus, frame));
        memory_region_add_subregion(si_root, links[i].local,
                                    sysbus_mmio_get_region(bus, 1 - frame));
        zena_fabric_export(fabric, links[i].name,
                           0x4000000000000ULL + links[i].host,
                           si_root, links[i].host, tze ? 0x20000 : 0x10000,
                           access);
        sysbus_connect_irq(bus, frame, zena_ap_irq(ap, links[i].ap_spi));
        sysbus_connect_irq(bus, 1 - frame,
                            zena_si_get_irq(si, links[i].si_irq));
    }

    /* Cfg2 inter-cluster links: SCP si0_mmap.h and deployed Zephyr DTS. */
    for (unsigned i = 0; i < 2; i++) {
        const char *name = i ? "si1-to-si0" : "si0-to-si1";
        SysBusDevice *bus = rom_mhu(parent, name, 8, false);

        memory_region_add_subregion(si_root, i ? 0x39200000 : 0x38200000,
                                    sysbus_mmio_get_region(bus, 0));
        memory_region_add_subregion(si_root, i ? 0x38240000 : 0x39240000,
                                    sysbus_mmio_get_region(bus, 1));
        sysbus_connect_irq(bus, 0, zena_si_get_irq(si, i ? 82 : 106));
        sysbus_connect_irq(bus, 1, zena_si_get_irq(si, i ? 107 : 83));
    }

    for (unsigned i = 0; i < 2; i++) {
        const char *name = i ? "rse-to-ap-secure" : "ap-to-rse-secure";
        SysBusDevice *bus = rom_mhu(parent, name, 4, false);
        unsigned rse_frame = i ? 0 : 1;
        MemoryRegion *host = sysbus_mmio_get_region(bus, 1 - rse_frame);
        AddressSpace *host_as = g_new0(AddressSpace, 1);

        zena_rse_map_secure_mmio(rse, sysbus_mmio_get_region(bus, rse_frame),
                                 i ? 0x501a0000 : 0x501b0000, name);
        address_space_init(host_as, host, name);
        zena_fabric_export(fabric, name,
                           i ? 0x300001b630000ULL : 0x300001b600000ULL,
                           host, 0, 0x10000, ZENA_FABRIC_SECURE);
        address_space_destroy_free(host_as);
        sysbus_connect_irq(bus, rse_frame, zena_rse_get_irq(rse, i ? 44 : 45));
        zena_rse_register_reset_device(rse, DEVICE(bus));
        /* shortcut: AP Secure firmware polls this link; no AP IRQ is routed. */
    }
}
