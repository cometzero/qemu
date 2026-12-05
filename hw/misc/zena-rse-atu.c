/*
 * Zena CSS RSE address translation unit, 32 regions with 8 KiB granules.
 *
 * Register layout and page-shifted offsets follow TF-M's atu_rse_drv.
 * The downstream allowlist is a development profile, not an NI-710AE APU.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/misc/zena-rse-atu.h"

#define TYPE_ZENA_RSE_ATU "zena-rse-atu"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaRSEATU, ZENA_RSE_ATU)
#define TYPE_ZENA_RSE_ATU_IOMMU "zena-rse-atu-iommu"
#define ATU_REGIONS 32
#define ATU_PAGE_BITS 13
#define ATU_PAGE_SIZE (1ULL << ATU_PAGE_BITS)
#define ATU_PAGE_MASK (ATU_PAGE_SIZE - 1)
#define ATU_LA_MASK ((1U << (32 - ATU_PAGE_BITS)) - 1)
#define ATU_PA_MASK ((1ULL << 52) - 1)
#define ATU_VIEWS 4

struct ZenaRSEATU {
    SysBusDevice parent_obj;
    MemoryRegion regs;
    IOMMUMemoryRegion upstream;
    MemoryRegion windows[3];
    MemoryRegion blocked;
    AddressSpace blocked_as;
    AddressSpace regs_as;
    AddressSpace *downstream[ATU_VIEWS];
    qemu_irq irq;
    bool secure_user_config;
    uint32_t enable, status, irq_enable, mismatch;
    uint32_t start[ATU_REGIONS], end[ATU_REGIONS];
    uint32_t add_lo[ATU_REGIONS], add_hi[ATU_REGIONS];
    uint32_t roba[ATU_REGIONS], gpv[ATU_REGIONS];
};

static void atu_irq_update(ZenaRSEATU *s)
{
    qemu_set_irq(s->irq, s->status & s->irq_enable & 1);
}

static void atu_invalidate(ZenaRSEATU *s)
{
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = {
            .iova = 0,
            .translated_addr = 0,
            .addr_mask = UINT32_MAX,
            .perm = IOMMU_NONE,
        },
    };

    /* Flush cached CPU translations after any live mapping change. */
    for (unsigned i = 0; i < ATU_VIEWS; i++) {
        memory_region_notify_iommu(&s->upstream, i, event);
    }
}

static uint32_t *atu_region_reg(ZenaRSEATU *s, hwaddr addr)
{
    if (addr >= 0x20 && addr < 0xa0) {
        return &s->start[(addr - 0x20) / 4];
    }
    if (addr >= 0xa0 && addr < 0x120) {
        return &s->end[(addr - 0xa0) / 4];
    }
    if (addr >= 0x120 && addr < 0x1a0) {
        return &s->add_lo[(addr - 0x120) / 4];
    }
    if (addr >= 0x1a0 && addr < 0x220) {
        return &s->add_hi[(addr - 0x1a0) / 4];
    }
    if (addr >= 0x220 && addr < 0x2a0) {
        return &s->roba[(addr - 0x220) / 4];
    }
    if (addr >= 0x2a0 && addr < 0x320) {
        return &s->gpv[(addr - 0x2a0) / 4];
    }
    return NULL;
}

static MemTxResult atu_reg_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    static const uint8_t ids[] = {
        0x04, 0, 0, 0, 0xc0, 0xb3, 0x1b, 0, 0x0d, 0xf0, 0x05, 0xb1,
    };
    ZenaRSEATU *s = opaque;
    uint32_t *reg;

    *value = 0;
    if (!attrs.unspecified &&
        (!attrs.secure || (attrs.user && !s->secure_user_config))) {
        return MEMTX_ACCESS_ERROR;
    }
    reg = atu_region_reg(s, addr);
    if (reg) {
        *value = *reg;
        return MEMTX_OK;
    }
    if (addr >= 0xfd0 && addr <= 0xffc) {
        *value = ids[(addr - 0xfd0) / 4];
        return MEMTX_OK;
    }
    switch (addr) {
    case 0:
        *value = 0x5d5; /* LA=32, PA=52, PS=13, 2^5 regions. */
        break;
    case 4:
        *value = s->enable;
        break;
    case 8:
        *value = s->status;
        break;
    case 0xc:
        *value = s->irq_enable;
        break;
    case 0x10:
        break;
    case 0x14:
        *value = s->mismatch;
        break;
    default:
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult atu_reg_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    ZenaRSEATU *s = opaque;
    uint32_t *reg;

    if (!attrs.unspecified &&
        (!attrs.secure || (attrs.user && !s->secure_user_config))) {
        return MEMTX_ACCESS_ERROR;
    }
    reg = atu_region_reg(s, addr);
    if (reg) {
        if (addr < 0x120) {
            value &= ATU_LA_MASK;
        } else if (addr >= 0x1a0 && addr < 0x220) {
            value &= 0x7f;
        } else if (addr >= 0x220 && addr < 0x2a0) {
            value &= 0xffff;
        }
        if (*reg != (uint32_t)value) {
            *reg = value;
            if (addr < 0x2a0) {
                atu_invalidate(s);
            }
        }
        return MEMTX_OK;
    }
    if (addr >= 0xfd0 && addr <= 0xffc) {
        return MEMTX_OK; /* Identification registers are read-only. */
    }
    switch (addr) {
    case 0:
    case 8:
    case 0x14:
        return MEMTX_OK; /* Read-only. */
    case 4:
        if (s->enable != (uint32_t)value) {
            s->enable = value;
            atu_invalidate(s);
        }
        break;
    case 0xc:
        s->irq_enable = value & 1;
        atu_irq_update(s);
        break;
    case 0x10:
        s->status &= ~(value & 1);
        atu_irq_update(s);
        break;
    default:
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps atu_reg_ops = {
    .read_with_attrs = atu_reg_read,
    .write_with_attrs = atu_reg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static MemTxResult atu_mismatch(ZenaRSEATU *s, hwaddr addr)
{
    s->mismatch = addr;
    s->status |= 1;
    atu_irq_update(s);
    return MEMTX_DECODE_ERROR;
}

static MemTxResult atu_blocked_read(void *opaque, hwaddr addr, uint64_t *value,
                                   unsigned size, MemTxAttrs attrs)
{
    *value = 0;
    return atu_mismatch(opaque, addr);
}

static MemTxResult atu_blocked_write(void *opaque, hwaddr addr, uint64_t value,
                                    unsigned size, MemTxAttrs attrs)
{
    return atu_mismatch(opaque, addr);
}

static const MemoryRegionOps atu_blocked_ops = {
    .read_with_attrs = atu_blocked_read,
    .write_with_attrs = atu_blocked_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
};

static bool atu_override(unsigned encoding, bool value)
{
    return encoding == 0 ? value : encoding == 3;
}

static bool atu_attributes_valid(uint32_t roba)
{
    /* This machine implements S/NS only. Root and Realm are unsupported. */
    if ((roba >> 14) != 2) {
        return false;
    }
    for (unsigned bit = 0; bit < 14; bit += 2) {
        if (((roba >> bit) & 3) == 1) {
            return false; /* Reserved output-attribute encoding. */
        }
    }
    return true;
}

static IOMMUTLBEntry atu_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                  IOMMUAccessFlags flags, int iommu_idx)
{
    ZenaRSEATU *s = container_of(iommu, ZenaRSEATU, upstream);
    uint32_t page = addr >> ATU_PAGE_BITS;
    int region = -1;
    bool ns, user;
    uint32_t roba;
    uint64_t offset;
    IOMMUTLBEntry entry = {
        .target_as = &s->blocked_as,
        .iova = addr & ~ATU_PAGE_MASK,
        .translated_addr = addr & ~ATU_PAGE_MASK,
        .addr_mask = ATU_PAGE_MASK,
        .perm = IOMMU_RW,
    };

    for (unsigned i = 0; i < ATU_REGIONS; i++) {
        if ((s->enable & (1U << i)) && page >= s->start[i] &&
            page <= s->end[i]) {
            if (region >= 0) {
                return entry; /* Ambiguous overlap fails closed. */
            }
            region = i;
        }
    }
    if (region < 0) {
        return entry;
    }
    roba = s->roba[region];
    if (!atu_attributes_valid(roba)) {
        entry.perm = IOMMU_NONE;
        return entry;
    }
    ns = atu_override((roba >> 2) & 3, iommu_idx >= 2);
    user = !atu_override(roba & 3, !(iommu_idx & 1));
    offset = (((uint64_t)s->add_hi[region] << 32) |
              s->add_lo[region]) << ATU_PAGE_BITS;
    entry.translated_addr = (entry.iova + offset) & ATU_PA_MASK;
    entry.target_as = s->downstream[(ns ? 2 : 0) | user];
    return entry;
}

static int atu_attrs_to_index(IOMMUMemoryRegion *iommu, MemTxAttrs attrs)
{
    return ((attrs.unspecified || attrs.secure) ? 0 : 2) | attrs.user;
}

static int atu_num_indexes(IOMMUMemoryRegion *iommu)
{
    return ATU_VIEWS;
}

static uint64_t atu_min_page_size(IOMMUMemoryRegion *iommu)
{
    return ATU_PAGE_SIZE;
}

static void atu_reset(DeviceState *dev)
{
    ZenaRSEATU *s = ZENA_RSE_ATU(dev);

    s->enable = s->status = s->mismatch = 0;
    s->irq_enable = 1;
    memset(s->start, 0, sizeof(s->start));
    memset(s->end, 0, sizeof(s->end));
    memset(s->add_lo, 0, sizeof(s->add_lo));
    memset(s->add_hi, 0, sizeof(s->add_hi));
    memset(s->gpv, 0, sizeof(s->gpv));
    for (unsigned i = 0; i < ATU_REGIONS; i++) {
        s->roba[i] = 0x8000;
    }
    atu_invalidate(s);
    atu_irq_update(s);
}

static void atu_init(Object *obj)
{
    ZenaRSEATU *s = ZENA_RSE_ATU(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->regs, obj, &atu_reg_ops, s, "rse-atu-regs",
                          0x1000);
    sysbus_init_mmio(sbd, &s->regs);
    address_space_init(&s->regs_as, &s->regs, "atu-config-export");
    memory_region_init_iommu(&s->upstream, sizeof(s->upstream),
                             TYPE_ZENA_RSE_ATU_IOMMU, obj, "rse-atu-upstream",
                             1ULL << 32);
    sysbus_init_mmio(sbd, MEMORY_REGION(&s->upstream));
    memory_region_init_io(&s->blocked, obj, &atu_blocked_ops, s,
                          "rse-atu-blocked", 1ULL << 32);
    address_space_init(&s->blocked_as, &s->blocked, "rse-atu-blocked");
    sysbus_init_irq(sbd, &s->irq);
}

static void atu_realize(DeviceState *dev, Error **errp)
{
    ZenaRSEATU *s = ZENA_RSE_ATU(dev);

    for (unsigned i = 0; i < ATU_VIEWS; i++) {
        if (!s->downstream[i]) {
            error_setg(errp, "RSE ATU requires all fabric output views");
            return;
        }
    }
}

static void atu_finalize(Object *obj)
{
    ZenaRSEATU *s = ZENA_RSE_ATU(obj);

    address_space_destroy(&s->blocked_as);
    address_space_destroy(&s->regs_as);
}

static ZenaRSEATU *atu_create(Object *parent, const char *name,
                              ZenaFabric *fabric, qemu_irq irq,
                              ZenaFabricMaster master)
{
    ZenaRSEATU *s = ZENA_RSE_ATU(qdev_new(TYPE_ZENA_RSE_ATU));

    object_property_add_child(parent, name, OBJECT(s));
    for (unsigned i = 0; i < ATU_VIEWS; i++) {
        s->downstream[i] = zena_fabric_as(fabric, master, i < 2, i & 1);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(s), 0, irq);
    return s;
}

ZenaRSEATU *zena_rse_atu_create(Object *parent, MemoryRegion *rse_root,
                               ZenaFabric *fabric, qemu_irq irq)
{
    static const hwaddr bases[] = { 0x12000000, 0x60000000, 0x70000000 };
    static const uint64_t sizes[] = { 16 * MiB, 256 * MiB, 256 * MiB };
    ZenaRSEATU *s = atu_create(parent, "rse-atu", fabric, irq, ZENA_MASTER_RSE);

    memory_region_add_subregion(rse_root, 0x50150000, &s->regs);
    for (unsigned i = 0; i < ARRAY_SIZE(bases); i++) {
        g_autofree char *name = g_strdup_printf("rse-atu-window%u", i);

        memory_region_init_alias(&s->windows[i], OBJECT(s), name,
                                 MEMORY_REGION(&s->upstream), bases[i],
                                 sizes[i]);
        memory_region_add_subregion(rse_root, bases[i], &s->windows[i]);
    }
    return s;
}

void zena_si_atu_create(Object *parent, MemoryRegion *si_root,
                        ZenaFabric *fabric, bool secure_user_config)
{
    ZenaRSEATU *s = atu_create(parent, "si-atu", fabric, NULL, ZENA_MASTER_SI);

    s->secure_user_config = secure_user_config;
    /* PCMA uses the same register protocol as TF-M's RSE ATU driver. */
    memory_region_add_subregion(si_root, 0x31000000, &s->regs);
    memory_region_init_alias(&s->windows[0], OBJECT(s), "si-pcma-window",
                             MEMORY_REGION(&s->upstream), 0x80000000, 2 * GiB);
    memory_region_add_subregion(si_root, 0x80000000, &s->windows[0]);
    /* shortcut: mismatch status only; wire IRQ when SI error routing is known. */
}

void zena_host_atu_create(Object *parent, const char *name, MemoryRegion *root,
                          hwaddr base, uint64_t size, ZenaFabric *fabric,
                          hwaddr config_phys, qemu_irq irq,
                          bool secure_user_config, ZenaFabricMaster master)
{
    ZenaRSEATU *s = atu_create(parent, name, fabric, irq, master);

    s->secure_user_config = secure_user_config;
    memory_region_init_alias(&s->windows[0], OBJECT(s), name,
                             MEMORY_REGION(&s->upstream), base, size);
    memory_region_add_subregion(root, base, &s->windows[0]);
    zena_fabric_export(fabric, name, config_phys, &s->regs, 0, 0x1000,
                       ZENA_FABRIC_SECURE);
}

static void atu_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = atu_realize;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, atu_reset);
}

static void atu_iommu_class_init(ObjectClass *oc, const void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(oc);

    imrc->translate = atu_translate;
    imrc->attrs_to_index = atu_attrs_to_index;
    imrc->num_indexes = atu_num_indexes;
    imrc->get_min_page_size = atu_min_page_size;
}

static const TypeInfo atu_types[] = {
    {
        .name = TYPE_ZENA_RSE_ATU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(ZenaRSEATU),
        .instance_init = atu_init,
        .instance_finalize = atu_finalize,
        .class_init = atu_class_init,
    }, {
        .name = TYPE_ZENA_RSE_ATU_IOMMU,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = atu_iommu_class_init,
    },
};

DEFINE_TYPES(atu_types)
