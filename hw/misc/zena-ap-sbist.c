/*
 * Zena AP SBIST: limited firmware-facing FVP compatibility.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * FVP Zena CSS Cfg2 cold-reset observations: FCTLR=160<<32, SIDR=0x41000000,
 * FPIR/FFMIR/SOR=0. The reference TF-A PFDI_ERROR path writes 64-bit FCTLR=4.
 * Repeating that store, without a clear, produces another FMU ERR_IN event.
 *
 * Only this fault-injection path and diagnostic readback are implemented.
 * This is not an SBIST algorithm, watchdog, CSR mirror or safety model.
 * Other widths, operations and security attributes remain unsupported.
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/misc/zena-ap-sbist.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(ZenaAPSBIST, ZENA_AP_SBIST)

struct ZenaAPSBIST {
    SysBusDevice parent_obj;
    MemoryRegion regs;
    qemu_irq fault;
    uint64_t fctlr;
};

#define SBIST_FCTLR_RESET (UINT64_C(160) << 32)
#define SBIST_FAIL UINT64_C(4)

static bool sbist_access(hwaddr addr, unsigned size, MemTxAttrs attrs)
{
    /* Unspecified attributes are used by QEMU debug/qtest accesses only. */
    return size == 8 && !(addr & 7) &&
           (attrs.unspecified || attrs.secure);
}

static MemTxResult sbist_read(void *opaque, hwaddr addr, uint64_t *value,
                             unsigned size, MemTxAttrs attrs)
{
    ZenaAPSBIST *s = opaque;

    *value = 0;
    if (!sbist_access(addr, size, attrs)) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0: /* FCTLR */
        *value = s->fctlr;
        break;
    case 8: /* FPIR */
    case 16: /* FFMIR */
    case 32: /* SOR */
        break;
    case 24: /* SIDR */
        *value = 0x41000000;
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult sbist_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size, MemTxAttrs attrs)
{
    ZenaAPSBIST *s = opaque;

    if (!sbist_access(addr, size, attrs) || addr || value != SBIST_FAIL) {
        return MEMTX_ERROR;
    }
    s->fctlr = value;
    /* Pulse models the observed repeatable event, not physical pulse timing. */
    qemu_irq_pulse(s->fault);
    return MEMTX_OK;
}

static const MemoryRegionOps sbist_ops = {
    .read_with_attrs = sbist_read,
    .write_with_attrs = sbist_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 8, .max_access_size = 8 },
    .impl = { .min_access_size = 8, .max_access_size = 8 },
};

static void sbist_reset_enter(Object *obj, ResetType type)
{
    ZENA_AP_SBIST(obj)->fctlr = SBIST_FCTLR_RESET;
}

static void sbist_reset_hold(Object *obj, ResetType type)
{
    qemu_set_irq(ZENA_AP_SBIST(obj)->fault, 0);
}

static void sbist_init(Object *obj)
{
    ZenaAPSBIST *s = ZENA_AP_SBIST(obj);

    memory_region_init_io(&s->regs, obj, &sbist_ops, s, TYPE_ZENA_AP_SBIST,
                          0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->regs);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->fault);
}

static const VMStateDescription vmstate_sbist = {
    .name = TYPE_ZENA_AP_SBIST,
    .unmigratable = 1,
};

static void sbist_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->user_creatable = false;
    dc->vmsd = &vmstate_sbist;
    rc->phases.enter = sbist_reset_enter;
    rc->phases.hold = sbist_reset_hold;
}

static const TypeInfo sbist_type = {
    .name = TYPE_ZENA_AP_SBIST,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaAPSBIST),
    .instance_init = sbist_init,
    .class_init = sbist_class_init,
};

static void sbist_register_types(void)
{
    type_register_static(&sbist_type);
}

type_init(sbist_register_types)

void zena_ap_sbist_create(Object *parent, const char *name, MemoryRegion *root,
                         hwaddr base, qemu_irq fault)
{
    DeviceState *dev = qdev_new(TYPE_ZENA_AP_SBIST);

    object_property_add_child(parent, name, OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(root, base,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, fault);
}
