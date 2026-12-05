/*
 * Zena CSS development fabric: bounded, explicit SMD target exports.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "hw/arm/arm-security.h"
#include "hw/arm/zena-css-fabric.h"
#include "qom/object.h"
#include "system/memory.h"

#define TYPE_ZENA_FABRIC "zena-css-fabric"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaFabric, ZENA_FABRIC)
#define TYPE_ZENA_FABRIC_EXPORT "zena-css-fabric-export"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaFabricExport, ZENA_FABRIC_EXPORT)
#define FABRIC_SIZE (1ULL << 52)
#define FABRIC_VIEWS 4

typedef struct FabricPort {
    MemoryRegion mr;
    ZenaFabricExport *export;
    unsigned view;
} FabricPort;

struct ZenaFabricExport {
    Object parent_obj;
    MemoryRegion *target;
    FabricPort port[FABRIC_VIEWS];
    hwaddr offset;
    bool mmio;
};

struct ZenaFabric {
    Object parent_obj;
    MemoryRegion root[FABRIC_VIEWS];
    AddressSpace as[FABRIC_VIEWS];
    AddressSpace *master_as[ZENA_MASTER_COUNT][FABRIC_VIEWS];
    bool initialized;
};

static MemTxAttrs fabric_output_attrs(FabricPort *p, MemTxAttrs attrs)
{
    attrs.unspecified = false;
    attrs.secure = p->view < 2;
    attrs.space = arm_secure_to_space(attrs.secure);
    attrs.user = p->view & 1;
    return attrs;
}

static MemTxResult fabric_read(void *opaque, hwaddr addr, uint64_t *value,
                              unsigned size, MemTxAttrs attrs)
{
    FabricPort *p = opaque;

    if (!p->export->target->enabled) {
        *value = 0;
        return MEMTX_DECODE_ERROR;
    }
    return memory_region_dispatch_read(p->export->target,
                                        p->export->offset + addr, value,
                                        size_memop(size) | MO_LE,
                                        fabric_output_attrs(p, attrs));
}

static MemTxResult fabric_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size, MemTxAttrs attrs)
{
    FabricPort *p = opaque;

    /* Direct dispatch must preserve a peripheral's local gating state. */
    if (!p->export->target->enabled) {
        return MEMTX_DECODE_ERROR;
    }
    return memory_region_dispatch_write(p->export->target,
                                         p->export->offset + addr, value,
                                         size_memop(size) | MO_LE,
                                         fabric_output_attrs(p, attrs));
}

static const MemoryRegionOps fabric_ops = {
    .read_with_attrs = fabric_read,
    .write_with_attrs = fabric_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .valid.unaligned = true,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
    .impl.unaligned = true,
};

ZenaFabric *zena_fabric_create(Object *parent)
{
    ZenaFabric *s = ZENA_FABRIC(object_new(TYPE_ZENA_FABRIC));

    object_property_add_child(parent, "fabric", OBJECT(s));
    object_unref(OBJECT(s));
    for (unsigned i = 0; i < FABRIC_VIEWS; i++) {
        g_autofree char *name = g_strdup_printf("zena-smd-%s-%s",
                                               i < 2 ? "s" : "ns",
                                               i & 1 ? "user" : "priv");
        memory_region_init(&s->root[i], OBJECT(s), name, FABRIC_SIZE);
        address_space_init(&s->as[i], &s->root[i], name);
    }
    s->initialized = true;
    return s;
}

AddressSpace *zena_fabric_as(ZenaFabric *s, ZenaFabricMaster master,
                             bool secure, bool user)
{
    unsigned view = (secure ? 0 : 2) | user;
    AddressSpace *as = s->master_as[master][view];

    return as ? as : &s->as[view];
}

void zena_fabric_set_master_as(ZenaFabric *s, ZenaFabricMaster master,
                               unsigned view, AddressSpace *as)
{
    assert(!s->master_as[master][view]);
    s->master_as[master][view] = as;
}

void zena_fabric_export(ZenaFabric *s, const char *name, hwaddr physical,
                        MemoryRegion *source_root, hwaddr source_offset,
                        uint64_t size, unsigned access)
{
    MemoryRegionSection section;
    ZenaFabricExport *e;

    if (!size || physical >= FABRIC_SIZE || size > FABRIC_SIZE - physical ||
        !access || (access & ~(ZENA_FABRIC_SECURE | ZENA_FABRIC_NONSECURE))) {
        error_report("zena fabric: invalid export %s", name);
        exit(1);
    }
    section = memory_region_find(source_root, source_offset, size);
    if (!section.mr || section.offset_within_address_space != source_offset ||
        int128_get64(section.size) != size ||
        memory_region_is_iommu(section.mr)) {
        error_report("zena fabric: %s must be within one leaf RAM/MMIO region",
                     name);
        exit(1);
    }
    e = ZENA_FABRIC_EXPORT(object_new(TYPE_ZENA_FABRIC_EXPORT));
    object_property_add_child(OBJECT(s), name, OBJECT(e));
    object_unref(OBJECT(e));
    e->offset = section.offset_within_region;
    e->mmio = !memory_region_is_ram(section.mr);
    if (e->mmio) {
        e->target = section.mr;
        memory_region_ref(e->target);
    }
    for (unsigned i = 0; i < FABRIC_VIEWS; i++) {
        FabricPort *p = &e->port[i];
        unsigned required = i < 2 ? ZENA_FABRIC_SECURE : ZENA_FABRIC_NONSECURE;
        g_autofree char *port_name = g_strdup_printf("%s-%u", name, i);

        if (!(access & required)) {
            continue;
        }
        if (e->mmio) {
            p->export = e;
            p->view = i;
            memory_region_init_io(&p->mr, OBJECT(e), &fabric_ops, p,
                                  port_name, size);
        } else {
            /* A real RAM alias allows instruction fetch through the ATU. */
            memory_region_init_alias(&p->mr, OBJECT(e), port_name, section.mr,
                                     e->offset, size);
        }
        memory_region_add_subregion(&s->root[i], physical, &p->mr);
    }
    memory_region_unref(section.mr);
}

static void fabric_finalize(Object *obj)
{
    ZenaFabric *s = ZENA_FABRIC(obj);

    if (s->initialized) {
        for (unsigned i = 0; i < FABRIC_VIEWS; i++) {
            address_space_destroy(&s->as[i]);
        }
    }
}

static void fabric_export_finalize(Object *obj)
{
    ZenaFabricExport *e = ZENA_FABRIC_EXPORT(obj);

    if (e->mmio) {
        memory_region_unref(e->target);
    }
}

static const TypeInfo fabric_types[] = {
    {
        .name = TYPE_ZENA_FABRIC,
        .parent = TYPE_OBJECT,
        .instance_size = sizeof(ZenaFabric),
        .instance_finalize = fabric_finalize,
    }, {
        .name = TYPE_ZENA_FABRIC_EXPORT,
        .parent = TYPE_OBJECT,
        .instance_size = sizeof(ZenaFabricExport),
        .instance_finalize = fabric_export_finalize,
    },
};

DEFINE_TYPES(fabric_types)
