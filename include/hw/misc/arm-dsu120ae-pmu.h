/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_DSU120AE_PMU_H
#define HW_ARM_DSU120AE_PMU_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"

#define TYPE_ARM_DSU120AE_PMU "arm-dsu120ae-pmu"
OBJECT_DECLARE_SIMPLE_TYPE(ARMDSU120AEPMUState, ARM_DSU120AE_PMU)

enum ARMDSU120AEPMUReg {
    ARM_DSU120AE_PMU_PMCR,
    ARM_DSU120AE_PMU_CNTENSET,
    ARM_DSU120AE_PMU_CNTENCLR,
    ARM_DSU120AE_PMU_OVSSET,
    ARM_DSU120AE_PMU_OVSCLR,
    ARM_DSU120AE_PMU_SELR,
    ARM_DSU120AE_PMU_INTENSET,
    ARM_DSU120AE_PMU_INTENCLR,
    ARM_DSU120AE_PMU_CCNTR,
    ARM_DSU120AE_PMU_XEVTYPER,
    ARM_DSU120AE_PMU_XEVCNTR,
    ARM_DSU120AE_PMU_CEID0,
    ARM_DSU120AE_PMU_CEID1,
    ARM_DSU120AE_PMU_MDCR,
};

struct ARMDSU120AEPMUState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    QEMUTimer *timer;
    qemu_irq irq;
    uint64_t affinity;
    uint64_t counter[6];
    uint64_t snapshot[6];
    uint32_t event[6];
    uint32_t control;
    uint32_t enabled;
    uint32_t overflow;
    uint32_t inten;
    uint32_t selector;
    uint32_t mdcr;
    uint32_t snapshot_overflow;
    uint32_t snapshot_reset;
    bool no_capture;
    int64_t last_update;
};

/* Both sysreg and MMIO callers must serialize access with the BQL. */
uint64_t arm_dsu120ae_pmu_read(ARMDSU120AEPMUState *s,
                              enum ARMDSU120AEPMUReg reg);
void arm_dsu120ae_pmu_write(ARMDSU120AEPMUState *s,
                           enum ARMDSU120AEPMUReg reg, uint64_t value);

#endif
