/*
 * Bounded Zena SMCF MGI: DEN0108 sampling, interrupt and DMA protocols.
 * Cfg2 v2.3 connects test sensor inputs to the MGIs, as on the FVP.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/bitops.h"
#include "qemu/module.h"
#include "qemu/guest-random.h"
#include "qemu/timer.h"
#include "hw/arm/arm-security.h"
#include "hw/misc/zena-smcf.h"
#include "hw/core/irq.h"
#include "qapi/error.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(ZenaSMCF, ZENA_SMCF)

#define IRQ_SAMPLE (1U << 0)
#define IRQ_MONITOR (1U << 1)
#define IRQ_MODE (1U << 2)
#define IRQ_ERROR (1U << 4)
#define IRQ_CONFIG (1U << 7)
#define IRQ_WRITE (1U << 8)
#define IRQ_MASK (IRQ_SAMPLE | IRQ_MONITOR | IRQ_MODE | IRQ_ERROR | \
                  IRQ_CONFIG | IRQ_WRITE)
#define COUNT_MASK 0x0fffffff

struct ZenaSMCF {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    AddressSpace *dma_as;
    qemu_irq irq;
    QEMUTimer *timer;
    uint32_t enable, config, period, delay;
    uint32_t monitor, broadcast, mode[2];
    uint32_t irq_status, irq_mask, error;
    uint32_t write_enable, write_config;
    uint64_t write_addr;
    uint32_t data[3], valid, sample_id;
    uint32_t input[3], input_valid;
    bool test_source;
};

static void smcf_irq(ZenaSMCF *s)
{
    qemu_set_irq(s->irq, (s->irq_status & ~s->irq_mask) != 0);
}

static void smcf_error(ZenaSMCF *s, uint32_t code)
{
    if (s->error & (1U << 30)) {
        s->error |= 1U << 31;
    } else {
        s->error = (1U << 30) | code;
    }
    s->irq_status |= IRQ_ERROR;
    smcf_irq(s);
}

static MemTxResult smcf_dma_word(ZenaSMCF *s, hwaddr addr, uint32_t value)
{
    MemTxAttrs attrs = { .secure = true, .space = ARMSS_Secure };
    uint32_t word = cpu_to_le32(value);

    return address_space_write(s->dma_as, addr, attrs, &word, sizeof(word));
}

static bool smcf_dma(ZenaSMCF *s)
{
    uint32_t words[7];
    unsigned n = 0, end_id = 0;
    uint32_t ids = (s->write_config >> 4) & 3;

    if (s->write_config & (1U << 8)) {
        words[n++] = 0; /* Group ID and monitor count are both zero. */
    }
    if (s->write_config & (1U << 9)) {
        words[n++] = s->valid;
    }
    if (ids && (s->write_config & (1U << 10))) {
        words[n++] = s->sample_id;
        if (ids == 2) {
            end_id = n++;
            words[end_id] = 0;
        }
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->data); i++) {
        words[n++] = s->data[i];
    }
    for (unsigned i = 0; i < n; i++) {
        if (smcf_dma_word(s, s->write_addr + i * 4, words[i]) != MEMTX_OK) {
            return false;
        }
    }
    /* Publish the final count only after every payload word was written. */
    return !end_id || smcf_dma_word(s, s->write_addr + end_id * 4,
                                   s->sample_id) == MEMTX_OK;
}

static void smcf_sample(void *opaque)
{
    ZenaSMCF *s = opaque;

    s->enable &= ~2U;
    if (!(s->monitor & 1)) {
        smcf_error(s, 1); /* Sample on disabled monitor. */
    } else {
        s->valid = s->input_valid & 1;
        if (s->test_source && !s->valid) {
            /* The FVP supplies twelve synthetic 8-bit sensor/AMU samples. */
            qemu_guest_getrandom_nofail(s->data, sizeof(s->data));
            s->valid = 1;
        } else {
            memcpy(s->data, s->input, sizeof(s->data));
        }
        s->sample_id = 0x80000000 | ((s->sample_id + 1) & COUNT_MASK);
        s->irq_status |= IRQ_SAMPLE;
        if (s->write_enable) {
            if (smcf_dma(s)) {
                s->irq_status |= IRQ_WRITE;
            } else {
                /* Implementation-defined error 32: DMA transaction failed. */
                smcf_error(s, 32);
            }
        }
    }
    if (s->config == 1 && (s->enable & 1)) {
        s->enable |= 2;
        /*
         * shortcut: 125 MHz reference clock; connect a Clock for rate changes.
         */
        timer_mod_ns(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                     MAX(1U, s->period) * 8ULL);
    } else {
        s->enable = 0;
    }
    smcf_irq(s);
}

static MemTxResult smcf_read(void *opaque, hwaddr addr, uint64_t *value,
                              unsigned size, MemTxAttrs attrs)
{
    ZenaSMCF *s = opaque;
    static const uint8_t id[] = {
        4, 0, 0, 0, 0xd0, 0xb8, 0xb, 0, 0xd, 0xf0, 5, 0xb1,
    };

    *value = 0;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0x000:
        break; /* One monitor, group 0. */
    case 0x008:
        *value = 0x01d0000b;
        break; /* 12 packed 8-bit values. */
    case 0x010:
        *value = (1U << 31) | (1U << 28);
        break; /* Timer and DMA. */
    case 0x018:
        *value = 0x00151f02;
        break; /* Two 32-bit mode registers. */
    case 0x030:
        *value = s->enable;
        break;
    case 0x038:
        *value = s->config;
        break;
    case 0x040:
        *value = s->period;
        break;
    case 0x048:
        *value = s->delay;
        break;
    case 0x060:
    case 0x070:
        *value = s->monitor;
        break;
    case 0x080:
        *value = s->broadcast;
        break;
    case 0x090:
    case 0x0c0:
        *value = s->mode[0];
        break;
    case 0x098:
    case 0x0c8:
        *value = s->mode[1];
        break;
    case 0x100:
        *value = s->irq_status;
        break;
    case 0x110:
        *value = s->irq_mask;
        break;
    case 0x150:
        *value = s->error;
        break;
    case 0x160:
        *value = s->write_enable;
        break;
    case 0x168:
        *value = s->write_config;
        break;
    case 0x170:
        *value = (uint32_t)s->write_addr;
        break;
    case 0x174:
        *value = s->write_addr >> 32;
        break;
    case 0x190:
        break; /* No disconnected monitor. */
    case 0x198:
        *value = 1;
        break;
    case 0x700:
    case 0x704:
    case 0x708:
        *value = s->data[(addr - 0x700) / 4];
        break;
    case 0xf00:
        *value = s->valid;
        break;
    case 0xf40:
    case 0xf48:
        *value = s->sample_id;
        break;
    case 0xfc0:
        *value = 0;
        break; /* Development model, no silicon IIDR claim. */
    case 0xfc8:
        *value = 0x10;
        break;
    case 0xfd0 ... 0xffc:
        *value = id[(addr - 0xfd0) / 4];
        break;
    default:
        break; /* Reserved MGI aperture reads zero on FVP. */
    }
    return MEMTX_OK;
}

static MemTxResult smcf_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size, MemTxAttrs attrs)
{
    ZenaSMCF *s = opaque;

    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0x030:
        if (!(value & 1)) {
            s->enable = 0;
            timer_del(s->timer);
        } else if (!(s->enable & 1)) {
            s->enable = 3;
            timer_mod_ns(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                         MAX(1U, s->delay) * 8ULL);
        }
        break;
    case 0x038:
        if (value > 1 || (s->enable & 1)) {
            return MEMTX_ERROR; /* Only manual and periodic sampling. */
        }
        s->config = value;
        break;
    case 0x040:
        s->period = value;
        break;
    case 0x048:
        s->delay = value & 0x1fffff;
        break;
    case 0x060:
        if (s->monitor != (value & 1)) {
            s->monitor = value & 1;
            s->irq_status |= IRQ_MONITOR;
        }
        break;
    case 0x080:
        s->broadcast = value & 1;
        break;
    case 0x090:
    case 0x098:
        if (s->broadcast & 1) {
            if (!(s->monitor & 1)) {
                smcf_error(s, 5);
                break;
            }
            s->mode[(addr - 0x90) / 8] = value;
            s->irq_status |= IRQ_MODE;
        }
        break;
    case 0x100:
        s->irq_status &= ~value;
        if (value & IRQ_ERROR) {
            s->error = 0;
        }
        break;
    case 0x110:
        s->irq_mask = value & IRQ_MASK;
        break;
    case 0x160:
        s->write_enable = value & 1;
        break;
    case 0x168:
        if ((value & ~0x730U) || ((value >> 4) & 3) == 3 ||
            s->write_enable) {
            return MEMTX_ERROR; /* No alerts or tag inputs in this profile. */
        }
        s->write_config = value;
        break;
    case 0x170:
        if ((value & 3) || s->write_enable) {
            return MEMTX_ERROR;
        }
        s->write_addr = deposit64(s->write_addr, 0, 32, value);
        break;
    case 0x174:
        if (s->write_enable || value > 0xfffff) {
            return MEMTX_ERROR;
        }
        s->write_addr = deposit64(s->write_addr, 32, 32, value);
        break;
    default:
        return MEMTX_ERROR;
    }
    smcf_irq(s);
    return MEMTX_OK;
}

static const MemoryRegionOps smcf_ops = {
    .read_with_attrs = smcf_read,
    .write_with_attrs = smcf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void smcf_reset(Object *obj, ResetType type)
{
    ZenaSMCF *s = ZENA_SMCF(obj);

    timer_del(s->timer);
    s->enable = s->config = s->period = s->delay = 0;
    s->monitor = s->mode[0] = s->mode[1] = 0;
    s->broadcast = 1;
    s->irq_status = IRQ_CONFIG;
    s->irq_mask = IRQ_MASK;
    s->error = s->write_enable = s->write_config = 0;
    s->write_addr = 0;
    memset(s->data, 0, sizeof(s->data));
    s->valid = s->sample_id = 0;
}

static void smcf_reset_hold(Object *obj, ResetType type)
{
    smcf_irq(ZENA_SMCF(obj));
}

static void smcf_init(Object *obj)
{
    ZenaSMCF *s = ZENA_SMCF(obj);

    memory_region_init_io(&s->mmio, obj, &smcf_ops, s, TYPE_ZENA_SMCF, 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, smcf_sample, s);
    for (unsigned i = 0; i < ARRAY_SIZE(s->input); i++) {
        g_autofree char *name = g_strdup_printf("monitor-data%u", i);
        object_property_add_uint32_ptr(obj, name, &s->input[i],
                                       OBJ_PROP_FLAG_READWRITE);
    }
    object_property_add_uint32_ptr(obj, "monitor-valid", &s->input_valid,
                                   OBJ_PROP_FLAG_READWRITE);
}

static void smcf_finalize(Object *obj)
{
    ZenaSMCF *s = ZENA_SMCF(obj);

    timer_free(s->timer);
}

static const VMStateDescription vmstate_smcf = {
    .name = TYPE_ZENA_SMCF,
    .unmigratable = 1,
};

static void smcf_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->user_creatable = false;
    dc->vmsd = &vmstate_smcf;
    rc->phases.enter = smcf_reset;
    rc->phases.hold = smcf_reset_hold;
}

static const TypeInfo smcf_type = {
    .name = TYPE_ZENA_SMCF,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaSMCF),
    .instance_init = smcf_init,
    .instance_finalize = smcf_finalize,
    .class_init = smcf_class_init,
};

static void smcf_register_types(void)
{
    type_register_static(&smcf_type);
}

type_init(smcf_register_types)

DeviceState *zena_smcf_create(Object *parent, const char *name,
                              AddressSpace *dma_as, qemu_irq irq,
                              bool test_source)
{
    DeviceState *dev = qdev_new(TYPE_ZENA_SMCF);
    ZenaSMCF *s = ZENA_SMCF(dev);

    g_assert(dma_as);
    s->dma_as = dma_as;
    s->test_source = test_source;
    object_property_add_child(parent, name, OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, irq);
    return dev;
}
