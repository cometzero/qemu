/*
 * Functional RAM poison consumption for the Arm DSU RAS test model.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/misc/arm-ras-poison.h"
#include "hw/core/boards.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "qemu/bitops.h"
#include "qemu/rcu.h"
#include "system/address-spaces.h"

#define POISON_PAGE_SIZE 4096
#define POISON_LINE_SIZE 64

void arm_ras_poison_reset(ARMDSURASState *s)
{
    if (s->poison_ram) {
        memory_region_del_subregion(get_system_memory(), &s->poison_overlay);
        address_space_destroy(&s->poison_ram_as);
        memory_region_unref(s->poison_ram);
        s->poison_ram = NULL;
    }
    s->poison_active = false;
    s->poison_rewritten = 0;
}

static MemTxResult poison_read(void *opaque, hwaddr offset, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    ARMDSURASState *s = opaque;
    unsigned line = s->poison_pa & (POISON_PAGE_SIZE - 1);
    uint8_t bytes[8] = { 0 };
    MemTxResult result;

    *value = 0;
    if (offset < line + POISON_LINE_SIZE && offset + size > line) {
        /* A CPU load reports a synchronous external abort via MEMTX_ERROR. */
        return MEMTX_ERROR;
    }
    result = address_space_read(&s->poison_ram_as,
                                s->poison_ram_offset + offset, attrs,
                                bytes, size);
    if (result != MEMTX_OK) {
        return result;
    }
    for (unsigned i = 0; i < size; i++) {
        *value |= (uint64_t)bytes[i] << (i * 8);
    }
    return MEMTX_OK;
}

static MemTxResult poison_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    ARMDSURASState *s = opaque;
    unsigned line = s->poison_pa & (POISON_PAGE_SIZE - 1);
    uint8_t bytes[8] = { 0 };
    MemTxResult result;

    for (unsigned i = 0; i < size; i++) {
        bytes[i] = value >> (i * 8);
    }
    /* Normal RAM writes dirty pages and invalidate translated code. */
    result = address_space_write(&s->poison_ram_as,
                                 s->poison_ram_offset + offset, attrs,
                                 bytes, size);
    if (result != MEMTX_OK) {
        return result;
    }
    for (unsigned i = 0; i < size; i++) {
        if (offset + i >= line && offset + i < line + POISON_LINE_SIZE) {
            s->poison_rewritten |= BIT_ULL(offset + i - line);
        }
    }
    if (s->poison_rewritten == UINT64_MAX) {
        /* A partial write cannot repair the remaining bytes of the line. */
        arm_ras_poison_reset(s);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps poison_ops = {
    .read_with_attrs = poison_read,
    .write_with_attrs = poison_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

static bool poison_map(ARMDSURASState *s, Error **errp)
{
    hwaddr page = s->poison_pa & ~(uint64_t)(POISON_PAGE_SIZE - 1);
    hwaddr offset, length = POISON_PAGE_SIZE;
    MemoryRegion *ram;
    RCU_READ_LOCK_GUARD();

    if (s->poison_pa & (POISON_LINE_SIZE - 1)) {
        error_setg(errp, "Poison address must be 64-byte aligned");
        return false;
    }
    ram = address_space_translate(&address_space_memory, page, &offset,
                                  &length, true, MEMTXATTRS_UNSPECIFIED);
    if (ram != current_machine->ram || !memory_region_is_ram(ram) ||
        ram->readonly || length < POISON_PAGE_SIZE ||
        offset > memory_region_size(ram) ||
        memory_region_size(ram) - offset < POISON_PAGE_SIZE) {
        error_setg(errp, "Poison requires a contiguous writable main RAM page");
        return false;
    }
    memory_region_ref(ram);
    s->poison_ram = ram;
    /* An AddressSpace root retains its MemoryRegion address in the FlatView. */
    s->poison_ram_offset = offset + ram->addr;
    address_space_init(&s->poison_ram_as, ram, "arm-ras-poison-ram");
    memory_region_add_subregion_overlap(get_system_memory(), page,
                                       &s->poison_overlay, INT_MAX);
    s->poison_active = true;
    return true;
}

static void inject_poison(Object *obj, Visitor *v, const char *name,
                          void *opaque, Error **errp)
{
    ARMDSURASState *s = ARM_DSU_RAS(obj);
    uint64_t pa;

    if (!visit_type_uint64(v, name, &pa, errp)) {
        return;
    }
    /* ponytail: one line per DSU; a fault map is needed for multiple lines. */
    if (s->poison_active || (s->record.status & BIT(30))) {
        error_setg(errp, "Repair active poison and clear the RAS record first");
        return;
    }
    s->poison_pa = pa;
    if (!poison_map(s, errp)) {
        return;
    }
    s->poison_rewritten = 0;
    if (!s->dsu120ae) {
        s->record.addr = pa;
        /* Legacy functional deferred RAM error: AV, V, DE and SERR=2. */
        s->record.status = BIT_ULL(31) | BIT(30) | BIT(23) | 2;
    } else if (s->record.ctlr & 1) {
        /* DSU-120AE has no address syndrome; the host PA stays private. */
        s->record.status = BIT(30) | BIT(23) | 2;
    }
    arm_dsu_ras_update_irq(s);
}

static bool poison_active(Object *obj, Error **errp)
{
    return ARM_DSU_RAS(obj)->poison_active;
}

static bool poison_needed(void *opaque)
{
    return ((ARMDSURASState *)opaque)->poison_active;
}

static int poison_post_load(void *opaque, int version_id)
{
    ARMDSURASState *s = opaque;
    Error *err = NULL;

    if (!s->poison_active || s->poison_rewritten == UINT64_MAX ||
        !poison_map(s, &err)) {
        error_free(err);
        return -EINVAL;
    }
    return 0;
}

const VMStateDescription vmstate_arm_ras_poison = {
    .name = "arm-dsu-ras/poison",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = poison_needed,
    .post_load = poison_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(poison_active, ARMDSURASState),
        VMSTATE_UINT64(poison_pa, ARMDSURASState),
        VMSTATE_UINT64(poison_rewritten, ARMDSURASState),
        VMSTATE_END_OF_LIST()
    },
};

void arm_ras_poison_init(ARMDSURASState *s)
{
    Object *obj = OBJECT(s);

    memory_region_init_io(&s->poison_overlay, obj, &poison_ops, s,
                          "arm-ras-poison", POISON_PAGE_SIZE);
    object_property_add(obj, "inject-poison", "uint64", &uint64_type_info,
                        NULL, inject_poison, NULL, NULL);
    object_property_add_bool(obj, "poison-active", poison_active, NULL);
}
