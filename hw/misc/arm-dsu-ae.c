/*
 * DSU-120AE reset-time configuration view, without physical DCLS simulation.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/arm-dsu-ae.h"
#include "target/arm/cpu.h"
#include "qemu/module.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(ARMDSUAEState, ARM_DSU_AE)

struct ARMDSUAEState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t mode;
    uint32_t first_cpu_index;
    uint32_t num_cpus;
    bool write_unlocked;
};

static uint64_t arm_dsu_ae_read(void *opaque, hwaddr offset, unsigned size)
{
    ARMDSUAEState *s = opaque;
    uint64_t value = 0;
    bool locked = s->mode == ARM_DSU_AE_LOCK;
    bool cluster_locked = s->mode != ARM_DSU_AE_SPLIT;
    unsigned int i;

    switch (offset & ~7ULL) {
    case 0x00:
        value = 5; /* Mixed-configuration. */
        break;
    case 0x08:
        value = cluster_locked;
        break;
    case 0x10:
        /* This view has no PPU: a running core keeps its cluster on. */
        for (i = 0; i < s->num_cpus; i++) {
            ARMCPU *cpu = ARM_CPU(qemu_get_cpu(s->first_cpu_index + i));

            if (cpu->power_state != PSCI_OFF) {
                value = cluster_locked ? 1 : 4;
                break;
            }
        }
        break;
    case 0x20:
        for (i = 0; i < s->num_cpus; i++) {
            value |= (uint64_t)(i & 1 ? 7 : 5) << (i * 4);
        }
        break;
    case 0x30:
        for (i = 0; i < s->num_cpus; i++) {
            value |= (uint64_t)locked << (i * 4);
        }
        break;
    case 0x40:
        for (i = 0; i < s->num_cpus; i++) {
            ARMCPU *cpu = ARM_CPU(qemu_get_cpu(s->first_cpu_index + i));

            if (locked && (i & 1)) {
                ARMCPU *primary =
                    ARM_CPU(qemu_get_cpu(s->first_cpu_index + i - 1));

                if (primary->power_state != PSCI_OFF) {
                    value |= 3ULL << (i * 4);
                }
                continue;
            }
            if (cpu->power_state != PSCI_OFF) {
                value |= (uint64_t)(locked ? 1 : 4) << (i * 4);
            }
        }
        break;
    }
    return value >> ((offset & 4) * 8);
}

static MemTxResult arm_dsu_ae_read_attrs(void *opaque, hwaddr offset,
                                        uint64_t *value, unsigned size,
                                        MemTxAttrs attrs)
{
    *value = (attrs.secure || attrs.unspecified) ?
        arm_dsu_ae_read(opaque, offset, size) : 0;
    return MEMTX_OK;
}

static MemTxResult arm_dsu_ae_write_attrs(void *opaque, hwaddr offset,
                                         uint64_t value, unsigned size,
                                         MemTxAttrs attrs)
{
    ARMDSUAEState *s = opaque;

    if (!attrs.secure && !attrs.unspecified) {
        return MEMTX_OK;
    }
    if ((offset & ~7ULL) == 0x60) {
        if (!(offset & 4)) {
            s->write_unlocked = (value & 0xff) == 0xba;
        }
        return MEMTX_OK;
    }
    if (!s->write_unlocked) {
        return MEMTX_ERROR;
    }
    /* Mixed-configuration uses one key per successful register write. */
    s->write_unlocked = false;
    /* Mode registers remain read-only even after unlocking. */
    return MEMTX_OK;
}

static void arm_dsu_ae_reset(DeviceState *dev)
{
    ARM_DSU_AE(dev)->write_unlocked = false;
}

static const VMStateDescription vmstate_arm_dsu_ae = {
    .name = TYPE_ARM_DSU_AE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(mode, ARMDSUAEState),
        VMSTATE_UINT32_EQUAL(first_cpu_index, ARMDSUAEState),
        VMSTATE_UINT32_EQUAL(num_cpus, ARMDSUAEState),
        VMSTATE_BOOL(write_unlocked, ARMDSUAEState),
        VMSTATE_END_OF_LIST()
    },
};

static const MemoryRegionOps arm_dsu_ae_ops = {
    .read_with_attrs = arm_dsu_ae_read_attrs,
    .write_with_attrs = arm_dsu_ae_write_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static void arm_dsu_ae_init(Object *obj)
{
    ARMDSUAEState *s = ARM_DSU_AE(obj);

    memory_region_init_io(&s->mmio, obj, &arm_dsu_ae_ops, s,
                          TYPE_ARM_DSU_AE, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static const Property arm_dsu_ae_properties[] = {
    DEFINE_PROP_UINT32("mode", ARMDSUAEState, mode, ARM_DSU_AE_HYBRID),
    DEFINE_PROP_UINT32("first-cpu", ARMDSUAEState, first_cpu_index, 0),
    DEFINE_PROP_UINT32("num-cpus", ARMDSUAEState, num_cpus, 2),
};

static void arm_dsu_ae_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->user_creatable = false;
    dc->vmsd = &vmstate_arm_dsu_ae;
    device_class_set_legacy_reset(dc, arm_dsu_ae_reset);
    device_class_set_props(dc, arm_dsu_ae_properties);
}

static const TypeInfo arm_dsu_ae_type = {
    .name = TYPE_ARM_DSU_AE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMDSUAEState),
    .instance_init = arm_dsu_ae_init,
    .class_init = arm_dsu_ae_class_init,
};

static void arm_dsu_ae_register_types(void)
{
    type_register_static(&arm_dsu_ae_type);
}
type_init(arm_dsu_ae_register_types)
