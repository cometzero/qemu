/*
 * Zena CSS AP utility-bus controls for reference ROM boot.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/arm/zena-css-ap-cub.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/misc/arm-dsu120ae.h"
#include "qemu/module.h"
#include "qemu/bitops.h"
#include "qemu/timer.h"
#include "system/memory.h"
#include "system/reset.h"
#include "system/cpus.h"
#include "target/arm/cpu.h"
#include "target/arm/internals.h"
#include "trace.h"

#define TYPE_ZENA_AP_CUB "zena-ap-cub"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaAPCUB, ZENA_AP_CUB)
#define CLUSTERS 4
#define CORES 4
#define PPU_COUNT (CORES + 1)
#define CUB_BASE 0x140000000ULL
#define CUB_STRIDE 0x4000000
#define PPU_CLUSTER 0x1030000
#define PPU_CORE 0x1080000
#define PPU_CORE_STRIDE 0x100000
#define AE_BASE 0x1050000
#define CSR_BASE 0x2000000

#define POLICY_MASK 0x010f110f
#define DYNAMIC BIT(8)
#define LOCK_OFF BIT(12)
#define OP_DYNAMIC BIT(24)
#define ON 8
#define FULL_RET 5

typedef struct CUBCluster CUBCluster;

typedef struct CUBPPU {
    MemoryRegion mr;
    CUBCluster *cluster;
    ARMCPU *cpu;
    unsigned index; /* 0 is cluster; 1..4 are cores. */
    uint32_t policy, status, imr, isr, iesr;
    unsigned generation;
    bool powerdown_ready;
    bool retention_ready;
    QEMUTimer *retention_timer;
    int64_t retention_start_ns;
    bool powerup_pending;
    uint8_t cluster_pwrdn;
    bool devactive;
    bool wake_request;
    IRQState wake_in;
    qemu_irq irq;
} CUBPPU;

struct CUBCluster {
    MemoryRegion ae, csr, reserved;
    ZenaAPCUB *owner;
    unsigned index;
    bool key;
    CUBPPU ppu[PPU_COUNT];
    uint32_t broadcast, window[8];
    uint64_t rvbar[CORES];
    bool updating;
};

struct ZenaAPCUB {
    Object parent_obj;
    CUBCluster cluster[CLUSTERS];
    unsigned ncpu;
    DeviceState *gic;
};

static bool cub_retention_policy(uint32_t policy)
{
    return (policy & DYNAMIC) &&
           ((policy & 0xf) == 0 || (policy & 0xf) == FULL_RET);
}

static bool cub_core_demand(CUBPPU *p)
{
    return p->cpu && !(p->status & LOCK_OFF) &&
           ((p->policy & 0xf) == ON ||
            ((p->policy & DYNAMIC) && p->wake_request));
}

static bool cub_cluster_busy(CUBCluster *c)
{
    for (unsigned i = 1; i < PPU_COUNT; i++) {
        CUBPPU *core = &c->ppu[i];

        /* PWSR changes before queued CPU work completes. */
        if (core->cpu && ((core->status & 0xf) == ON ||
                          core->cpu->power_state != PSCI_OFF)) {
            return true;
        }
    }
    return false;
}

static bool cub_active(CUBPPU *p)
{
    CUBCluster *c = p->cluster;

    if (p->index) {
        bool ready = (p->powerdown_ready || p->retention_ready) && p->cpu &&
                     qatomic_read(&CPU(p->cpu)->halted) &&
                     (qatomic_read(&p->cpu->env.halt_reason) == HALT_WFI ||
                      qatomic_read(&p->cpu->env.halt_reason) == HALT_WFE);

        /* WakeRequest cannot cancel an in-progress core powerdown. */
        return (p->status & 0xf) == ON ? !ready : p->wake_request;
    }
    if (cub_cluster_busy(c)) {
        return true;
    }
    for (unsigned i = 1; i < PPU_COUNT; i++) {
        if (cub_core_demand(&c->ppu[i]) || c->ppu[i].cluster_pwrdn) {
            return true;
        }
    }
    return false;
}

static void cub_update_activity(CUBPPU *p)
{
    bool active = cub_active(p);

    if (active != p->devactive &&
        (p->iesr & (active ? BIT(16) : BIT(17)))) {
        p->isr |= BIT(16);
    }
    p->devactive = active;
    qemu_set_irq(p->irq, p->isr != 0);
}

typedef struct CUBCPUWork {
    CUBPPU *ppu;
    unsigned generation;
    uint64_t vector;
} CUBCPUWork;

static MemTxResult cub_policy(CUBPPU *p, uint32_t value, bool programming);
static void cub_update_cluster(CUBCluster *c);
static void cub_schedule_retention(CUBPPU *p);

static void cub_cpu_power(CPUState *cs, run_on_cpu_data data)
{
    g_autofree CUBCPUWork *work = data.host_ptr;
    ARMCPU *cpu = ARM_CPU(cs);
    uint64_t vector = work->vector;

    trace_zena_ap_ppu_cpu(work->ppu->cluster->index, work->ppu->index,
                         vector, work->generation, work->ppu->generation,
                         work->ppu->policy, work->ppu->status, cpu->power_state);
    if (work->generation != work->ppu->generation) {
        return; /* A reset or later policy superseded this queued request. */
    }

    cpu_reset(cs);
    if (vector != UINT64_MAX) {
        cpu->env.cp15.rvbar = vector;
        cpu_set_pc(cs, vector);
        arm_set_cpu_power_state(cpu, PSCI_ON);
        cs->halted = false;
        work->ppu->powerup_pending = false;
        work->ppu->cluster_pwrdn = 0;
    } else {
        arm_set_cpu_power_state(cpu, PSCI_OFF);
        cs->halted = true;
        if (work->ppu->policy & DYNAMIC) {
            cub_policy(work->ppu, work->ppu->policy, false);
        }
    }
    cub_update_cluster(work->ppu->cluster);
}

static MemTxResult cub_policy(CUBPPU *p, uint32_t value, bool programming)
{
    CUBCluster *c = p->cluster;
    unsigned old = p->status & 0xf;
    unsigned mode = value & 0xf;
    unsigned opmode = (value >> 16) & 0xf;
    uint32_t events = 0;
    bool active = cub_active(p);
    bool lock_enabled = (value & (DYNAMIC | LOCK_OFF)) ==
                        (DYNAMIC | LOCK_OFF);
    bool locked = lock_enabled && (p->status & LOCK_OFF);

    trace_zena_ap_ppu_policy(c->index, p->index, value, p->status,
                            programming, p->wake_request, p->powerdown_ready,
                            p->cpu ? p->cpu->power_state : -1);
    if ((value & ~POLICY_MASK) ||
        (mode != 0 && mode != ON &&
         !(mode == FULL_RET && p->index && (value & DYNAMIC))) ||
        (p->index ? opmode != 0 || (value & OP_DYNAMIC) : opmode > 7)) {
        return MEMTX_ERROR;
    }
    /* OFF is a minimum: retained idle requests FULL_RET, not destructive OFF. */
    if (p->index && (value & DYNAMIC) && mode == 0 &&
        (p->retention_ready || old == FULL_RET)) {
        mode = p->retention_ready ? FULL_RET : ON;
    }
    /* Retention is entered from a live WFI, never by powering up an OFF CPU. */
    if (mode == FULL_RET && (!p->cpu || p->cpu->power_state == PSCI_OFF ||
                            p->powerup_pending)) {
        return MEMTX_ERROR;
    }
    if (old == FULL_RET && mode == 0) {
        return MEMTX_ERROR; /* FULL_RET must return through ON before OFF. */
    }
    if (mode == FULL_RET && !p->retention_ready) {
        active = true;
    }
    if (p->retention_timer && !cub_retention_policy(value)) {
        timer_del(p->retention_timer);
        p->retention_ready = false;
    }
    /*
     * A720AE acknowledges powerdown only after CORE_PWRDN_EN and WFI.
     * Keep a static OFF request pending until then: the CPU must still
     * finish its PSCI bookkeeping after the SCP acknowledges the request.
     */
    if (active && ((value & DYNAMIC) ||
                   (p->index && mode == 0 && old == ON &&
                    !p->powerup_pending))) {
        mode = ON;
    }
    if (locked) {
        mode = old;
    }
    if (mode == ON && c->index * CORES >= c->owner->ncpu) {
        return MEMTX_ERROR;
    }
    if (!p->index && mode == 0 && cub_cluster_busy(c)) {
        /* Never remove cluster power from an active core. */
        return MEMTX_ERROR;
    }
    if (p->index && mode == ON && (c->ppu[0].status & 0xf) != ON) {
        /* DSU-120AE TRM: a core request may precede its parent request. */
        p->policy = value;
        p->status = old | (value & (DYNAMIC | OP_DYNAMIC | 0xf0000));
        cub_update_activity(p);
        cub_update_cluster(c);
        return MEMTX_OK;
    }
    p->policy = value;
    p->status = mode | (value & (DYNAMIC | OP_DYNAMIC | 0xf0000));
    if (lock_enabled && !mode && (locked || old != mode || programming)) {
        p->status |= LOCK_OFF;
    }
    if (old != mode) {
        if (!(value & DYNAMIC)) {
            events |= 3 & ~p->imr;
        } else if (mode == (value & 0xf) && !(p->imr & BIT(5))) {
            events |= BIT(5);
        }
        if (p->index && (old == FULL_RET || mode == FULL_RET)) {
            trace_zena_ap_ppu_retention(c->index, p->index, mode,
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - p->retention_start_ns);
            /* WFI retains CPU/register/RAM state; IRQ wake resumes after WFI. */
            if (mode == ON) {
                p->retention_ready = false;
            }
        } else if (p->index) {
            CUBCPUWork *work = g_new(CUBCPUWork, 1);

            /* A later static OFF can cancel ON before its CPU work runs. */
            p->powerup_pending = mode == ON;
            if (mode == ON) {
                p->powerdown_ready = false;
            }

            *work = (CUBCPUWork) {
                .ppu = p,
                .generation = ++p->generation,
                .vector = mode == ON ? c->rvbar[p->index - 1] : UINT64_MAX,
            };
            async_run_on_cpu(CPU(p->cpu), cub_cpu_power,
                             RUN_ON_CPU_HOST_PTR(work));
        }
    }
    if (programming && p->retention_timer) {
        cub_schedule_retention(p);
    }
    p->isr |= events;
    cub_update_activity(p);
    cub_update_cluster(c);
    return MEMTX_OK;
}

static void cub_update_cluster(CUBCluster *c)
{
    CUBPPU *parent = &c->ppu[0];

    if (c->updating) {
        return;
    }
    c->updating = true;
    /*
     * DSU-120AE TRM, interrupt-controller-driven ON/OFF sequence: the
     * parent follows eligible core requests and the last completed OFF.
     * PWRDN/MEMRET advice retains ON; physical retention is not modeled.
     */
    if (parent->policy & DYNAMIC) {
        cub_policy(parent, parent->policy, false);
    } else {
        cub_update_activity(parent);
    }
    if ((parent->status & 0xf) == ON) {
        for (unsigned i = 1; i < PPU_COUNT; i++) {
            CUBPPU *core = &c->ppu[i];

            if (cub_core_demand(core) &&
                ((core->status & 0xf) == ON ||
                 core->cpu->power_state == PSCI_OFF)) {
                cub_policy(core, core->policy, false);
            }
        }
    }
    c->updating = false;
}

static void cub_retention_expired(void *opaque)
{
    CUBPPU *p = opaque;

    if (cub_retention_policy(p->policy) &&
        (p->status & 0xf) == ON && !p->wake_request &&
        qatomic_read(&CPU(p->cpu)->halted) &&
        (qatomic_read(&p->cpu->env.halt_reason) == HALT_WFI ||
                      qatomic_read(&p->cpu->env.halt_reason) == HALT_WFE) &&
        !(p->cpu->env.a720ae_cpupwrctlr & 1)) {
        p->retention_ready = true;
        cub_policy(p, p->policy, false);
    }
}

static void cub_cpu_wake(void *opaque, int irq, int level)
{
    CUBPPU *p = opaque;

    if (p->wake_request == !!level) {
        return;
    }
    p->wake_request = level;
    if (level) {
        timer_del(p->retention_timer);
    }
    trace_zena_ap_ppu_wake(p->cluster->index, p->index, level);
    cub_update_activity(p);
    if ((p->policy & DYNAMIC) &&
        ((p->status & 0xf) == ON || (p->status & 0xf) == FULL_RET ||
         p->cpu->power_state == PSCI_OFF)) {
        cub_policy(p, p->policy, false);
    }
}

static void cub_schedule_retention(CUBPPU *p)
{
    ARMCPU *cpu = p->cpu;
    ARMHaltReason reason = qatomic_read(&cpu->env.halt_reason);
    static const unsigned ticks[] = {0, 128, 512, 2048, 4096,
                                     8192, 16384, 32768};
    unsigned control = (cpu->env.a720ae_cpupwrctlr >>
                        (reason == HALT_WFE ? 7 : 4)) & 7;

    if (cub_retention_policy(p->policy) &&
        (p->status & 0xf) == ON && qatomic_read(&CPU(cpu)->halted) &&
        (reason == HALT_WFI || reason == HALT_WFE) &&
        !(cpu->env.a720ae_cpupwrctlr & 1) && !p->wake_request && control) {
        timer_mod(p->retention_timer, MAX(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                  p->retention_start_ns +
                  (uint64_t)ticks[control] * gt_cntfrq_period_ns(cpu)));
    }
}

static void cub_cpu_idle(ARMCPU *cpu, void *opaque, bool entering)
{
    CUBPPU *p = opaque;

    timer_del(p->retention_timer);
    p->retention_ready = false;
    if (!entering) {
        if ((p->status & 0xf) == FULL_RET) {
            cub_policy(p, p->policy, false);
        }
    } else {
        p->retention_start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        cub_schedule_retention(p);
    }
}

static void cub_cpu_wfi(ARMCPU *cpu, void *opaque)
{
    CUBPPU *p = opaque;

    if ((p->status & 0xf) == ON) {
        trace_zena_ap_ppu_wfi(p->cluster->index, p->index,
                             cpu->env.a720ae_cpupwrctlr);
        p->powerdown_ready = cpu->env.a720ae_cpupwrctlr & 1;
        if (p->powerdown_ready) {
            ARMDSU120AEState *dsu = ARM_DSU120AE(cpu->ras_dsu);
            unsigned core = CPU(cpu)->cpu_index % dsu->num_cores;

            /* CPU reset clears this per-thread register; retain its advice. */
            p->cluster_pwrdn = dsu->pwrdn[core] & 3;
        }
        cub_policy(p, p->policy, false);

    }
}

static MemTxResult cub_ppu_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    CUBPPU *p = opaque;

    *value = 0;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0:
        *value = p->policy;
        break;
    case 8:
        *value = p->status;
        break;
    case 0x10:
        *value = (cub_active(p) ? BIT(ON) : 0) |
                 (p->retention_ready ? BIT(FULL_RET) : 0);
        break;
    case 0x1c:
        break; /* Write-only UNLK. */
    case 0x30:
        *value = p->imr;
        break;
    case 0x38:
        *value = p->isr;
        break;
    case 0x40:
        *value = p->iesr;
        break;
    case 0xfb0:
        /* Core dynamic FULL_RET; clusters expose eight operating modes. */
        *value = BIT(28) | BIT(20) | BIT(16) | BIT(8) |
                 (p->index ? BIT(26) : 7 << 4);
        break;
    case 0xfcc:
        *value = 0x11;
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult cub_ppu_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    CUBPPU *p = opaque;

    if ((!attrs.unspecified && !attrs.secure) || !p->cluster->key) {
        return MEMTX_ERROR;
    }
    p->cluster->key = false;
    switch (addr) {
    case 0:
        return cub_policy(p, value, true);
    case 0x1c:
        if (value != 1) {
            return MEMTX_ERROR;
        }
        p->status &= ~LOCK_OFF;
        cub_policy(p, p->policy, false);
        break;
    case 0x30:
        p->imr = value & 0x3f;
        break;
    case 0x38:
        p->isr &= ~(value & 0x7ff3f);
        break;
    case 0x40:
        if (value & ~0x30000U) {
            return MEMTX_ERROR;
        }
        p->iesr = value;
        break;
    default:
        return MEMTX_ERROR;
    }
    qemu_set_irq(p->irq, p->isr != 0);
    return MEMTX_OK;
}

static const MemoryRegionOps cub_ppu_ops = {
    .read_with_attrs = cub_ppu_read,
    .write_with_attrs = cub_ppu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static MemTxResult cub_ae_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    CUBCluster *c = opaque;
    uint64_t v = 0;

    *value = 0;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    switch (addr & ~7ULL) {
    case 0:
        v = 5;
        break; /* Mixed configuration, modeled in Split mode. */
    case 8:
        break;
    case 0x10:
        v = (c->ppu[0].status & 0xf) == ON ? 4 : 0;
        break;
    case 0x20:
        v = 0x7575;
        break;
    case 0x30:
        break;
    case 0x40:
        for (unsigned i = 0; i < CORES; i++) {
            if ((c->ppu[i + 1].status & 0xf) == ON) {
                v |= 4ULL << (4 * i);
            }
        }
        break;
    case 0x60:
        break;
    default:
        return MEMTX_ERROR;
    }
    *value = v >> ((addr & 4) * 8);
    return MEMTX_OK;
}

static MemTxResult cub_ae_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size, MemTxAttrs attrs)
{
    CUBCluster *c = opaque;

    if ((!attrs.unspecified && !attrs.secure) || addr != 0x60) {
        return MEMTX_ERROR;
    }
    c->key = (value & 0xff) == 0xba;
    return MEMTX_OK;
}

static const MemoryRegionOps cub_ae_ops = {
    .read_with_attrs = cub_ae_read,
    .write_with_attrs = cub_ae_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 8,
};

static MemTxResult cub_csr_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    CUBCluster *c = opaque;

    *value = 0;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr == 0) {
        return MEMTX_OK; /* Little-endian reset state. */
    }
    if (addr == 4) {
        *value = c->broadcast;
    } else if (addr >= 0x34 && addr <= 0x50) {
        *value = c->window[(addr - 0x34) / 4];
    } else if (addr >= 0x100 && addr < 0x120) {
        *value = c->rvbar[(addr - 0x100) / 8] >> ((addr & 4) * 8);
    } else {
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult cub_csr_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    CUBCluster *c = opaque;

    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr == 0) {
        return value == 0 ? MEMTX_OK : MEMTX_ERROR;
    }
    if (addr == 4) {
        /* shortcut: programming state; no TCG MTE/cache timing behavior. */
        c->broadcast = value & 0xf;
    } else if (addr >= 0x34 && addr <= 0x50) {
        /* shortcut: stored windows; add CHI filtering with a port model. */
        c->window[(addr - 0x34) / 4] = value & 0xffffffff;
    } else if (addr >= 0x100 && addr < 0x120) {
        unsigned core = (addr - 0x100) / 8;

        if ((c->ppu[core + 1].status & 0xf) != 0) {
            return MEMTX_ERROR; /* Reprogram only while the core is in reset. */
        }
        c->rvbar[core] = deposit64(c->rvbar[core], (addr & 4) * 8, 32, value);
        c->rvbar[core] &= 0xfffffffffffcULL;
    } else {
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps cub_csr_ops = {
    .read_with_attrs = cub_csr_read,
    .write_with_attrs = cub_csr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static MemTxResult cub_reserved_read(void *opaque, hwaddr addr,
                                     uint64_t *value, unsigned size,
                                     MemTxAttrs attrs)
{
    *value = 0;
    return MEMTX_OK;
}

static MemTxResult cub_reserved_write(void *opaque, hwaddr addr,
                                      uint64_t value, unsigned size,
                                      MemTxAttrs attrs)
{
    return MEMTX_ERROR;
}

static const MemoryRegionOps cub_reserved_ops = {
    .read_with_attrs = cub_reserved_read,
    .write_with_attrs = cub_reserved_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 8,
};

static void cub_reset(void *opaque)
{
    ZenaAPCUB *s = opaque;

    for (unsigned i = 0; i < CLUSTERS; i++) {
        CUBCluster *c = &s->cluster[i];

        c->key = false;
        c->updating = false;
        c->broadcast = 0;
        memset(c->window, 0, sizeof(c->window));
        memset(c->rvbar, 0, sizeof(c->rvbar));
        for (unsigned j = 0; j < PPU_COUNT; j++) {
            CUBPPU *p = &c->ppu[j];

            if (p->retention_timer) {
                timer_del(p->retention_timer);
            }
            p->retention_ready = false;
            p->generation++;
            p->powerdown_ready = false;
            p->powerup_pending = false;
            p->cluster_pwrdn = 0;
            p->devactive = false;
            p->wake_request = false;
            p->policy = j ? 0 : 7 << 16;
            p->status = p->isr = p->iesr = 0;
            p->imr = 0x3a;
            qemu_set_irq(p->irq, 0);
        }
    }
}

static void cub_map(ZenaAPCUB *s, MemoryRegion *root, ZenaFabric *fabric,
                    MemoryRegion *mr, const MemoryRegionOps *ops, void *opaque,
                    const char *name, hwaddr base)
{
    memory_region_init_io(mr, OBJECT(s), ops, opaque, name, 0x10000);
    memory_region_add_subregion(root, base, mr);
    zena_fabric_export(fabric, name, base, root, base, 0x10000,
                      ZENA_FABRIC_SECURE);
}

void zena_ap_cub_create(Object *parent, MemoryRegion *root, ZenaFabric *fabric,
                       unsigned ncpu, ZenaSIDomain *si, DeviceState *gic)
{
    ZenaAPCUB *s = ZENA_AP_CUB(object_new(TYPE_ZENA_AP_CUB));

    assert(ncpu == 4 || ncpu == 16);
    s->ncpu = ncpu;
    s->gic = gic;
    object_ref(OBJECT(gic));
    object_property_add_child(parent, "ap-cub", OBJECT(s));
    object_unref(OBJECT(s));
    for (unsigned i = 0; i < CLUSTERS; i++) {
        CUBCluster *c = &s->cluster[i];
        hwaddr base = CUB_BASE + i * CUB_STRIDE;
        g_autofree char *ae_name = g_strdup_printf("ap-cl%u-ae", i);
        g_autofree char *csr_name = g_strdup_printf("ap-cl%u-csr", i);
        g_autofree char *reserved_name = g_strdup_printf("ap-cl%u-reserved", i);

        c->owner = s;
        c->index = i;
        if (i * CORES < ncpu) {
            ARMCPU *cpu = ARM_CPU(qemu_get_cpu(i * CORES));
            SysBusDevice *dsu = SYS_BUS_DEVICE(cpu->ras_dsu);
            static const hwaddr offsets[] = { 0x1020000, 0x1000000 };

            for (unsigned frame = 0; frame < ARRAY_SIZE(offsets); frame++) {
                MemoryRegion *mr = sysbus_mmio_get_region(dsu, frame);
                g_autofree char *name = g_strdup_printf("ap-cl%u-dsu-%u",
                                                        i, frame);
                hwaddr address = base + offsets[frame];

                memory_region_add_subregion(root, address, mr);
                zena_fabric_export(fabric, name, address, root, address,
                                   memory_region_size(mr), ZENA_FABRIC_SECURE |
                                   ZENA_FABRIC_NONSECURE);
            }
            qdev_connect_gpio_out_named(DEVICE(dsu), "ras-fhi", 0,
                                        zena_si_get_irq(si, 332 + i * 4));
            qdev_connect_gpio_out_named(DEVICE(dsu), "ras-eri", 0,
                                        zena_si_get_irq(si, 333 + i * 4));
        }
        /* Guide table 9-6 reserved range; FVP reads zero after power-up. */
        memory_region_init_io(&c->reserved, OBJECT(s), &cub_reserved_ops, c,
                              reserved_name, 0xc00000);
        memory_region_add_subregion(root, base + 0x1400000, &c->reserved);
        zena_fabric_export(fabric, reserved_name, base + 0x1400000, root,
                           base + 0x1400000, 0xc00000,
                           ZENA_FABRIC_SECURE | ZENA_FABRIC_NONSECURE);
        cub_map(s, root, fabric, &c->ae, &cub_ae_ops, c, ae_name,
                base + AE_BASE);
        cub_map(s, root, fabric, &c->csr, &cub_csr_ops, c, csr_name,
                base + CSR_BASE);
        for (unsigned j = 0; j < PPU_COUNT; j++) {
            CUBPPU *p = &c->ppu[j];
            hwaddr offset = j ? PPU_CORE + (j - 1) * PPU_CORE_STRIDE :
                               PPU_CLUSTER;
            g_autofree char *name = g_strdup_printf("ap-cl%u-ppu%u", i, j);

            p->cluster = c;
            p->index = j;
            if (j && i * CORES + j - 1 < ncpu) {
                ARMCPU *cpu = ARM_CPU(qemu_get_cpu(i * CORES + j - 1));
                g_autofree char *wake_name =
                    g_strdup_printf("wake-request[%u]", i * CORES + j - 1);

                p->cpu = cpu;
                p->retention_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                                  cub_retention_expired, p);
                object_ref(OBJECT(cpu));
                arm_cpu_set_wfi_callback(cpu, cub_cpu_wfi, p);
                assert(!cpu->idle_callback);
                cpu->idle_opaque = p;
                qatomic_set(&cpu->idle_callback, cub_cpu_idle);

                qemu_init_irq_child(OBJECT(s), wake_name, &p->wake_in,
                                    cub_cpu_wake, p, 0);
                qdev_connect_gpio_out_named(gic, wake_name, 0, &p->wake_in);
            }
            p->irq = zena_si_get_irq(si, 260 + i * PPU_COUNT + j);
            cub_map(s, root, fabric, &p->mr, &cub_ppu_ops, p, name,
                    base + offset);
        }
    }
    qemu_register_reset(cub_reset, s);
}

static void cub_finalize(Object *obj)
{
    ZenaAPCUB *s = ZENA_AP_CUB(obj);

    for (unsigned i = 0; i < CLUSTERS; i++) {
        for (unsigned j = 1; j < PPU_COUNT; j++) {
            ARMCPU *cpu = s->cluster[i].ppu[j].cpu;

            if (cpu) {
                g_autofree char *wake_name =
                    g_strdup_printf("wake-request[%u]", i * CORES + j - 1);

                qdev_connect_gpio_out_named(s->gic, wake_name, 0, NULL);
                arm_cpu_set_wfi_callback(cpu, NULL, NULL);
                qatomic_set(&cpu->idle_callback, NULL);
                cpu->idle_opaque = NULL;
                timer_free(s->cluster[i].ppu[j].retention_timer);
                object_unref(OBJECT(cpu));
            }
        }
    }
    object_unref(OBJECT(s->gic));
    qemu_unregister_reset(cub_reset, obj);
}

static const TypeInfo cub_type = {
    .name = TYPE_ZENA_AP_CUB,
    .parent = TYPE_OBJECT,
    .instance_size = sizeof(ZenaAPCUB),
    .instance_finalize = cub_finalize,
};

static void cub_register_types(void)
{
    type_register_static(&cub_type);
}

type_init(cub_register_types)
