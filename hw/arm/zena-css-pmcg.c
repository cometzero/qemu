/*
 * Zena CSS Cfg2 SMMU performance monitor counter groups.
 *
 * The FVP has 32 writable 32-bit counters and separate counter pages.
 * TCU event counts follow transactions handled by the SMMUv3 model.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/bitops.h"
#include "hw/arm/smmuv3.h"
#include "hw/arm/zena-css-full.h"
#include "hw/core/or-irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"

#define TYPE_ZENA_PMCG "zena-smmu-pmcg"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaPMCG, ZENA_PMCG)

struct ZenaPMCG {
    SysBusDevice parent_obj;
    MemoryRegion config;
    MemoryRegion counters;
    qemu_irq irq;
    uint32_t evcntr[32];
    uint32_t evtyper[32];
    Notifier observer;
    ZenaPMCG *pci_tbu;
    uint32_t ceid;
    uint32_t sid;
    uint32_t cnten;
    uint32_t inten;
    uint32_t ovs;
    uint32_t cr;
    uint32_t irq_ctrl;
};

static void pmcg_update_irq(ZenaPMCG *s)
{
    qemu_set_irq(s->irq, s->irq_ctrl && (s->ovs & s->inten));
}

static void pmcg_count_group(ZenaPMCG *s, const SMMUPMUEvents *events,
                             bool tbu)
{
    uint32_t mask, active;
    bool overflow = false;

    if (!s->cr) {
        return;
    }
    /* SPAN ignores trailing ones and the first zero in the programmed SID. */
    mask = s->evtyper[0] & BIT(29) ? ~(s->sid ^ (s->sid + 1)) : UINT32_MAX;
    if ((events->sid ^ s->sid) & mask) {
        return;
    }
    for (active = s->cnten; active; active &= active - 1) {
        unsigned idx = ctz32(active);
        unsigned event = extract32(s->evtyper[idx], 0, 16);
        uint32_t old = s->evcntr[idx];

        if (event < SMMU_PMU_NUM_EVENTS && (s->ceid & (1U << event))) {
            unsigned delta = tbu && event == SMMU_PMU_TLB_MISS ?
                             events->input_tlb_miss : events->count[event];
            s->evcntr[idx] += delta;
            if (s->evcntr[idx] < old) {
                s->ovs |= 1u << idx;
                overflow = true;
            }
        }
    }
    if (overflow) {
        pmcg_update_irq(s);
    }
}

static void pmcg_count(Notifier *notifier, void *data)
{
    ZenaPMCG *tcu = container_of(notifier, ZenaPMCG, observer);
    const SMMUPMUEvents *events = data;
    ZenaPMCG *tbu = events->pci ? tcu->pci_tbu : NULL;

    if (!qatomic_read(&tcu->cr) && (!tbu || !qatomic_read(&tbu->cr))) {
        return;
    }
    BQL_LOCK_GUARD();
    pmcg_count_group(tcu, events, false);
    if (tbu) {
        pmcg_count_group(tbu, events, true);
    }
}

static uint64_t pmcg_config_read(void *opaque, hwaddr addr, unsigned size)
{
    ZenaPMCG *s = opaque;

    if (addr >= 0x400 && addr < 0x480) {
        return s->evtyper[(addr - 0x400) / 4];
    }
    switch (addr) {
    case 0xa00: /* Global stream ID filter */
        return s->sid;
    case 0xc00: /* CNTENSET0 */
    case 0xc20: /* CNTENCLR0 */
        return s->cnten;
    case 0xc40: /* INTENSET0 */
    case 0xc60: /* INTENCLR0 */
        return s->inten;
    case 0xe00: /* CFGR */
        /* Global SID filter, relocated counters, SIZE=31, NCTR=31. */
        return 0x901f1f;
    case 0xe04: /* CR */
        return s->cr;
    case 0xe20: /* CEID0 */
        return s->ceid;
    case 0xe50: /* IRQ_CTRL */
        return s->irq_ctrl;
    default:
        return 0;
    }
}

static void pmcg_config_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    ZenaPMCG *s = opaque;

    if (addr >= 0x400 && addr < 0x480) {
        s->evtyper[(addr - 0x400) / 4] = value & 0x2000ffff;
        return;
    }
    switch (addr) {
    case 0xa00:
        s->sid = value;
        break;
    case 0xc00:
        s->cnten |= value;
        break;
    case 0xc20:
        s->cnten &= ~value;
        break;
    case 0xc40:
        s->inten |= value;
        break;
    case 0xc60:
        s->inten &= ~value;
        break;
    case 0xe04:
        qatomic_set(&s->cr, value & 1);
        break;
    case 0xe50:
        s->irq_ctrl = value & 1;
        break;
    default:
        return;
    }
    pmcg_update_irq(s);
}

static uint64_t pmcg_counter_read(void *opaque, hwaddr addr, unsigned size)
{
    ZenaPMCG *s = opaque;

    if (addr < sizeof(s->evcntr)) {
        return s->evcntr[addr / 4];
    }
    if (addr == 0xc80 || addr == 0xcc0) {
        return s->ovs;
    }
    return 0;
}

static void pmcg_counter_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size)
{
    ZenaPMCG *s = opaque;

    if (addr < sizeof(s->evcntr)) {
        s->evcntr[addr / 4] = value;
    } else if (addr == 0xc80) { /* OVSCLR0 */
        s->ovs &= ~value;
    } else if (addr == 0xcc0) { /* OVSSET0 */
        s->ovs |= value;
    }
    pmcg_update_irq(s);
}

static const MemoryRegionOps pmcg_config_ops = {
    .read = pmcg_config_read,
    .write = pmcg_config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps pmcg_counter_ops = {
    .read = pmcg_counter_read,
    .write = pmcg_counter_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void pmcg_init(Object *obj)
{
    ZenaPMCG *s = ZENA_PMCG(obj);

    memory_region_init_io(&s->config, obj, &pmcg_config_ops, s,
                          "pmcg-config", 0x1000);
    memory_region_init_io(&s->counters, obj, &pmcg_counter_ops, s,
                          "pmcg-counters", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->config);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->counters);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static void pmcg_reset(Object *obj, ResetType type)
{
    ZenaPMCG *s = ZENA_PMCG(obj);

    memset(s->evcntr, 0, sizeof(s->evcntr));
    memset(s->evtyper, 0, sizeof(s->evtyper));
    s->sid = 0;
    s->cnten = 0;
    s->inten = 0;
    s->ovs = 0;
    qatomic_set(&s->cr, 0);
    s->irq_ctrl = 0;
    pmcg_update_irq(s);
}

static const VMStateDescription vmstate_pmcg = {
    .name = TYPE_ZENA_PMCG,
    .unmigratable = true,
};

static void pmcg_class_init(ObjectClass *oc, const void *data)
{
    DEVICE_CLASS(oc)->user_creatable = false;
    DEVICE_CLASS(oc)->vmsd = &vmstate_pmcg;
    RESETTABLE_CLASS(oc)->phases.hold = pmcg_reset;
}

static const TypeInfo pmcg_type = {
    .name = TYPE_ZENA_PMCG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaPMCG),
    .instance_init = pmcg_init,
    .class_init = pmcg_class_init,
};

static void pmcg_register_types(void)
{
    type_register_static(&pmcg_type);
}
type_init(pmcg_register_types)

void zena_cfg2_pmcg_create(Object *parent, MemoryRegion *root, qemu_irq irq)
{
    /* One TCU and five TBUs share the wired overflow interrupt. */
    static const hwaddr bases[] = {
        0x1c0030000, 0x1c0120000, 0x1c01a0000, 0x1c0220000,
        0x1c02a0000, 0x1c0320000,
    };
    DeviceState *combined = qdev_new(TYPE_OR_IRQ);
    ZenaPMCG *tcu = NULL;

    object_property_add_child(parent, "pmcg-irq", OBJECT(combined));
    qdev_prop_set_uint16(combined, "num-lines", ARRAY_SIZE(bases));
    qdev_realize_and_unref(combined, NULL, &error_fatal);
    qdev_connect_gpio_out(combined, 0, irq);

    for (unsigned i = 0; i < ARRAY_SIZE(bases); i++) {
        DeviceState *dev = qdev_new(TYPE_ZENA_PMCG);
        SysBusDevice *bus = SYS_BUS_DEVICE(dev);
        g_autofree char *name = g_strdup_printf("pmcg%u", i);

        if (i == 0) {
            SMMUv3State *smmu = ARM_SMMUV3(object_resolve_path_component(
                                              parent, "smmu"));
            ZenaPMCG *pmcg = ZENA_PMCG(dev);

            tcu = pmcg;
            pmcg->ceid = MAKE_64BIT_MASK(1, SMMU_PMU_NUM_EVENTS - 1);
            pmcg->observer.notify = pmcg_count;
            smmu->pmu_observer = &pmcg->observer;
        } else if (i == 1) {
            /* The board's PCI host uses TBU0, like the FVP PCI logger. */
            tcu->pci_tbu = ZENA_PMCG(dev);
            tcu->pci_tbu->ceid = BIT(SMMU_PMU_TRANSACTION) |
                                 BIT(SMMU_PMU_TLB_MISS);
        }
        object_property_add_child(parent, name, OBJECT(dev));
        sysbus_realize_and_unref(bus, &error_fatal);
        memory_region_add_subregion(root, bases[i],
                                    sysbus_mmio_get_region(bus, 0));
        memory_region_add_subregion(root, bases[i] + 0x10000,
                                    sysbus_mmio_get_region(bus, 1));
        sysbus_connect_irq(bus, 0, qdev_get_gpio_in(combined, i));
    }
}
