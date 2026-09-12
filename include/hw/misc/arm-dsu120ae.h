/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_DSU120AE_H
#define HW_ARM_DSU120AE_H

#include "hw/misc/arm-dsu-ras.h"

#define TYPE_ARM_DSU120AE "arm-dsu-120ae"
OBJECT_DECLARE_SIMPLE_TYPE(ARMDSU120AEState, ARM_DSU120AE)

struct ARMDSU120AEState {
    ARMDSURASState parent_obj;
    MemoryRegion control_mmio;
    DeviceState *pmu;
    uint32_t num_cores;
    uint64_t control[19];
    uint64_t pwrdn[14];
    uint64_t ppstart;
    uint64_t ppend;
    uint64_t l3hit;
    uint64_t l3miss;
};

/* Offsets are those of the secure utility-bus control page. */
uint64_t arm_dsu120ae_control_read(ARMDSU120AEState *s, unsigned offset);
void arm_dsu120ae_control_write(ARMDSU120AEState *s, unsigned offset,
                              uint64_t value);

#endif
