/*
 * MHUv3 transport for local Zena CSS integration experiments.
 * Register contract: Arm MHU-320AE TRM 107612_0001, PBX/MBX DBE/FCE pages.
 * Optional TrustZone security-control frames precede PBX/MBX.
 * Both ends are in an always-powered functional domain.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/host-utils.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/arm-mhuv3.h"
#include "migration/vmstate.h"

#define BLOCK_SIZE 0x10000
#define CHANNELS 128
#define FAST_CHANNELS 1024
#define FAST_GROUPS (FAST_CHANNELS / 32)
#define FIFO_CHANNELS 64
#define FIFO_BYTES 1024
#define FIFO_INT_MASK 0x80000007U

typedef struct MHUFifo {
    uint8_t data[FIFO_BYTES];
    uint8_t flags[FIFO_BYTES];
    uint8_t history[8];
    uint32_t head;
    uint32_t count;
    uint32_t tx_flags;
    uint32_t ack_count;
    uint32_t control[2];
    uint32_t status[2];
    uint32_t enable[2];
    uint32_t tide[2];
    bool push_error;
} MHUFifo;

typedef struct MHUFrame {
    MemoryRegion mr;
    ARMMHUv3State *link;
    bool receiver;
} MHUFrame;

struct ARMMHUv3State {
    SysBusDevice parent_obj;
    MHUFrame frame[2];
    qemu_irq irq[2];
    qemu_irq fast_irq[FAST_GROUPS];
    qemu_irq fast_channel_irq[FAST_CHANNELS];
    bool tze;
    bool tze_migrated;
    bool fvp_tze_reset;
    uint8_t security_group[2];
    uint32_t num_channels;
    uint32_t status[CHANNELS];
    uint32_t mask[CHANNELS];
    uint32_t ack[CHANNELS];
    uint32_t ack_enable[CHANNELS];
    uint32_t tx_combine[CHANNELS];
    uint32_t rx_combine[CHANNELS];
    uint32_t control[2];
    uint32_t num_fast_channels;
    uint32_t fast_tx[FAST_CHANNELS];
    uint32_t fast_rx[FAST_CHANNELS];
    uint32_t fast_pending[FAST_GROUPS];
    uint32_t fast_control;
    uint32_t fast_enable;
    bool fast_migrated;
    uint32_t fast_channel_width;
    uint32_t fast_channels_per_group;
    bool fast_group_interrupts;
    bool fast_group_interrupts_expected;
    bool fast_topology_migrated;
    bool wide_migrated;
    uint32_t num_fifo_channels;
    uint32_t fifo_depth;
    bool fifo_64bit;
    bool fifo_migrated;
    bool fifo_64bit_expected;
    MHUFifo fifo[FIFO_CHANNELS];
    qemu_irq fifo_irq[2][FIFO_CHANNELS];
};

static unsigned mhu_fast_groups(ARMMHUv3State *s)
{
    return DIV_ROUND_UP(s->num_fast_channels, s->fast_channels_per_group);
}

static uint32_t mhu_fast_mask(ARMMHUv3State *s)
{
    unsigned groups = mhu_fast_groups(s);

    return groups == 32 ? UINT32_MAX : (1U << groups) - 1;
}

static uint32_t mhu_fast_status(ARMMHUv3State *s)
{
    uint32_t status = 0;

    /* Without group interrupts, FCG_INT_EN is RAZ/WI. */
    if (s->fast_group_interrupts && (s->fast_control & 4)) {
        for (unsigned i = 0; i < mhu_fast_groups(s); i++) {
            if (s->fast_pending[i]) {
                status |= 1U << i;
            }
        }
    }
    return status & s->fast_enable;
}

static bool mhu_pending(ARMMHUv3State *s, unsigned ch, bool rx)
{
    return rx ? (s->status[ch] & ~s->mask[ch]) && s->rx_combine[ch] :
                s->ack[ch] && s->ack_enable[ch] && s->tx_combine[ch];
}

static bool mhu_fifo_pending(MHUFifo *f, bool rx)
{
    return f->status[rx] & f->enable[rx];
}

static void mhu_update(ARMMHUv3State *s)
{
    bool tx = false, rx = mhu_fast_status(s) != 0;

    for (unsigned i = 0; i < s->num_channels; i++) {
        tx |= mhu_pending(s, i, false);
        rx |= mhu_pending(s, i, true);
    }
    for (unsigned i = 0; i < FIFO_CHANNELS; i++) {
        MHUFifo *f = &s->fifo[i];
        bool pending[2] = {
            i < s->num_fifo_channels && mhu_fifo_pending(f, 0),
            i < s->num_fifo_channels && mhu_fifo_pending(f, 1),
        };

        tx |= pending[0] && (f->control[0] & 1);
        rx |= pending[1] && (f->control[1] & 1);
        qemu_set_irq(s->fifo_irq[0][i], pending[0]);
        qemu_set_irq(s->fifo_irq[1][i], pending[1]);
    }
    for (unsigned i = 0; i < FAST_GROUPS; i++) {
        qemu_set_irq(s->fast_irq[i], s->fast_group_interrupts &&
                     (s->fast_control & 4) &&
                     i < mhu_fast_groups(s) && s->fast_pending[i]);
    }
    for (unsigned i = 0; i < s->num_fast_channels; i++) {
        qemu_set_irq(s->fast_channel_irq[i], (s->fast_control & 4) &&
                     (s->fast_pending[i / s->fast_channels_per_group] &
                      (1U << (i % s->fast_channels_per_group))));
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

/* The FIFO contains byte data and SOT/EOT/ACK metadata in wire order. */
static void mhu_fifo_tide(MHUFifo *f, unsigned before)
{
    for (unsigned side = 0; side < 2; side++) {
        unsigned low = f->tide[side] & 0x3ff;
        unsigned high = (f->tide[side] >> 16) & 0x3ff;

        if (before <= high && f->count > high) {
            f->status[side] |= 4;
        }
        if (before > low && f->count <= low) {
            f->status[side] |= 2;
        }
    }
}

static void mhu_fifo_pop(ARMMHUv3State *s, MHUFifo *f, unsigned size)
{
    unsigned before = f->count;
    unsigned mask = pow2ceil(s->fifo_depth / 4 + 1) - 1;

    size = MIN(size, f->count);
    for (unsigned i = 0; i < size; i++) {
        if ((f->flags[f->head] & 5) == 5) {
            unsigned count = f->ack_count & mask;

            if (!count) {
                f->status[0] |= 1;
            }
            f->ack_count = (f->ack_count & 0x800) | ((count + 1) & mask) |
                           (count == mask ? 0x800 : 0);
        }
        f->head = (f->head + 1) % s->fifo_depth;
    }
    f->count -= size;
    mhu_fifo_tide(f, before);
}

static uint64_t mhu_fifo_read(ARMMHUv3State *s, MHUFifo *f, bool rx,
                              unsigned reg, unsigned size)
{
    uint64_t value = 0;
    bool msbf = f->control[rx] & 2;

    switch (reg) {
    case 0:
    case 4:
        if (!rx) {
            return ((uint64_t)f->push_error << (size * 8 - 1)) |
                   (s->fifo_depth - f->count);
        }
        memset(f->history, 0, sizeof(f->history));
        unsigned count = MIN(size, f->count);
        for (unsigned i = 0; i < count; i++) {
            unsigned pos = (f->head + i) % s->fifo_depth;
            unsigned shift = (msbf ? size - 1 - i : i) * 8;

            value |= (uint64_t)f->data[pos] << shift;
            f->history[i] = 4 | (f->flags[pos] >> 1);
            if ((f->control[1] & 12) == 12 && (f->flags[pos] & 4)) {
                count = i + 1;
                break;
            }
        }
        if (f->control[1] & 4) {
            mhu_fifo_pop(s, f, count);
        }
        break;
    case 8:
    case 12:
        if (!rx) {
            return reg == 8 ? f->tx_flags : 0;
        }
        value = (uint64_t)f->count << (size * 8 - 11);
        for (unsigned i = 0; i < size; i++) {
            value |= (uint64_t)f->history[i] << ((msbf ? size - 1 - i : i) * 4);
        }
        break;
    case 0x10:
        return f->status[rx];
    case 0x18:
        return f->enable[rx];
    case 0x20:
        return f->control[rx];
    case 0x24:
        return (f->control[rx] & (1U << 31)) |
               (rx ? f->count : (s->fifo_depth - f->count) |
                                ((uint32_t)f->push_error << 16));
    case 0x28:
        if (!rx) {
            value = f->ack_count;
            f->ack_count = 0;
        }
        break;
    case 0x2c:
        return f->tide[rx];
    }
    return value;
}

static void mhu_fifo_write(ARMMHUv3State *s, MHUFifo *f, bool rx,
                           unsigned reg, uint64_t value, unsigned size)
{
    unsigned mode = (f->control[0] >> 2) & 3;
    unsigned before = f->count;

    switch (reg) {
    case 0:
    case 4:
        if (rx) {
            if (!(f->control[1] & 4)) {
                mhu_fifo_pop(s, f, size);
            }
            break;
        }
        f->push_error = s->fifo_depth - f->count < size ||
                        (size == 8 && !s->fifo_64bit);
        if (f->push_error || ((f->control[0] | f->control[1]) & (1U << 31))) {
            break;
        }
        for (unsigned i = 0; i < size; i++) {
            unsigned pos = (f->head + f->count++) % s->fifo_depth;
            unsigned shift = ((f->control[0] & 2) ? size - 1 - i : i) * 8;

            f->data[pos] = value >> shift;
            f->flags[pos] = (i == 0 ? f->tx_flags & 2 : 0) |
                            (i == size - 1 ? f->tx_flags & 5 : 0);
        }
        if ((f->tx_flags & 5) == 5) {
            f->status[1] |= 1;
        }
        if (mode == 1) {
            f->tx_flags = (f->tx_flags & 1) | ((f->tx_flags & 4) >> 1);
        } else if (mode == 2) {
            f->tx_flags ^= 6;
        }
        mhu_fifo_tide(f, before);
        break;
    case 8:
        if (!rx) {
            if (!mode || (mode == 1 && (value & 6))) {
                f->tx_flags = value & 7;
            } else {
                f->tx_flags = (f->tx_flags & 6) | (value & 1);
            }
        }
        break;
    case 0x14:
        f->status[rx] &= ~(value & FIFO_INT_MASK);
        break;
    case 0x18:
        f->enable[rx] = value & FIFO_INT_MASK;
        break;
    case 0x20:
        if (!rx && ((value >> 2) & 3) != mode && (value & 12)) {
            f->tx_flags = (f->tx_flags & 1) | 2;
        }
        if ((value & (1U << 31)) && !(f->control[rx] & (1U << 31))) {
            f->head = f->count = f->ack_count = 0;
            memset(f->history, 0, sizeof(f->history));
            f->tx_flags = 2;
            f->push_error = false;
            /* Both always-powered ends complete the flush immediately. */
            f->status[0] = f->status[1] = 1U << 31;
        }
        f->control[rx] = value & 0x8000000fU;
        break;
    case 0x28:
        if (rx && !(f->control[1] & 4) &&
            ((value & 7) == 3 || ((value & 7) == 7 && s->fifo_64bit))) {
            mhu_fifo_pop(s, f, (value & 7) + 1);
        }
        break;
    case 0x2c: {
        unsigned mask = (pow2ceil(s->fifo_depth) - 1) & 0x3fc;

        f->tide[rx] = value & (mask | (mask << 16));
        break;
    }
    }
}

static uint64_t mhu_box_read(void *opaque, hwaddr addr, unsigned size)
{
    MHUFrame *f = opaque;
    ARMMHUv3State *s = f->link;
    bool rx = f->receiver;

    if (addr >= 0x2000 && addr < 0x3000) {
        unsigned ch = (addr - 0x2000) / 64;
        uint64_t value;

        if (ch >= s->num_fifo_channels) {
            return 0;
        }
        value = mhu_fifo_read(s, &s->fifo[ch], rx, addr & 63, size);
        mhu_update(s);
        return value;
    }
    if (addr >= 0x3000 && addr < 0x4000) {
        unsigned word = (addr - 0x3000) / 4;
        unsigned ch = word / (s->fast_channel_width / 32);
        uint32_t *payload = rx ? s->fast_rx : s->fast_tx;

        if (ch >= s->num_fast_channels) {
            return 0;
        }
        if (rx) {
            s->fast_pending[ch / s->fast_channels_per_group] &=
                ~(1U << (ch % s->fast_channels_per_group));
            mhu_update(s);
        }
        return payload[word] |
               (size == 8 ? (uint64_t)payload[word + 1] << 32 : 0);
    }
    if (addr >= 0x410 && addr < 0x418) {
        unsigned first = (addr - 0x410) * 8;
        uint32_t bits = 0;

        for (unsigned i = 0; i < 32 && first + i < s->num_fifo_channels; i++) {
            MHUFifo *fifo = &s->fifo[first + i];

            bits |= (uint32_t)(mhu_fifo_pending(fifo, rx) &&
                               (fifo->control[rx] & 1)) << i;
        }
        return bits;
    }
    if (rx && addr >= 0x480 && addr < 0x500) {
        unsigned group = (addr - 0x480) / 4;

        return s->fast_group_interrupts && group < mhu_fast_groups(s) ?
               s->fast_pending[group] : 0;
    }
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
        return 1 | (s->tze ? 0x1000 : 0) | (s->num_fast_channels ? 0x100 : 0) |
               (s->num_fifo_channels ? 0x10 : 0);
    case 0x020:
        return s->num_channels - 1;
    case 0x030:
        return s->num_fifo_channels ? ((s->fifo_depth - 1) << 16) |
               (s->fifo_64bit ? 0x800 : 0) | 0x400 |
               (s->num_fifo_channels - 1) : 0;
    case 0x040:
        return s->num_fast_channels ?
               (s->fast_channel_width << 21) |
               ((s->fast_channels_per_group - 1) << 16) |
               ((mhu_fast_groups(s) - 1) << 11) |
               (rx && s->fast_group_interrupts ? 1U << 10 : 0) |
               (s->num_fast_channels - 1) : 0;
    case 0x100:
        return s->control[rx];
    case 0x140:
        return rx && s->num_fast_channels ? s->fast_control : 0;
    case 0x144:
        return rx && s->fast_group_interrupts ? s->fast_enable : 0;
    case 0x470:
        return rx ? mhu_fast_status(s) : 0;
    case 0xfc8:
        return 0x43b; /* Arm implementer. */
    case 0xfcc:
        return 0x20; /* MHU architecture v3.0. */
    default:
        return 0; /* Reserved and absent extensions are RAZ/WI. */
    }
}

static void mhu_box_write(void *opaque, hwaddr addr, uint64_t value,
                          unsigned size)
{
    MHUFrame *f = opaque;
    ARMMHUv3State *s = f->link;
    bool rx = f->receiver;

    if (addr >= 0x2000 && addr < 0x3000) {
        unsigned ch = (addr - 0x2000) / 64;

        if (ch < s->num_fifo_channels) {
            mhu_fifo_write(s, &s->fifo[ch], rx, addr & 63, value, size);
        }
    } else if (addr >= 0x3000 && addr < 0x4000) {
        unsigned word = (addr - 0x3000) / 4;
        unsigned ch = word / (s->fast_channel_width / 32);

        if (ch >= s->num_fast_channels) {
            return;
        }
        if (!rx) {
            s->fast_tx[word] = value;
            if (size == 8) {
                s->fast_tx[word + 1] = value >> 32;
            }
            s->fast_pending[ch / s->fast_channels_per_group] |=
                1U << (ch % s->fast_channels_per_group);
        }
        s->fast_rx[word] = value;
        if (size == 8) {
            s->fast_rx[word + 1] = value >> 32;
        }
    } else if (rx && s->num_fast_channels && addr == 0x140) {
        s->fast_control = value & 4;
    } else if (rx && s->num_fast_channels && s->fast_group_interrupts &&
               addr == 0x144) {
        s->fast_enable = value & mhu_fast_mask(s);
    } else if (addr == 0x100) {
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

static uint64_t mhu_read(void *opaque, hwaddr addr, unsigned size)
{
    MHUFrame *f = opaque;
    ARMMHUv3State *s = f->link;

    if (!s->tze || addr >= BLOCK_SIZE) {
        return mhu_box_read(f, addr % BLOCK_SIZE, size);
    }

    switch (addr) {
    case 0x000:
        return f->receiver ? 3 : 2; /* RSC or SSC */
    case 0x010:
    case 0x020:
    case 0x030:
    case 0x040:
    case 0xfc8:
    case 0xfcc:
        return mhu_box_read(f, addr, size);
    case 0x110:
        return s->security_group[f->receiver];
    default:
        return 0;
    }
}

static void mhu_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    MHUFrame *f = opaque;
    ARMMHUv3State *s = f->link;

    if (!s->tze || addr >= BLOCK_SIZE) {
        mhu_box_write(f, addr % BLOCK_SIZE, value, size);
    } else if (addr == 0x110 && (value & 3) < 2) {
        s->security_group[f->receiver] = value & 1;
    }
}

static bool mhu_valid(void *opaque, hwaddr addr, unsigned size,
                       bool is_write, MemTxAttrs attrs)
{
    MHUFrame *f = opaque;
    ARMMHUv3State *s = f->link;

    if (s->tze) {
        if (!attrs.unspecified && !attrs.secure &&
            (addr < BLOCK_SIZE || !s->security_group[f->receiver])) {
            return false;
        }
        if (addr < BLOCK_SIZE) {
            return size == 4;
        }
        addr -= BLOCK_SIZE;
    }
    if (size == 4) {
        return true;
    }
    if (addr >= 0x2000 && addr < 0x3000) {
        return (addr & 63) == 8 ? f->receiver :
               (addr & 63) == 0 && s->fifo_64bit;
    }
    return addr >= 0x3000 && addr < 0x4000 && s->fast_channel_width == 64;
}

static const MemoryRegionOps mhu_ops = {
    .read = mhu_read,
    .write = mhu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8,
               .accepts = mhu_valid },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static void mhu_reset(DeviceState *dev)
{
    ARMMHUv3State *s = ARM_MHUV3(dev);

    /*
     * Cfg2 FVP 11.32 resets both SG registers to 2 and allows S and NS
     * box accesses until firmware explicitly assigns the security group.
     */
    memset(s->security_group, s->fvp_tze_reset ? 2 : 0,
           sizeof(s->security_group));
    memset(s->status, 0, sizeof(s->status));
    memset(s->mask, 0, sizeof(s->mask));
    memset(s->ack, 0, sizeof(s->ack));
    memset(s->ack_enable, 0, sizeof(s->ack_enable));
    memset(s->control, 0, sizeof(s->control));
    memset(s->fast_tx, 0, sizeof(s->fast_tx));
    memset(s->fast_rx, 0, sizeof(s->fast_rx));
    memset(s->fast_pending, 0, sizeof(s->fast_pending));
    memset(s->fifo, 0, sizeof(s->fifo));
    for (unsigned i = 0; i < FIFO_CHANNELS; i++) {
        MHUFifo *f = &s->fifo[i];

        f->tx_flags = 2;
        f->control[0] = f->control[1] = 1;
        f->enable[0] = 1U << 31;
        f->enable[1] = 0x80000001U;
        f->tide[0] = f->tide[1] = ((s->fifo_depth - 1) & ~3U) << 16;
    }
    s->fast_control = 4;
    s->fast_enable = mhu_fast_mask(s);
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
        return;
    }
    if ((s->fast_channel_width != 32 && s->fast_channel_width != 64) ||
        s->num_fast_channels > FAST_CHANNELS / (s->fast_channel_width / 32)) {
        error_setg(errp, "MHUv3 fast channels require width 32/count <= 1024 "
                   "or width 64/count <= 512");
        return;
    }
    if (!s->fast_channels_per_group || s->fast_channels_per_group > 32 ||
        mhu_fast_groups(s) > FAST_GROUPS) {
        error_setg(errp, "MHUv3 fast-channels-per-group must be 1..32 "
                   "with at most 32 groups");
        return;
    }
    if (s->num_fifo_channels > FIFO_CHANNELS ||
        s->fifo_depth < 4 || s->fifo_depth > FIFO_BYTES) {
        error_setg(errp, "MHUv3 FIFO count must be 0..64 and "
                   "depth 4..1024 bytes");
        return;
    }
    if (s->tze) {
        for (unsigned i = 0; i < 2; i++) {
            memory_region_set_size(&s->frame[i].mr, 2 * BLOCK_SIZE);
        }
    }
    if (s->num_fast_channels) {
        qdev_init_gpio_out_named(dev, s->fast_channel_irq, "fast-channel-irq",
                                 s->num_fast_channels);
    }
}

static int mhu_pre_load(void *opaque)
{
    ARMMHUv3State *s = opaque;

    s->tze_migrated = false;
    s->fast_migrated = s->wide_migrated = s->fifo_migrated = false;
    s->fifo_64bit_expected = s->fifo_64bit;
    s->fast_topology_migrated = false;
    s->fast_group_interrupts_expected = s->fast_group_interrupts;
    return 0;
}

static int mhu_post_load(void *opaque, int version_id)
{
    ARMMHUv3State *s = opaque;

    if (s->tze != s->tze_migrated ||
        !!s->num_fast_channels != s->fast_migrated ||
        (s->fast_channel_width == 64) != s->wide_migrated ||
        !!s->num_fifo_channels != s->fifo_migrated ||
        (s->fast_channels_per_group != 32 || !s->fast_group_interrupts) !=
        s->fast_topology_migrated) {
        return -EINVAL;
    }
    mhu_update(s);
    return 0;
}

static bool mhu_tze_needed(void *opaque)
{
    return ((ARMMHUv3State *)opaque)->tze;
}

static int mhu_tze_post_load(void *opaque, int version_id)
{
    ARMMHUv3State *s = opaque;

    s->tze_migrated = true;
    return 0;
}

static const VMStateDescription vmstate_mhu_tze = {
    .name = TYPE_ARM_MHUV3 "/trustzone",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = mhu_tze_needed,
    .post_load = mhu_tze_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(security_group, ARMMHUv3State, 2),
        VMSTATE_END_OF_LIST()
    },
};

static bool mhu_fast_needed(void *opaque)
{
    return ((ARMMHUv3State *)opaque)->num_fast_channels != 0;
}

static int mhu_fast_post_load(void *opaque, int version_id)
{
    ARMMHUv3State *s = opaque;

    s->fast_migrated = true;
    return 0;
}

static const VMStateDescription vmstate_mhu_fast = {
    .name = TYPE_ARM_MHUV3 "/fast-channels",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = mhu_fast_needed,
    .post_load = mhu_fast_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(num_fast_channels, ARMMHUv3State),
        VMSTATE_UINT32_ARRAY(fast_tx, ARMMHUv3State, FAST_CHANNELS),
        VMSTATE_UINT32_ARRAY(fast_rx, ARMMHUv3State, FAST_CHANNELS),
        VMSTATE_UINT32_ARRAY(fast_pending, ARMMHUv3State, FAST_GROUPS),
        VMSTATE_UINT32(fast_control, ARMMHUv3State),
        VMSTATE_UINT32(fast_enable, ARMMHUv3State),
        VMSTATE_END_OF_LIST()
    },
};

static bool mhu_fast_topology_needed(void *opaque)
{
    ARMMHUv3State *s = opaque;

    return s->fast_channels_per_group != 32 || !s->fast_group_interrupts;
}

static int mhu_fast_topology_post_load(void *opaque, int version_id)
{
    ARMMHUv3State *s = opaque;

    if (s->fast_group_interrupts != s->fast_group_interrupts_expected) {
        return -EINVAL;
    }
    s->fast_topology_migrated = true;
    return 0;
}

/* Keep the existing stream unchanged for the default 32-channel groups. */
static const VMStateDescription vmstate_mhu_fast_topology = {
    .name = TYPE_ARM_MHUV3 "/fast-channel-topology",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = mhu_fast_topology_needed,
    .post_load = mhu_fast_topology_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(fast_channels_per_group, ARMMHUv3State),
        VMSTATE_BOOL(fast_group_interrupts, ARMMHUv3State),
        VMSTATE_END_OF_LIST()
    },
};

static bool mhu_wide_needed(void *opaque)
{
    return ((ARMMHUv3State *)opaque)->fast_channel_width == 64;
}

static int mhu_wide_post_load(void *opaque, int version_id)
{
    ((ARMMHUv3State *)opaque)->wide_migrated = true;
    return 0;
}

static const VMStateDescription vmstate_mhu_wide = {
    .name = TYPE_ARM_MHUV3 "/wide-fast-channels",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = mhu_wide_needed,
    .post_load = mhu_wide_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(fast_channel_width, ARMMHUv3State),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_mhu_fifo_channel = {
    .name = TYPE_ARM_MHUV3 "/fifo-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(data, MHUFifo, FIFO_BYTES),
        VMSTATE_UINT8_ARRAY(flags, MHUFifo, FIFO_BYTES),
        VMSTATE_UINT8_ARRAY(history, MHUFifo, 8),
        VMSTATE_UINT32(head, MHUFifo),
        VMSTATE_UINT32(count, MHUFifo),
        VMSTATE_UINT32(tx_flags, MHUFifo),
        VMSTATE_UINT32(ack_count, MHUFifo),
        VMSTATE_UINT32_ARRAY(control, MHUFifo, 2),
        VMSTATE_UINT32_ARRAY(status, MHUFifo, 2),
        VMSTATE_UINT32_ARRAY(enable, MHUFifo, 2),
        VMSTATE_UINT32_ARRAY(tide, MHUFifo, 2),
        VMSTATE_BOOL(push_error, MHUFifo),
        VMSTATE_END_OF_LIST()
    },
};

static bool mhu_fifo_needed(void *opaque)
{
    return ((ARMMHUv3State *)opaque)->num_fifo_channels != 0;
}

static int mhu_fifo_post_load(void *opaque, int version_id)
{
    ARMMHUv3State *s = opaque;

    if (s->fifo_64bit != s->fifo_64bit_expected) {
        return -EINVAL;
    }

    for (unsigned i = 0; i < s->num_fifo_channels; i++) {
        if (s->fifo[i].head >= s->fifo_depth ||
            s->fifo[i].count > s->fifo_depth) {
            return -EINVAL;
        }
    }
    s->fifo_migrated = true;
    return 0;
}

static const VMStateDescription vmstate_mhu_fifo = {
    .name = TYPE_ARM_MHUV3 "/fifo-channels",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = mhu_fifo_needed,
    .post_load = mhu_fifo_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(num_fifo_channels, ARMMHUv3State),
        VMSTATE_UINT32_EQUAL(fifo_depth, ARMMHUv3State),
        VMSTATE_BOOL(fifo_64bit, ARMMHUv3State),
        VMSTATE_STRUCT_ARRAY(fifo, ARMMHUv3State, FIFO_CHANNELS, 1,
                             vmstate_mhu_fifo_channel, MHUFifo),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_mhu = {
    .name = TYPE_ARM_MHUV3,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = mhu_pre_load,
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
    .subsections = (const VMStateDescription * const []) {
        &vmstate_mhu_tze,
        &vmstate_mhu_fast,
        &vmstate_mhu_wide,
        &vmstate_mhu_fifo,
        &vmstate_mhu_fast_topology,
        NULL
    },
};

static const Property mhu_properties[] = {
    DEFINE_PROP_BOOL("fvp-tze-reset", ARMMHUv3State, fvp_tze_reset, false),
    DEFINE_PROP_BOOL("trustzone", ARMMHUv3State, tze, false),
    DEFINE_PROP_UINT32("num-channels", ARMMHUv3State, num_channels, 1),
    DEFINE_PROP_UINT32("num-fast-channels", ARMMHUv3State,
                       num_fast_channels, 0),
    DEFINE_PROP_UINT32("fast-channel-width", ARMMHUv3State,
                       fast_channel_width, 32),
    DEFINE_PROP_UINT32("fast-channels-per-group", ARMMHUv3State,
                       fast_channels_per_group, 32),
    DEFINE_PROP_BOOL("fast-group-interrupts", ARMMHUv3State,
                    fast_group_interrupts, true),
    DEFINE_PROP_UINT32("num-fifo-channels", ARMMHUv3State,
                       num_fifo_channels, 0),
    DEFINE_PROP_UINT32("fifo-depth", ARMMHUv3State, fifo_depth, 32),
    DEFINE_PROP_BOOL("fifo-64bit", ARMMHUv3State, fifo_64bit, false),
};

static void mhu_init(Object *obj)
{
    ARMMHUv3State *s = ARM_MHUV3(obj);

    qdev_init_gpio_out_named(DEVICE(obj), s->fast_irq, "fast-irq", FAST_GROUPS);
    qdev_init_gpio_out_named(DEVICE(obj), s->fifo_irq[0], "fifo-tx-irq",
                             FIFO_CHANNELS);
    qdev_init_gpio_out_named(DEVICE(obj), s->fifo_irq[1], "fifo-rx-irq",
                             FIFO_CHANNELS);
    for (unsigned i = 0; i < 2; i++) {
        s->frame[i].link = s;
        s->frame[i].receiver = i;
        memory_region_init_io(&s->frame[i].mr, obj, &mhu_ops, &s->frame[i],
                              i ? "mhuv3.mbx" : "mhuv3.pbx", BLOCK_SIZE);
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
