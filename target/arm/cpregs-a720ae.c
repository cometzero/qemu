/*
 * Cortex-A720AE implementation-defined controls and trace filter state.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "cpregs.h"
#include "internals.h"

static CPAccessResult control_access(CPUARMState *env, const ARMCPRegInfo *ri,
                                 bool isread)
{
    int el = arm_current_el(env);
    uint64_t gate = ri->crm == 10 ? BIT_ULL(6) :
                    ri->crm == 1 ? BIT_ULL(1) : BIT_ULL(7);

    if (el == 1 && (arm_hcr_el2_eff(env) & HCR_TIDCP)) {
        return CP_ACCESS_TRAP_EL2;
    }
    if (!isread) {
        if (el == 1 && arm_is_el2_enabled(env) &&
            !(env->cll_actlr[0] & gate)) {
            return CP_ACCESS_TRAP_EL2;
        }
        if (el < 3 && arm_feature(env, ARM_FEATURE_EL3) &&
            !(env->cll_actlr[1] & gate)) {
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
    uint64_t mask = BIT_ULL(6) | BIT_ULL(1) | BIT_ULL(7); /* CLL/ECTLR/PWR */

    if (cpu->ras_dsu && cpu->ras_dsu->dsu120ae) {
        /* ACTLREN, ECTLREN, PWREN, QOSEN and CLUSTERPMUEN. */
        mask |= 0x1883;
    }
    env->cll_actlr[ri->opc1 == 6] = value & mask;
}

static void cpuectlr_write(CPUARMState *env, const ARMCPRegInfo *ri,
                           uint64_t value)
{
    /* TRM A.1.11: RES0 fields; each L2 way partition is capped at eight. */
    value &= UINT64_C(0x3ffffffffffff1fe);
    for (unsigned bit = 24; bit <= 32; bit += 4) {
        value = deposit64(value, bit, 4, MIN(extract64(value, bit, 4), 8));
    }
    env->a720ae_cpuectlr = value;
}

static void cpupwrctlr_write(CPUARMState *env, const ARMCPRegInfo *ri,
                             uint64_t value)
{
    /* Retention controls and a power-down request, not a power transition. */
    env->a720ae_cpupwrctlr = value & 0x3f1;
}

static CPAccessResult trfcr_access(CPUARMState *env, const ARMCPRegInfo *ri,
                                   bool isread)
{
    int el = arm_current_el(env);

    if (el < 2 && (arm_mdcr_el2_eff(env) & MDCR_TTRF)) {
        return CP_ACCESS_TRAP_EL2;
    }
    if (el < 3 && (env->cp15.mdcr_el3 & MDCR_TTRF)) {
        return CP_ACCESS_TRAP_EL3;
    }
    return CP_ACCESS_OK;
}

static void trfcr_write(CPUARMState *env, const ARMCPRegInfo *ri,
                         uint64_t value)
{
    unsigned index = ri->opc1 == 4;

    /* Filter programming state; TCG does not emit ETE trace packets. */
    env->a720ae_trfcr[index] = value & (index ? 0x6b : 0x63);
}

/* Cfg2 exposes physical PARTIDs 0..63 and PMGs 0..1 to software. */
#define MPAM_LABEL_MASK  UINT64_C(0x0101003f003f)
#define MPAM_EN          BIT_ULL(63)
#define MPAM_TRAPLOWER   BIT_ULL(62)
#define MPAM_TRAP_EL0    BIT_ULL(49)
#define MPAM_TRAP_EL1    BIT_ULL(48)

static CPAccessResult mpam_access(CPUARMState *env, const ARMCPRegInfo *ri,
                                  bool isread)
{
    int el = arm_current_el(env);

    if (el < 3 && (env->mpam_el[3] & MPAM_TRAPLOWER)) {
        return CP_ACCESS_TRAP_EL3;
    }
    if (el == 1 && arm_is_el2_enabled(env) && ri->crm == 5 &&
        (env->mpam_el[2] & (ri->opc2 ? MPAM_TRAP_EL0 : MPAM_TRAP_EL1))) {
        return CP_ACCESS_TRAP_EL2;
    }
    return CP_ACCESS_OK;
}

static uint64_t mpam_read(CPUARMState *env, const ARMCPRegInfo *ri)
{
    uint64_t value = raw_read(env, ri);

    return value | (env->mpam_el[3] & MPAM_EN);
}

static void mpam_write(CPUARMState *env, const ARMCPRegInfo *ri, uint64_t value)
{
    uint64_t mask = MPAM_LABEL_MASK;

    if (ri->opc1 == 6) {
        mask |= MPAM_EN | MPAM_TRAPLOWER;
    } else if (ri->opc1 == 4) {
        mask |= MPAM_TRAP_EL0 | MPAM_TRAP_EL1;
    }
    raw_write(env, ri, value & mask);
}

static const ARMCPRegInfo cfg2_mpam_regs[] = {
    { .name = "MPAMIDR_EL1", .state = ARM_CP_STATE_AA64,
      .opc0 = 3, .opc1 = 0, .crn = 10, .crm = 4, .opc2 = 4,
      .access = PL1_R, .type = ARM_CP_CONST, .accessfn = mpam_access,
      .resetvalue = UINT64_C(0x10000003f) },
    { .name = "MPAM0_EL1", .state = ARM_CP_STATE_AA64,
      .opc0 = 3, .opc1 = 0, .crn = 10, .crm = 5, .opc2 = 1,
      .access = PL1_RW, .accessfn = mpam_access, .writefn = mpam_write,
      .fieldoffset = offsetof(CPUARMState, mpam_el[0]) },
    { .name = "MPAM1_EL1", .state = ARM_CP_STATE_AA64,
      .opc0 = 3, .opc1 = 0, .crn = 10, .crm = 5, .opc2 = 0,
      .access = PL1_RW, .accessfn = mpam_access, .writefn = mpam_write,
      .readfn = mpam_read, .fieldoffset = offsetof(CPUARMState, mpam_el[1]),
      .nv2_redirect_offset = 0x900 | NV2_REDIR_NV1,
      .vhe_redir_to_el2 = ENCODE_AA64_CP_REG(3, 4, 10, 5, 0),
      .vhe_redir_to_el01 = ENCODE_AA64_CP_REG(3, 5, 10, 5, 0) },
    { .name = "MPAM2_EL2", .state = ARM_CP_STATE_AA64,
      .opc0 = 3, .opc1 = 4, .crn = 10, .crm = 5, .opc2 = 0,
      .access = PL2_RW, .accessfn = mpam_access, .writefn = mpam_write,
      .readfn = mpam_read, .fieldoffset = offsetof(CPUARMState, mpam_el[2]) },
    { .name = "MPAM3_EL3", .state = ARM_CP_STATE_AA64,
      .opc0 = 3, .opc1 = 6, .crn = 10, .crm = 5, .opc2 = 0,
      .access = PL3_RW, .writefn = mpam_write, .resetvalue = MPAM_TRAPLOWER,
      .fgt = FGT_MPAM3_EL3, .fieldoffset = offsetof(CPUARMState, mpam_el[3]) },
};

void arm_register_a720ae_cp_regs(ARMCPU *cpu)
{
    static const ARMCPRegInfo regs[] = {
        { .name = "IMP_CPUECTLR_EL1", .state = ARM_CP_STATE_AA64,
          .opc0 = 3, .opc1 = 0, .crn = 15, .crm = 1, .opc2 = 4,
          .access = PL1_RW, .accessfn = control_access,
          .writefn = cpuectlr_write,
          .fieldoffset = offsetof(CPUARMState, a720ae_cpuectlr),
          .resetvalue = UINT64_C(0x242000720620b014) },
        { .name = "IMP_CPUPWRCTLR_EL1", .state = ARM_CP_STATE_AA64,
          .type = ARM_CP_IO, /* PPU readers on other CPUs hold the BQL. */
          .opc0 = 3, .opc1 = 0, .crn = 15, .crm = 2, .opc2 = 7,
          .access = PL1_RW, .accessfn = control_access,
          .writefn = cpupwrctlr_write,
          .fieldoffset = offsetof(CPUARMState, a720ae_cpupwrctlr) },
        { .name = "TRFCR_EL1", .state = ARM_CP_STATE_AA64,
          .opc0 = 3, .opc1 = 0, .crn = 1, .crm = 2, .opc2 = 1,
          .access = PL1_RW, .accessfn = trfcr_access,
          .writefn = trfcr_write, .fgt = FGT_TRFCR_EL1,
          .nv2_redirect_offset = 0x880 | NV2_REDIR_NV1,
          .vhe_redir_to_el2 = ENCODE_AA64_CP_REG(3, 4, 1, 2, 1),
          .vhe_redir_to_el01 = ENCODE_AA64_CP_REG(3, 5, 1, 2, 1),
          .fieldoffset = offsetof(CPUARMState, a720ae_trfcr[0]) },
        { .name = "TRFCR_EL2", .state = ARM_CP_STATE_AA64,
          .opc0 = 3, .opc1 = 4, .crn = 1, .crm = 2, .opc2 = 1,
          .access = PL2_RW, .accessfn = trfcr_access,
          .writefn = trfcr_write,
          .fieldoffset = offsetof(CPUARMState, a720ae_trfcr[1]) },
#define CLL_REG(n) \
        { .name = "IMP_CPUCLL" #n "_EL1", .state = ARM_CP_STATE_AA64, \
          .opc0 = 3, .opc1 = 0, .crn = 15, .crm = 10, .opc2 = n, \
          .access = PL1_RW, .accessfn = control_access, .writefn = cll_write, \
          .fieldoffset = offsetof(CPUARMState, cll[n]) }
        CLL_REG(0), CLL_REG(1), CLL_REG(2), CLL_REG(3),
#undef CLL_REG
        { .name = "IMP_CPUCLLCTLR_EL1", .state = ARM_CP_STATE_AA64,
          .opc0 = 3, .opc1 = 0, .crn = 15, .crm = 10, .opc2 = 4,
          .access = PL1_RW, .accessfn = control_access, .writefn = cll_write,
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

    /* TCG does not model cache allocation or retention timing. */
    define_arm_cp_regs(cpu, regs);
    if (cpu->cfg2_mpam) {
        define_arm_cp_regs(cpu, cfg2_mpam_regs);
    }
}
