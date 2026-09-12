/*
 * Arm DSU-120AE r0p1 cluster control programming model.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/misc/arm-dsu120ae.h"
#include "hw/misc/arm-dsu120ae-pmu.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/bitops.h"

static ResettablePhases parent_phases;

uint64_t arm_dsu120ae_control_read(ARMDSU120AEState *s, unsigned offset)
{
    switch (offset) {
    case 0:
        return 1; /* r0p1, TRM 107721 A.1.2. */
    case 8:
    case 0x58: /* Auxiliary controls are reserved for Arm internal use. */
    case 0x68:
        return 0;
    case 0x50:
        /*
         * Functional configuration: one node/slice, four-way snoop filter,
         * one CHI requester, ECC, no L3, ACP or peripheral port. TCG does
         * not model the snoop filter or cache timing.
         */
        return BIT_ULL(61) | (9ULL << 55) | BIT_ULL(51) | BIT(17) |
               BIT(14) | ((s->num_cores - 1) << 4) | (s->num_cores - 1);
    case 0x10:
    case 0x28 ... 0x48:
    case 0x60:
    case 0x80:
    case 0x88:
    case 0x90:
        return s->control[offset / 8];
    default:
        return 0;
    }
}

void arm_dsu120ae_control_write(ARMDSU120AEState *s, unsigned offset,
                              uint64_t value)
{
    uint64_t mask;

    switch (offset) {
    case 0x10:
        mask = (1ULL << s->num_cores) - 1;
        mask = (mask << 48) | (mask << 32) | UINT32_MAX;
        break;
    case 0x28 ... 0x40:
    case 0x90:
        mask = UINT32_MAX;
        break;
    case 0x48:
        mask = 0xffff;
        break;
    case 0x60:
        mask = 0x3c00001f87f2ULL;
        break;
    case 0x80:
        s->control[offset / 8] = (value & 1) | 0x400;
        return;
    case 0x88:
        mask = 0xf;
        break;
    default:
        return;
    }
    /* ponytail: programming state only; add cache/PPU effects with a model. */
    s->control[offset / 8] = value & mask;
}

static MemTxResult control_read(void *opaque, hwaddr offset, uint64_t *value,
                                unsigned size, MemTxAttrs attrs)
{
    *value = 0;
    if (attrs.secure || attrs.unspecified) {
        *value = arm_dsu120ae_control_read(opaque, offset & ~7ULL);
        *value >>= (offset & 7) * 8;
    }
    return MEMTX_OK;
}

static MemTxResult control_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size, MemTxAttrs attrs)
{
    ARMDSU120AEState *s = opaque;
    unsigned reg = offset & ~7ULL;

    if (attrs.secure || attrs.unspecified) {
        if (size == 4) {
            value = deposit64(arm_dsu120ae_control_read(s, reg),
                              (offset & 7) * 8, 32, value);
        }
        arm_dsu120ae_control_write(s, reg, value);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps control_ops = {
    .read_with_attrs = control_read,
    .write_with_attrs = control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static void dsu120ae_reset_hold(Object *obj, ResetType type)
{
    ARMDSU120AEState *s = ARM_DSU120AE(obj);

    if (parent_phases.hold) {
        parent_phases.hold(obj, type);
    }
    memset(s->control, 0, sizeof(s->control));
    memset(s->pwrdn, 0, sizeof(s->pwrdn));
    s->control[0x10 / 8] = 0xa40170;
    s->control[0x48 / 8] = 0xeebe;
    s->control[0x60 / 8] = 0x340000000552ULL;
    s->control[0x80 / 8] = 0x400;
    s->ppstart = s->ppend = s->l3hit = s->l3miss = 0;
}

static void dsu120ae_realize(DeviceState *dev, Error **errp)
{
    ARMDSU120AEState *s = ARM_DSU120AE(dev);

    if (!s->num_cores || s->num_cores > 14) {
        error_setg(errp, "DSU-120AE requires between 1 and 14 cores");
        return;
    }
    qdev_prop_set_uint64(s->pmu, "affinity", s->parent_obj.affinity);
    sysbus_realize(SYS_BUS_DEVICE(s->pmu), errp);
}

static const VMStateDescription vmstate_dsu120ae = {
    .name = "arm-dsu-120ae",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(parent_obj, ARMDSU120AEState, 0,
                       vmstate_arm_dsu_ras, ARMDSURASState),
        VMSTATE_UINT32_EQUAL(num_cores, ARMDSU120AEState),
        VMSTATE_UINT64_ARRAY(control, ARMDSU120AEState, 19),
        VMSTATE_UINT64_ARRAY(pwrdn, ARMDSU120AEState, 14),
        VMSTATE_UINT64(ppstart, ARMDSU120AEState),
        VMSTATE_UINT64(ppend, ARMDSU120AEState),
        VMSTATE_UINT64(l3hit, ARMDSU120AEState),
        VMSTATE_UINT64(l3miss, ARMDSU120AEState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property dsu120ae_properties[] = {
    DEFINE_PROP_UINT32("num-cores", ARMDSU120AEState, num_cores, 1),
};

static void dsu120ae_init(Object *obj)
{
    ARMDSU120AEState *s = ARM_DSU120AE(obj);

    s->parent_obj.dsu120ae = true;
    s->pmu = qdev_new(TYPE_ARM_DSU120AE_PMU);
    object_property_add_child(obj, "pmu", OBJECT(s->pmu));
    object_unref(OBJECT(s->pmu));
    memory_region_init_io(&s->control_mmio, obj, &control_ops, s,
                          "arm-dsu-120ae-control", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->control_mmio);
}

static void dsu120ae_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    resettable_class_set_parent_phases(rc, NULL, dsu120ae_reset_hold,
                                       NULL, &parent_phases);
    dc->realize = dsu120ae_realize;
    dc->vmsd = &vmstate_dsu120ae;
    device_class_set_props(dc, dsu120ae_properties);
}

static const TypeInfo dsu120ae_type = {
    .name = TYPE_ARM_DSU120AE,
    .parent = TYPE_ARM_DSU_RAS,
    .instance_size = sizeof(ARMDSU120AEState),
    .instance_init = dsu120ae_init,
    .class_init = dsu120ae_class_init,
};

static void dsu120ae_register_types(void)
{
    type_register_static(&dsu120ae_type);
}
type_init(dsu120ae_register_types)
