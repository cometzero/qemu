/*
 * AArch64 Statistical Profiling Extension for the non-secure host.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "cpregs.h"
#include "helper-a64.h"
#include "internals.h"
#include "hw/core/irq.h"
#include "qemu/main-loop.h"
#include "system/address-spaces.h"

#define PMBSR_S BIT(17)
#define PMBSR_FULL (PMBSR_S | 1)
#define PMBSR_FAULT (PMBSR_S | (0x24U << 26))
#define SPE_RECORD_SIZE 64

static uint64_t pmbidr_read(CPUARMState *env, const ARMCPRegInfo *ri)
{
    /* ALIGN = 6. P indicates that a higher exception level owns the buffer. */
    return 6 | (arm_spe_permitted(env, arm_current_el(env)) ? 0 : BIT(4));
}

static CPAccessResult spe_access(CPUARMState *env, const ARMCPRegInfo *ri,
                                 bool isread)
{
    int el = arm_current_el(env);

    if (el == 1 && arm_is_el2_enabled(env) &&
        ((env->cp15.mdcr_el2 & MDCR_TPMS) ||
         (env->cp15.mdcr_el2 & MDCR_E2PB) != MDCR_E2PB)) {
        return CP_ACCESS_TRAP_EL2;
    }
    if (el < 3 && !arm_spe_permitted(env, el)) {
        return CP_ACCESS_TRAP_EL3;
    }
    return CP_ACCESS_OK;
}

static bool spe_host(CPUARMState *env)
{
    return (arm_hcr_el2_eff(env) & (HCR_E2H | HCR_TGE)) ==
           (HCR_E2H | HCR_TGE);
}

static uint64_t pmscr_read(CPUARMState *env, const ARMCPRegInfo *ri)
{
    return spe_host(env) ? env->cp15.pmscr_el2 : env->cp15.pmscr_el1;
}

static void pmscr_write(CPUARMState *env, const ARMCPRegInfo *ri, uint64_t v)
{
    if (spe_host(env)) {
        env->cp15.pmscr_el2 = v;
    } else {
        env->cp15.pmscr_el1 = v;
    }
}

static void spe_status(CPUARMState *env, const ARMCPRegInfo *ri, uint64_t v)
{
    BQL_LOCK_GUARD();
    env->cp15.pmbsr = v;
    qemu_set_irq(env_archcpu(env)->spe_interrupt, !!(v & PMBSR_S));
}

#define SPE_REG(name_, crm_, op2_) \
    .name = #name_ "_EL1", .state = ARM_CP_STATE_AA64, \
    .opc0 = 3, .opc1 = 0, .crn = 9, .crm = crm_, .opc2 = op2_, \
    .fgt = FGT_##name_##_EL1

static const ARMCPRegInfo spe_regs[] = {
    { SPE_REG(PMSCR, 9, 0), .access = PL1_RW, .accessfn = spe_access,
      .fieldoffset = offsetof(CPUARMState, cp15.pmscr_el1),
      .readfn = pmscr_read, .writefn = pmscr_write,
      .raw_readfn = raw_read, .raw_writefn = raw_write },
    { .name = "PMSCR_EL2", .state = ARM_CP_STATE_AA64,
      .opc0 = 3, .opc1 = 4, .crn = 9, .crm = 9, .opc2 = 0,
      .access = PL2_RW, .accessfn = spe_access,
      .fieldoffset = offsetof(CPUARMState, cp15.pmscr_el2) },
    { SPE_REG(PMSICR, 9, 2), .access = PL1_RW, .accessfn = spe_access,
      .fieldoffset = offsetof(CPUARMState, cp15.pmsicr) },
    { SPE_REG(PMSIRR, 9, 3), .access = PL1_RW, .accessfn = spe_access,
      .fieldoffset = offsetof(CPUARMState, cp15.pmsirr) },
    { SPE_REG(PMSFCR, 9, 4), .access = PL1_RW, .accessfn = spe_access,
      .fieldoffset = offsetof(CPUARMState, cp15.pmsfcr) },
    { SPE_REG(PMSEVFR, 9, 5), .access = PL1_RW, .accessfn = spe_access,
      .type = ARM_CP_CONST },
    { SPE_REG(PMSLATFR, 9, 6), .access = PL1_RW, .accessfn = spe_access,
      .type = ARM_CP_CONST },
    /* 12-bit counters, 64-byte records, 4096-instruction interval, FT. */
    { SPE_REG(PMSIDR, 9, 7), .access = PL1_R, .accessfn = spe_access,
      .type = ARM_CP_CONST, .resetvalue = 0x26802 },
    { SPE_REG(PMBLIMITR, 10, 0), .access = PL1_RW, .accessfn = spe_access,
      .fieldoffset = offsetof(CPUARMState, cp15.pmblimitr) },
    { SPE_REG(PMBPTR, 10, 1), .access = PL1_RW, .accessfn = spe_access,
      .fieldoffset = offsetof(CPUARMState, cp15.pmbptr) },
    { SPE_REG(PMBSR, 10, 3), .access = PL1_RW, .accessfn = spe_access,
      .type = ARM_CP_IO, .writefn = spe_status,
      .fieldoffset = offsetof(CPUARMState, cp15.pmbsr) },
    { SPE_REG(PMBIDR, 10, 7), .access = PL1_R,
      .type = ARM_CP_NO_RAW, .readfn = pmbidr_read },
};

void arm_spe_init(ARMCPU *cpu)
{
    cpu->has_spe = true;
    define_arm_cp_regs(cpu, spe_regs);
}

static void spe_write(CPUARMState *env, uint8_t *record, bool host)
{
    uint64_t ptr = env->cp15.pmbptr;
    uint64_t limit = env->cp15.pmblimitr & ~0xfffULL;
    ARMMMUIdx idx = host ? ARMMMUIdx_E20_2 : ARMMMUIdx_E10_1;
    GetPhysAddrResult res = {};
    ARMMMUFaultInfo fi = {};

    if (ptr >= limit) {
        spe_status(env, NULL, PMBSR_FULL);
        return;
    }
    /* A record aligned as specified by PMBIDR cannot cross a page. */
    if (!QEMU_IS_ALIGNED(ptr, SPE_RECORD_SIZE) ||
        !get_phys_addr(env, ptr, MMU_DATA_STORE, 0, idx, &res, &fi) ||
        address_space_write(arm_addressspace(env_cpu(env), res.f.attrs),
                            res.f.phys_addr, res.f.attrs, record,
                            SPE_RECORD_SIZE) != MEMTX_OK) {
        spe_status(env, NULL, PMBSR_FAULT);
        return;
    }
    env->cp15.pmbptr += SPE_RECORD_SIZE;
    if (env->cp15.pmbptr == limit) {
        spe_status(env, NULL, PMBSR_FULL);
    }
}

void HELPER(spe_sample)(CPUARMState *env, uint64_t pc, uint64_t addr,
                        uint32_t op)
{
    uint64_t filter = env->cp15.pmsfcr;
    uint64_t cr, ts, tag;
    uint32_t reload;
    bool host;
    uint8_t record[SPE_RECORD_SIZE] = {};
    uint8_t *p = record;

    if (env->cp15.pmbsr & PMBSR_S) {
        return;
    }
    if (env->cp15.pmsicr > 1) {
        env->cp15.pmsicr--;
        return;
    }

    ts = gt_get_countervalue(env);
    reload = env->cp15.pmsirr & 0xffffff00;
    if (env->cp15.pmsirr & 1) {
        /* Deterministic interval jitter from the virtual clock and PC. */
        reload |= (ts ^ (pc >> 2)) & 0xff;
    }
    env->cp15.pmsicr = reload;
    if ((filter & BIT(1)) && !(op & (filter >> 16) & 7)) {
        return;
    }

    host = spe_host(env);
    cr = pmscr_read(env, NULL);
    tag = BIT_ULL(63) | ((uint64_t)arm_current_el(env) << 61);
    *p++ = 0xb0; /* Instruction address, NS and EL. */
    stq_le_p(p, deposit64(tag, 0, 56, pc));
    p += 8;
    if (op & SPE_BRANCH) {
        *p++ = 0x4a;
        *p++ = ((op & SPE_COND) ? 1 : 0) | ((op & SPE_INDIRECT) ? 2 : 0);
        *p++ = 0xb1;
        stq_le_p(p, deposit64(tag, 0, 56, addr));
        p += 8;
    } else if (op & (SPE_LOAD | SPE_STORE)) {
        *p++ = 0x49;
        *p++ = ((op & SPE_STORE) ? 1 : 0) | ((op & SPE_SIMD) ? 4 : 0);
        *p++ = 0xb2;
        stq_le_p(p, addr);
        p += 8;
    } else {
        *p++ = 0x48;
        *p++ = 0;
    }
    *p++ = 0x42; /* Events: retired, and not-taken where applicable. */
    *p++ = BIT(1) | ((op & SPE_NOT_TAKEN) ? BIT(6) : 0);
    if (cr & BIT(3)) {
        *p++ = host ? 0x65 : 0x64;
        stl_le_p(p, env->cp15.contextidr_el[host ? 2 : 1]);
        p += 4;
    }
    if (cr & BIT(5)) {
        *p++ = 0x71;
        stq_le_p(p, ts - (host || (cr & BIT(6)) ? 0 : env->cp15.cntvoff_el2));
    } else {
        *p = 0x01;
    }
    spe_write(env, record, host);
}
