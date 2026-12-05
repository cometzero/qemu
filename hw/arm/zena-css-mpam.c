/*
 * Cfg2 MPAM cache allocation and occupancy control frames.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/host-utils.h"
#include "hw/arm/zena-css-full.h"
#include "hw/arm/zena-css-fabric.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_ZENA_MSC "zena-mpam-msc"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaMSC, ZENA_MSC)

typedef enum {
    MSC_DSU,
    MSC_SLC,
    MSC_SMMU,
} ZenaMSCKind;

typedef struct {
    uint16_t partid_max;
    uint16_t cpbm_mask;
    /* CMAX is a 16-bit fraction with the implemented bits left-aligned. */
    uint16_t cmax_mask;
    unsigned monitors;
} ZenaMSCConfig;

static const ZenaMSCConfig msc_config[] = {
    [MSC_DSU] = { .partid_max = 63, .cpbm_mask = 0xff },
    [MSC_SLC] = { .partid_max = 63, .cpbm_mask = 0xffff,
                  .cmax_mask = 0xfe00, .monitors = 8 },
    [MSC_SMMU] = { .partid_max = 511, .cmax_mask = 0xff00, .monitors = 1 },
};

struct ZenaMSC {
    SysBusDevice parent_obj;
    MemoryRegion regs;
    const ZenaMSCConfig *cfg;
    uint16_t partid;
    uint16_t monitor;
    uint16_t cpbm[512];
    uint16_t cmax[512];
    uint32_t filter[8];
    uint32_t ctl[8];
};

static uint64_t msc_read(void *opaque, hwaddr addr, unsigned size)
{
    ZenaMSC *s = opaque;
    bool valid_part = s->partid <= s->cfg->partid_max;
    bool valid_mon = s->monitor < s->cfg->monitors;

    switch (addr) {
    case 0: /* MPAMF_IDR */
        return s->cfg->partid_max | BIT(16) |
               (s->cfg->cpbm_mask ? BIT(25) : 0) |
               (s->cfg->cmax_mask ? BIT(24) | BIT(30) : 0);
    case 0x20: /* MPAMF_AIDR */
        return 0x11;
    case 0x30: /* MPAMF_CPOR_IDR */
        return ctpop16(s->cfg->cpbm_mask);
    case 0x38: /* MPAMF_CCAP_IDR */
        return ctpop16(s->cfg->cmax_mask);
    case 0x80: /* MPAMF_MSMON_IDR */
        return s->cfg->monitors ? BIT(16) : 0;
    case 0x88: /* MPAMF_CSUMON_IDR */
        return s->cfg->monitors;
    case 0x100: /* MPAMCFG_PART_SEL */
        return s->partid;
    case 0x108: /* MPAMCFG_CMAX */
        return valid_part ? s->cmax[s->partid] : 0;
    case 0x1000: /* MPAMCFG_CPBM */
        return valid_part ? s->cpbm[s->partid] : 0;
    case 0x800: /* MSMON_CFG_MON_SEL */
        return s->monitor;
    case 0x810: /* MSMON_CFG_CSU_FLT */
        return valid_mon ? s->filter[s->monitor] : 0;
    case 0x818: /* MSMON_CFG_CSU_CTL */
        return valid_mon ? s->ctl[s->monitor] | 0x43 : 0;
    default:
        /* As on the FVP, MSMON_CSU has no occupancy data source. */
        return 0;
    }
}

static void msc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    ZenaMSC *s = opaque;

    switch (addr) {
    case 0x100:
        s->partid = value;
        break;
    case 0x108:
        if (s->partid <= s->cfg->partid_max) {
            s->cmax[s->partid] = value & s->cfg->cmax_mask;
        }
        break;
    case 0x1000:
        if (s->partid <= s->cfg->partid_max) {
            s->cpbm[s->partid] = value & s->cfg->cpbm_mask;
        }
        break;
    case 0x800:
        if (s->cfg->monitors) {
            s->monitor = value;
        }
        break;
    case 0x810:
        if (s->monitor < s->cfg->monitors) {
            s->filter[s->monitor] = value & (s->cfg->partid_max | BIT(16));
        }
        break;
    case 0x818:
        if (s->monitor < s->cfg->monitors) {
            s->ctl[s->monitor] = value & (BIT(31) | BIT(17) | BIT(16));
        }
        break;
    }
}

static const MemoryRegionOps msc_ops = {
    .read = msc_read,
    .write = msc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void msc_reset(Object *obj, ResetType type)
{
    ZenaMSC *s = ZENA_MSC(obj);

    s->partid = s->monitor = 0;
    for (unsigned i = 0; i <= s->cfg->partid_max; i++) {
        s->cpbm[i] = s->cfg->cpbm_mask;
        s->cmax[i] = s->cfg->cmax_mask;
    }
    memset(s->filter, 0, sizeof(s->filter));
    memset(s->ctl, 0, sizeof(s->ctl));
}

static void msc_realize(DeviceState *dev, Error **errp)
{
    ZenaMSC *s = ZENA_MSC(dev);

    /* The SLC CPBM page is adjacent to the HN's MPAM feature page. */
    memory_region_init_io(&s->regs, OBJECT(dev), &msc_ops, s, "mpam-msc",
                          s->cfg->cpbm_mask ? 0x2000 : 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->regs);
}

static const VMStateDescription vmstate_msc = {
    .name = TYPE_ZENA_MSC,
    .unmigratable = true,
};

static void msc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = msc_realize;
    dc->user_creatable = false;
    dc->vmsd = &vmstate_msc;
    RESETTABLE_CLASS(oc)->phases.hold = msc_reset;
}

static const TypeInfo msc_type = {
    .name = TYPE_ZENA_MSC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaMSC),
    .class_init = msc_class_init,
};

static void msc_register_types(void)
{
    type_register_static(&msc_type);
}
type_init(msc_register_types)

static void msc_create(Object *parent, MemoryRegion *root, hwaddr base,
                       ZenaMSCKind kind)
{
    DeviceState *dev = qdev_new(TYPE_ZENA_MSC);
    g_autofree char *name = g_strdup_printf("mpam-msc@%" HWADDR_PRIx, base);
    ZenaMSC *s = ZENA_MSC(dev);

    s->cfg = &msc_config[kind];
    object_property_add_child(parent, name, OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    /* SLC MSC pages are inside the CMN node's configuration aperture. */
    memory_region_add_subregion_overlap(root, base, &s->regs, 1);
}

static void export_cmn_region(ZenaFabric *fabric, MemoryRegion *root,
                              hwaddr base, hwaddr size)
{
    g_autofree char *name = g_strdup_printf("ap-cmn-%" HWADDR_PRIx, base);

    zena_fabric_export(fabric, name, base, root, base, size,
                       ZENA_FABRIC_SECURE);
}

void zena_cfg2_mpam_create(Object *parent, MemoryRegion *root,
                           ZenaFabric *fabric, unsigned ncpu)
{
    hwaddr cursor = 0x100000000ULL;

    for (unsigned i = 0; i < ncpu / 4; i++) {
        msc_create(parent, root, 0x141010000ULL + i * 0x4000000, MSC_DSU);
    }
    for (unsigned i = 0; i < 8; i++) {
        hwaddr base = 0x102491000ULL + i / 2 * 0x2000000 + i % 2 * 0x400000;

        msc_create(parent, root, base, MSC_SLC);
        /* Keep both the HN and MSC accessible through the secure SMD view. */
        export_cmn_region(fabric, root, cursor, base - cursor);
        export_cmn_region(fabric, root, base, 0x2000);
        cursor = base + 0x2000;
    }
    export_cmn_region(fabric, root, cursor, 0x140000000ULL - cursor);
    msc_create(parent, root, 0x1c0050000, MSC_SMMU);
    for (unsigned i = 0; i < 5; i++) {
        msc_create(parent, root, 0x1c0140000ULL + i * 0x80000, MSC_SMMU);
    }
}
