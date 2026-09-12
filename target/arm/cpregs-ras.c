/* A720AE RAS system-register bank. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "cpu.h"
#include "cpregs.h"
#include "internals.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"

void arm_cpu_ras_update_irq(ARMCPU *cpu)
{
    ARMRASErrorRecord *r = &cpu->env.ras_core;
    bool valid = r->status & (1U << 30);
    bool uncorrected = r->status & (1U << 29);
    bool deferred = r->status & (1U << 23);
    bool overflow = r->misc[0] & (BIT_ULL(39) | BIT_ULL(47));

    qemu_set_irq(cpu->ras_fhi, valid &&
                 (((r->ctlr & (1U << 3)) && (uncorrected || deferred)) ||
                  ((r->ctlr & (1U << 8)) && overflow)));
    qemu_set_irq(cpu->ras_eri, valid && uncorrected && (r->ctlr & (1U << 2)));
}

static void ras_timer_schedule(ARMCPU *cpu)
{
    ARMRASErrorRecord *r = &cpu->env.ras_core;

    if (r->pfgctl & (1U << 31)) {
        /* Functional 1GHz clock, independent of guest CNTFRQ. */
        timer_mod(cpu->ras_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  MAX(r->pfgcdn, 1));
    } else {
        timer_del(cpu->ras_timer);
    }
}

static void ras_timer_expired(void *opaque)
{
    ARMCPU *cpu = opaque;
    ARMRASErrorRecord *r = &cpu->env.ras_core;

    if (arm_ras_record_generate(r)) {
        /* A720AE pseudo UC: IDS=0, AET=UC, DFSC=asynchronous external abort. */
        arm_cpu_inject_serror(cpu, 0x211);
    }
    arm_cpu_ras_update_irq(cpu);
    if (r->pfgctl & (1U << 30)) {
        ras_timer_schedule(cpu);
    }
}

void arm_cpu_ras_init(ARMCPU *cpu)
{
    cpu->ras_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ras_timer_expired, cpu);
    qdev_init_gpio_out_named(DEVICE(cpu), &cpu->ras_fhi, "ras-fhi", 1);
    qdev_init_gpio_out_named(DEVICE(cpu), &cpu->ras_eri, "ras-eri", 1);
}

uint64_t arm_cpu_ras_read(ARMCPU *cpu, enum ARMRASErrorRegister reg)
{
    return arm_ras_record_read(&cpu->env.ras_core, false, reg);
}

void arm_cpu_ras_write(ARMCPU *cpu, enum ARMRASErrorRegister reg,
                       uint64_t value)
{
    arm_ras_record_write(&cpu->env.ras_core, false, reg, value);
    if (reg == ARM_RAS_PFGCTL) {
        ras_timer_schedule(cpu);
    }
    arm_cpu_ras_update_irq(cpu);
}

static CPAccessResult ras_access(CPUARMState *env, const ARMCPRegInfo *ri,
                                bool isread)
{
    bool pfg = !strncmp(ri->name, "ERXPFG", 6);

    if (pfg) {
        if (arm_current_el(env) < 2 && arm_is_el2_enabled(env) &&
            !(arm_hcr_el2_eff(env) & HCR_FIEN)) {
            return CP_ACCESS_TRAP_EL2;
        }
        if (arm_current_el(env) < 3 && arm_feature(env, ARM_FEATURE_EL3) &&
            !(env->cp15.scr_el3 & SCR_FIEN)) {
            return CP_ACCESS_TRAP_EL3;
        }
        return CP_ACCESS_OK;
    }
    if (arm_current_el(env) < 2 && (arm_hcr_el2_eff(env) & HCR_TERR)) {
        return CP_ACCESS_TRAP_EL2;
    }
    if (!arm_is_el3_or_mon(env) && (env->cp15.scr_el3 & SCR_TERR)) {
        return CP_ACCESS_TRAP_EL3;
    }
    return CP_ACCESS_OK;
}

static uint64_t ras_read(CPUARMState *env, const ARMCPRegInfo *ri)
{
    ARMCPU *cpu = env_archcpu(env);
    uint64_t value = 0;
    bool locked = bql_locked();

    if (env->ras_errselr >= 2) {
        return 0;
    }
    if (!locked) {
        bql_lock();
    }
    value = env->ras_errselr ? arm_cpu_ras_read(cpu, ri->resetvalue) :
        arm_dsu_ras_read(cpu->ras_dsu, ri->resetvalue);
    if (!locked) {
        bql_unlock();
    }
    return value;
}

static void ras_write(CPUARMState *env, const ARMCPRegInfo *ri, uint64_t value)
{
    ARMCPU *cpu = env_archcpu(env);
    bool locked = bql_locked();

    if (env->ras_errselr >= 2) {
        return;
    }
    if (!locked) {
        bql_lock();
    }
    if (env->ras_errselr) {
        arm_cpu_ras_write(cpu, ri->resetvalue, value);
    } else {
        arm_dsu_ras_write(cpu->ras_dsu, ri->resetvalue, value);
    }
    if (!locked) {
        bql_unlock();
    }
}

static void ras_selector_write(CPUARMState *env, const ARMCPRegInfo *ri,
                               uint64_t value)
{
    env->ras_errselr = value & 1;
}

static void ras_reset(CPUARMState *env, const ARMCPRegInfo *ri)
{
    ARMCPU *cpu = env_archcpu(env);

    memset(&env->ras_core, 0, sizeof(env->ras_core));
    env->ras_core.pfgctl = 0x1000;
    env->ras_errselr = 0;
    timer_del(cpu->ras_timer);
    arm_cpu_ras_update_irq(cpu);
}

#define RAS_REG(name_, crm_, op2_, reg_, access_, fgt_) \
    { .name = name_, .state = ARM_CP_STATE_AA64, \
      .opc0 = 3, .opc1 = 0, .crn = 5, .crm = crm_, .opc2 = op2_, \
      .access = access_, .accessfn = ras_access, .fgt = fgt_, \
      .type = ARM_CP_NO_RAW | ARM_CP_IO, .resetvalue = reg_, \
      .readfn = ras_read, .writefn = ras_write }

static const ARMCPRegInfo ras_regs[] = {
    { .name = "ERRIDR_EL1", .state = ARM_CP_STATE_AA64,
      .opc0 = 3, .opc1 = 0, .crn = 5, .crm = 3, .opc2 = 0,
      .access = PL1_R, .accessfn = ras_access, .fgt = FGT_ERRIDR_EL1,
      .type = ARM_CP_CONST | ARM_CP_OVERRIDE, .resetvalue = 2 },
    { .name = "ERRSELR_EL1", .state = ARM_CP_STATE_AA64,
      .opc0 = 3, .opc1 = 0, .crn = 5, .crm = 3, .opc2 = 1,
      .access = PL1_RW, .accessfn = ras_access, .fgt = FGT_ERRSELR_EL1,
      .fieldoffset = offsetof(CPUARMState, ras_errselr),
      .writefn = ras_selector_write, .raw_writefn = raw_write,
      .resetfn = ras_reset },
    RAS_REG("ERXFR_EL1", 4, 0, ARM_RAS_FR, PL1_R, FGT_ERXFR_EL1),
    RAS_REG("ERXCTLR_EL1", 4, 1, ARM_RAS_CTLR, PL1_RW, FGT_ERXCTLR_EL1),
    RAS_REG("ERXSTATUS_EL1", 4, 2, ARM_RAS_STATUS, PL1_RW, FGT_ERXSTATUS_EL1),
    RAS_REG("ERXADDR_EL1", 4, 3, ARM_RAS_ADDR, PL1_RW, FGT_ERXADDR_EL1),
    RAS_REG("ERXPFGF_EL1", 4, 4, ARM_RAS_PFGF, PL1_R, FGT_ERXPFGF_EL1),
    RAS_REG("ERXPFGCTL_EL1", 4, 5, ARM_RAS_PFGCTL, PL1_RW, FGT_ERXPFGCTL_EL1),
    RAS_REG("ERXPFGCDN_EL1", 4, 6, ARM_RAS_PFGCDN, PL1_RW, FGT_ERXPFGCDN_EL1),
    RAS_REG("ERXMISC0_EL1", 5, 0, ARM_RAS_MISC0, PL1_RW, FGT_ERXMISCN_EL1),
    RAS_REG("ERXMISC1_EL1", 5, 1, ARM_RAS_MISC1, PL1_RW, FGT_ERXMISCN_EL1),
    RAS_REG("ERXMISC2_EL1", 5, 2, ARM_RAS_MISC2, PL1_RW, FGT_ERXMISCN_EL1),
    RAS_REG("ERXMISC3_EL1", 5, 3, ARM_RAS_MISC3, PL1_RW, FGT_ERXMISCN_EL1),
};

void arm_register_ras_regs(ARMCPU *cpu)
{
    if (cpu->has_ras_records && cpu->ras_dsu) {
        define_arm_cp_regs(cpu, ras_regs);
    }
}
