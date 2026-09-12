/*
 * Cortex-A720AE implementation-defined cache-line lockout registers.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "cpregs.h"
#include "internals.h"

static CPAccessResult cll_access(CPUARMState *env, const ARMCPRegInfo *ri,
                                 bool isread)
{
    int el = arm_current_el(env);

    if (el == 1 && (arm_hcr_el2_eff(env) & HCR_TIDCP)) {
        return CP_ACCESS_TRAP_EL2;
    }
    if (!isread) {
        if (el == 1 && arm_is_el2_enabled(env) &&
            !(env->cll_actlr[0] & (1U << 6))) {
            return CP_ACCESS_TRAP_EL2;
        }
        if (el < 3 && arm_feature(env, ARM_FEATURE_EL3) &&
            !(env->cll_actlr[1] & (1U << 6))) {
            return CP_ACCESS_TRAP_EL3;
        }
    }
    return CP_ACCESS_OK;
}

static void cll_write(CPUARMState *env, const ARMCPRegInfo *ri, uint64_t value)
{
    if (ri->opc2 == 4) {
        env->cll_ctlr = value & 0xf;
    } else {
        env->cll[ri->opc2] = value & UINT32_MAX;
    }
}

static void cll_actlr_write(CPUARMState *env, const ARMCPRegInfo *ri,
                            uint64_t value)
{
    ARMCPU *cpu = env_archcpu(env);
    uint64_t mask = 1U << 6; /* CLLEN */

    if (cpu->ras_dsu && cpu->ras_dsu->dsu120ae) {
        /* ACTLREN, ECTLREN, PWREN, QOSEN and CLUSTERPMUEN. */
        mask |= 0x1883;
    }
    env->cll_actlr[ri->opc1 == 6] = value & mask;
}

void arm_register_a720ae_cp_regs(ARMCPU *cpu)
{
    static const ARMCPRegInfo regs[] = {
#define CLL_REG(n) \
        { .name = "IMP_CPUCLL" #n "_EL1", .state = ARM_CP_STATE_AA64, \
          .opc0 = 3, .opc1 = 0, .crn = 15, .crm = 10, .opc2 = n, \
          .access = PL1_RW, .accessfn = cll_access, .writefn = cll_write, \
          .fieldoffset = offsetof(CPUARMState, cll[n]) }
        CLL_REG(0), CLL_REG(1), CLL_REG(2), CLL_REG(3),
#undef CLL_REG
        { .name = "IMP_CPUCLLCTLR_EL1", .state = ARM_CP_STATE_AA64,
          .opc0 = 3, .opc1 = 0, .crn = 15, .crm = 10, .opc2 = 4,
          .access = PL1_RW, .accessfn = cll_access, .writefn = cll_write,
          .fieldoffset = offsetof(CPUARMState, cll_ctlr) },
        { .name = "ACTLR_EL2", .state = ARM_CP_STATE_AA64,
          .opc0 = 3, .opc1 = 4, .crn = 1, .crm = 0, .opc2 = 1,
          .access = PL2_RW, .type = ARM_CP_OVERRIDE,
          .writefn = cll_actlr_write,
          .fieldoffset = offsetof(CPUARMState, cll_actlr[0]) },
        { .name = "ACTLR_EL3", .state = ARM_CP_STATE_AA64,
          .opc0 = 3, .opc1 = 6, .crn = 1, .crm = 0, .opc2 = 1,
          .access = PL3_RW, .type = ARM_CP_OVERRIDE,
          .writefn = cll_actlr_write,
          .fieldoffset = offsetof(CPUARMState, cll_actlr[1]) },
    };

    /* TCG does not model cache allocation; these are programming state. */
    define_arm_cp_regs(cpu, regs);
}
