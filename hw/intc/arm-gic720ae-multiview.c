/*
 * GIC-720AE AP multiview front end for local Zena CSS experiments.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * GIC-720AE TRM 102666_0201, section 4.5. The native GIC owns interrupt
 * state; this front end owns assignment and the four group-enable banks.
 * The direct-Linux loader profile assigns all resources to view 1.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/intc/arm-gic720ae-multiview.h"
#include "hw/intc/arm_gicv3.h"
#include "hw/intc/arm_gicv3_its_common.h"
#include "hw/intc/gicv3_internal.h"
#include "migration/vmstate.h"

#define RD_BASE 0x80000
#define ITS_BASE 0x40000
#define VIEW_COUNT 4
#define IRQ_COUNT 1024
#define MV_CPU_COUNT 16

OBJECT_DECLARE_SIMPLE_TYPE(GIC720AEMultiview, ARM_GIC720AE_MULTIVIEW)

typedef struct GIC720AEView {
    MemoryRegion mr;
    GIC720AEMultiview *s;
    unsigned index;
} GIC720AEView;

struct GIC720AEMultiview {
    SysBusDevice parent_obj;
    GICv3State *gic;
    GICv3ITSState *its;
    MemoryRegion backend;
    AddressSpace as;
    GIC720AEView view[VIEW_COUNT];
    bool direct_boot;
    bool has_gict;
    GIC720AERAS ras;
    uint32_t ctl[VIEW_COUNT];
    uint8_t irq_view[IRQ_COUNT];
    uint8_t cpu_view[MV_CPU_COUNT];
};

/* GIC-720AE Cfg2 functional error-injection sources. */
static const struct {
    uint32_t ap_offset;
    uint32_t si_offset;
    uint64_t capabilities;
    uint8_t ce_record;
    uint8_t misc;
} gic720ae_sources[] = {
    { 0x0ea00, 0x0ea00, 0x1000ffff000001ff, 3, 0 },    /* SGI */
    { 0x0ea08, 0x0ea08, 0x1000ffff000001ff, 1, 0 },    /* SPI */
    { 0x0ea18, 0x0ea18, 0x1000ffff000001ff, 5, 0 },    /* Target SPI */
    { 0x9f010, 0x5f010, 0x1000004000000007, 7, 0x80 }, /* RD0 PPI */
    { 0x4c000, 0,       0x1000020000000088, 25, 1 },   /* Collection */
    { 0x4c008, 0,       0x1000080000000071, 25, 3 },   /* Device */
    { 0x4c010, 0,       0x1000001000000017, 25, 2 },   /* Event */
};

static void gic720ae_ras_update(GIC720AERAS *s)
{
    /* Cfg2 uses ERR0CTLR to gate both outputs for all record pairs. */
    bool ce = s->valid & 0xaaaaaaaa;
    bool ue = s->valid & 0x55555555;

    qemu_set_irq(s->fhi, (ce && (s->control & BIT(8))) ||
                         (ue && (s->control & BIT(3))));
    qemu_set_irq(s->eri, ue && (s->control & BIT(2)));
}

void gic720ae_ras_reset(GIC720AERAS *s)
{
    s->control = 0;
    s->valid = 0;
    s->recovery = 0;
    memset(s->status, 0, sizeof(s->status));
    memset(s->misc, 0, sizeof(s->misc));
    memset(s->inject_low, 0, sizeof(s->inject_low));
    gic720ae_ras_update(s);
}

static void gic720ae_inject(GIC720AERAS *s, unsigned source, uint64_t value)
{
    bool ue = value & (1ULL << 31);
    unsigned n = gic720ae_sources[source].ce_record + ue;
    uint32_t syndrome = n >= 25 ? 0x106 : 0x107;
    uint32_t status = (ue ? 0x64200000 : 0x46000000) | syndrome;

    if (!(value & (1ULL << 63)) || !(ue || (value & (1ULL << 15)))) {
        return;
    }
    if (ue && (n == 2 || n == 4 || n == 8)) {
        s->recovery |= n;
    }
    if (s->valid & (1U << n)) {
        s->status[n] |= 1U << 27;  /* Overflow, preserve the first error. */
    } else {
        s->status[n] = status;
        s->misc[n] = gic720ae_sources[source].misc;
        s->valid |= 1U << n;
    }
    gic720ae_ras_update(s);
}

static void gic720ae_ras_ack(GIC720AERAS *s, unsigned n, uint32_t value)
{
    uint32_t status = s->status[n];
    uint32_t pending;

    if (!(status & BIT(30))) {
        return;
    }
    /* Acknowledge OF, then UE/CE, before clearing the valid snapshot. */
    pending = status & BIT(27);
    if (!pending) {
        pending = status & (BIT(29) | MAKE_64BIT_MASK(24, 2));
    }
    if (pending && !(pending & value)) {
        return;
    }
    s->status[n] = (status & ~(value & 0xfff80000U) & ~0xffffU) |
                   (value & 0xffff);
    if (!(s->status[n] & BIT(30))) {
        s->valid &= ~BIT(n);
    }
    gic720ae_ras_update(s);
}

bool gic720ae_ras_access(GIC720AERAS *s, hwaddr addr, uint64_t *value,
                         unsigned size, bool write, bool si)
{
    hwaddr reg = addr & ~7ULL;
    unsigned shift = (addr & 4) * 8;
    bool aligned = (size == 4 || size == 8) && !(addr & (size - 1));

    /*
     * With the Cfg2 CLI injection location, SPI ID 0 maps to ICERRR2,
     * SGI 0 to RD2 ICDERRR, and the PPI injection to RD0 ISERRR0.
     * These flags survive GICT acknowledgment until software repairs them.
     */
    unsigned recovery = 0;
    if (addr == 0xe108) {
        recovery = 2;
    } else if (addr == (si ? 0x9c008 : 0x11c008)) {
        recovery = 4;
    } else if (addr == (si ? 0x5c100 : 0x9c100) ||
               addr == (si ? 0x5c180 : 0x9c180)) {
        recovery = 8;
    }
    if (recovery && size == 4) {
        if (!write) {
            *value = !!(s->recovery & recovery);
        } else if (*value & 1) {
            if ((addr & 0xffff) == 0xc180) {
                s->recovery |= recovery;
            } else {
                s->recovery &= ~recovery;
            }
        }
        return true;
    }

    if (addr >= GIC720AE_GICT_BASE && addr < GIC720AE_GICT_END) {
        unsigned offset = addr - GIC720AE_GICT_BASE;
        unsigned n = offset / 64;
        uint64_t result = 0;

        if (aligned && n < ARRAY_SIZE(s->status)) {
            switch (offset % 64) {
            case 0:
                result = n ? 0 : 0xaa1;
                break;
            case 8:
                if (write && !n) {
                    s->control = *value;
                    gic720ae_ras_update(s);
                }
                result = n ? 0 : s->control;
                break;
            case 16:
                if (write) {
                    gic720ae_ras_ack(s, n, *value);
                }
                result = s->status[n];
                break;
            case 32:
                result = s->misc[n];
                break;
            }
        } else if (aligned) {
            switch (offset) {
            case 0xe000:
                result = s->valid;
                break;
            case 0xffc8:
                result = si ? 9 : 29;
                break;
            case 0xfffc:
                result = 0xb1;
                break;
            }
        }
        if (!write) {
            *value = result;
        }
        return true;
    }

    for (unsigned i = 0; i < ARRAY_SIZE(gic720ae_sources); i++) {
        hwaddr base = si ? gic720ae_sources[i].si_offset :
                           gic720ae_sources[i].ap_offset;

        if (!base || base != reg) {
            continue;
        }
        if (write && aligned) {
            uint64_t data = *value;

            if (!shift) {
                s->inject_low[i] = data;
            }
            if (size == 8 || shift) {
                if (shift) {
                    data = (data << 32) | s->inject_low[i];
                }
                gic720ae_inject(s, i, data);
            }
        } else if (!write) {
            *value = aligned ? gic720ae_sources[i].capabilities >> shift : 0;
        }
        return true;
    }
    return false;
}

void gic720ae_multiview_enable_gict(DeviceState *dev,
                                    qemu_irq fhi, qemu_irq eri)
{
    GIC720AEMultiview *s = ARM_GIC720AE_MULTIVIEW(dev);

    s->ras.fhi = fhi;
    s->ras.eri = eri;
    s->has_gict = true;
}

static MemTxResult mv_read(GIC720AEMultiview *s, hwaddr addr, uint64_t *val,
                          unsigned size, MemTxAttrs attrs)
{
    uint8_t buf[8] = {};
    MemTxResult ret = address_space_read(&s->as, addr, attrs, buf, size);

    *val = ldn_le_p(buf, size);
    return ret;
}

static MemTxResult mv_write(GIC720AEMultiview *s, hwaddr addr, uint64_t val,
                           unsigned size, MemTxAttrs attrs)
{
    uint8_t buf[8];

    stn_le_p(buf, size, val);
    return address_space_write(&s->as, addr, attrs, buf, size);
}

static bool mv_enabled(void *opaque, unsigned cpu, unsigned group)
{
    GIC720AEMultiview *s = opaque;
    unsigned view = s->cpu_view[cpu];
    unsigned bit = group == GICV3_G0 ? 1 : group == GICV3_G1 ? 4 : 2;

    return view && (s->ctl[0] & s->ctl[view] & bit);
}

static bool mv_irq_allowed(void *opaque, unsigned cpu, unsigned irq)
{
    GIC720AEMultiview *s = opaque;

    return s->irq_view[irq] && s->irq_view[irq] == s->cpu_view[cpu];
}

static bool mv_sgi_allowed(void *opaque, unsigned source, unsigned target)
{
    GIC720AEMultiview *s = opaque;

    return s->cpu_view[source] && s->cpu_view[source] == s->cpu_view[target];
}

static bool mv_lpi_allowed(void *opaque, unsigned cpu)
{
    GIC720AEMultiview *s = opaque;

    return s->cpu_view[cpu] == 1;
}

static void mv_update(GIC720AEMultiview *s)
{
    MemTxAttrs attrs = { .secure = true };
    uint32_t ctl = 0x30 | (s->ctl[0] &
                         (s->ctl[1] | s->ctl[2] | s->ctl[3]) & 7);

    mv_write(s, 0, ctl, 4, attrs);
    gicv3_full_update(s->gic);
}

static bool mv_bitmap(hwaddr addr, unsigned *first, unsigned *bits)
{
    if ((addr >= 0x80 && addr < 0x400) ||
        (addr >= 0xd00 && addr < 0xd80) ||
        (addr >= 0xf80 && addr < 0x1000)) {
        *first = ((addr & 0x7f) / 4) * 32;
        *bits = 1;
    } else if (addr >= 0x400 && addr < 0x800) {
        *first = (addr & ~3ULL) - 0x400;
        *bits = 8;
    } else if ((addr >= 0xc00 && addr < 0xd00) ||
               (addr >= 0xe00 && addr < 0xf00)) {
        *first = ((addr & 0xff) / 4) * 16;
        *bits = 2;
    } else {
        return false;
    }
    return true;
}

static uint32_t mv_mask(GIC720AEMultiview *s, unsigned view,
                        unsigned first, unsigned bits)
{
    uint32_t mask = 0;

    for (unsigned i = 0; i < 32 / bits; i++) {
        if (first + i >= 32 && first + i < s->gic->num_irq &&
            (!view || s->irq_view[first + i] == view)) {
            mask |= ((1U << bits) - 1) << (i * bits);
        }
    }
    return mask;
}

static bool mv_rd(GIC720AEMultiview *s, hwaddr addr, unsigned *cpu,
                  hwaddr *offset)
{
    if (addr < RD_BASE || addr >= RD_BASE + s->gic->num_cpu * 0x40000) {
        return false;
    }
    *cpu = (addr - RD_BASE) / 0x40000;
    *offset = (addr - RD_BASE) % 0x40000;
    return true;
}

static bool mv_rd_access(GIC720AEMultiview *s, unsigned view,
                         unsigned cpu, hwaddr off)
{
    if (view && s->cpu_view[cpu] != view) {
        return false;
    }
    if (view && (off == 0x24 || off == 0x2c ||
                 off == 0x1f000 || off == 0x1f004)) {
        return false;
    }
    /* Views 2 and 3 implement no physical or virtual LPIs. */
    return view < 2 || !((off >= 0x40 && off < 0xc0) || off >= 0x20000);
}

static MemTxResult mv_view_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    GIC720AEView *v = opaque;
    GIC720AEMultiview *s = v->s;
    unsigned view = v->index, cpu, first, bits;
    hwaddr off;
    MemTxResult ret;

    *value = 0;
    if (!view && !attrs.secure && !attrs.unspecified) {
        return MEMTX_OK;
    }
    if (!view && attrs.unspecified) {
        attrs.secure = true;
    }
    if (!view && s->has_gict &&
        gic720ae_ras_access(&s->ras, addr, value, size, false, false)) {
        return MEMTX_OK;
    }
    if (mv_rd(s, addr, &cpu, &off)) {
        if (!mv_rd_access(s, view, cpu, off)) {
            return MEMTX_OK;
        }
        if (off == 0x2c) {
            *value = s->cpu_view[cpu];
            return MEMTX_OK;
        }
        ret = mv_read(s, addr, value, size, attrs);
        if (!off && view > 1) {
            *value &= ~1ULL;
        } else if (off == 8) {
            bool last = true;

            if (!view) {
                /* The management view enumerates the complete aperture. */
                last = cpu == s->gic->num_cpu - 1;
            } else {
                /* OS views terminate at native redistributor boundaries. */
                for (unsigned i = cpu; i + 1 < s->gic->num_cpu &&
                     !(s->gic->cpu[i].gicr_typer & GICR_TYPER_LAST); i++) {
                    if (s->cpu_view[i + 1] == view) {
                        last = false;
                        break;
                    }
                }
            }
            *value = (*value & ~0x10ULL) | (last ? 0x10 : 0);
            if (view > 1) {
                /* LPI/vPE capabilities are restricted to PE views 0/1. */
                *value &= ~((1ULL << 26) | 0xcf);
            }
        }
        return ret;
    }
    if (addr >= ITS_BASE &&
        addr < ITS_BASE + memory_region_size(&s->its->iomem_main)) {
        return view < 2 ? mv_read(s, addr, value, size, attrs) : MEMTX_OK;
    }
    if (addr >= 0x10000) {
        return MEMTX_OK;
    }
    /*
     * TRM table 5-3: virtual capabilities are visible only in views 0/1;
     * the Secure Access Control register belongs to management view 0.
     */
    if ((addr == GICD_TYPER2 && view > 1) ||
        (addr == GIC720AE_SAC && view)) {
        return MEMTX_OK;
    }
    if (addr == 0) {
        *value = 0x30 | s->ctl[view];
        if (!attrs.secure && !attrs.unspecified) {
            *value &= 0x12;
        }
        return MEMTX_OK;
    }
    if (addr >= 0xf600 && addr < 0xf600 + s->gic->num_irq / 4) {
        if (!view && size == 4 && !(addr & 3) && addr >= 0xf608) {
            for (unsigned i = 0; i < 16; i++) {
                *value |= (uint32_t)s->irq_view[(addr - 0xf600) * 4 + i]
                          << (i * 2);
            }
        }
        return MEMTX_OK;
    }
    if (addr >= 0x6000 && addr < 0x8000) {
        unsigned irq = (addr - 0x6000) / 8;

        if (irq >= s->gic->num_irq ||
            (view && s->irq_view[irq] != view)) {
            return MEMTX_OK;
        }
    }
    ret = mv_read(s, addr, value, size, attrs);
    if (addr == 4 && view > 1) {
        *value &= ~((1U << 17) | (1U << 18));
    } else if (addr == 0xf000 || addr == 0xf004) {
        *value |= addr == 0xf004 ? (1U << 21) :
                  size == 8 ? (1ULL << 53) : 0;
        if (addr == 0xf000 && view > 1) {
            *value &= ~0x3000ULL;
        }
    } else if (mv_bitmap(addr, &first, &bits)) {
        *value &= mv_mask(s, view, first, bits) >> ((addr & 3) * 8);
    }
    return ret;
}

static MemTxResult mv_view_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    GIC720AEView *v = opaque;
    GIC720AEMultiview *s = v->s;
    unsigned view = v->index, cpu, first, bits;
    hwaddr off;

    if (!view && !attrs.secure && !attrs.unspecified) {
        return MEMTX_OK;
    }
    if (!view && attrs.unspecified) {
        attrs.secure = true;
    }
    if (!view && s->has_gict &&
        gic720ae_ras_access(&s->ras, addr, &value, size, true, false)) {
        return MEMTX_OK;
    }
    if (mv_rd(s, addr, &cpu, &off)) {
        if (!mv_rd_access(s, view, cpu, off)) {
            return MEMTX_OK;
        }
        if (off == 0x2c) {
            if (!view && value < VIEW_COUNT && !(s->ctl[0] & 7)) {
                s->cpu_view[cpu] = value;
                mv_update(s);
            }
            return MEMTX_OK;
        }
        if (view > 1 && off == 0) {
            value &= ~1ULL;
        }
        return mv_write(s, addr, value, size, attrs);
    }
    if (addr >= ITS_BASE &&
        addr < ITS_BASE + memory_region_size(&s->its->iomem_main)) {
        /* MSI translation is available in every view, control in 0/1 only. */
        if (view < 2 || addr == ITS_BASE + 0x10040) {
            return mv_write(s, addr, value, size, attrs);
        }
        return MEMTX_OK;
    }
    if (addr >= 0x10000) {
        return MEMTX_OK;
    }
    if (addr == 0) {
        uint32_t mask = (attrs.secure || attrs.unspecified) ? 7 : 2;

        /* DS is a RO reset tie-off; this profile uses two states per view. */
        s->ctl[view] = (s->ctl[view] & ~mask) | (value & mask);
        mv_update(s);
        return MEMTX_OK;
    }
    if (addr >= 0xf600 && addr < 0xf600 + s->gic->num_irq / 4) {
        if (!view && size == 4 && !(addr & 3) && addr >= 0xf608) {
            for (unsigned i = 0; i < 16; i++) {
                unsigned irq = (addr - 0xf600) * 4 + i;

                /* TRM requires the SPI disabled before reassignment. */
                if (!(s->gic->enabled[irq / 32] & (1U << (irq % 32)))) {
                    s->irq_view[irq] = (value >> (i * 2)) & 3;
                }
            }
            mv_update(s);
        }
        return MEMTX_OK;
    }
    if (mv_bitmap(addr, &first, &bits)) {
        uint32_t mask = mv_mask(s, view, first, bits);
        hwaddr aligned = addr & ~3ULL;
        uint64_t old;
        unsigned shift = (addr & 3) * 8;
        uint32_t access_mask = size >= 4 ? UINT32_MAX :
                               ((1U << (size * 8)) - 1) << shift;

        mask &= access_mask;
        value <<= shift;
        if (addr >= 0x100 && addr < 0x400) {
            return mv_write(s, aligned, value & mask, 4, attrs);
        }
        mv_read(s, aligned, &old, 4, attrs);
        return mv_write(s, aligned, (old & ~mask) | (value & mask), 4, attrs);
    }
    if (addr >= 0x6000 && addr < 0x8000) {
        unsigned irq = (addr - 0x6000) / 8;

        if (irq >= s->gic->num_irq ||
            (view && s->irq_view[irq] != view)) {
            return MEMTX_OK;
        }
    }
    if (addr == 0x40 || addr == 0x48 || addr == 0x50 || addr == 0x58) {
        unsigned irq = value & 0x3ff;

        if (irq >= s->gic->num_irq ||
            (view && s->irq_view[irq] != view)) {
            return MEMTX_OK;
        }
    }
    /* Global implementation configuration belongs to the management view. */
    if (view && (addr == GIC720AE_SAC || addr >= 0xf000)) {
        return MEMTX_OK;
    }
    return mv_write(s, addr, value, size, attrs);
}

static const MemoryRegionOps mv_ops = {
    .read_with_attrs = mv_view_read,
    .write_with_attrs = mv_view_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void mv_reset_hold(Object *obj, ResetType type)
{
    GIC720AEMultiview *s = ARM_GIC720AE_MULTIVIEW(obj);

    gic720ae_ras_reset(&s->ras);
    memset(s->ctl, 0, sizeof(s->ctl));
    /* ROM firmware owns initial resource assignment and master enables. */
    s->ctl[0] = s->direct_boot ? 7 : 0;
    memset(s->cpu_view, s->direct_boot, sizeof(s->cpu_view));
    memset(s->irq_view, s->direct_boot, sizeof(s->irq_view));
}

static void mv_reset_exit(Object *obj, ResetType type)
{
    mv_update(ARM_GIC720AE_MULTIVIEW(obj));
}

static void mv_realize(DeviceState *dev, Error **errp)
{
    GIC720AEMultiview *s = ARM_GIC720AE_MULTIVIEW(dev);

    if (!s->gic || !s->its || s->gic->num_cpu > MV_CPU_COUNT ||
        s->gic->num_irq > IRQ_COUNT || s->gic->revision != 4) {
        error_setg(errp, "GIC multiview needs a GICv4 and ITS, "
                   "<=16 CPUs/1024 IRQs");
        return;
    }
    memory_region_init(&s->backend, OBJECT(s), "gic720ae-private", VIEW_COUNT *
                       GIC720AE_VIEW_SIZE);
    address_space_init(&s->as, &s->backend, "gic720ae-private");
    memory_region_add_subregion(&s->backend, 0,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(s->gic), 0));
    for (unsigned i = 0, offset = RD_BASE;
         i < s->gic->nb_redist_regions; i++) {
        MemoryRegion *mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(s->gic),
                                                 i + 1);

        memory_region_add_subregion(&s->backend, offset, mr);
        offset += memory_region_size(mr);
    }
    memory_region_add_subregion(&s->backend, ITS_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(s->its), 0));
    s->gic->view_opaque = s;
    s->gic->view_enabled = mv_enabled;
    s->gic->irq_allowed = mv_irq_allowed;
    s->gic->sgi_allowed = mv_sgi_allowed;
    s->gic->lpi_allowed = mv_lpi_allowed;
}

static void mv_init(Object *obj)
{
    GIC720AEMultiview *s = ARM_GIC720AE_MULTIVIEW(obj);

    for (unsigned i = 0; i < VIEW_COUNT; i++) {
        s->view[i].s = s;
        s->view[i].index = i;
        memory_region_init_io(&s->view[i].mr, obj, &mv_ops, &s->view[i],
                              "gic720ae-view", GIC720AE_VIEW_SIZE);
        sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->view[i].mr);
    }
}

static const Property mv_properties[] = {
    DEFINE_PROP_BOOL("direct-boot", GIC720AEMultiview, direct_boot, false),
    DEFINE_PROP_LINK("gic", GIC720AEMultiview, gic, TYPE_ARM_GICV3,
                     GICv3State *),
    DEFINE_PROP_LINK("its", GIC720AEMultiview, its, TYPE_ARM_GICV3_ITS,
                     GICv3ITSState *),
};

static const VMStateDescription mv_vmstate = {
    .name = TYPE_ARM_GIC720AE_MULTIVIEW,
    .unmigratable = 1,
};

static void mv_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = mv_realize;
    dc->user_creatable = false;
    dc->vmsd = &mv_vmstate;
    rc->phases.hold = mv_reset_hold;
    rc->phases.exit = mv_reset_exit;
    device_class_set_props(dc, mv_properties);
}

static const TypeInfo mv_type = {
    .name = TYPE_ARM_GIC720AE_MULTIVIEW,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(GIC720AEMultiview),
    .instance_init = mv_init,
    .class_init = mv_class_init,
};

static void mv_register_types(void)
{
    type_register_static(&mv_type);
}
type_init(mv_register_types)
