/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_DSU_RAS_H
#define HW_ARM_DSU_RAS_H

#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qemu/timer.h"

typedef struct ARMRASErrorRecord {
    uint64_t ctlr;
    uint64_t status;
    uint64_t addr;
    uint64_t misc[4];
    uint64_t pfgctl;
    uint64_t pfgcdn;
} ARMRASErrorRecord;

#define TYPE_ARM_DSU_RAS "arm-dsu-ras"
OBJECT_DECLARE_SIMPLE_TYPE(ARMDSURASState, ARM_DSU_RAS)

struct ARMDSURASState {
    SysBusDevice parent_obj;
    ARMRASErrorRecord record;
    MemoryRegion mmio;
    QEMUTimer *timer;
    qemu_irq fhi;
    qemu_irq eri;
    qemu_irq crit;
    uint64_t affinity;
    /* Immutable profile selected by the DSU-120AE subtype. */
    bool dsu120ae;
    MemoryRegion poison_overlay;
    MemoryRegion *poison_ram;
    AddressSpace poison_ram_as;
    uint64_t poison_pa;
    uint64_t poison_rewritten;
    uint64_t poison_ram_offset;
    bool poison_active;
};

enum ARMRASErrorRegister {
    ARM_RAS_FR, ARM_RAS_CTLR, ARM_RAS_STATUS, ARM_RAS_ADDR,
    ARM_RAS_PFGF, ARM_RAS_PFGCTL, ARM_RAS_PFGCDN,
    ARM_RAS_MISC0, ARM_RAS_MISC1, ARM_RAS_MISC2, ARM_RAS_MISC3,
};

extern const VMStateDescription vmstate_arm_ras_record;
extern const VMStateDescription vmstate_arm_dsu_ras;
/* Callers serialize access with the BQL, including the system-register view. */
uint64_t arm_ras_record_read(ARMRASErrorRecord *r, bool dsu,
                             enum ARMRASErrorRegister reg);
void arm_ras_record_write(ARMRASErrorRecord *r, bool dsu,
                          enum ARMRASErrorRegister reg, uint64_t value);
/* Returns true when an enabled uncontainable error must signal SError. */
bool arm_ras_record_generate(ARMRASErrorRecord *r);
uint64_t arm_dsu_ras_read(ARMDSURASState *s, enum ARMRASErrorRegister reg);
void arm_dsu_ras_write(ARMDSURASState *s, enum ARMRASErrorRegister reg,
                       uint64_t value);
bool arm_ras_mmio_register(hwaddr offset, enum ARMRASErrorRegister *reg);
void arm_dsu_ras_update_irq(ARMDSURASState *s);
uint64_t arm_ras_mmio_id(hwaddr offset, uint32_t iidr, uint64_t affinity);

#endif
