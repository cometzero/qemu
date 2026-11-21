/*
 * Zena CSS NI-710AE FMU endpoints, for local reference firmware experiments.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Arm NI-710AE TRM 102756_0002_05, sections 2.9 and 15.11.
 * Endpoint lists and critical vector follow the FVP Zena Cfg2 configuration.
 * Software injection reports a fault; it does not corrupt interconnect data.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/zena-ni710ae-fmu.h"

#define TYPE_ZENA_NI_FMU "zena-ni710ae-fmu"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaNIFMU, ZENA_NI_FMU)

#define RECORDS 45
#define ST_V BIT(30)
#define ST_UE BIT(29)
#define ST_OF BIT(27)
#define ST_CI BIT(19)
#define ST_W1C 0x6f380000U
#define CT_MASK 0x210d
#define SM_MASK 0x3ffff

struct ZenaNIFMU {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq[3];
    uint32_t profile;
    const uint32_t *nodes;
    unsigned count;
    uint32_t ctl, status[RECORDS], enable[RECORDS];
    uint8_t syndrome[RECORDS];
    uint64_t sminfo;
    bool unlocked;
    hwaddr paired_half;
};

/* ERR_MISC0 endpoint IDs, read from the configured FVP FMU record tables. */
static const uint32_t cluster_nodes[] = {
    0x4, 0x10004, 0x20004, 0x5, 0x10005, 0x20009, 0x30009,
    0x80006, 0x90006, 0xa0006, 0xb0006, 0x61,
};
static const uint32_t sysctrl_nodes[] = {
    0x4, 0x10004, 0x20004, 0x5, 0x10005, 0x20005, 0x30005,
    0x40005, 0x50005, 0x60005, 0x70005, 0x80005, 0x90005,
    0xa0005, 0xb0005, 0xc0009, 0x110006, 0x120006, 0x130006,
    0x140006, 0x61,
};
static const uint32_t smd_nodes[] = {
    0x4, 0x10004, 0x20004, 0x30004, 0x40004, 0x50004,
    0x5, 0x10005, 0x20005, 0x30005, 0x40005, 0x50005, 0x60005,
    0x70009, 0x80009, 0x90009, 0xa0009, 0xb0009, 0x130006,
    0x140006, 0x150006, 0x160006, 0x170006, 0x61,
};

static const uint32_t si_primary_nodes[] = {
    0x4, 0x10004, 0x20004, 0x30004, 0x40004, 0x50004, 0x60004,
    0x70004, 0x80004, 0x5, 0x10005, 0x20005, 0x30005, 0x40005,
    0x50005, 0x60005, 0x70005, 0x80005, 0x90005, 0xa0005,
    0xb0005, 0xc0005, 0xd0005, 0xe0005, 0xf0005, 0x100005,
    0x110009, 0x120009, 0x130009, 0x140009, 0x150009, 0x160009,
    0x170009, 0x180009, 0x190009, 0x1a0009, 0x1b0009, 0x1c0009,
    0x1d0009, 0x280006, 0x290006, 0x2a0006, 0x2b0006, 0x2c0006, 0x61,
};

static int ni_fmu_selected(ZenaNIFMU *s)
{
    for (unsigned i = 0; i < s->count; i++) {
        if (s->sminfo == s->nodes[i]) {
            return i;
        }
    }
    return -1;
}

static void ni_fmu_update(ZenaNIFMU *s)
{
    bool cri = false, eri = false, fhi = false;

    for (unsigned i = 0; i < s->count; i++) {
        uint32_t st = s->status[i];

        if (!(st & ST_V)) {
            continue;
        }
        cri |= (st & ST_CI) && (s->ctl & BIT(13));
        eri |= (st & ST_UE) && (s->ctl & BIT(2));
        fhi |= (st & ST_UE) && (s->ctl & BIT(3));
        fhi |= (st & 0xff00) == (14 << 8) && (s->ctl & BIT(8));
    }
    qemu_set_irq(s->irq[0], cri);
    qemu_set_irq(s->irq[1], eri);
    qemu_set_irq(s->irq[2], fhi);
}

static void ni_fmu_record(ZenaNIFMU *s, int n, unsigned mechanism)
{
    uint32_t status;

    if (n < 0 || mechanism >= 18 || !(s->ctl & 1) ||
        !(s->enable[n] & BIT(mechanism))) {
        return;
    }
    /* SI primary additionally classifies APU faults as noncritical. */
    status = ST_V | (mechanism << 8);
    if (mechanism != 14) {
        status |= ST_UE;
        if (s->profile != ZENA_NI_FMU_SI_PRIMARY || mechanism != 10) {
            status |= ST_CI;
        }
    }
    if (s->status[n] & ST_V) {
        /* FVP Cfg2 retains its first report until software acknowledges it. */
        s->status[n] |= ST_OF;
    } else {
        s->status[n] = status;
        s->syndrome[n] = mechanism;
    }
    ni_fmu_update(s);
}

void zena_ni710ae_fmu_report(DeviceState *dev, uint32_t node,
                            unsigned mechanism)
{
    ZenaNIFMU *s = ZENA_NI_FMU(dev);

    for (unsigned i = 0; i < s->count; i++) {
        if (s->nodes[i] == node) {
            ni_fmu_record(s, i, mechanism);
            return;
        }
    }
}

static MemTxResult ni_fmu_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    ZenaNIFMU *s = opaque;
    unsigned n = addr / 64;
    int selected = ni_fmu_selected(s);

    *value = 0;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr < s->count * 64) {
        switch (addr & 63) {
        case 0:
            *value = n ? 1 : 0x8008a2;
            break;
        case 8:
            *value = n ? 0 : s->ctl;
            break;
        case 0x10:
            *value = s->status[n] | !!(s->status[n] & ST_V);
            break;
        case 0x20:
            *value = s->nodes[n];
            break;
        }
        return MEMTX_OK;
    }
    switch (addr) {
    case 0xe000:
    case 0xe004:
        for (unsigned i = 0; i < s->count; i++) {
            if (i / 32 == (addr - 0xe000) / 4) {
                *value |= (uint32_t)!!(s->status[i] & ST_V) << (i % 32);
            }
        }
        break;
    case 0xe100:
        *value = 0x43d1043b;
        break;
    case 0xe200:
        *value = s->unlocked ? 0xbe : 0;
        break;
    case 0xe204:
        *value = selected < 0 ? 0 : s->enable[selected];
        break;
    case 0xe210:
        *value = (uint32_t)s->sminfo;
        break;
    case 0xe214:
        *value = s->sminfo >> 32;
        break;
    case 0xffbc:
        *value = 0x47710a00;
        break;
    case 0xffc8:
        *value = s->count;
        break;
    default:
        if (addr >= 0xffd0) {
            static const uint8_t id[] = {
                0x44, 0, 0, 0, 0x3d, 0xb4, 0x1b, 0, 0xd, 0xf0, 5, 0xb1,
            };

            *value = id[(addr - 0xffd0) / 4];
        }
        break;
    }
    return MEMTX_OK;
}

static bool ni_fmu_wide(hwaddr addr)
{
    return addr == 8 || addr == 12 || addr == 0xe210 || addr == 0xe214 ||
           (addr < RECORDS * 64 &&
            ((addr & 63) == 0x10 || (addr & 63) == 0x14 ||
             (addr & 63) == 0x20 || (addr & 63) == 0x24));
}

static MemTxResult ni_fmu_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    ZenaNIFMU *s = opaque;
    unsigned n = addr / 64;
    bool unlocked = s->unlocked;

    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr == 0xe200) {
        s->unlocked = (value & 0xff) == 0xbe;
        s->paired_half = UINT64_MAX;
        return MEMTX_OK;
    }
    s->unlocked = false;
    if (!unlocked && addr != s->paired_half) {
        s->paired_half = UINT64_MAX;
        return MEMTX_OK;
    }
    /* A split 64-bit APB write needs only one key, in either word order. */
    s->paired_half = unlocked && ni_fmu_wide(addr) ? addr ^ 4 : UINT64_MAX;
    if (addr == 8) {
        s->ctl = value & CT_MASK;
    } else if (n < s->count && (addr & 63) == 0x10) {
        if (s->profile == ZENA_NI_FMU_SI_PRIMARY) {
            /* FVP SI: W1C mirror; V clear retains the first syndrome. */
            if (s->status[n] & ST_V) {
                if (value & ST_V) {
                    s->status[n] = s->syndrome[n] << 8;
                } else {
                    s->status[n] &= ~(value & (ST_W1C | 0xff00));
                }
            }
        } else {
            s->status[n] &= ~(value & ST_W1C);
            s->status[n] = (s->status[n] & ~0xff00U) | (value & 0xff00);
        }
    } else if (addr == 0xe210) {
        s->sminfo = (s->sminfo & 0xffffffff00000000ULL) | (uint32_t)value;
    } else if (addr == 0xe214) {
        s->sminfo = (s->sminfo & 0xffffffff) | ((value & 0x3fffffff) << 32);
    } else if (addr == 0xe204) {
        int selected = ni_fmu_selected(s);

        if (selected >= 0) {
            s->enable[selected] = value & SM_MASK;
        }
    } else if (addr == 0xe208) {
        ni_fmu_record(s, ni_fmu_selected(s), value & 63);
    }
    ni_fmu_update(s);
    return MEMTX_OK;
}

static const MemoryRegionOps ni_fmu_ops = {
    .read_with_attrs = ni_fmu_read,
    .write_with_attrs = ni_fmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void ni_fmu_reset(Object *obj, ResetType type)
{
    ZenaNIFMU *s = ZENA_NI_FMU(obj);

    s->ctl = 1;
    s->sminfo = 0;
    s->unlocked = false;
    s->paired_half = UINT64_MAX;
    memset(s->status, 0, sizeof(s->status));
    memset(s->syndrome, 0, sizeof(s->syndrome));
    memset(s->enable, 0, sizeof(s->enable));
    ni_fmu_update(s);
}

static void ni_fmu_realize(DeviceState *dev, Error **errp)
{
    ZenaNIFMU *s = ZENA_NI_FMU(dev);

    switch (s->profile) {
    case ZENA_NI_FMU_CLUSTER:
        s->nodes = cluster_nodes;
        s->count = ARRAY_SIZE(cluster_nodes);
        break;
    case ZENA_NI_FMU_SYSCTRL:
        s->nodes = sysctrl_nodes;
        s->count = ARRAY_SIZE(sysctrl_nodes);
        break;
    case ZENA_NI_FMU_SMD:
        s->nodes = smd_nodes;
        s->count = ARRAY_SIZE(smd_nodes);
        break;
    case ZENA_NI_FMU_SI_PRIMARY:
        s->nodes = si_primary_nodes;
        s->count = ARRAY_SIZE(si_primary_nodes);
        break;
    default:
        error_setg(errp, "Invalid Zena NI FMU profile");
    }
}

static void ni_fmu_init(Object *obj)
{
    ZenaNIFMU *s = ZENA_NI_FMU(obj);

    memory_region_init_io(&s->mmio, obj, &ni_fmu_ops, s, "ni-fmu", 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (unsigned i = 0; i < 3; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
}

static const Property ni_fmu_properties[] = {
    DEFINE_PROP_UINT32("profile", ZenaNIFMU, profile, ZENA_NI_FMU_CLUSTER),
};

static void ni_fmu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ni_fmu_realize;
    dc->user_creatable = false;
    device_class_set_props(dc, ni_fmu_properties);
    RESETTABLE_CLASS(klass)->phases.hold = ni_fmu_reset;
}

static const TypeInfo ni_fmu_type = {
    .name = TYPE_ZENA_NI_FMU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaNIFMU),
    .instance_init = ni_fmu_init,
    .class_init = ni_fmu_class_init,
};

static void ni_fmu_register_types(void)
{
    type_register_static(&ni_fmu_type);
}
type_init(ni_fmu_register_types)

DeviceState *zena_ni710ae_fmu_create(Object *parent, const char *name,
                                   ZenaNIFMUProfile profile)
{
    DeviceState *dev = qdev_new(TYPE_ZENA_NI_FMU);

    object_property_add_child(parent, name, OBJECT(dev));
    qdev_prop_set_uint32(dev, "profile", profile);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    return dev;
}
