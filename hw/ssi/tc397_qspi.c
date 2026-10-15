/* SPDX-License-Identifier: GPL-2.0-or-later */
/* TC39x-B register subset: Infineon iLLD ac8fb805633894b89819b953516b4e94387056fd.
 * Four-entry FIFOs, short 8-bit master mode; asynchronous SPI1 remote bus.
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "migration/vmstate.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include <zlib.h>

#define TYPE_TC397_QSPI "tc397-qspi"
OBJECT_DECLARE_SIMPLE_TYPE(TC397QSPIState, TC397_QSPI)
struct TC397QSPIState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    CharFrontend chr;
    qemu_irq irq[3];
    uint32_t clc, global, global1, bacon, econ[8], ssoc, flags;
    uint32_t txfifo[4], rxfifo[4];
    bool config[4];
    unsigned nt, nr;
    uint8_t tx[64], rx[64];
    unsigned txpos, rxpos;
    guint watch;
    bool connected, ready, pending, cs, last;
    uint64_t generation;
    uint32_t id;
    QEMUTimer *deadline;
};
static void advance(TC397QSPIState *s);
static void update(TC397QSPIState *s)
{
    qemu_set_irq(s->irq[0], !!(s->flags & s->global1 & (1 << 9)));
    qemu_set_irq(s->irq[1], !!(s->flags & s->global1 & (1 << 10)));
    qemu_set_irq(s->irq[2], !!(s->flags & s->global1 & 0x1ff));
}
static void fault(TC397QSPIState *s, uint32_t error)
{
    s->flags |= error;
    s->pending = s->cs = false;
    s->nt = 0;
    timer_del(s->deadline);
    update(s);
}
static gboolean transmit(void *unused, GIOCondition cond, void *opaque)
{
    TC397QSPIState *s = opaque;
    s->watch = 0;
    while (s->connected && s->txpos < 64) {
        int n = qemu_chr_fe_write(&s->chr, s->tx + s->txpos, 64 - s->txpos);
        if (n <= 0) {
            if (!(cond & G_IO_HUP)) {
                s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                                transmit, s);
            }
            return G_SOURCE_REMOVE;
        }
        s->txpos += n;
    }
    return G_SOURCE_REMOVE;
}
static void record(TC397QSPIState *s, unsigned type)
{
    memset(s->tx, 0, 64);
    memcpy(s->tx, "SPI1", 4);
    s->tx[4] = type;
    stq_le_p(s->tx + 8, s->generation);
    stl_le_p(s->tx + 16, s->id);
}
static void send_record(TC397QSPIState *s)
{
    stl_le_p(s->tx + 60, crc32(0, s->tx, 60));
    s->txpos = 0;
    transmit(NULL, G_IO_OUT, s);
}
static void hello(TC397QSPIState *s)
{
    if (s->watch) { g_source_remove(s->watch); s->watch = 0; }
    if (++s->generation == 0) { s->generation = 1; }
    s->ready = s->pending = s->cs = false;
    s->rxpos = 0;
    s->id = 0;
    if (s->connected) { record(s, 1); send_record(s); }
}
static void timeout(void *opaque)
{
    TC397QSPIState *s = opaque;
    fault(s, 128);
    hello(s);
}
static void advance(TC397QSPIState *s)
{
    if (s->pending || !(s->global & (1 << 24)) || (s->clc & 1)) { return; }
    while (s->nt) {
        uint32_t word = s->txfifo[0];
        bool config = s->config[0];
        memmove(s->txfifo, s->txfifo + 1, --s->nt * sizeof(uint32_t));
        memmove(s->config, s->config + 1, s->nt * sizeof(bool));
        if (s->nt <= ((s->global1 >> 16) & 3)) { s->flags |= 1 << 9; }
        if (config) { s->bacon = word; continue; }
        if (!s->ready) { fault(s, 128); return; }
        /* CPH=1 samples the leading edge in Infineon's convention (mode 0). */
        if ((s->global & ((3u << 25) | (1 << 9) | (1 << 14))) ||
            (s->bacon & 0xf0400000) || !(s->bacon & (1 << 21)) ||
            ((s->bacon >> 23) & 31) != 7 ||
            (s->econ[0] & 0xc0007000) != (1 << 12) ||
            !(s->ssoc & (1 << 16))) { fault(s, 2); return; }
        s->last = s->bacon & 1;
        s->id++;
        record(s, 3);
        s->tx[6] = (!s->cs ? 1 : 0) | (s->last ? 2 : 0);
        s->tx[7] = 1;
        unsigned e = s->econ[0];
        unsigned div = ((s->global & 255) + 1) * ((e & 63) + 1) *
                       (((e >> 6) & 3) + 1 + ((e >> 8) & 3) + ((e >> 10) & 3));
        stl_le_p(s->tx + 20, 100000000 / div);
        s->tx[26] = 8;
        s->tx[28] = word;
        s->pending = s->cs = true;
        send_record(s);
        timer_mod(s->deadline, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
        break;
    }
    update(s);
}
static int can_receive(void *opaque) { return 64; }
static void receive(void *opaque, const uint8_t *buf, int len)
{
    TC397QSPIState *s = opaque;
    for (int i = 0; i < len; i++) {
        s->rx[s->rxpos++] = buf[i];
        if (s->rxpos != 64) { continue; }
        s->rxpos = 0;
        if (memcmp(s->rx, "SPI1", 4) ||
            (uint32_t)ldl_le_p(s->rx + 60) != (uint32_t)crc32(0, s->rx, 60)) {
            qemu_log_mask(LOG_GUEST_ERROR, "TC397_SPI invalid record\n");
            fault(s, 2);
            hello(s);
            continue;
        }
        if (ldq_le_p(s->rx + 8) != s->generation) { continue; }
        if (s->rx[4] == 5) {
            bool valid = s->rx[5] == 1 && ldl_le_p(s->rx + 16) <= s->id;
            for (unsigned j = 6; j < 60; j++) {
                if (j < 8 || j >= 20) { valid &= s->rx[j] == 0; }
            }
            if (valid) {
                /* CANCEL linearizes peer reset after any delivered COMPLETE. */
                s->nr = 0;
                s->flags &= ~(1 << 10);
                fault(s, 128);
                hello(s);
            } else {
                fault(s, 2);
            }
            continue;
        }
        if (s->rx[4] == 2 && !s->ready && !s->rx[5]) {
            bool valid = true;
            for (unsigned j = 6; j < 60; j++) {
                if (j < 8 || j >= 16) { valid &= s->rx[j] == 0; }
            }
            if (!valid) { fault(s, 2); continue; }
            s->ready = true;
            qemu_log_mask(LOG_GUEST_ERROR, "TC397_SPI ready generation=%"PRIu64"\n", s->generation);
            advance(s);
        } else if (s->rx[4] == 4 && s->pending &&
                   ldl_le_p(s->rx + 16) == s->id) {
            timer_del(s->deadline);
            s->pending = false;
            if ((s->rx[5] != 0 && s->rx[5] != 3) || s->rx[7] != 1 ||
                s->rx[6] != s->tx[6] || memcmp(s->rx + 20, s->tx + 20, 8)) {
                fault(s, 2);
                hello(s);
                continue;
            }
            /* Slave underrun still clocks MISO filler; only the slave knows it. */
            if (s->rx[5] == 3) {
                qemu_log_mask(LOG_TRACE, "TC397_SPI slave-fifo-error id=%u\n", s->id);
            }
            if (s->nr == 4) { fault(s, 32); continue; }
            s->rxfifo[s->nr++] = s->rx[28];
            if (s->nr > ((s->global1 >> 18) & 3)) { s->flags |= 1 << 10; }
            if (s->last) { s->cs = false; }
            update(s);
            advance(s);
        }
    }
}
static void event(void *opaque, QEMUChrEvent event)
{
    TC397QSPIState *s = opaque;
    if (event != CHR_EVENT_OPENED && event != CHR_EVENT_CLOSED) { return; }
    if (s->pending) { fault(s, 128); }
    s->connected = event == CHR_EVENT_OPENED;
    hello(s);
}
static uint64_t read_reg(void *opaque, hwaddr addr, unsigned size)
{
    TC397QSPIState *s = opaque;
    uint32_t value;
    switch (addr) {
    case 0: return s->clc;
    case 8: return 0x00230001;
    case 0x10: return s->global;
    case 0x14: return s->global1;
    case 0x18: return s->bacon;
    case 0x20 ... 0x3c: return s->econ[(addr - 0x20) / 4];
    case 0x40: return s->flags | (s->nt << 16) | (s->nr << 19) |
                       (s->pending ? 4u << 28 : 0);
    case 0x48: return s->ssoc;
    case 0x90: case 0x94:
        if (!s->nr) { s->flags |= 64; update(s); return UINT32_MAX; }
        value = s->rxfifo[0];
        if (addr == 0x90) {
            memmove(s->rxfifo, s->rxfifo + 1, --s->nr * sizeof(uint32_t));
        }
        return value;
    case 0xf8: return 0;
    case 0xfc: return UINT32_MAX;
    default: return 0;
    }
}
static void reset(DeviceState *dev)
{
    TC397QSPIState *s = TC397_QSPI(dev);
    s->clc = 3;
    s->global = s->global1 = s->bacon = s->ssoc = s->flags = 0;
    s->nt = s->nr = 0;
    memset(s->econ, 0, sizeof(s->econ));
    timer_del(s->deadline);
    hello(s);
    update(s);
}
static void write_reg(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    TC397QSPIState *s = opaque;
    switch (addr) {
    case 0: s->clc = (value & 1) ? 3 : 0; break;
    case 0x10:
        if (value & (3u << 30)) {
            s->nt = s->nr = s->flags = 0;
            timer_del(s->deadline);
            hello(s);
        }
        s->global = value & ~(3u << 30); break;
    case 0x14: s->global1 = value; break;
    case 0x20 ... 0x3c: s->econ[(addr - 0x20) / 4] = value; break;
    case 0x48: s->ssoc = value; break;
    case 0x54: s->flags &= ~(value & 0x9fff); break;
    case 0x60 ... 0x80:
        if (s->nt == 4) { s->flags |= 8; break; }
        s->config[s->nt] = addr == 0x60;
        s->txfifo[s->nt++] = value;
        break;
    default: break;
    }
    advance(s);
    update(s);
}
static const MemoryRegionOps ops = {
    .read = read_reg, .write = write_reg, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};
static void realize(DeviceState *dev, Error **errp)
{
    TC397QSPIState *s = TC397_QSPI(dev);
    qemu_chr_fe_set_handlers(&s->chr, can_receive, receive, event, NULL, s, NULL, true);
}
static void init(Object *obj)
{
    TC397QSPIState *s = TC397_QSPI(obj);
    memory_region_init_io(&s->mmio, obj, &ops, s, TYPE_TC397_QSPI, 0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    for (unsigned i = 0; i < 3; i++) { sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]); }
    s->generation = ((uint64_t)g_random_int() << 32) | g_random_int();
    s->deadline = timer_new_ms(QEMU_CLOCK_REALTIME, timeout, s);
}
static void finalize(Object *obj)
{
    TC397QSPIState *s = TC397_QSPI(obj);
    if (s->watch) { g_source_remove(s->watch); }
    timer_free(s->deadline);
}
static const Property properties[] = { DEFINE_PROP_CHR("chardev", TC397QSPIState, chr) };
static const VMStateDescription vmstate = { .name = TYPE_TC397_QSPI, .unmigratable = true };
static void class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = realize;
    dc->vmsd = &vmstate;
    device_class_set_legacy_reset(dc, reset);
    device_class_set_props(dc, properties);
}
static const TypeInfo info = {
    .name = TYPE_TC397_QSPI, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC397QSPIState), .instance_init = init,
    .instance_finalize = finalize, .class_init = class_init,
};
static void register_types(void) { type_register_static(&info); }
type_init(register_types)
