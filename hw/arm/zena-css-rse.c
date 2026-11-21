/*
 * Zena CSS RSE domain, for local ROM and TF-M experiments.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "elf.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/zena-css-rse.h"
#include "hw/char/pl011.h"
#include "hw/block/flash.h"
#include "hw/core/boards.h"
#include "hw/core/resettable.h"
#include "hw/core/irq.h"
#include "hw/core/split-irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/cpu/cluster.h"
#include "hw/dma/arm-dma350.h"
#include "hw/misc/arm-mhuv3.h"
#include "hw/misc/tz-mpc.h"
#include "hw/misc/zena-rse-bootctrl.h"
#include "hw/misc/zena-rse-crypto.h"
#include "hw/misc/zena-rse-atu.h"
#include "hw/misc/tz-ppc.h"
#include "hw/timer/sse-counter.h"
#include "hw/timer/sse-timer.h"
#include "hw/watchdog/sbsa_gwdt.h"
#include "target/arm/internals.h"
#include "hw/watchdog/cmsdk-apb-watchdog.h"
#include "migration/blocker.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/qtest.h"
#include "system/system.h"
#include "system/tcg.h"

#define TYPE_ZENA_RSE MACHINE_TYPE_NAME("zena-css-rse")
OBJECT_DECLARE_SIMPLE_TYPE(ZenaRSEState, ZENA_RSE)

#define TYPE_ZENA_RSE_DOMAIN "zena-css-rse-domain"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaRSEDomain, ZENA_RSE_DOMAIN)

#define TYPE_ZENA_RSE_FILTER "zena-rse-secure-filter"
#define RSE_VM_SIZE (256 * KiB)
#define RSE_TCM_SIZE (32 * KiB)
#define RSE_RAM_SIZE (2 * RSE_VM_SIZE + 2 * RSE_TCM_SIZE)
#define RSE_CLOCK_HZ 100000000
#define RSE_TIMER_MASK 0x27
#define RSE_PPC_IRQ_MASK 0x11

/*
 * A fixed Secure-only gate. It is not an ITGU/DTGU model. An IOMMU keeps
 * permitted RAM accesses executable and blocks *all* Non-secure aliases.
 */
typedef struct RSESecureFilter {
    IOMMUMemoryRegion iommu;
    AddressSpace downstream_as;
    AddressSpace blocked_as;
    MemoryRegion blocked;
    bool privileged;
} RSESecureFilter;

struct ZenaRSEDomain {
    Object parent_obj;
    ResettableState reset_state;
    MemoryRegion *root;
    AddressSpace loader_as;
    CPUClusterState cluster;
    ARMv7MState armv7m;
    TZMPC mpc[2];
    TZPPC ppc[2];
    SSECounter counter;
    MemoryRegion vm[2];
    MemoryRegion tcm[2];
    MemoryRegion rom;
    MemoryRegion aliases[12];
    MemoryRegion sacfg;
    MemoryRegion nsacfg;
    MemoryRegion sysinfo;
    MemoryRegion flash_window;
    RSESecureFilter filters[16];
    unsigned nfilters;
    Clock *clock;
    DeviceState *timers[4];
    DeviceState *watchdog[2];
    uint32_t nmi_sources;
    DeviceState *uart;
    DeviceState *dma;
    ZenaRSEBootCtrl *bootctrl;
    bool initialized;
    bool local_reset_pending;
    bool boot_wait;
    GPtrArray *reset_devices;
    uint32_t secrespcfg;
    uint32_t nsccfg;
    uint32_t spcsecctrl;
    uint32_t ppc_ns;
    uint32_t ppc_sp;
    uint32_t ppc_nsp;
    uint32_t ppc_exp_sp;
    uint32_t ppc_irq_enable;
    uint32_t ppc_irq_status;
    uint32_t mpc_irq_status;
};

struct ZenaRSEState {
    MachineState parent_obj;
    ZenaRSEDomain domain;
    Error *migration_blocker;
    uint32_t init_svtor;
    bool init_svtor_set;
    bool rom_boot;
    char *flash_image;
    char *otp_image;
    char *otp_output;
};

static MemTxResult rse_block_read(void *opaque, hwaddr addr, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    *value = 0;
    return MEMTX_ERROR;
}

static MemTxResult rse_block_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    return MEMTX_ERROR;
}

static const MemoryRegionOps rse_block_ops = {
    .read_with_attrs = rse_block_read,
    .write_with_attrs = rse_block_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
};

static IOMMUTLBEntry rse_filter_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                        IOMMUAccessFlags flags, int index)
{
    RSESecureFilter *f = (RSESecureFilter *)iommu;
    bool allowed = index == 0 || (index == 1 && !f->privileged);

    return (IOMMUTLBEntry) {
        .target_as = allowed ? &f->downstream_as : &f->blocked_as,
        .iova = 0,
        .translated_addr = 0,
        .addr_mask = memory_region_size(MEMORY_REGION(iommu)) - 1,
        .perm = IOMMU_RW,
    };
}

static int rse_filter_index(IOMMUMemoryRegion *iommu, MemTxAttrs attrs)
{
    if (attrs.unspecified) {
        return 0;
    }
    return !attrs.secure ? 2 : attrs.user;
}

static int rse_filter_num_indexes(IOMMUMemoryRegion *iommu)
{
    return 3;
}

static void rse_filter_class_init(ObjectClass *oc, const void *data)
{
    IOMMUMemoryRegionClass *ic = IOMMU_MEMORY_REGION_CLASS(oc);

    ic->translate = rse_filter_translate;
    ic->attrs_to_index = rse_filter_index;
    ic->num_indexes = rse_filter_num_indexes;
}

static MemoryRegion *rse_secure_filter(ZenaRSEDomain *s, MemoryRegion *mr,
                                       bool privileged, const char *name)
{
    RSESecureFilter *f;
    uint64_t size = memory_region_size(mr);

    assert(s->nfilters < ARRAY_SIZE(s->filters));
    f = &s->filters[s->nfilters++];
    memory_region_init_iommu(&f->iommu, sizeof(*f), TYPE_ZENA_RSE_FILTER,
                             OBJECT(s), name, size);
    f->privileged = privileged;
    memory_region_init_io(&f->blocked, OBJECT(s), &rse_block_ops, f,
                          "zena-rse.blocked", size);
    address_space_init(&f->downstream_as, mr, name);
    address_space_init(&f->blocked_as, &f->blocked, "zena-rse.blocked");
    return MEMORY_REGION(&f->iommu);
}

void zena_rse_map_secure_mmio(ZenaRSEDomain *s, MemoryRegion *mr, hwaddr base,
                              const char *name)
{
    memory_region_add_subregion(s->root, base,
                                 rse_secure_filter(s, mr, false, name));
}

static void rse_alias(ZenaRSEDomain *s, unsigned index, MemoryRegion *mr,
                      hwaddr addr, const char *name)
{
    memory_region_init_alias(&s->aliases[index], OBJECT(s), name, mr, 0,
                             memory_region_size(mr));
    memory_region_add_subregion(s->root, addr, &s->aliases[index]);
}

static void rse_update_ppc(ZenaRSEDomain *s)
{
    unsigned i;
    uint32_t ap = (s->ppc_sp & ~s->ppc_ns) | (s->ppc_nsp & s->ppc_ns);

    for (i = 0; i < 7; i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->ppc[0]),
                                           "cfg_nonsec", i),
                     extract32(s->ppc_ns, i, 1));
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->ppc[0]), "cfg_ap", i),
                     extract32(ap, i, 1));
    }
    /* Both fixed NS watchdog frames ignore transaction security. */
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->ppc[0]), "cfg_ap", 7),
                 extract32(s->ppc_nsp, 6, 1));
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->ppc[1]), "cfg_ap", 9),
                 !!s->ppc_exp_sp);
    for (i = 0; i < 2; i++) {
        DeviceState *dev = DEVICE(&s->ppc[i]);
        unsigned bit = i * 4;

        qemu_set_irq(qdev_get_gpio_in_named(dev, "cfg_sec_resp", 0),
                     s->secrespcfg);
        qemu_set_irq(qdev_get_gpio_in_named(dev, "irq_enable", 0),
                     extract32(s->ppc_irq_enable, bit, 1));
    }
}

/* NMI producers must be ORed: clearing one must not hide another source. */
static void rse_nmi(void *opaque, int n, int level)
{
    ZenaRSEDomain *s = opaque;

    s->nmi_sources = deposit32(s->nmi_sources, n, 1, !!level);
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->armv7m), "NMI", 0),
                 !!s->nmi_sources);
}

static void rse_ppc_irq(void *opaque, int n, int level)
{
    ZenaRSEDomain *s = opaque;

    s->ppc_irq_status = deposit32(s->ppc_irq_status, n * 4, 1, !!level);
    qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->armv7m), 10),
                 !!s->ppc_irq_status);
}

static void rse_mpc_irq(void *opaque, int n, int level)
{
    ZenaRSEDomain *s = opaque;

    s->mpc_irq_status = deposit32(s->mpc_irq_status, n, 1, !!level);
    qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->armv7m), 9),
                 !!s->mpc_irq_status);
}

static uint32_t rse_id_read(hwaddr addr, uint8_t part)
{
    static const uint8_t id[] = {
        4, 0, 0, 0, 0, 0xb8, 0x0b, 0, 0x0d, 0xf0, 5, 0xb1,
    };

    return addr == 0xfe0 ? part : id[(addr - 0xfd0) / 4];
}

static MemTxResult rse_sacfg_read(void *opaque, hwaddr addr, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    ZenaRSEDomain *s = opaque;

    if (!attrs.unspecified && (!attrs.secure || attrs.user)) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0x000: /* RAZ/W1S configuration lock. */
        *value = 0;
        break;
    case 0x010:
        *value = s->secrespcfg;
        break;
    case 0x014:
        *value = s->nsccfg;
        break;
    case 0x01c:
        *value = s->mpc_irq_status;
        break;
    case 0x020:
        *value = s->ppc_irq_status;
        break;
    case 0x024:
        *value = 0;
        break;
    case 0x028:
        *value = s->ppc_irq_enable;
        break;
    case 0x070:
        *value = s->ppc_ns;
        break;
    case 0x080: /* LSC control is always Secure. */
        *value = 0;
        break;
    case 0x0b0:
        *value = s->ppc_sp;
        break;
    case 0x0c0:
        *value = s->ppc_exp_sp;
        break;
    case 0x0d0: /* DMA master defaults to Secure. */
        *value = 0;
        break;
    case 0xfd0 ... 0xffc:
        *value = rse_id_read(addr, 0xc0);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "zena-rse SACFG read offset 0x%" HWADDR_PRIx
                      " is not implemented\n", addr);
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult rse_sacfg_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    ZenaRSEDomain *s = opaque;
    unsigned i;

    if (!attrs.unspecified && (!attrs.secure || attrs.user)) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0x000:
        s->spcsecctrl |= value & 1;
        break;
    case 0x010:
        s->secrespcfg = value & 1;
        break;
    case 0x014:
        if (!s->spcsecctrl) {
            s->nsccfg = value & 3;
        }
        break;
    case 0x024:
        for (i = 0; i < 2; i++) {
            qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->ppc[i]),
                                               "irq_clear", 0),
                         extract32(value, i * 4, 1));
        }
        break;
    case 0x028:
        s->ppc_irq_enable = value & RSE_PPC_IRQ_MASK;
        break;
    case 0x070:
        if (!s->spcsecctrl) {
            s->ppc_ns = value & RSE_TIMER_MASK;
        }
        break;
    case 0x080:
        break;
    case 0x0b0:
        if (!s->spcsecctrl) {
            s->ppc_sp = value & (RSE_TIMER_MASK | (1 << 6));
        }
        break;
    case 0x0c0:
        if (!s->spcsecctrl) {
            s->ppc_exp_sp = value & (1 << 9);
        }
        break;
    case 0x0d0:
        if (value) {
            return MEMTX_ERROR; /* NS master override is not modeled. */
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "zena-rse SACFG write offset 0x%" HWADDR_PRIx
                      " is not implemented\n", addr);
        return MEMTX_ERROR;
    }
    rse_update_ppc(s);
    return MEMTX_OK;
}

static MemTxResult rse_nsacfg_read(void *opaque, hwaddr addr, uint64_t *value,
                                   unsigned size, MemTxAttrs attrs)
{
    ZenaRSEDomain *s = opaque;

    if (attrs.user) {
        return MEMTX_ERROR;
    }
    if (addr == 0xb0) {
        *value = s->ppc_nsp;
    } else if (addr >= 0xfd0 && addr <= 0xffc) {
        *value = rse_id_read(addr, 0xc1);
    } else {
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult rse_nsacfg_write(void *opaque, hwaddr addr, uint64_t value,
                                    unsigned size, MemTxAttrs attrs)
{
    ZenaRSEDomain *s = opaque;

    if (attrs.user || addr != 0xb0) {
        return MEMTX_ERROR;
    }
    s->ppc_nsp = value & (RSE_TIMER_MASK | (1 << 6));
    rse_update_ppc(s);
    return MEMTX_OK;
}

static const MemoryRegionOps rse_sacfg_ops = {
    .read_with_attrs = rse_sacfg_read,
    .write_with_attrs = rse_sacfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps rse_nsacfg_ops = {
    .read_with_attrs = rse_nsacfg_read,
    .write_with_attrs = rse_nsacfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t rse_sysinfo_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case 0: /* Zena SoC integration identity. */
        return 0x7e20043b;
    case 4:
        /* M55, basic power infrastructure, crypto, no debug, 2 x 256 KiB. */
        return (3 << 16) | (1 << 9) | (18 << 4) | 2;
    case 8:
        return 0;
    case 12: /* SYS_CONFIG2.DMA_TYPE: DMA-350. */
        return 1 << 12;
    case 0xfc8: /* Local model, no hardware revision claim. */
        return 0;
    case 0xfd0 ... 0xffc:
        return rse_id_read(addr, 0xc5);
    default: /* Reserved: RAZ/WI. */
        return 0;
    }
}

static void rse_sysinfo_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    /* Read-only. */
}

static const MemoryRegionOps rse_sysinfo_ops = {
    .read = rse_sysinfo_read,
    .write = rse_sysinfo_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rse_idau_check(IDAUInterface *ii, uint32_t addr, int *region,
                           bool *exempt, bool *ns, bool *nsc)
{
    ZenaRSEDomain *s = ZENA_RSE_DOMAIN(ii);

    *region = extract32(addr, 28, 4);
    *ns = !(*region & 1);
    *nsc = (*region == 1 && (s->nsccfg & 1)) ||
           (*region == 3 && (s->nsccfg & 2));
    *exempt = (addr & 0xeff00000) == 0xe0000000;
}

static void rse_reset(void *opaque)
{
    ZenaRSEDomain *s = opaque;
    unsigned i;

    s->local_reset_pending = false;
    s->spcsecctrl = 0;
    s->secrespcfg = 0;
    s->nsccfg = 0;
    s->ppc_ns = 0;
    s->ppc_sp = 0;
    s->ppc_nsp = 0;
    s->ppc_exp_sp = 0;
    s->ppc_irq_enable = 0;
    s->ppc_irq_status = 0;
    s->mpc_irq_status = 0;
    for (i = 0; i < 2; i++) {
        DeviceState *dev = DEVICE(&s->ppc[i]);

        /* Clear the PPC's latched fault, then release the clear signal. */
        qemu_set_irq(qdev_get_gpio_in_named(dev, "irq_clear", 0), 1);
        qemu_set_irq(qdev_get_gpio_in_named(dev, "irq_clear", 0), 0);
    }
    rse_update_ppc(s);
    qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->armv7m), 9), 0);
    qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->armv7m), 10), 0);
}

static void rse_cpu_reset(void *opaque)
{
    ZenaRSEDomain *s = opaque;
    uint32_t attrs, address;

    object_property_set_int(OBJECT(s->armv7m.cpu), "init-svtor",
                             zena_rse_bootctrl_reset_vector(s->bootctrl),
                             &error_abort);
    cpu_reset(CPU(s->armv7m.cpu));
    s->boot_wait = zena_rse_bootctrl_cpu_wait(s->bootctrl);
    if (s->boot_wait) {
        arm_set_cpu_power_state(s->armv7m.cpu, PSCI_OFF);
        CPU(s->armv7m.cpu)->halted = 1;
    }
    address = zena_rse_bootctrl_dma_boot(s->bootctrl, &attrs);

    if (address) {
        arm_dma350_boot(ARM_DMA350(s->dma), address, attrs);
    }
}

static void rse_release_cpu(CPUState *cpu, run_on_cpu_data data)
{
    ZenaRSEDomain *s = data.host_ptr;

    if (!zena_rse_bootctrl_cpu_wait(s->bootctrl)) {
        object_property_set_int(OBJECT(s->armv7m.cpu), "init-svtor",
            zena_rse_bootctrl_reset_vector(s->bootctrl), &error_abort);
        cpu_reset(cpu);
        cpu->halted = 0;
        arm_set_cpu_power_state(s->armv7m.cpu, PSCI_ON);
        s->boot_wait = false;
    }
}

static void rse_cpuwait(void *opaque, int n, int level)
{
    ZenaRSEDomain *s = opaque;

    /* CPUWAIT is sampled at reset; writing one does not stop a running CPU. */
    if (!level && s->boot_wait) {
        async_run_on_cpu(CPU(s->armv7m.cpu), rse_release_cpu,
                         RUN_ON_CPU_HOST_PTR(s));
    }
}

static int rse_reset_cpu_device(Object *obj, void *opaque)
{
    DeviceState *dev = (DeviceState *)object_dynamic_cast(obj, TYPE_DEVICE);

    if (dev && dev->realized && !object_dynamic_cast(obj, TYPE_CPU)) {
        device_cold_reset(dev);
    }
    return 0;
}

static void rse_local_reset(CPUState *cpu, run_on_cpu_data data)
{
    ZenaRSEDomain *s = data.host_ptr;
    unsigned i;

    /* A system reset may have superseded this queued domain reset. */
    if (!s->local_reset_pending) {
        return;
    }
    for (i = 0; i < s->reset_devices->len; i++) {
        device_cold_reset(g_ptr_array_index(s->reset_devices, i));
    }
    for (i = 0; i < 2; i++) {
        device_cold_reset(DEVICE(&s->mpc[i]));
        device_cold_reset(DEVICE(&s->ppc[i]));
    }
    device_cold_reset(DEVICE(&s->counter));
    for (i = 0; i < ARRAY_SIZE(s->timers); i++) {
        device_cold_reset(s->timers[i]);
    }
    device_cold_reset(s->uart);
    object_child_foreach_recursive(OBJECT(&s->armv7m), rse_reset_cpu_device,
                                   NULL);
    rse_reset(s);
    /* RAM is retained; only the RSE CPU reloads its reset vectors. */
    rse_cpu_reset(s);
}

static void rse_system_resetreq(void *opaque, int n, int level)
{
    /* SWRESET requests a system cold reset, unlike the CPU's SYSRESETREQ. */
    if (level) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static void rse_sysresetreq(void *opaque, int n, int level)
{
    ZenaRSEDomain *s = opaque;

    if (level && !s->local_reset_pending) {
        s->local_reset_pending = true;
        /* Leave the AIRCR MMIO callback before resetting the CPU/NVIC. */
        async_run_on_cpu(CPU(s->armv7m.cpu), rse_local_reset,
                          RUN_ON_CPU_HOST_PTR(s));
    }
}

static void rse_check_elf(const char *filename, const char *option)
{
    if (filename) {
        union {
            Elf32_Ehdr elf32;
            Elf64_Ehdr elf64;
        } hdr;
        bool is64;

        if (!load_elf_hdr(filename, &hdr, &is64, &error_fatal) ||
            is64 || hdr.elf32.e_ident[EI_DATA] != ELFDATA2LSB ||
            le16_to_cpu(hdr.elf32.e_machine) != EM_ARM) {
            error_report("zena-css-rse %s requires a little-endian "
                         "32-bit Arm ELF image", option);
            exit(1);
        }
    }
}

static void rse_load_elf(ZenaRSEDomain *s, const char *filename)
{
    if (filename && load_elf_as(filename, NULL, NULL, NULL, NULL, NULL, NULL,
                                NULL, ELFDATA2LSB, EM_ARM, 1, 0,
                                &s->loader_as) < 0) {
        error_report("Could not load RSE ELF '%s'", filename);
        exit(1);
    }
}

static void rse_domain_init(ZenaRSEDomain *s, Object *device_parent,
                             MemoryRegion *root, const char *cpu_type,
                             uint32_t init_svtor, unsigned cluster_id,
                             unsigned serial_index, bool clustered,
                             const char *secure_elf, const char *ns_elf)
{
    MemoryRegion *sysmem = root;
    MemoryRegion *mr;
    Object *cpu_parent = device_parent;
    DeviceState *uart;
    unsigned i;
    static const unsigned timer_port[] = { 0, 1, 2, 5 };
    static const unsigned timer_irq[] = { 3, 4, 5, 27 };

    s->root = root;
    s->reset_devices = g_ptr_array_new();
    if (clustered) {
        object_initialize_child(OBJECT(s), "cluster", &s->cluster,
                                 TYPE_CPU_CLUSTER);
        qdev_prop_set_uint32(DEVICE(&s->cluster), "cluster-id", cluster_id);
        cpu_parent = OBJECT(&s->cluster);
    }
    s->clock = clock_new(device_parent, "rse-clock");
    clock_set_hz(s->clock, RSE_CLOCK_HZ);
    object_initialize_child(cpu_parent, "armv7m", &s->armv7m, TYPE_ARMV7M);
    qdev_prop_set_string(DEVICE(&s->armv7m), "cpu-type", cpu_type);
    qdev_prop_set_uint32(DEVICE(&s->armv7m), "num-irq", 192);
    qdev_prop_set_uint32(DEVICE(&s->armv7m), "num-prio-bits", 3);
    qdev_prop_set_uint32(DEVICE(&s->armv7m), "init-svtor", init_svtor);
    object_property_set_link(OBJECT(&s->armv7m), "memory", OBJECT(sysmem),
                             &error_abort);
    object_property_set_link(OBJECT(&s->armv7m), "idau", OBJECT(s),
                             &error_abort);
    qdev_connect_clock_in(DEVICE(&s->armv7m), "cpuclk", s->clock);
    qdev_connect_clock_in(DEVICE(&s->armv7m), "refclk", s->clock);
    sysbus_realize(SYS_BUS_DEVICE(&s->armv7m), &error_fatal);
    if (clustered) {
        qdev_realize(DEVICE(&s->cluster), NULL, &error_fatal);
        qdev_connect_gpio_out_named(DEVICE(&s->armv7m), "SYSRESETREQ", 0,
                                    qemu_allocate_irq(rse_sysresetreq, s, 0));
    }

    for (i = 0; i < 2; i++) {
        g_autofree char *name = g_strdup_printf("zena-rse.vm%u", i);
        g_autofree char *mpcname = g_strdup_printf("mpc%u", i);
        SysBusDevice *mpc;

        memory_region_init_ram_flags_nomigrate(&s->vm[i], OBJECT(s), name,
                                                RSE_VM_SIZE, 0, &error_fatal);
        object_initialize_child(device_parent, mpcname, &s->mpc[i],
                                 TYPE_TZ_MPC);
        mpc = SYS_BUS_DEVICE(&s->mpc[i]);
        object_property_set_link(OBJECT(mpc), "downstream", OBJECT(&s->vm[i]),
                                 &error_abort);
        sysbus_realize(mpc, &error_fatal);
        mr = sysbus_mmio_get_region(mpc, 1);
        memory_region_add_subregion(sysmem, 0x21000000 + i * RSE_VM_SIZE, mr);
        rse_alias(s, i, mr, 0x31000000 + i * RSE_VM_SIZE, mpcname);
        mr = rse_secure_filter(s, sysbus_mmio_get_region(mpc, 0), true,
                                mpcname);
        memory_region_add_subregion(sysmem, 0x50083000 + i * 0x1000, mr);
        qdev_connect_gpio_out_named(DEVICE(mpc), "irq", 0,
                                    qemu_allocate_irq(rse_mpc_irq, s, i));
    }
    for (i = 0; i < 2; i++) {
        const char *name = i ? "zena-rse.dtcm" : "zena-rse.itcm";
        hwaddr base = i ? 0x20000000 : 0;

        memory_region_init_ram_flags_nomigrate(&s->tcm[i], OBJECT(s), name,
                                                RSE_TCM_SIZE, 0, &error_fatal);
        mr = rse_secure_filter(s, &s->tcm[i], false, name);
        memory_region_add_subregion(sysmem, base, mr);
        rse_alias(s, 2 + i, mr, base + 0x10000000, name);
        rse_alias(s, 10 + i, mr, i ? 0x34000000 : 0x1a000000, name);
    }
    memory_region_init_ram_flags_nomigrate(&s->rom, OBJECT(s), "zena-rse.rom",
                                            128 * KiB, 0, &error_fatal);
    memory_region_set_readonly(&s->rom, true);
    mr = rse_secure_filter(s, &s->rom, false, "zena-rse.rom-filter");
    memory_region_add_subregion(sysmem, 0x11000000, mr);

    object_initialize_child(device_parent, "counter", &s->counter,
                            TYPE_SSE_COUNTER);
    qdev_connect_clock_in(DEVICE(&s->counter), "CLK", s->clock);
    sysbus_realize(SYS_BUS_DEVICE(&s->counter), &error_fatal);
    object_initialize_child(device_parent, "ppc0", &s->ppc[0], TYPE_TZ_PPC);
    object_initialize_child(device_parent, "ppcexp0", &s->ppc[1], TYPE_TZ_PPC);
    /* Internal ports 7/8 carry the fixed NS refresh/control frames. */
    qdev_prop_set_uint32(DEVICE(&s->ppc[0]), "NONSEC_MASK", (1 << 7) | (1 << 8));
    for (i = 0; i < 4; i++) {
        g_autofree char *name = g_strdup_printf("timer%u", i);
        g_autofree char *port = g_strdup_printf("port[%u]", timer_port[i]);
        DeviceState *timer = qdev_new(TYPE_SSE_TIMER);

        s->timers[i] = timer;
        object_property_add_child(device_parent, name, OBJECT(timer));
        object_property_set_link(OBJECT(timer), "counter", OBJECT(&s->counter),
                                 &error_abort);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(timer), &error_fatal);
        sysbus_connect_irq(SYS_BUS_DEVICE(timer), 0,
                            qdev_get_gpio_in(DEVICE(&s->armv7m), timer_irq[i]));
        object_property_set_link(OBJECT(&s->ppc[0]), port,
                                 OBJECT(sysbus_mmio_get_region(
                                     SYS_BUS_DEVICE(timer), 0)), &error_abort);
    }
    for (i = 0; i < 2; i++) {
        DeviceState *wd = qdev_new(TYPE_WDT_SBSA);
        const char *name = i ? "secure-watchdog" : "nonsecure-watchdog";
        hwaddr base = i ? 0x58040000 : 0x48040000;

        s->watchdog[i] = wd;
        object_property_add_child(device_parent, name, OBJECT(wd));
        qdev_prop_set_bit(wd, "ws1-action", false);
        object_property_set_link(OBJECT(wd), "counter", OBJECT(&s->counter),
                                 &error_abort);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(wd), &error_fatal);
        mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(wd), 1);
        if (i) {
            mr = rse_secure_filter(s, mr, true, "rse-swd-control");
            memory_region_add_subregion(sysmem, base, mr);
        } else {
            object_property_set_link(OBJECT(&s->ppc[0]), "port[8]", OBJECT(mr),
                                     &error_abort);
        }
        mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(wd), 0);
        if (i) {
            object_property_set_link(OBJECT(&s->ppc[0]), "port[6]", OBJECT(mr),
                                     &error_abort);
        } else {
            object_property_set_link(OBJECT(&s->ppc[0]), "port[7]", OBJECT(mr),
                                     &error_abort);
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(wd), 0,
            i ? qemu_allocate_irq(rse_nmi, s, 1) :
                zena_rse_get_irq(s, 1));
        zena_rse_register_reset_device(s, wd);
    }
    mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->counter), 0);
    object_property_set_link(OBJECT(&s->ppc[1]), "port[9]", OBJECT(mr),
                             &error_abort);
    for (i = 0; i < 2; i++) {
        sysbus_realize(SYS_BUS_DEVICE(&s->ppc[i]), &error_fatal);
        qdev_connect_gpio_out_named(DEVICE(&s->ppc[i]), "irq", 0,
                                    qemu_allocate_irq(rse_ppc_irq, s, i));
    }
    for (i = 0; i < 4; i++) {
        g_autofree char *name = g_strdup_printf("zena-rse.timer%u-alias", i);

        mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->ppc[0]), timer_port[i]);
        memory_region_add_subregion(sysmem, 0x48000000 + i * 0x1000, mr);
        rse_alias(s, 4 + i, mr, 0x58000000 + i * 0x1000, name);
    }
    memory_region_add_subregion(sysmem, 0x48040000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->ppc[0]), 8));
    memory_region_add_subregion(sysmem, 0x48041000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->ppc[0]), 7));
    memory_region_add_subregion(sysmem, 0x58041000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->ppc[0]), 6));
    memory_region_add_subregion(sysmem, 0x5015a000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->ppc[1]), 9));
    mr = rse_secure_filter(s, sysbus_mmio_get_region(
                            SYS_BUS_DEVICE(&s->counter), 1), false,
                            "zena-rse.counter-read");
    memory_region_add_subregion(sysmem, 0x5015b000, mr);

    uart = qdev_new(TYPE_PL011);
    s->uart = uart;
    object_property_add_child(device_parent, "uart", OBJECT(uart));
    qdev_prop_set_chr(uart, "chardev", serial_hd(serial_index));
    qdev_connect_clock_in(uart, "clk", s->clock);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                        qdev_get_gpio_in(DEVICE(&s->armv7m), 137));
    mr = rse_secure_filter(s, sysbus_mmio_get_region(SYS_BUS_DEVICE(uart), 0),
                            false, "zena-rse.uart-filter");
    memory_region_add_subregion(sysmem, 0x58101000, mr);

    memory_region_init_io(&s->sacfg, OBJECT(s), &rse_sacfg_ops, s,
                          "zena-rse.sacfg", 0x1000);
    memory_region_add_subregion(sysmem, 0x50080000, &s->sacfg);
    memory_region_init_io(&s->nsacfg, OBJECT(s), &rse_nsacfg_ops, s,
                          "zena-rse.nsacfg", 0x1000);
    memory_region_add_subregion(sysmem, 0x40080000, &s->nsacfg);
    memory_region_init_io(&s->sysinfo, OBJECT(s), &rse_sysinfo_ops, s,
                          "zena-rse.sysinfo", 0x1000);
    memory_region_add_subregion(sysmem, 0x58020000, &s->sysinfo);
    /* SYSINFO is accessible irrespective of transaction security. */
    rse_alias(s, 8, &s->sysinfo, 0x48020000, "zena-rse.sysinfo-ns");

    s->dma = qdev_new(TYPE_ARM_DMA350);
    qdev_prop_set_uint32(s->dma, "num-trigger-inputs", 6);
    qdev_prop_set_uint32(s->dma, "gpo-width", 5);
    object_property_add_child(device_parent, "dma350", OBJECT(s->dma));
    object_property_set_link(OBJECT(s->dma), "memory", OBJECT(sysmem),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->dma), &error_fatal);
    mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(s->dma), 0);
    /* DMA-350 has its own TrustZone register checks, outside the PPC. */
    memory_region_add_subregion(sysmem, 0x50002000, mr);
    rse_alias(s, 9, mr, 0x40002000, "zena-rse.dma-ns");
    for (i = 0; i < 3; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(s->dma), i,
                            qdev_get_gpio_in(DEVICE(&s->armv7m), 24 + i));
    }
    zena_rse_register_reset_device(s, s->dma);

    for (i = 0; i < 2; i++) {
        const char *name = i ? "monitor-to-rse" : "rse-to-monitor";
        DeviceState *mhu = qdev_new(TYPE_ARM_MHUV3);
        SysBusDevice *bus = SYS_BUS_DEVICE(mhu);

        object_property_add_child(device_parent, name, OBJECT(mhu));
        qdev_prop_set_uint32(mhu, "num-channels", 16);
        sysbus_realize_and_unref(bus, &error_fatal);
        zena_rse_map_secure_mmio(s, sysbus_mmio_get_region(bus, i),
                                 0x50160000 + i * 0x10000, name);
        sysbus_connect_irq(bus, i, zena_rse_get_irq(s, 40 + i));
        zena_rse_register_reset_device(s, mhu);
        /* shortcut: no AP monitor peer; its unmapped frame never ACKs. */
    }

    /* Neither image loading nor reset may use the machine's first CPU. */
    address_space_init(&s->loader_as, root, "zena-rse.loader");
    rse_load_elf(s, secure_elf);
    rse_load_elf(s, ns_elf);
    qemu_register_reset(rse_reset, s);
    s->initialized = true;
}

static void rse_add_boot_devices(Object *parent, ZenaRSEDomain *s,
                                  uint32_t init_svtor, const char *otp_image,
                                  const char *otp_output)
{
    DeviceState *ctrl = qdev_new(TYPE_ZENA_RSE_BOOTCTRL);
    DeviceState *crypto = qdev_new(TYPE_ZENA_RSE_CRYPTO);
    DeviceState *kmu = qdev_new(TYPE_ZENA_RSE_KMU);
    DeviceState *slow_wd = qdev_new(TYPE_CMSDK_APB_WATCHDOG);
    Clock *slowclk = clock_new(parent, "rse-slow-clock");
    static const hwaddr control_base[] = {
        0x58021000, 0x50010000, 0x500a0000, 0x5009f000, 0x58110000,
        0x58100000,
    };

    s->bootctrl = ZENA_RSE_BOOTCTRL(ctrl);
    object_property_add_child(parent, "bootctrl", OBJECT(ctrl));
    object_property_set_link(OBJECT(ctrl), "cpu", OBJECT(s->armv7m.cpu),
                             &error_fatal);
    qdev_prop_set_uint32(ctrl, "init-svtor", init_svtor);
    if (otp_image) {
        qdev_prop_set_string(ctrl, "otp-image", otp_image);
        qdev_prop_set_string(kmu, "otp-image", otp_image);
    }
    if (otp_output) {
        qdev_prop_set_string(ctrl, "otp-output", otp_output);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ctrl), &error_fatal);
    for (unsigned i = 0; i < ARRAY_SIZE(control_base); i++) {
        memory_region_add_subregion(s->root, control_base[i],
            sysbus_mmio_get_region(SYS_BUS_DEVICE(ctrl), i));
    }
    for (unsigned i = 0; i < 6; i++) {
        qdev_connect_gpio_out_named(ctrl, "dma-trigger", i,
            qdev_get_gpio_in_named(s->dma, "trigger", i));
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(ctrl), 5,
                       qemu_allocate_irq(rse_cpuwait, s, 0));
    for (unsigned ch = 0; ch < ARM_DMA350_CHANNELS; ch++) {
        for (unsigned bit = 0; bit < 5; bit++) {
            qdev_connect_gpio_out_named(s->dma, "gpo", ch * 32 + bit,
                qdev_get_gpio_in_named(ctrl, "dma-gpo", ch * 5 + bit));
        }
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(ctrl), 0,
                       qemu_allocate_irq(rse_sysresetreq, s, 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(ctrl), 4,
                       qemu_allocate_irq(rse_system_resetreq, s, 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(ctrl), 1, zena_rse_get_irq(s, 33));
    sysbus_connect_irq(SYS_BUS_DEVICE(ctrl), 2, zena_rse_get_irq(s, 32));
    sysbus_connect_irq(SYS_BUS_DEVICE(ctrl), 3, qemu_allocate_irq(rse_nmi, s, 0));
    for (unsigned i = 0; i < 2; i++) {
        qemu_irq reset = qdev_get_gpio_in_named(ctrl, "watchdog-reset", i);

        if (!i) {
            DeviceState *split = qdev_new(TYPE_SPLIT_IRQ);

            qdev_prop_set_uint16(split, "num-lines", 2);
            qdev_realize_and_unref(split, NULL, &error_fatal);
            qdev_connect_gpio_out(split, 0, zena_rse_get_irq(s, 0));
            qdev_connect_gpio_out(split, 1, reset);
            reset = qdev_get_gpio_in(split, 0);
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(s->watchdog[i]), 1, reset);
    }
    zena_rse_register_reset_device(s, ctrl);

    /* CRSAS Ma1 SLOWCLK watchdog, independent of the timestamp counter gate. */
    clock_set_hz(slowclk, 32000);
    object_property_add_child(parent, "slowclk-watchdog", OBJECT(slow_wd));
    qdev_connect_clock_in(slow_wd, "WDOGCLK", slowclk);
    qdev_prop_set_bit(slow_wd, "reset-action", false);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(slow_wd), &error_fatal);
    memory_region_add_subregion(s->root, 0x5802e000,
        rse_secure_filter(s, sysbus_mmio_get_region(SYS_BUS_DEVICE(slow_wd), 0),
                          true, "rse-slowclk-watchdog"));
    sysbus_connect_irq(SYS_BUS_DEVICE(slow_wd), 0,
                       qemu_allocate_irq(rse_nmi, s, 2));
    sysbus_connect_irq(SYS_BUS_DEVICE(slow_wd), 1,
                       qdev_get_gpio_in_named(ctrl, "watchdog-reset", 2));
    zena_rse_register_reset_device(s, slow_wd);

    object_property_add_child(parent, "crypto", OBJECT(crypto));
    object_property_set_link(OBJECT(crypto), "memory", OBJECT(s->root),
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(crypto), &error_fatal);
    memory_region_add_subregion(s->root, 0x50154000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(crypto), 0));
    memory_region_add_subregion(s->root, 0x5015d000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(crypto), 1));
    memory_region_add_subregion(s->root, 0x5015c000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(crypto), 2));
    sysbus_connect_irq(SYS_BUS_DEVICE(crypto), 0, zena_rse_get_irq(s, 58));
    sysbus_connect_irq(SYS_BUS_DEVICE(crypto), 1, zena_rse_get_irq(s, 62));
    /* TF-M rse_sam_config.h: RSE_SAM_EVENT_INTEGRITY_CHECKER_ALARM. */
    sysbus_connect_irq(SYS_BUS_DEVICE(crypto), 3,
                       qdev_get_gpio_in_named(ctrl, "integrity-success", 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(crypto), 2,
                       qdev_get_gpio_in_named(ctrl, "event", 35));
    zena_rse_register_reset_device(s, crypto);

    object_property_add_child(parent, "kmu", OBJECT(kmu));
    object_property_set_link(OBJECT(kmu), "bootctrl", OBJECT(ctrl),
                             &error_fatal);
    object_property_set_link(OBJECT(kmu), "memory", OBJECT(s->root),
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(kmu), &error_fatal);
    memory_region_add_subregion(s->root, 0x5009e000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(kmu), 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(kmu), 0, zena_rse_get_irq(s, 20));
    zena_rse_register_reset_device(s, kmu);

    /* Sample SYSCTRL boot pins only after the boot devices reset. */
    qemu_register_resettable(OBJECT(s));
}

ZenaRSEDomain *zena_rse_create(Object *parent, MemoryRegion *root,
                              unsigned cluster_id, unsigned serial_index,
                              const char *secure_elf, const char *ns_elf)
{
    ZenaRSEDomain *s = ZENA_RSE_DOMAIN(object_new(TYPE_ZENA_RSE_DOMAIN));

    rse_check_elf(secure_elf, "secure-elf");
    rse_check_elf(ns_elf, "ns-elf");
    object_property_add_child(parent, "rse", OBJECT(s));
    object_unref(OBJECT(s));
    rse_domain_init(s, OBJECT(s), root, ARM_CPU_TYPE_NAME("cortex-m55"),
                     0x31000000, cluster_id, serial_index, true,
                     secure_elf, ns_elf);
    rse_add_boot_devices(OBJECT(s), s, 0x31000000, NULL, NULL);
    return s;
}

qemu_irq zena_rse_get_irq(ZenaRSEDomain *s, unsigned irq)
{
    assert(irq < 192);
    return qdev_get_gpio_in(DEVICE(&s->armv7m), irq);
}

ARMCPU *zena_rse_get_cpu(ZenaRSEDomain *s)
{
    return s->armv7m.cpu;
}

void zena_rse_register_reset_device(ZenaRSEDomain *s, DeviceState *dev)
{
    /* The full machine owns dev for at least the lifetime of this domain. */
    g_ptr_array_add(s->reset_devices, dev);
}

static void rse_domain_finalize(Object *obj)
{
    ZenaRSEDomain *s = ZENA_RSE_DOMAIN(obj);
    unsigned i;

    g_clear_pointer(&s->reset_devices, g_ptr_array_unref);

    if (s->initialized) {
        qemu_unregister_reset(rse_reset, s);
        qemu_unregister_resettable(OBJECT(s));
        address_space_destroy(&s->loader_as);
    }
    for (i = 0; i < s->nfilters; i++) {
        address_space_destroy(&s->filters[i].downstream_as);
        address_space_destroy(&s->filters[i].blocked_as);
    }
}

static ResettableState *rse_domain_get_reset_state(Object *obj)
{
    return &ZENA_RSE_DOMAIN(obj)->reset_state;
}

static void rse_domain_reset_exit(Object *obj, ResetType type)
{
    /* Autoboot must start after the DMA's legacy reset hold phase. */
    rse_cpu_reset(ZENA_RSE_DOMAIN(obj));
}

static void rse_domain_class_init(ObjectClass *oc, const void *data)
{
    IDAUInterfaceClass *ic = IDAU_INTERFACE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->get_state = rse_domain_get_reset_state;
    rc->phases.exit = rse_domain_reset_exit;
    ic->check = rse_idau_check;
}

static MemTxResult rse_flash_read(void *opaque, hwaddr addr, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    return memory_region_dispatch_read(opaque, addr, value,
                                       size_memop(size) | MO_LE, attrs);
}

static MemTxResult rse_flash_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    return memory_region_dispatch_write(opaque, addr, value,
                                        size_memop(size) | MO_LE, attrs);
}

static const MemoryRegionOps rse_flash_ops = {
    .read_with_attrs = rse_flash_read,
    .write_with_attrs = rse_flash_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void rse_add_external_devices(Object *parent, ZenaRSEDomain *s,
                                     ZenaFabric *fabric, const char *image,
                                     const char *drive)
{
    DeviceState *flash = qdev_new(TYPE_PFLASH_CFI01);
    MemoryRegion *flash_mr;

    object_property_add_child(parent, "boot-flash", OBJECT(flash));
    qdev_prop_set_uint32(flash, "num-blocks", 16384);
    qdev_prop_set_uint64(flash, "sector-length", 4096);
    qdev_prop_set_uint8(flash, "width", 1);
    qdev_prop_set_uint8(flash, "device-width", 1);
    qdev_prop_set_uint8(flash, "max-device-width", 4);
    qdev_prop_set_uint16(flash, "id0", 0x89);
    qdev_prop_set_uint16(flash, "id1", 0x18);
    qdev_prop_set_string(flash, "name", "zena-rse.flash");
    if (drive) {
        object_property_set_str(OBJECT(flash), "drive", drive, &error_fatal);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(flash), &error_fatal);
    flash_mr = pflash_cfi01_get_memory(PFLASH_CFI01(flash));
    if (!drive) {
        memset(memory_region_get_ram_ptr(flash_mr), 0xff, 64 * MiB);
    }
    /*
     * Keep visibility in this stable MMIO window. Byte programming toggles
     * the CFI backend's ROMD state repeatedly; publishing those changes in
     * every fabric view needlessly rebuilds all CPU memory maps. The raw
     * region is disabled and unmapped, but retains its storage and device
     * callbacks. Dispatch still executes the complete CFI command protocol.
     */
    memory_region_set_enabled(flash_mr, false);
    memory_region_init_io(&s->flash_window, OBJECT(s), &rse_flash_ops, flash_mr,
                          "zena-rse.flash-window", 64 * MiB);
    memory_region_add_subregion(s->root, 0xb0000000,
        rse_secure_filter(s, &s->flash_window, false, "zena-rse.flash-secure"));
    if (image &&
        load_image_mr(image, flash_mr) < 0) {
        error_report("Could not load RSE flash image '%s' (maximum 64 MiB)",
                     image);
        exit(1);
    }
    zena_rse_register_reset_device(s, flash);
    zena_fabric_export(fabric, "host-uart", 0x20000d0300000ULL,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(s->uart), 0), 0, 0x1000,
        ZENA_FABRIC_NONSECURE);
    zena_fabric_export(fabric, "boot-flash", 0x8000060000000ULL,
        &s->flash_window, 0, 64 * MiB, ZENA_FABRIC_SECURE);
    zena_rse_register_reset_device(s, DEVICE(zena_rse_atu_create(
        parent, s->root, fabric, zena_rse_get_irq(s, 39))));
}

ZenaRSEDomain *zena_rse_create_rom(Object *parent, MemoryRegion *root,
                                  unsigned cluster, unsigned serial,
                                  ZenaFabric *fabric, const char *rom,
                                  const char *flash, const char *otp,
                                  const char *provisioning,
                                  const char *flash_drive,
                                  const char *otp_output)
{
    ZenaRSEDomain *s = ZENA_RSE_DOMAIN(object_new(TYPE_ZENA_RSE_DOMAIN));

    object_property_add_child(parent, "rse", OBJECT(s));
    object_unref(OBJECT(s));
    rse_domain_init(s, OBJECT(s), root, ARM_CPU_TYPE_NAME("cortex-m55"),
                    0x11000000, cluster, serial, true, NULL, NULL);
    if (rom) {
        load_image_targphys_as(rom, 0x11000000, 128 * KiB,
                              &s->loader_as, &error_fatal);
    }
    if (provisioning) {
        load_image_targphys_as(provisioning, 0x31060000, 128 * KiB,
                              &s->loader_as, &error_fatal);
    }
    rse_add_boot_devices(OBJECT(s), s, 0x11000000, otp, otp_output);
    rse_add_external_devices(OBJECT(s), s, fabric, flash, flash_drive);
    return s;
}

static void rse_init(MachineState *ms)
{
    ZenaRSEState *s = ZENA_RSE(ms);

    if (!tcg_enabled() && !qtest_enabled()) {
        error_report("zena-css-rse requires TCG");
        exit(1);
    }
    if (ms->ram_size != RSE_RAM_SIZE) {
        error_report("zena-css-rse has fixed 576 KiB RAM (-m 576K)");
        exit(1);
    }
    if ((!s->rom_boot && ms->firmware) || ms->dtb || ms->initrd_filename ||
        (ms->kernel_cmdline && *ms->kernel_cmdline)) {
        error_report("zena-css-rse supports runtime -kernel only; "
                     "-bios, -dtb, -initrd and -append are unsupported");
        exit(1);
    }
    if (s->rom_boot) {
        if (ms->kernel_filename || (!ms->firmware && !qtest_enabled())) {
            error_report("zena-css-rse boot-mode=rom requires -bios, "
                         "without -kernel");
            exit(1);
        }
        if (s->init_svtor_set && s->init_svtor != 0x11000000) {
            error_report("zena-css-rse ROM reset vector is 0x11000000");
            exit(1);
        }
        s->init_svtor = 0x11000000;
    }
    if ((s->init_svtor & 0x7f) ||
        !((s->rom_boot && s->init_svtor == 0x11000000) ||
          s->init_svtor == 0x10000000 ||
          (s->init_svtor >= 0x31000000 && s->init_svtor < 0x31080000))) {
        error_report("zena-css-rse init-svtor must be 128-byte aligned "
                     "in Secure VM or at Secure ITCM base");
        exit(1);
    }
    rse_check_elf(ms->kernel_filename, "-kernel");
    error_setg(&s->migration_blocker, "zena-css-rse migration is unsupported");
    migrate_add_blocker(&s->migration_blocker, &error_fatal);

    /* Keep standalone peripheral QOM paths and machine properties stable. */
    object_initialize_child(OBJECT(s), "rse", &s->domain, TYPE_ZENA_RSE_DOMAIN);
    rse_domain_init(&s->domain, OBJECT(s), get_system_memory(), ms->cpu_type,
                     s->init_svtor, 0, 0, false, ms->kernel_filename, NULL);
    if (s->rom_boot && ms->firmware &&
        load_image_targphys_as(ms->firmware, 0x11000000, 128 * KiB,
                              &s->domain.loader_as, &error_fatal) < 0) {
        error_report("Could not load RSE ROM '%s' (maximum 128 KiB)",
                     ms->firmware);
        exit(1);
    }
    rse_add_boot_devices(OBJECT(s), &s->domain, s->init_svtor,
                          s->otp_image, s->otp_output);
    rse_add_external_devices(OBJECT(s), &s->domain,
        zena_fabric_create(OBJECT(s)), s->flash_image, NULL);
}

static char *rse_get_boot_mode(Object *obj, Error **errp)
{
    return g_strdup(ZENA_RSE(obj)->rom_boot ? "rom" : "runtime");
}

static void rse_set_boot_mode(Object *obj, const char *value, Error **errp)
{
    if (strcmp(value, "runtime") && strcmp(value, "rom")) {
        error_setg(errp, "zena-css-rse supports boot-mode=runtime or rom");
        return;
    }
    ZENA_RSE(obj)->rom_boot = !strcmp(value, "rom");
}

static void rse_get_svtor(Object *obj, Visitor *v, const char *name,
                           void *opaque, Error **errp)
{
    ZenaRSEState *s = ZENA_RSE(obj);
    uint64_t value = s->init_svtor;

    visit_type_uint64(v, name, &value, errp);
}

static void rse_set_svtor(Object *obj, Visitor *v, const char *name,
                           void *opaque, Error **errp)
{
    ZenaRSEState *s = ZENA_RSE(obj);
    uint64_t value;

    if (!visit_type_uint64(v, name, &value, errp)) {
        return;
    }
    if (value > UINT32_MAX) {
        error_setg(errp, "init-svtor must fit in 32 bits");
        return;
    }
    s->init_svtor = value;
    s->init_svtor_set = true;
}

static char *rse_get_flash(Object *obj, Error **errp)
{
    return g_strdup(ZENA_RSE(obj)->flash_image);
}

static void rse_set_flash(Object *obj, const char *value, Error **errp)
{
    ZenaRSEState *s = ZENA_RSE(obj);

    g_free(s->flash_image);
    s->flash_image = g_strdup(value);
}

static char *rse_get_otp(Object *obj, Error **errp)
{
    return g_strdup(ZENA_RSE(obj)->otp_image);
}

static void rse_set_otp(Object *obj, const char *value, Error **errp)
{
    ZenaRSEState *s = ZENA_RSE(obj);

    g_free(s->otp_image);
    s->otp_image = g_strdup(value);
}

static char *rse_get_otp_output(Object *obj, Error **errp)
{
    return g_strdup(ZENA_RSE(obj)->otp_output);
}

static void rse_set_otp_output(Object *obj, const char *value, Error **errp)
{
    ZenaRSEState *s = ZENA_RSE(obj);

    g_free(s->otp_output);
    s->otp_output = g_strdup(value);
}

static void rse_instance_init(Object *obj)
{
    ZENA_RSE(obj)->init_svtor = 0x31000000;
}

static void rse_finalize(Object *obj)
{
    ZenaRSEState *s = ZENA_RSE(obj);

    migrate_del_blocker(&s->migration_blocker);
    g_free(s->flash_image);
    g_free(s->otp_image);
    g_free(s->otp_output);
}

static void rse_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char *const cpus[] = { ARM_CPU_TYPE_NAME("cortex-m55"), NULL };

    mc->desc = "Zena CSS RSE domain (local TF-M runtime development)";
    mc->init = rse_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m55");
    mc->valid_cpu_types = cpus;
    mc->default_cpus = 1;
    mc->min_cpus = 1;
    mc->max_cpus = 1;
    mc->default_ram_size = RSE_RAM_SIZE;
    mc->no_cdrom = true;
    mc->block_default_type = IF_NONE;
    object_class_property_add_str(oc, "flash-image", rse_get_flash,
                                   rse_set_flash);
    object_class_property_add_str(oc, "otp-image", rse_get_otp, rse_set_otp);
    object_class_property_add_str(oc, "otp-output", rse_get_otp_output,
                                   rse_set_otp_output);
    object_class_property_add_str(oc, "boot-mode", rse_get_boot_mode,
                                   rse_set_boot_mode);
    object_class_property_add(oc, "init-svtor", "uint64", &uint64_type_info,
                              rse_get_svtor, rse_set_svtor, NULL, NULL);
    object_class_property_set_description(oc, "init-svtor",
        "Secure reset vector address (default 0x31000000)");
}

static const TypeInfo rse_types[] = {
    {
        .name = TYPE_ZENA_RSE_FILTER,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .instance_size = sizeof(RSESecureFilter),
        .class_init = rse_filter_class_init,
    }, {
        .name = TYPE_ZENA_RSE_DOMAIN,
        .parent = TYPE_OBJECT,
        .instance_size = sizeof(ZenaRSEDomain),
        .instance_finalize = rse_domain_finalize,
        .class_init = rse_domain_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { TYPE_IDAU_INTERFACE }, { TYPE_RESETTABLE_INTERFACE }, { }
        },
    }, {
        .name = TYPE_ZENA_RSE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(ZenaRSEState),
        .instance_init = rse_instance_init,
        .instance_finalize = rse_finalize,
        .class_init = rse_class_init,
    },
};

DEFINE_TYPES(rse_types)
