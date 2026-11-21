/*
 * DMA-350 functional transfers for local Zena CSS experiments.
 * Register contract: Arm 102482_0000_04_en, sections 5.6 and 6.4-6.5.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/arm/arm-security.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/dma/arm-dma350.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"

#define CH_CMD       (0x00 / 4)
#define CH_STATUS    (0x04 / 4)
#define CH_INTREN    (0x08 / 4)
#define CH_CTRL      (0x0c / 4)
#define CH_SRCADDR   (0x10 / 4)
#define CH_DESADDR   (0x18 / 4)
#define CH_XSIZE     (0x20 / 4)
#define CH_XSIZEHI   (0x24 / 4)
#define CH_SRCCFG    (0x28 / 4)
#define CH_DESCFG    (0x2c / 4)
#define CH_XADDRINC  (0x30 / 4)
#define CH_YSTRIDE   (0x34 / 4)
#define CH_FILLVAL   (0x38 / 4)
#define CH_YSIZE     (0x3c / 4)
#define CH_TMPLTCFG  (0x40 / 4)
#define CH_SRCTMPLT  (0x44 / 4)
#define CH_DESTMPLT  (0x48 / 4)
#define CH_WRKREGPTR (0x88 / 4)
#define CH_WRKREGVAL (0x8c / 4)
#define CH_SRCTRIG   (0x4c / 4)
#define CH_DESTRIG   (0x50 / 4)
#define CH_OUTTRIG   (0x54 / 4)
#define CH_GPOEN0     (0x58 / 4)
#define CH_GPOVAL0    (0x60 / 4)
#define CH_LINKATTR  (0x70 / 4)
#define CH_AUTOCFG   (0x74 / 4)
#define CH_LINKADDR  (0x78 / 4)
#define CH_ERRINFO   (0x90 / 4)
#define CMD_ENABLE   BIT(0)
#define CMD_CLEAR    BIT(1)
#define CMD_DISABLE  BIT(2)
#define CMD_STOP     BIT(3)
#define CMD_PAUSE    BIT(4)
#define CMD_RESUME   BIT(5)
#define STAT_DONE    BIT(16)
#define STAT_ERR     BIT(17)
#define STAT_DISABLED BIT(18)
#define STAT_STOPPED BIT(19)
#define STAT_PAUSED  BIT(20)
#define STAT_RESUME  BIT(21)
#define STAT_SRCWAIT BIT(24)
#define STAT_DESWAIT BIT(25)
#define STAT_OUTWAIT BIT(26)
#define STAT_WAIT    (STAT_SRCWAIT | STAT_DESWAIT | STAT_OUTWAIT)
#define INTR_MASK    0x70f
#define STAT_W1C     (STAT_DONE | STAT_ERR | STAT_DISABLED | STAT_STOPPED)
#define CFG_ERROR    (BIT(25) | BIT(1))
#define BUS_READ_ERROR (BIT(16) | BIT(0))
#define BUS_WRITE_ERROR (BIT(17) | BIT(0))

struct ARMDMA350State;
typedef struct DMA350Channel {
    struct ARMDMA350State *dma;
    QEMUTimer *timer;
    uint32_t reg[64];
    uint32_t cfg;
    uint32_t initial[32];
    uint64_t line[2];
    uint32_t lines[2];
    uint32_t xsize[2];
    unsigned triggers;
    unsigned flow_left[2];
    bool flow_sw[2];
    unsigned template_pos[2];
    bool between;
    bool global_pause;
    unsigned index;
} DMA350Channel;

struct ARMDMA350State {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    MemoryRegion *memory;
    AddressSpace as;
    qemu_irq irq[3 + ARM_DMA350_CHANNELS];
    DMA350Channel ch[ARM_DMA350_CHANNELS];
    uint32_t num_channels;
    uint32_t address_width;
    uint32_t num_triggers;
    uint32_t gpo_width;
    uint32_t nonsec;
    uint32_t sec_ctrl;
    uint32_t sec_status;
    uint32_t ctrl[2];
    uint32_t chptr[2];
    uint32_t unit_status[2];
    bool was_busy[2];
    DMA350Channel *accessing;
    uint32_t trigger_levels;
    uint32_t trigger_nonsec;
    uint32_t trigger_ack;
    uint8_t trigger_type[32];
    unsigned trigger_owner[32];
    qemu_irq ack[32];
    qemu_irq ack_type[64];
    uint32_t gpo_value[ARM_DMA350_CHANNELS];
    qemu_irq gpo[ARM_DMA350_CHANNELS * 32];
};

static unsigned channel_world(DMA350Channel *c)
{
    return !!(c->dma->nonsec & BIT(c->index));
}

static uint32_t channel_irqs(ARMDMA350State *s, unsigned world)
{
    uint32_t bits = 0;

    for (unsigned i = 0; i < s->num_channels; i++) {
        if (channel_world(&s->ch[i]) == world &&
            (s->ch[i].reg[CH_STATUS] & INTR_MASK)) {
            bits |= BIT(i);
        }
    }
    return bits;
}

static void dma350_update_irq(ARMDMA350State *s)
{
    for (unsigned i = 0; i < 2; i++) {
        bool busy = false;

        for (unsigned j = 0; j < s->num_channels; j++) {
            busy |= channel_world(&s->ch[j]) == i &&
                    (s->ch[j].reg[CH_CMD] & CMD_ENABLE);
        }
        if (s->was_busy[i] && !busy) {
            s->unit_status[i] |= BIT(17);
        }
        s->was_busy[i] = busy;
        s->unit_status[i] = (s->unit_status[i] & ~15) |
                            ((s->unit_status[i] >> 16) & s->ctrl[i] & 14) |
                            !!((s->ctrl[i] & 1) && channel_irqs(s, i));
        qemu_set_irq(s->irq[i], !!(s->unit_status[i] & 15));
    }
    qemu_set_irq(s->irq[2], s->sec_status & 1);
    for (unsigned i = 0; i < s->num_channels; i++) {
        qemu_set_irq(s->irq[3 + i], !!(s->ch[i].reg[CH_STATUS] & INTR_MASK));
    }
}

static void channel_event(DMA350Channel *c, uint32_t status)
{
    c->reg[CH_STATUS] |= status | ((status >> 16) & c->reg[CH_INTREN]);
    dma350_update_irq(c->dma);
}

static void channel_reset(DMA350Channel *c)
{
    timer_del(c->timer);
    memset(c->reg, 0, sizeof(c->reg));
    c->between = c->global_pause = false;
    c->triggers = 0;
    memset(c->flow_left, 0, sizeof(c->flow_left));
    memset(c->flow_sw, 0, sizeof(c->flow_sw));
    memset(c->initial, 0, sizeof(c->initial));
    memset(c->line, 0, sizeof(c->line));
    memset(c->lines, 0, sizeof(c->lines));
    memset(c->xsize, 0, sizeof(c->xsize));
    memset(c->template_pos, 0, sizeof(c->template_pos));
    c->reg[CH_SRCTMPLT] = c->reg[CH_DESTMPLT] = 1;
    c->reg[CH_CTRL] = 0x00200200;
    c->reg[CH_SRCCFG] = c->reg[CH_DESCFG] = 0x000f0400;
}

static void channel_release_triggers(DMA350Channel *c)
{
    ARMDMA350State *s = c->dma;

    for (unsigned n = 0; n < s->num_triggers; n++) {
        if (s->trigger_owner[n] &&
            (s->trigger_owner[n] - 1) / 2 == c->index) {
            s->trigger_owner[n] = s->trigger_ack & BIT(n) ? UINT_MAX : 0;
        }
    }
    memset(c->flow_left, 0, sizeof(c->flow_left));
}

static void channel_finish(DMA350Channel *c, uint32_t event)
{
    bool clear = c->reg[CH_CMD] & CMD_CLEAR;

    channel_release_triggers(c);
    c->reg[CH_CMD] = 0;
    c->reg[CH_STATUS] &= ~(STAT_PAUSED | STAT_RESUME | STAT_WAIT | 0x700);
    timer_del(c->timer);
    channel_event(c, event);
    if (clear) {
        channel_reset(c);
        dma350_update_irq(c->dma);
    }
}

static void channel_error(DMA350Channel *c, uint32_t error)
{
    c->reg[CH_ERRINFO] = error;
    channel_finish(c, STAT_ERR);
}

static uint32_t channel_count(DMA350Channel *c, bool dst)
{
    unsigned shift = dst ? 16 : 0;

    return ((c->reg[CH_XSIZE] >> shift) & 0xffff) |
           (((c->reg[CH_XSIZEHI] >> shift) & 0xffff) << 16);
}

static void channel_set_count(DMA350Channel *c, bool dst, uint32_t count)
{
    unsigned shift = dst ? 16 : 0;

    c->reg[CH_XSIZE] = deposit32(c->reg[CH_XSIZE], shift, 16, count);
    c->reg[CH_XSIZEHI] = deposit32(c->reg[CH_XSIZEHI], shift, 16, count >> 16);
}

static MemTxAttrs channel_attrs(DMA350Channel *c, unsigned reg)
{
    bool secure = !channel_world(c) && !(c->reg[reg] & BIT(10));

    return (MemTxAttrs) {
        .secure = secure,
        .space = arm_secure_to_space(secure),
        .user = !(c->cfg & BIT(17)) || !(c->reg[reg] & BIT(11)),
        .memory = false,
    };
}

static uint64_t channel_address(DMA350Channel *c, unsigned reg)
{
    return c->reg[reg] | ((uint64_t)c->reg[reg + 1] << 32);
}

static void channel_set_address(DMA350Channel *c, unsigned reg, uint64_t value)
{
    c->reg[reg] = value;
    c->reg[reg + 1] = c->dma->address_width == 64 ? value >> 32 : 0;
}

static void channel_schedule(DMA350Channel *c)
{
    timer_mod(c->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1);
}

static void channel_wait(DMA350Channel *c, uint32_t wait)
{
    c->reg[CH_STATUS] &= ~(STAT_WAIT | 0x700);
    channel_event(c, wait);
}

static bool channel_hw_trigger(DMA350Channel *c, unsigned reg)
{
    return channel_world(c) ==
           !!(c->dma->trigger_nonsec & BIT(c->reg[reg] & 31)) &&
           (c->reg[reg] & 255) < c->dma->num_triggers &&
           extract32(c->reg[reg], 8, 2) == 2 &&
           (c->dma->trigger_levels & BIT(c->reg[reg] & 255));
}

static bool channel_flow(DMA350Channel *c, unsigned side)
{
    return (c->reg[CH_CTRL] & BIT(25 + side)) &&
           (c->reg[side ? CH_DESTRIG : CH_SRCTRIG] & 0xf00) == 0xa00;
}

static bool channel_flow_ready(DMA350Channel *c)
{
    ARMDMA350State *s = c->dma;
    uint32_t wait = 0;

    for (unsigned side = 0; side < 2; side++) {
        uint32_t cfg = c->reg[side ? CH_DESTRIG : CH_SRCTRIG];
        unsigned n = cfg & 255;

        if (!channel_flow(c, side)) {
            continue;
        }
        if (!c->flow_left[side] && s->trigger_owner[n] == c->index * 2 + side + 1 &&
            !(s->trigger_ack & BIT(n)) &&
            (s->trigger_levels & BIT(n)) && channel_count(c, side)) {
            c->flow_left[side] = s->trigger_type[n] & 2 ?
                                extract32(cfg, 16, 8) + 1 : 1;
            c->flow_sw[side] = false;
        }
        if ((!c->flow_left[side] && channel_count(c, side)) ||
            ((s->trigger_ack & BIT(n)) && !c->flow_sw[side])) {
            wait |= BIT(24 + side);
        }
    }
    channel_wait(c, wait);
    return !wait;
}

static void channel_flow_advance(DMA350Channel *c, unsigned side)
{
    ARMDMA350State *s = c->dma;
    unsigned n = c->reg[side ? CH_DESTRIG : CH_SRCTRIG] & 255;
    bool last = !channel_count(c, side);

    if (!channel_flow(c, side)) {
        return;
    }
    if (--c->flow_left[side] && !last) {
        return;
    }
    c->flow_left[side] = 0;
    if (!c->flow_sw[side]) {
        /* Qualifiers must be visible before the request owner observes ACK. */
        qemu_set_irq(s->ack_type[n * 2], 0);
        qemu_set_irq(s->ack_type[n * 2 + 1], last);
        s->trigger_ack |= BIT(n);
        qemu_set_irq(s->ack[n], 1);
    }
}

static bool channel_prepare(DMA350Channel *c, bool fresh)
{
    uint32_t ctrl = c->reg[CH_CTRL];
    unsigned xtype = extract32(ctrl, 9, 3);
    unsigned ytype = extract32(ctrl, 12, 3);
    unsigned done = extract32(ctrl, 21, 3);
    unsigned reload = extract32(ctrl, 18, 3);

    if (xtype > 3 || ytype > 3 || (done != 0 && done != 1 && done != 3) ||
        (reload && !(reload & 1)) || (ctrl & BIT(29)) ||
        ((ctrl & BIT(25)) && (c->reg[CH_SRCTRIG] & 0xf00) != 0 &&
         (c->reg[CH_SRCTRIG] & 0xf00) != 0x200 &&
         (c->reg[CH_SRCTRIG] & 0xf00) != 0xa00) ||
        ((ctrl & BIT(26)) && (c->reg[CH_DESTRIG] & 0xf00) != 0 &&
         (c->reg[CH_DESTRIG] & 0xf00) != 0x200 &&
         (c->reg[CH_DESTRIG] & 0xf00) != 0xa00) ||
        ((ctrl & BIT(27)) && (c->reg[CH_OUTTRIG] & 0x300))) {
        channel_error(c, CFG_ERROR);
        return false;
    }
    for (unsigned i = 0; i < 2; i++) {
        uint32_t trigger = c->reg[i ? CH_DESTRIG : CH_SRCTRIG];

        if ((ctrl & BIT(25 + i)) && (trigger & 0x300) == 0x200 &&
            ((trigger & 255) >= c->dma->num_triggers ||
             channel_world(c) !=
             !!(c->dma->trigger_nonsec & BIT(trigger & 31)))) {
            channel_error(c, CFG_ERROR);
            return false;
        }
    }
    if ((channel_flow(c, 0) || channel_flow(c, 1)) &&
        (xtype != 1 || ytype ||
         channel_count(c, 0) != channel_count(c, 1) ||
         ((ctrl & BIT(25)) && (ctrl & BIT(26)) &&
          (c->reg[CH_SRCTRIG] & 0x300) == 0x200 &&
          (c->reg[CH_DESTRIG] & 0x300) == 0x200 &&
          (c->reg[CH_SRCTRIG] & 255) == (c->reg[CH_DESTRIG] & 255)))) {
        channel_error(c, CFG_ERROR);
        return false;
    }
    for (unsigned side = 0; side < 2; side++) {
        unsigned n = c->reg[side ? CH_DESTRIG : CH_SRCTRIG] & 255;

        if ((ctrl & BIT(25 + side)) &&
            (c->reg[side ? CH_DESTRIG : CH_SRCTRIG] & 0x300) == 0x200) {
            if (c->dma->trigger_owner[n] &&
                (c->dma->trigger_owner[n] - 1) / 2 != c->index) {
                channel_error(c, CFG_ERROR);
                return false;
            }
            if (!c->dma->trigger_owner[n]) {
                c->dma->trigger_owner[n] = c->index * 2 + side + 1;
            }
        }
    }
    memset(c->flow_left, 0, sizeof(c->flow_left));
    memset(c->flow_sw, 0, sizeof(c->flow_sw));
    if (fresh) {
        memcpy(c->initial, c->reg, sizeof(c->initial));
    }
    for (unsigned i = 0; i < 2; i++) {
        c->template_pos[i] = 0;
        c->line[i] = channel_address(c, i ? CH_DESADDR : CH_SRCADDR);
        c->xsize[i] = channel_count(c, i);
        c->lines[i] = ytype ? extract32(c->reg[CH_YSIZE], 16 * i, 16) : 1;
        if (!c->xsize[i]) {
            c->lines[i] = 0;
        }
    }
    /* No producer is an empty command unless the selected mode can fill. */
    if (!c->lines[0] && (ytype ? ytype != 3 : xtype != 3)) {
        c->lines[1] = 0;
    }
    if (!ytype && xtype == 1 && c->lines[0] && c->lines[1] &&
        c->xsize[0] != c->xsize[1]) {
        channel_error(c, CFG_ERROR);
        return false;
    }
    c->triggers = 0;
    c->between = false;
    if (ctrl & BIT(28)) {
        uint32_t value = (c->dma->gpo_value[c->index] & ~c->reg[CH_GPOEN0]) |
                         (c->reg[CH_GPOVAL0] & c->reg[CH_GPOEN0]);

        c->dma->gpo_value[c->index] = value;
        for (unsigned i = 0; i < 32; i++) {
            qemu_set_irq(c->dma->gpo[c->index * 32 + i], !!(value & BIT(i)));
        }
    }
    channel_wait(c, ((ctrl & BIT(25)) && !channel_flow(c, 0) && !channel_hw_trigger(c, CH_SRCTRIG) ?
                     STAT_SRCWAIT : 0) |
                    ((ctrl & BIT(26)) && !channel_flow(c, 1) && !channel_hw_trigger(c, CH_DESTRIG) ?
                     STAT_DESWAIT : 0));
    if (c->dma->ctrl[channel_world(c)] & BIT(8)) {
        channel_finish(c, STAT_STOPPED);
    } else {
        c->global_pause = c->dma->ctrl[channel_world(c)] & BIT(9);
        if (c->global_pause) {
            c->reg[CH_STATUS] |= STAT_PAUSED;
        }
        channel_schedule(c);
    }
    return true;
}

static void channel_config(DMA350Channel *c, unsigned reg, uint32_t value)
{
    switch (reg) {
    case CH_INTREN:
        c->reg[reg] = value & INTR_MASK;
        break;
    case CH_CTRL:
        c->reg[reg] = value & (0x0ffc7e03 |
                              (c->dma->gpo_width ? BIT(28) : 0));
        break;
    case CH_SRCADDR:
    case CH_DESADDR:
    case CH_XSIZE:
    case CH_XSIZEHI:
    case CH_XADDRINC:
    case CH_YSTRIDE:
    case CH_FILLVAL:
    case CH_YSIZE:
        c->reg[reg] = value;
        break;
    case CH_SRCADDR + 1:
    case CH_DESADDR + 1:
    case CH_LINKADDR + 1:
        c->reg[reg] = c->dma->address_width == 64 ? value : 0;
        break;
    case CH_SRCCFG:
    case CH_DESCFG:
        c->reg[reg] = value & 0xf0fff;
        break;
    case CH_TMPLTCFG:
        c->reg[reg] = value & 0x1f1f00;
        break;
    case CH_SRCTMPLT:
    case CH_DESTMPLT:
        c->reg[reg] = value | 1;
        break;
    case CH_GPOEN0:
    case CH_GPOVAL0:
        c->reg[reg] = c->dma->gpo_width ?
                      value & MAKE_64BIT_MASK(0, c->dma->gpo_width) : 0;
        break;
    case CH_SRCTRIG:
    case CH_DESTRIG:
        c->reg[reg] = value & 0xff0fff;
        break;
    case CH_OUTTRIG:
        c->reg[reg] = value & 0x300;
        break;
    case CH_LINKATTR:
        c->reg[reg] = value & 0x3ff;
        break;
    case CH_AUTOCFG:
        c->reg[reg] = value & 0x1ffff;
        break;
    case CH_LINKADDR:
        c->reg[reg] = value & ~2U;
        break;
    }
}

static bool channel_fetch(DMA350Channel *c)
{
    uint64_t addr = channel_address(c, CH_LINKADDR) & ~3ULL;
    uint32_t words[32], header;
    bool secure = !channel_world(c);
    MemTxAttrs attrs = {
        .secure = secure,
        .space = arm_secure_to_space(secure),
        .user = !(c->cfg & BIT(17)),
        .memory = true,
    };

    if (address_space_read(&c->dma->as, addr, attrs, words, 4) != MEMTX_OK) {
        channel_error(c, BUS_READ_ERROR);
        return false;
    }
    header = ldl_le_p(words);
    if (!header || (header & (BIT(1) | BIT(23) | BIT(25) | BIT(27)))) {
        channel_error(c, BIT(24) | BIT(1));
        return false;
    }
    unsigned count = ctpop32(header & ~1U);
    if (count && (addr > UINT64_MAX - (count + 1) * 4 ||
        (c->dma->address_width == 32 &&
         addr + (count + 1) * 4 > (1ULL << 32)) ||
        address_space_read(&c->dma->as, addr + 4, attrs,
                           words, count * 4) != MEMTX_OK)) {
        channel_error(c, BUS_READ_ERROR);
        return false;
    }
    if (header & 1) {
        memset(&c->reg[CH_INTREN], 0, (32 - CH_INTREN) * sizeof(uint32_t));
        c->reg[CH_SRCTMPLT] = c->reg[CH_DESTMPLT] = 1;
        c->reg[CH_CTRL] = 0x00200200;
        c->reg[CH_SRCCFG] = c->reg[CH_DESCFG] = 0xf0400;
    }
    for (unsigned i = 2, word = 0; i < 32; i++) {
        if (header & BIT(i)) {
            channel_config(c, i, ldl_le_p(&words[word++]));
        }
    }
    return channel_prepare(c, true);
}

static void channel_next(DMA350Channel *c)
{
    c->between = false;
    if (c->reg[CH_CMD] & CMD_DISABLE) {
        channel_finish(c, STAT_DISABLED);
    } else if (c->reg[CH_AUTOCFG]) {
        if (!(c->reg[CH_AUTOCFG] & BIT(16))) {
            c->reg[CH_AUTOCFG]--;
        }
        channel_prepare(c, false);
    } else if (c->reg[CH_LINKADDR] & 1) {
        channel_fetch(c);
    } else {
        channel_finish(c, 0);
    }
}

static void channel_complete(DMA350Channel *c)
{
    uint32_t ctrl = c->reg[CH_CTRL];
    unsigned done = extract32(ctrl, 21, 3);
    unsigned reload = extract32(ctrl, 18, 3);
    bool notify = done == 3 || (done == 1 && !c->reg[CH_AUTOCFG]);
    bool more = c->reg[CH_AUTOCFG] || (c->reg[CH_LINKADDR] & 1);

    channel_release_triggers(c);
    if (notify) {
        channel_event(c, STAT_DONE);
    }
    if (reload) {
        c->reg[CH_XSIZE] = c->initial[CH_XSIZE];
        c->reg[CH_XSIZEHI] = c->initial[CH_XSIZEHI];
        c->reg[CH_YSIZE] = c->initial[CH_YSIZE];
        if (reload & 2) {
            c->reg[CH_SRCADDR] = c->initial[CH_SRCADDR];
            c->reg[CH_SRCADDR + 1] = c->initial[CH_SRCADDR + 1];
        }
        if (reload & 4) {
            c->reg[CH_DESADDR] = c->initial[CH_DESADDR];
            c->reg[CH_DESADDR + 1] = c->initial[CH_DESADDR + 1];
        }
    }
    if (more && notify && (ctrl & BIT(24)) &&
        !(c->reg[CH_CMD] & CMD_DISABLE)) {
        c->between = true;
        c->reg[CH_STATUS] |= STAT_PAUSED | STAT_RESUME;
    } else {
        channel_next(c);
    }
}

static void channel_line_end(DMA350Channel *c, unsigned side, unsigned size)
{
    unsigned reg = side ? CH_DESADDR : CH_SRCADDR;
    unsigned ytype = extract32(c->reg[CH_CTRL], 12, 3);

    if (c->lines[side]) {
        c->lines[side]--;
    }
    if (ytype) {
        c->template_pos[side] = 0;
        c->line[side] += (int64_t)size *
                         (int16_t)(c->reg[CH_YSTRIDE] >> (side * 16));
        channel_set_address(c, reg, c->line[side]);
        c->reg[CH_YSIZE] = deposit32(c->reg[CH_YSIZE], side * 16, 16,
                                     c->lines[side]);
    }
    if (c->lines[side]) {
        channel_set_count(c, side, c->xsize[side]);
    }
}

static MemTxResult channel_transfer(DMA350Channel *c, bool write, void *buf,
                                    unsigned size)
{
    unsigned addr_reg = write ? CH_DESADDR : CH_SRCADDR;
    unsigned cfg_reg = write ? CH_DESCFG : CH_SRCCFG;
    uint64_t addr = channel_address(c, addr_reg) & ~(uint64_t)(size - 1);
    MemTxResult result;

    /* Cross-channel programming is used by ROM ICS; self-access is blocked. */
    c->dma->accessing = c;
    result = address_space_rw(&c->dma->as, addr, channel_attrs(c, cfg_reg),
                              buf, size, write);
    c->dma->accessing = NULL;
    return result;
}

static void channel_advance(DMA350Channel *c, unsigned side, unsigned size)
{
    unsigned length = extract32(c->reg[CH_TMPLTCFG], side ? 16 : 8, 5) + 1;
    uint32_t pattern = c->reg[side ? CH_DESTMPLT : CH_SRCTMPLT];
    unsigned steps = 0;
    unsigned reg = side ? CH_DESADDR : CH_SRCADDR;
    int16_t increment = c->reg[CH_XADDRINC] >> (side * 16);

    do {
        steps++;
        c->template_pos[side] = (c->template_pos[side] + 1) % length;
    } while (!(pattern & BIT(c->template_pos[side])));
    channel_set_address(c, reg, channel_address(c, reg) +
                        (int64_t)size * increment * steps);
}

static void channel_run(void *opaque)
{
    DMA350Channel *c = opaque;
    uint32_t ctrl = c->reg[CH_CTRL];
    unsigned size = 1U << (ctrl & 3);
    unsigned xtype = extract32(ctrl, 9, 3);
    unsigned ytype = extract32(ctrl, 12, 3);
    uint8_t data[8];

    if (!(c->reg[CH_CMD] & CMD_ENABLE) ||
        (c->reg[CH_STATUS] & (STAT_PAUSED | STAT_WAIT))) {
        return;
    }
    if (c->between) {
        channel_next(c);
        return;
    }
    if ((channel_flow(c, 0) || channel_flow(c, 1)) &&
        !channel_flow_ready(c)) {
        return;
    }
    /* shortcut: paired beats omit FIFO prefetch; add it for decoupled timing. */
    for (unsigned n = 0; xtype && c->lines[1] && n < 256; n++) {
        uint32_t src_count = channel_count(c, false);
        uint32_t dst_count = channel_count(c, true);

        if ((channel_flow(c, 0) || channel_flow(c, 1)) &&
            !channel_flow_ready(c)) {
            return;
        }
        if (!c->lines[0] && ytype == 2) {
            c->line[0] = c->initial[CH_SRCADDR] |
                         ((uint64_t)c->initial[CH_SRCADDR + 1] << 32);
            channel_set_address(c, CH_SRCADDR, c->line[0]);
            c->lines[0] = c->initial[CH_YSIZE] & 0xffff;
            src_count = c->xsize[0];
            channel_set_count(c, false, src_count);
        }
        if (!c->lines[0] && ytype != 3 && !(xtype == 3 && !ytype)) {
            break;
        }
        if (!src_count && xtype == 2) {
            channel_set_address(c, CH_SRCADDR, c->line[0]);
            c->template_pos[0] = 0;
            src_count = c->xsize[0];
        }
        if (!c->lines[0] || !src_count) {
            stl_le_p(data, c->reg[CH_FILLVAL]);
            stl_le_p(data + 4, c->reg[CH_FILLVAL]);
        } else if (channel_transfer(c, false, data, size) != MEMTX_OK) {
            channel_error(c, BUS_READ_ERROR);
            return;
        }
        if (channel_transfer(c, true, data, size) != MEMTX_OK) {
            channel_error(c, BUS_WRITE_ERROR);
            return;
        }
        if (c->lines[0] && src_count) {
            channel_advance(c, 0, size);
            channel_set_count(c, false, --src_count);
            if (!src_count && xtype == 1) {
                channel_line_end(c, 0, size);
            }
        }
        channel_advance(c, 1, size);
        channel_set_count(c, true, --dst_count);
        channel_flow_advance(c, 0);
        channel_flow_advance(c, 1);
        if (!dst_count) {
            channel_line_end(c, 1, size);
            if (xtype != 1 && c->lines[0]) {
                channel_line_end(c, 0, size);
            }
        }
    }
    if (xtype && c->lines[1] &&
        (c->lines[0] || (xtype == 3 && !ytype) || ytype == 2 || ytype == 3)) {
        channel_schedule(c);
        return;
    }
    if ((channel_flow(c, 0) || channel_flow(c, 1)) &&
        !channel_flow_ready(c)) {
        return;
    }
    if ((ctrl & BIT(27)) && !(c->triggers & 4)) {
        channel_wait(c, STAT_OUTWAIT);
        return;
    }
    channel_complete(c);
}

static void channel_command(DMA350Channel *c, uint32_t value)
{
    if (c->reg[CH_CMD] & CMD_ENABLE) {
        c->reg[CH_CMD] |= value & (CMD_CLEAR | CMD_DISABLE);
        if (value & CMD_STOP) {
            channel_finish(c, STAT_STOPPED);
        } else if (value & CMD_PAUSE) {
            c->reg[CH_CMD] |= CMD_PAUSE;
            c->reg[CH_STATUS] |= STAT_PAUSED | STAT_RESUME;
            timer_del(c->timer);
        } else if (value & CMD_RESUME) {
            c->reg[CH_CMD] &= ~CMD_PAUSE;
            c->reg[CH_STATUS] &= ~STAT_RESUME;
            if (!c->global_pause) {
                c->reg[CH_STATUS] &= ~STAT_PAUSED;
            }
            channel_schedule(c);
        }
        static const unsigned request[] = { 16, 20, 24 };
        for (unsigned i = 0; i < 3; i++) {
            uint32_t wait = BIT(24 + i);
            if ((value & BIT(request[i])) && (c->reg[CH_STATUS] & wait)) {
                if (i < 2 && channel_flow(c, i)) {
                    unsigned reg = i ? CH_DESTRIG : CH_SRCTRIG;
                    unsigned n = c->reg[reg] & 255;

                    if (c->dma->trigger_ack & BIT(n)) {
                        continue;
                    }
                    c->flow_left[i] = value & BIT(request[i] + 2) ?
                                     extract32(c->reg[reg], 16, 8) + 1 : 1;
                    c->flow_sw[i] = true;
                }
                c->triggers |= BIT(i);
                c->reg[CH_STATUS] &= ~(wait | (wait >> 16));
                channel_schedule(c);
            }
        }
        return;
    }
    if (value & CMD_ENABLE) {
        c->reg[CH_CMD] = CMD_ENABLE | (value & CMD_CLEAR);
        c->reg[CH_STATUS] = c->reg[CH_ERRINFO] = 0;
        channel_prepare(c, true);
    } else if (value & CMD_CLEAR) {
        channel_reset(c);
    }
}

/* Board calls this after reset release with stable automatic-boot pins. */
void arm_dma350_boot(ARMDMA350State *s, uint32_t address, uint32_t attributes)
{
    DMA350Channel *c = &s->ch[0];

    c->reg[CH_CMD] = CMD_ENABLE;
    c->reg[CH_CTRL] = 0;
    c->reg[CH_LINKATTR] = attributes & 0x3ff;
    c->reg[CH_LINKADDR] = (address & ~3U) | 1;
    c->between = true;
    channel_schedule(c);
}

static void dma350_trigger(void *opaque, int n, int level)
{
    ARMDMA350State *s = opaque;

    s->trigger_levels = deposit32(s->trigger_levels, n, 1, !!level);
    if (!level && (s->trigger_ack & BIT(n))) {
        s->trigger_ack &= ~BIT(n);
        if (s->trigger_owner[n] == UINT_MAX) {
            s->trigger_owner[n] = 0;
        }
        qemu_set_irq(s->ack[n], 0);
        qemu_set_irq(s->ack_type[n * 2], 0);
        qemu_set_irq(s->ack_type[n * 2 + 1], 0);
    }
    for (unsigned i = 0; i < s->num_channels; i++) {
        DMA350Channel *c = &s->ch[i];
        uint32_t ready = 0;

        if (!(c->reg[CH_CMD] & CMD_ENABLE)) {
            continue;
        }
        if (channel_hw_trigger(c, CH_SRCTRIG) || channel_flow(c, 0)) {
            ready |= STAT_SRCWAIT;
        }
        if (channel_hw_trigger(c, CH_DESTRIG) || channel_flow(c, 1)) {
            ready |= STAT_DESWAIT;
        }
        if (c->reg[CH_STATUS] & ready) {
            c->reg[CH_STATUS] &= ~(ready | (ready >> 16));
            channel_schedule(c);
        }
    }
}

static void dma350_trigger_type(void *opaque, int n, int level)
{
    ARMDMA350State *s = opaque;

    s->trigger_type[n / 2] = deposit32(s->trigger_type[n / 2], n % 2,
                                      1, !!level);
}

static bool dma350_access(ARMDMA350State *s, hwaddr addr, MemTxAttrs attrs,
                          MemTxResult *result)
{
    bool channel = addr >= 0x1000 && addr < 0x1000 + s->num_channels * 0x100;
    bool secure = addr < 0x200 ||
                  (channel && !(s->nonsec & BIT((addr - 0x1000) / 0x100)));

    *result = MEMTX_OK;
    if (attrs.unspecified || (addr >= 0xf00 && addr < 0x1000)) {
        return true;
    }
    if (secure && !attrs.secure) {
        s->sec_status |= STAT_DONE | (s->sec_ctrl & 1);
        dma350_update_irq(s);
        *result = s->sec_ctrl & 2 ? MEMTX_ACCESS_ERROR : MEMTX_OK;
        return false;
    }
    if (attrs.user && ((!channel && addr < 0x300) ||
        (channel && (s->ch[(addr - 0x1000) / 0x100].cfg & BIT(17))))) {
        return false;
    }
    return true;
}

static uint32_t channel_read(DMA350Channel *c, unsigned reg)
{
    switch (reg * 4) {
    case CH_WRKREGVAL * 4:
        switch (c->reg[CH_WRKREGPTR]) {
        case 1: return c->initial[CH_SRCADDR];
        case 2: return c->initial[CH_SRCADDR + 1];
        case 3: return c->initial[CH_DESADDR];
        case 4: return c->initial[CH_DESADDR + 1];
        case 5: return c->xsize[0];
        case 6: return c->xsize[1];
        case 7: return c->line[0];
        case 8: return c->line[0] >> 32;
        case 9: return c->line[1];
        case 10: return c->line[1] >> 32;
        case 11: return c->initial[CH_YSIZE] & 0xffff;
        case 12: return c->initial[CH_YSIZE] >> 16;
        default: return 0;
        }
    case 0xc8:
        return 0x3a00043b;
    case 0xf8:
        return (15 << 26) | (3 << 22) |
               ((c->dma->address_width - 1) << 16) | 1;
    case 0xfc:
        return (c->dma->gpo_width << 19) |
               (c->dma->num_triggers ? BIT(5) : 0) |
               BIT(10) | BIT(9) | BIT(8) | BIT(4) | BIT(3) |
               BIT(2) | BIT(1) | BIT(0);
    case 0x28:
    case 0x2c:
        return (c->reg[reg] & ~(BIT(10) | BIT(11))) |
               (channel_world(c) ? BIT(10) : c->reg[reg] & BIT(10)) |
               ((c->cfg & BIT(17)) ? c->reg[reg] & BIT(11) : 0);
    default:
        return c->reg[reg];
    }
}

static MemTxResult dma350_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    ARMDMA350State *s = opaque;
    MemTxResult result;

    *value = 0;
    if (s->accessing && (addr < 0x1000 ||
        addr >= 0x1000 + s->num_channels * 0x100 ||
        (addr - 0x1000) / 0x100 == s->accessing->index)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (!dma350_access(s, addr, attrs, &result)) {
        return result;
    }
    if (addr >= 0x1000 && addr < 0x1000 + s->num_channels * 0x100) {
        *value = channel_read(&s->ch[(addr - 0x1000) / 0x100],
                              (addr & 255) / 4);
    } else if (addr >= 0x100 && addr < 0x300) {
        unsigned world = addr >= 0x200;
        unsigned ch = s->chptr[world];

        switch (addr & 255) {
        case 0:
            *value = channel_irqs(s, world);
            break;
        case 8:
            *value = s->unit_status[world];
            break;
        case 12:
            *value = s->ctrl[world];
            break;
        case 20:
            *value = ch;
            break;
        case 24:
            if (ch < s->num_channels &&
                channel_world(&s->ch[ch]) == world) {
                *value = s->ch[ch].cfg;
            }
            break;
        }
    } else {
        switch (addr) {
        case 0:
            *value = s->nonsec;
            break;
        case 8:
            *value = s->trigger_nonsec;
            break;
        case 0x40:
            *value = s->sec_ctrl;
            break;
        case 0x44:
            *value = s->sec_status;
            break;
        case 0xfb0:
            *value = (3 << 16) | ((s->address_width - 1) << 10) |
                     ((s->num_channels - 1) << 4);
            break;
        case 0xfb4:
            *value = s->num_triggers;
            break;
        case 0xfb8:
            *value = BIT(8);
            break;
        case 0xfc8:
            *value = 0x3a00043b;
            break;
        case 0xfd0:
            *value = 0x14;
            break;
        case 0xfe0:
            *value = 0xa0;
            break;
        case 0xfe4:
            *value = 0xb3;
            break;
        case 0xfe8:
            *value = 0x0b;
            break;
        case 0xff0:
            *value = 0x0d;
            break;
        case 0xff4:
            *value = 0xf0;
            break;
        case 0xff8:
            *value = 0x05;
            break;
        case 0xffc:
            *value = 0xb1;
            break;
        }
    }
    return MEMTX_OK;
}

static MemTxResult dma350_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    ARMDMA350State *s = opaque;
    MemTxResult result;

    if (s->accessing && (addr < 0x1000 ||
        addr >= 0x1000 + s->num_channels * 0x100 ||
        (addr - 0x1000) / 0x100 == s->accessing->index)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (!dma350_access(s, addr, attrs, &result)) {
        return result;
    }
    if (addr >= 0x1000 && addr < 0x1000 + s->num_channels * 0x100) {
        DMA350Channel *c = &s->ch[(addr - 0x1000) / 0x100];
        unsigned reg = (addr & 255) / 4;

        if (reg == CH_CMD) {
            channel_command(c, value);
        } else if (reg == CH_STATUS) {
            value &= STAT_W1C;
            c->reg[CH_STATUS] &= ~(value | (value >> 16));
            if (value & STAT_ERR) {
                c->reg[CH_ERRINFO] = 0;
            }
        } else if (reg == CH_WRKREGPTR) {
            c->reg[reg] = value & 15;
        } else if (reg == CH_INTREN) {
            c->reg[reg] = value & INTR_MASK;
        } else if (!(c->reg[CH_CMD] & CMD_ENABLE)) {
            channel_config(c, reg, value);
        }
    } else if (addr >= 0x100 && addr < 0x300) {
        unsigned world = addr >= 0x200;
        unsigned ch = s->chptr[world];

        switch (addr & 255) {
        case 8:
            s->unit_status[world] &= ~(value & 0xe0000);
            if (value & BIT(18)) {
                s->ctrl[world] &= ~BIT(8);
            }
            if (value & BIT(19)) {
                s->ctrl[world] &= ~BIT(9);
                for (unsigned i = 0; i < s->num_channels; i++) {
                    DMA350Channel *c = &s->ch[i];

                    if (channel_world(c) == world && c->global_pause) {
                        c->global_pause = false;
                        if (!(c->reg[CH_CMD] & CMD_PAUSE) && !c->between) {
                            c->reg[CH_STATUS] &= ~STAT_PAUSED;
                            if (c->reg[CH_CMD] & CMD_ENABLE) {
                                channel_schedule(c);
                            }
                        }
                    }
                }
            }
            break;
        case 12:
            s->ctrl[world] = (s->ctrl[world] & 0x300) | (value & 0x30f);
            for (unsigned i = 0; i < s->num_channels; i++) {
                DMA350Channel *c = &s->ch[i];

                if (channel_world(c) != world ||
                    !(c->reg[CH_CMD] & CMD_ENABLE)) {
                    continue;
                }
                if (s->ctrl[world] & BIT(8)) {
                    channel_finish(c, STAT_STOPPED);
                } else if (s->ctrl[world] & BIT(9)) {
                    c->global_pause = true;
                    c->reg[CH_STATUS] |= STAT_PAUSED;
                    timer_del(c->timer);
                }
            }
            if (s->ctrl[world] & BIT(8)) {
                s->unit_status[world] |= BIT(18);
            }
            if (s->ctrl[world] & BIT(9)) {
                s->unit_status[world] |= BIT(19);
            }
            break;
        case 20:
            s->chptr[world] = value & 63;
            break;
        case 24:
            if (ch < s->num_channels &&
                channel_world(&s->ch[ch]) == world &&
                !(s->ch[ch].reg[CH_CMD] & CMD_ENABLE)) {
                s->ch[ch].cfg = value & BIT(17);
            }
            break;
        }
    } else if (addr == 0x44) {
        if (value & STAT_DONE) {
            s->sec_status = 0;
        }
    } else if (!(s->sec_ctrl & BIT(31))) {
        if (addr == 0) {
            for (unsigned i = 0; i < s->num_channels; i++) {
                if (!(s->ch[i].reg[CH_CMD] & CMD_ENABLE)) {
                    s->nonsec = deposit32(s->nonsec, i, 1, value >> i);
                }
            }
        } else if (addr == 8 && s->num_triggers) {
            uint32_t busy = s->trigger_ack;

            for (unsigned i = 0; i < s->num_channels; i++) {
                DMA350Channel *c = &s->ch[i];

                if (!(c->reg[CH_CMD] & CMD_ENABLE)) {
                    continue;
                }
                for (unsigned side = 0; side < 2; side++) {
                    uint32_t cfg = c->reg[side ? CH_DESTRIG : CH_SRCTRIG];

                    if ((c->reg[CH_CTRL] & BIT(25 + side)) &&
                        (cfg & 0x300) == 0x200 && (cfg & 255) < 32) {
                        busy |= BIT(cfg & 255);
                    }
                }
            }
            s->trigger_nonsec = (s->trigger_nonsec & busy) |
                (value & ~busy & MAKE_64BIT_MASK(0, s->num_triggers));
        } else if (addr == 0x40) {
            s->sec_ctrl = value & (BIT(31) | 3);
        }
    }
    dma350_update_irq(s);
    return MEMTX_OK;
}

static const MemoryRegionOps dma350_ops = {
    .read_with_attrs = dma350_read,
    .write_with_attrs = dma350_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void dma350_reset(DeviceState *dev)
{
    ARMDMA350State *s = ARM_DMA350(dev);

    s->nonsec = s->sec_ctrl = s->sec_status = 0;
    s->trigger_nonsec = s->trigger_ack = 0;
    memset(s->trigger_owner, 0, sizeof(s->trigger_owner));
    for (unsigned i = 0; i < 32; i++) {
        qemu_set_irq(s->ack[i], 0);
        qemu_set_irq(s->ack_type[i * 2], 0);
        qemu_set_irq(s->ack_type[i * 2 + 1], 0);
    }
    memset(s->ctrl, 0, sizeof(s->ctrl));
    memset(s->chptr, 0, sizeof(s->chptr));
    memset(s->unit_status, 0, sizeof(s->unit_status));
    memset(s->was_busy, 0, sizeof(s->was_busy));
    for (unsigned i = 0; i < s->num_channels; i++) {
        channel_reset(&s->ch[i]);
        s->ch[i].cfg = 0;
    }
    memset(s->gpo_value, 0, sizeof(s->gpo_value));
    for (unsigned i = 0; i < ARRAY_SIZE(s->gpo); i++) {
        qemu_set_irq(s->gpo[i], 0);
    }
    dma350_update_irq(s);
}

static void dma350_realize(DeviceState *dev, Error **errp)
{
    ARMDMA350State *s = ARM_DMA350(dev);

    if (!s->num_channels || s->num_channels > ARM_DMA350_CHANNELS ||
        (s->address_width != 32 && s->address_width != 64) ||
        s->num_triggers > 32 || s->gpo_width > 32) {
        error_setg(errp, "arm-dma350 requires 1..4 channels and "
                   "32/64-bit addresses");
        return;
    }
    if (!s->memory) {
        error_setg(errp, "arm-dma350 requires its owning domain's memory");
        return;
    }
    address_space_init(&s->as, s->memory, "arm-dma350");
}

static void dma350_unrealize(DeviceState *dev)
{
    ARMDMA350State *s = ARM_DMA350(dev);

    for (unsigned i = 0; i < s->num_channels; i++) {
        timer_del(s->ch[i].timer);
    }
    address_space_destroy(&s->as);
}

static void dma350_init(Object *obj)
{
    ARMDMA350State *s = ARM_DMA350(obj);

    qdev_init_gpio_in_named(DEVICE(s), dma350_trigger, "trigger", 32);
    qdev_init_gpio_in_named(DEVICE(s), dma350_trigger_type, "trigger-type", 64);
    qdev_init_gpio_out_named(DEVICE(s), s->ack, "trigger-ack", 32);
    qdev_init_gpio_out_named(DEVICE(s), s->ack_type, "trigger-ack-type", 64);
    qdev_init_gpio_out_named(DEVICE(s), s->gpo, "gpo", ARRAY_SIZE(s->gpo));
    memory_region_init_io(&s->mmio, obj, &dma350_ops, s,
                          TYPE_ARM_DMA350, 0x2000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (unsigned i = 0; i < ARRAY_SIZE(s->irq); i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
    for (unsigned i = 0; i < ARM_DMA350_CHANNELS; i++) {
        s->ch[i].dma = s;
        s->ch[i].index = i;
        s->ch[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, channel_run,
                                     &s->ch[i]);
    }
}

static void dma350_finalize(Object *obj)
{
    ARMDMA350State *s = ARM_DMA350(obj);

    for (unsigned i = 0; i < ARM_DMA350_CHANNELS; i++) {
        timer_free(s->ch[i].timer);
    }
}

static const Property dma350_properties[] = {
    DEFINE_PROP_UINT32("num-trigger-inputs", ARMDMA350State, num_triggers, 0),
    DEFINE_PROP_UINT32("gpo-width", ARMDMA350State, gpo_width, 0),
    DEFINE_PROP_UINT32("num-channels", ARMDMA350State, num_channels, 4),
    DEFINE_PROP_UINT32("address-width", ARMDMA350State, address_width, 32),
    DEFINE_PROP_LINK("memory", ARMDMA350State, memory, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static const VMStateDescription vmstate_dma350 = {
    .name = TYPE_ARM_DMA350,
    .unmigratable = true,
};

static void dma350_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = dma350_realize;
    dc->unrealize = dma350_unrealize;
    dc->vmsd = &vmstate_dma350;
    device_class_set_legacy_reset(dc, dma350_reset);
    device_class_set_props(dc, dma350_properties);
}

static const TypeInfo dma350_info = {
    .name = TYPE_ARM_DMA350,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMDMA350State),
    .instance_init = dma350_init,
    .instance_finalize = dma350_finalize,
    .class_init = dma350_class_init,
};

static void dma350_register_types(void)
{
    type_register_static(&dma350_info);
}

type_init(dma350_register_types)
