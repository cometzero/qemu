/*
 * MHUv3 doorbell transport for local Zena CSS integration experiments.
 * Register contract: Arm MHU-320AE TRM 107612_0001, PBX/MBX DBE pages.
 * FIFO, fast channels, DMA, TrustZone extension and RAS are not implemented
 * or advertised. Both ends are in an always-powered functional domain.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/arm-mhuv3.h"
#include "migration/vmstate.h"

#define CHANNELS 128

typedef struct MHUFrame {
    MemoryRegion mr;
    ARMMHUv3State *link;
    bool receiver;
} MHUFrame;

struct ARMMHUv3State {
    SysBusDevice parent_obj;
    MHUFrame frame[2];
    qemu_irq irq[2];
    uint32_t num_channels;
    uint32_t status[CHANNELS];
    uint32_t mask[CHANNELS];
    uint32_t ack[CHANNELS];
    uint32_t ack_enable[CHANNELS];
    uint32_t tx_combine[CHANNELS];
    uint32_t rx_combine[CHANNELS];
    uint32_t control[2];
};

static bool mhu_pending(ARMMHUv3State *s, unsigned ch, bool rx)
{
    return rx ? (s->status[ch] & ~s->mask[ch]) && s->rx_combine[ch] :
                s->ack[ch] && s->ack_enable[ch] && s->tx_combine[ch];
}

static void mhu_update(ARMMHUv3State *s)
{
    bool tx = false, rx = false;

    for (unsigned i = 0; i < s->num_channels; i++) {
        tx |= mhu_pending(s, i, false);
        rx |= mhu_pending(s, i, true);
    }
    qemu_set_irq(s->irq[0], tx);
    qemu_set_irq(s->irq[1], rx);
}

void arm_mhuv3_doorbell(ARMMHUv3State *s, bool assert)
{
    if (assert) {
        s->status[0] |= 1;
    } else {
        s->ack[0] |= s->status[0] & 1;
        s->status[0] &= ~1;
    }
    mhu_update(s);
}

static uint64_t mhu_read(void *opaque, hwaddr addr, unsigned size)
{
    MHUFrame *f = opaque;
    ARMMHUv3State *s = f->link;
    bool rx = f->receiver;

    if (addr >= 0x1000 && addr < 0x2000) {
        unsigned ch = (addr - 0x1000) / 32;

        if (ch >= s->num_channels) {
            return 0;
        }
        switch (addr & 31) {
        case 0x00:
            return s->status[ch];
        case 0x04:
            return rx ? s->status[ch] & ~s->mask[ch] : 0;
        case 0x10:
            return rx ? s->mask[ch] : s->ack[ch];
        case 0x18:
            return rx ? 0 : s->ack_enable[ch];
        case 0x1c:
            return rx ? s->rx_combine[ch] : s->tx_combine[ch];
        default:
            return 0;
        }
    }
    if (addr >= 0x400 && addr < 0x410) {
        unsigned first = (addr - 0x400) * 8;
        uint32_t bits = 0;

        for (unsigned i = 0; i < 32 && first + i < s->num_channels; i++) {
            bits |= (uint32_t)mhu_pending(s, first + i, rx) << i;
        }
        return bits;
    }
    switch (addr) {
    case 0x000:
        return rx ? 1 : 0;
    case 0x010:
        return 1; /* Doorbell extension only. */
    case 0x020:
        return s->num_channels - 1;
    case 0x100:
        return s->control[rx];
    case 0xfc8:
        return 0x43b; /* Arm implementer. */
    case 0xfcc:
        return 0x20; /* MHU architecture v3.0. */
    default:
        return 0; /* Reserved and absent extensions are RAZ/WI. */
    }
}

static void mhu_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    MHUFrame *f = opaque;
    ARMMHUv3State *s = f->link;
    bool rx = f->receiver;

    if (addr == 0x100) {
        s->control[rx] = value & 3;
    } else if (addr >= 0x1000 && addr < 0x2000) {
        unsigned ch = (addr - 0x1000) / 32;

        if (ch >= s->num_channels) {
            return;
        }
        if (rx) {
            switch (addr & 31) {
            case 0x08:
                if (s->status[ch] & value) {
                    s->ack[ch] = 1;
                }
                s->status[ch] &= ~value;
                break;
            case 0x14:
                s->mask[ch] |= value;
                break;
            case 0x18:
                s->mask[ch] &= ~value;
                break;
            case 0x1c:
                s->rx_combine[ch] = value & 1;
                break;
            default:
                break;
            }
        } else {
            switch (addr & 31) {
            case 0x0c:
                s->status[ch] |= value;
                break;
            case 0x14:
                s->ack[ch] &= ~(value & 1);
                break;
            case 0x18:
                s->ack_enable[ch] = value & 1;
                break;
            case 0x1c:
                s->tx_combine[ch] = value & 1;
                break;
            default:
                break;
            }
        }
    }
    mhu_update(s);
}

static const MemoryRegionOps mhu_ops = {
    .read = mhu_read,
    .write = mhu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void mhu_reset(DeviceState *dev)
{
    ARMMHUv3State *s = ARM_MHUV3(dev);

    memset(s->status, 0, sizeof(s->status));
    memset(s->mask, 0, sizeof(s->mask));
    memset(s->ack, 0, sizeof(s->ack));
    memset(s->ack_enable, 0, sizeof(s->ack_enable));
    memset(s->control, 0, sizeof(s->control));
    for (unsigned i = 0; i < CHANNELS; i++) {
        s->tx_combine[i] = s->rx_combine[i] = 1;
    }
    mhu_update(s);
}

static void mhu_realize(DeviceState *dev, Error **errp)
{
    ARMMHUv3State *s = ARM_MHUV3(dev);

    if (!s->num_channels || s->num_channels > CHANNELS) {
        error_setg(errp, "MHUv3 num-channels must be between 1 and 128");
    }
}

static int mhu_post_load(void *opaque, int version_id)
{
    mhu_update(opaque);
    return 0;
}

static const VMStateDescription vmstate_mhu = {
    .name = TYPE_ARM_MHUV3,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mhu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(status, ARMMHUv3State, CHANNELS),
        VMSTATE_UINT32_ARRAY(mask, ARMMHUv3State, CHANNELS),
        VMSTATE_UINT32_ARRAY(ack, ARMMHUv3State, CHANNELS),
        VMSTATE_UINT32_ARRAY(ack_enable, ARMMHUv3State, CHANNELS),
        VMSTATE_UINT32_ARRAY(tx_combine, ARMMHUv3State, CHANNELS),
        VMSTATE_UINT32_ARRAY(rx_combine, ARMMHUv3State, CHANNELS),
        VMSTATE_UINT32_ARRAY(control, ARMMHUv3State, 2),
        VMSTATE_END_OF_LIST()
    },
};

static const Property mhu_properties[] = {
    DEFINE_PROP_UINT32("num-channels", ARMMHUv3State, num_channels, 1),
};

static void mhu_init(Object *obj)
{
    ARMMHUv3State *s = ARM_MHUV3(obj);

    for (unsigned i = 0; i < 2; i++) {
        s->frame[i].link = s;
        s->frame[i].receiver = i;
        memory_region_init_io(&s->frame[i].mr, obj, &mhu_ops, &s->frame[i],
                              i ? "mhuv3.mbx" : "mhuv3.pbx", 0x10000);
        sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->frame[i].mr);
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
}

static void mhu_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = mhu_realize;
    device_class_set_legacy_reset(dc, mhu_reset);
    device_class_set_props(dc, mhu_properties);
    dc->vmsd = &vmstate_mhu;
}

static const TypeInfo mhu_type = {
    .name = TYPE_ARM_MHUV3,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMMHUv3State),
    .instance_init = mhu_init,
    .class_init = mhu_class_init,
};

static void mhu_register(void)
{
    type_register_static(&mhu_type);
}

type_init(mhu_register);
