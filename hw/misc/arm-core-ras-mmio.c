/* Cortex-A720AE external RAS view. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "target/arm/cpu.h"
#include "hw/misc/arm-dsu-ras.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/module.h"

#define TYPE_ARM_CORE_RAS_MMIO "arm-core-ras-mmio"
OBJECT_DECLARE_SIMPLE_TYPE(ARMCoreRASMMIOState, ARM_CORE_RAS_MMIO)

struct ARMCoreRASMMIOState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    ARMCPU *cpu;
};

static uint64_t arm_core_ras_read(void *opaque, hwaddr offset, unsigned size)
{
    ARMCoreRASMMIOState *s = opaque;
    enum ARMRASErrorRegister reg;
    uint32_t midr = GET_IDREG(&s->cpu->isar, MIDR);
    uint32_t iidr = (extract32(midr, 4, 12) << 20) |
                    (extract32(midr, 20, 4) << 16) |
                    (extract32(midr, 0, 4) << 12) | 0x43b;

    if (arm_ras_mmio_register(offset, &reg)) {
        return arm_cpu_ras_read(s->cpu, reg) >> ((offset & 4) * 8);
    }
    if (offset == 0xe00) {
        return !!(arm_cpu_ras_read(s->cpu, ARM_RAS_STATUS) & BIT(30));
    }
    return arm_ras_mmio_id(offset, iidr, s->cpu->mp_affinity | BIT(31));
}

static void arm_core_ras_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    ARMCoreRASMMIOState *s = opaque;
    enum ARMRASErrorRegister reg;

    if (!arm_ras_mmio_register(offset, &reg)) {
        return;
    }
    if (size == 4) {
        uint64_t old = arm_cpu_ras_read(s->cpu, reg);

        if (reg == ARM_RAS_STATUS) {
            old &= ~0xfff80000ULL;
        }
        value = deposit64(old, (offset & 4) * 8, 32, value);
    }
    arm_cpu_ras_write(s->cpu, reg, value);
}

static MemTxResult arm_core_ras_read_attrs(void *opaque, hwaddr offset,
                                          uint64_t *value, unsigned size,
                                          MemTxAttrs attrs)
{
    *value = (attrs.secure || attrs.unspecified) ?
             arm_core_ras_read(opaque, offset, size) : 0;
    return MEMTX_OK;
}

static MemTxResult arm_core_ras_write_attrs(void *opaque, hwaddr offset,
                                           uint64_t value, unsigned size,
                                           MemTxAttrs attrs)
{
    if (attrs.secure || attrs.unspecified) {
        arm_core_ras_write(opaque, offset, value, size);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps arm_core_ras_ops = {
    .read_with_attrs = arm_core_ras_read_attrs,
    .write_with_attrs = arm_core_ras_write_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static void arm_core_ras_realize(DeviceState *dev, Error **errp)
{
    ARMCoreRASMMIOState *s = ARM_CORE_RAS_MMIO(dev);

    if (!s->cpu || !s->cpu->ras_timer) {
        error_setg(errp, "arm-core-ras-mmio requires a RAS-enabled CPU");
    }
}

static void arm_core_ras_init(Object *obj)
{
    ARMCoreRASMMIOState *s = ARM_CORE_RAS_MMIO(obj);

    memory_region_init_io(&s->mmio, obj, &arm_core_ras_ops, s,
                          TYPE_ARM_CORE_RAS_MMIO, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static const Property arm_core_ras_properties[] = {
    DEFINE_PROP_LINK("cpu", ARMCoreRASMMIOState, cpu, TYPE_ARM_CPU, ARMCPU *),
};

static void arm_core_ras_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->user_creatable = false;
    dc->realize = arm_core_ras_realize;
    device_class_set_props(dc, arm_core_ras_properties);
    /* The CPU owns all record state, reset, timers and migration. */
}

static const TypeInfo arm_core_ras_type = {
    .name = TYPE_ARM_CORE_RAS_MMIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMCoreRASMMIOState),
    .instance_init = arm_core_ras_init,
    .class_init = arm_core_ras_class_init,
};

static void arm_core_ras_register_types(void)
{
    type_register_static(&arm_core_ras_type);
}
type_init(arm_core_ras_register_types)
