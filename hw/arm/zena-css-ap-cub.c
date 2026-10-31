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
#include "system/memory.h"
#include "system/reset.h"
#include "system/cpus.h"
#include "target/arm/cpu.h"
#include "target/arm/internals.h"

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

typedef struct CUBCluster CUBCluster;

typedef struct CUBPPU {
    MemoryRegion mr;
    CUBCluster *cluster;
    ARMCPU *cpu;
    unsigned index; /* 0 is cluster; 1..4 are cores. */
    uint32_t policy, status, imr, isr, iesr;
    unsigned generation;
    bool powerdown_ready;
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
};

struct ZenaAPCUB {
    Object parent_obj;
    CUBCluster cluster[CLUSTERS];
    unsigned ncpu;
};

static bool cub_active(CUBPPU *p)
{
    CUBCluster *c = p->cluster;

    if (p->index) {
        bool ready = p->powerdown_ready && p->cpu &&
                     qatomic_read(&CPU(p->cpu)->halted) &&
                     qatomic_read(&p->cpu->env.halt_reason) == HALT_WFI;

        return (p->status & 0xf) == ON && !ready;
    }
    for (unsigned i = 1; i < PPU_COUNT; i++) {
        if ((c->ppu[i].status & 0xf) == ON) {
            return true;
        }
    }
    return false;
}

typedef struct CUBCPUWork {
    CUBPPU *ppu;
    unsigned generation;
    uint64_t vector;
} CUBCPUWork;

static void cub_cpu_power(CPUState *cs, run_on_cpu_data data)
{
    g_autofree CUBCPUWork *work = data.host_ptr;
    ARMCPU *cpu = ARM_CPU(cs);
    uint64_t vector = work->vector;

    if (work->generation != work->ppu->generation) {
        return; /* A reset or later policy superseded this queued request. */
    }

    cpu_reset(cs);
    if (vector != UINT64_MAX) {
        cpu->env.cp15.rvbar = vector;
        cpu_set_pc(cs, vector);
        arm_set_cpu_power_state(cpu, PSCI_ON);
        cs->halted = false;
    } else {
        arm_set_cpu_power_state(cpu, PSCI_OFF);
        cs->halted = true;
    }
}

static MemTxResult cub_policy(CUBPPU *p, uint32_t value)
{
    CUBCluster *c = p->cluster;
    unsigned old = p->status & 0xf;
    unsigned mode = value & 0xf;
    unsigned opmode = (value >> 16) & 0xf;
    uint32_t events = 0;
    bool active = cub_active(p);

    if ((value & ~POLICY_MASK) || (mode != 0 && mode != ON) ||
        (p->index ? opmode != 0 || (value & OP_DYNAMIC) : opmode > 7)) {
        return MEMTX_ERROR;
    }
    /*
     * A720AE acknowledges powerdown only after CORE_PWRDN_EN and WFI.
     * Keep a static OFF request pending until then: the CPU must still
     * finish its PSCI bookkeeping after the SCP acknowledges the request.
     */
    if (active && ((value & DYNAMIC) || (p->index && mode == 0))) {
        mode = ON;
    }
    if (mode == ON && (c->index * CORES >= c->owner->ncpu ||
        (p->index && (c->ppu[0].status & 0xf) != ON))) {
        return MEMTX_ERROR;
    }
    if (!p->index && mode == 0 && active) {
        /* Never remove cluster power from an active core. */
        return MEMTX_ERROR;
    }
    p->policy = value;
    p->status = mode | (value & (DYNAMIC | OP_DYNAMIC | 0xf0000));
    if ((value & (DYNAMIC | LOCK_OFF)) == (DYNAMIC | LOCK_OFF) && !mode) {
        p->status |= LOCK_OFF;
    }
    if (old != mode) {
        if (!(value & DYNAMIC)) {
            events |= 3 & ~p->imr;
        } else if (mode == (value & 0xf) && !(p->imr & BIT(5))) {
            events |= BIT(5);
        }
        if ((old == ON && (p->iesr & BIT(17))) ||
            (mode == ON && (p->iesr & BIT(16)))) {
            events |= BIT(16);
        }
        if (p->index) {
            CUBCPUWork *work = g_new(CUBCPUWork, 1);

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
    p->isr |= events;
    qemu_set_irq(p->irq, p->isr != 0);
    return MEMTX_OK;
}

static void cub_cpu_wfi(ARMCPU *cpu, void *opaque)
{
    CUBPPU *p = opaque;

    if ((p->status & 0xf) == ON) {
        p->powerdown_ready = cpu->env.a720ae_cpupwrctlr & 1;
        cub_policy(p, p->policy);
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
        *value = cub_active(p) ? BIT(ON) : 0;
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
        /* Static/dynamic OFF and ON; clusters expose eight operating modes. */
        *value = BIT(28) | BIT(20) | BIT(16) | BIT(8) |
                 (p->index ? 0 : 7 << 4);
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
        return cub_policy(p, value);
    case 0x1c:
        if (value != 1) {
            return MEMTX_ERROR;
        }
        p->status &= ~LOCK_OFF;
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

        if ((c->ppu[core + 1].status & 0xf) == ON) {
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
        c->broadcast = 0;
        memset(c->window, 0, sizeof(c->window));
        memset(c->rvbar, 0, sizeof(c->rvbar));
        for (unsigned j = 0; j < PPU_COUNT; j++) {
            CUBPPU *p = &c->ppu[j];

            p->generation++;
            p->powerdown_ready = false;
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
                       unsigned ncpu, ZenaSIDomain *si)
{
    ZenaAPCUB *s = ZENA_AP_CUB(object_new(TYPE_ZENA_AP_CUB));

    assert(ncpu == 4 || ncpu == 16);
    s->ncpu = ncpu;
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

                p->cpu = cpu;
                object_ref(OBJECT(cpu));
                arm_cpu_set_wfi_callback(cpu, cub_cpu_wfi, p);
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
                arm_cpu_set_wfi_callback(cpu, NULL, NULL);
                object_unref(OBJECT(cpu));
            }
        }
    }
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
