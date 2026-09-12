/*
 * Arm DSU-120AE shared cluster system-register interface.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "cpregs.h"
#include "internals.h"
#include "hw/misc/arm-dsu120ae.h"
#include "hw/misc/arm-dsu120ae-pmu.h"
#include "qemu/main-loop.h"

enum {
    DSU_PWRDN = 0x100,
    DSU_PWRSTAT,
    DSU_L3HIT,
    DSU_L3MISS,
    DSU_PPSTART,
    DSU_PPEND,
};

static CPAccessResult dsu_access(CPUARMState *env, const ARMCPRegInfo *ri,
                                 bool isread)
{
    int el = arm_current_el(env);
    unsigned gate = ri->resetvalue >> 32;

    if (el == 1 && arm_is_el2_enabled(env) &&
        (arm_hcr_el2_eff(env) & HCR_TIDCP)) {
        return CP_ACCESS_TRAP_EL2;
    }
    if (!isread && gate) {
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

static uint64_t dsu_read(CPUARMState *env, const ARMCPRegInfo *ri)
{
    ARMCPU *cpu = env_archcpu(env);
    ARMDSU120AEState *s = ARM_DSU120AE(cpu->ras_dsu);
    uint64_t value = 0;
    /* virt supplies uniform clusters with one thread per core. */
    unsigned core = CPU(cpu)->cpu_index % s->num_cores;

    BQL_LOCK_GUARD();
    switch ((uint32_t)ri->resetvalue) {
    case DSU_PWRDN:
        return core < s->num_cores ? s->pwrdn[core] : 0;
    case DSU_PWRSTAT:
        /* No L3 RAM is implemented. Only combined advisory bits exist. */
        for (unsigned i = 0; i < s->num_cores; i++) {
            value |= s->pwrdn[i] & 3;
        }
        return value;
    case DSU_L3HIT:
        return s->l3hit;
    case DSU_L3MISS:
        return s->l3miss;
    case DSU_PPSTART:
        return s->ppstart;
    case DSU_PPEND:
        return s->ppend;
    default:
        return arm_dsu120ae_control_read(s, ri->resetvalue);
    }
}

static void dsu_write(CPUARMState *env, const ARMCPRegInfo *ri, uint64_t value)
{
    ARMCPU *cpu = env_archcpu(env);
    ARMDSU120AEState *s = ARM_DSU120AE(cpu->ras_dsu);
    unsigned core = CPU(cpu)->cpu_index % s->num_cores;

    BQL_LOCK_GUARD();
    switch ((uint32_t)ri->resetvalue) {
    case DSU_PWRDN:
        if (core < s->num_cores) {
            s->pwrdn[core] = value & 7;
        }
        break;
    case DSU_PWRSTAT:
        break;
    case DSU_L3HIT:
        s->l3hit = value & UINT32_MAX;
        break;
    case DSU_L3MISS:
        s->l3miss = value & UINT32_MAX;
        break;
    case DSU_PPSTART:
        s->ppstart = value & 0xffffffff00000ULL;
        break;
    case DSU_PPEND:
        s->ppend = value & 0xffffffff00000ULL;
        break;
    default:
        arm_dsu120ae_control_write(s, ri->resetvalue, value);
        break;
    }
}

static void dsu_reset(CPUARMState *env, const ARMCPRegInfo *ri)
{
    /* A PE reset must not reset the other PEs' shared cluster controls. */
    if ((uint32_t)ri->resetvalue == DSU_PWRDN) {
        dsu_write(env, ri, 0);
    }
}

static uint64_t dsu_pmu_read(CPUARMState *env, const ARMCPRegInfo *ri)
{
    ARMDSU120AEState *s = ARM_DSU120AE(env_archcpu(env)->ras_dsu);

    BQL_LOCK_GUARD();
    return arm_dsu120ae_pmu_read(ARM_DSU120AE_PMU(s->pmu),
                                (uint32_t)ri->resetvalue);
}

static void dsu_pmu_write(CPUARMState *env, const ARMCPRegInfo *ri,
                          uint64_t value)
{
    ARMDSU120AEState *s = ARM_DSU120AE(env_archcpu(env)->ras_dsu);

    BQL_LOCK_GUARD();
    arm_dsu120ae_pmu_write(ARM_DSU120AE_PMU(s->pmu),
                           (uint32_t)ri->resetvalue, value);
}

void arm_register_dsu120ae_cp_regs(ARMCPU *cpu)
{
    static const ARMCPRegInfo regs[] = {
#define DSU_REG(name_, crm_, op2_, reg_, gate_) \
        { .name = "IMP_CLUSTER" name_ "_EL1", \
          .state = ARM_CP_STATE_AA64, .opc0 = 3, .opc1 = 0, \
          .crn = 15, .crm = crm_, .opc2 = op2_, .access = PL1_RW, \
          .type = ARM_CP_NO_RAW | ARM_CP_IO, .accessfn = dsu_access, \
          .readfn = dsu_read, .writefn = dsu_write, .resetfn = dsu_reset, \
          .resetvalue = reg_ | ((uint64_t)(gate_) << 32) }
        DSU_REG("CFR", 3, 0, 0x50, 0),
        DSU_REG("IDR", 3, 1, 0, 0),
        DSU_REG("REVIDR", 3, 2, 8, 0),
        DSU_REG("ACTLR", 3, 3, 0x58, 1),
        DSU_REG("ECTLR", 3, 4, 0x60, 2),
        DSU_REG("PWRCTLR", 3, 5, 0x10, 1U << 7),
        DSU_REG("PWRDN", 3, 6, DSU_PWRDN, 1U << 7),
        DSU_REG("PWRSTAT", 3, 7, DSU_PWRSTAT, 1U << 7),
        DSU_REG("L3DNTH0", 4, 0, 0x28, 1U << 7),
        DSU_REG("L3DNTH1", 4, 1, 0x30, 1U << 7),
        DSU_REG("L3UPTH0", 4, 2, 0x38, 1U << 7),
        DSU_REG("L3UPTH1", 4, 3, 0x40, 1U << 7),
        DSU_REG("BUSQOS", 4, 4, 0x48, 1U << 11),
        DSU_REG("L3HIT", 4, 5, DSU_L3HIT, 1U << 7),
        DSU_REG("L3MISS", 4, 6, DSU_L3MISS, 1U << 7),
        DSU_REG("PPSTART", 9, 0, DSU_PPSTART, 2),
        DSU_REG("PPEND", 9, 1, DSU_PPEND, 2),
        DSU_REG("CFR2", 9, 2, 0x68, 0),
        DSU_REG("L3UPTH2", 9, 3, 0x90, 0),
#undef DSU_REG
#define PMU_REG(name_, crm_, op2_, reg_) \
        { .name = "IMP_CLUSTERPM" name_ "_EL1", \
          .state = ARM_CP_STATE_AA64, .opc0 = 3, .opc1 = 0, \
          .crn = 15, .crm = crm_, .opc2 = op2_, .access = PL1_RW, \
          .type = ARM_CP_NO_RAW | ARM_CP_IO, .accessfn = dsu_access, \
          .readfn = dsu_pmu_read, .writefn = dsu_pmu_write, \
          .resetvalue = ARM_DSU120AE_PMU_##reg_ | (1ULL << 44) }
        PMU_REG("CR", 5, 0, PMCR),
        PMU_REG("CNTENSET", 5, 1, CNTENSET),
        PMU_REG("CNTENCLR", 5, 2, CNTENCLR),
        PMU_REG("OVSSET", 5, 3, OVSSET),
        PMU_REG("OVSCLR", 5, 4, OVSCLR),
        PMU_REG("SELR", 5, 5, SELR),
        PMU_REG("INTENSET", 5, 6, INTENSET),
        PMU_REG("INTENCLR", 5, 7, INTENCLR),
        PMU_REG("CCNTR", 6, 0, CCNTR),
        PMU_REG("XEVTYPER", 6, 1, XEVTYPER),
        PMU_REG("XEVCNTR", 6, 2, XEVCNTR),
        PMU_REG("CEID0", 6, 4, CEID0),
        PMU_REG("CEID1", 6, 5, CEID1),
#undef PMU_REG
        { .name = "IMP_CLUSTERPMMDCR_EL3", .state = ARM_CP_STATE_AA64,
          .opc0 = 3, .opc1 = 6, .crn = 15, .crm = 6, .opc2 = 3,
          .access = PL3_RW, .type = ARM_CP_NO_RAW | ARM_CP_IO,
          .readfn = dsu_pmu_read, .writefn = dsu_pmu_write,
          .resetvalue = ARM_DSU120AE_PMU_MDCR },
    };

    if (cpu->ras_dsu &&
        object_dynamic_cast(OBJECT(cpu->ras_dsu), TYPE_ARM_DSU120AE)) {
        define_arm_cp_regs(cpu, regs);
    }
}
