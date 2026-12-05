/*
 * Cfg2 physical PARTID register readback and MPAM enable aliasing.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>

#define READ(reg) ({ uint64_t value; \
    asm volatile("mrs %0, " #reg : "=r"(value)); value; })
#define WRITE(reg, val) \
    asm volatile("msr " #reg ", %0; isb" :: "r"((uint64_t)(val)) : "memory")

int main(void)
{
    const uint64_t label_mask = UINT64_C(0x0101003f003f);
    const uint64_t enabled = UINT64_C(1) << 63;
    const uint64_t traps = UINT64_C(3) << 48;

    if (((READ(id_aa64pfr0_el1) >> 40) & 15) != 1 ||
        READ(S3_0_C10_C4_4) != UINT64_C(0x10000003f)) {
        return 1;
    }
    WRITE(S3_6_C10_C5_0, enabled);
    WRITE(S3_4_C10_C5_0, UINT64_MAX);
    WRITE(S3_0_C10_C5_1, UINT64_MAX);
    WRITE(S3_0_C10_C5_0, 0x120013);
    if (READ(S3_4_C10_C5_0) != (enabled | traps | label_mask) ||
        READ(S3_0_C10_C5_1) != label_mask ||
        READ(S3_0_C10_C5_0) != (enabled | 0x120013)) {
        return 2;
    }
    WRITE(S3_6_C10_C5_0, 0);
    return READ(S3_4_C10_C5_0) != (traps | label_mask) ||
           READ(S3_0_C10_C5_0) != 0x120013;
}
