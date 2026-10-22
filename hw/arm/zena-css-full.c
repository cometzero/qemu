/*
 * Zena CSS multi-domain development machine.
 *
 * This initial profile composes the independently loaded AP, RSE and SI
 * runtimes. It does not implement the authenticated RSE ROM boot chain.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/arm/zena-css-full.h"
#include "hw/arm/zena-css-fabric.h"
#include "hw/arm/zena-css-rse.h"
#include "hw/arm/zena-css-si.h"
#include "hw/misc/arm-mhuv3.h"
#include "hw/misc/zena-rse-atu.h"
#include "migration/blocker.h"
#include "system/address-spaces.h"
#include "system/qtest.h"
#include "system/tcg.h"
#include "target/arm/cpu.h"

#define TYPE_ZENA_FULL_MACHINE MACHINE_TYPE_NAME("zena-css-full")
OBJECT_DECLARE_SIMPLE_TYPE(ZenaFullState, ZENA_FULL_MACHINE)

#define ZENA_FULL_AUX_CPUS 6
#define ZENA_FULL_RAM_SIZE (2 * GiB)

struct ZenaFullState {
    MachineState parent_obj;
    MemoryRegion si_root;
    MemoryRegion rse_root;
    MemoryRegion ap_si_mailbox;
    Object *ap_root;
    ZenaAPDomain *ap;
    ZenaSIDomain *si;
    ZenaRSEDomain *rse;
    ZenaFabric *fabric;
    char *rse_firmware;
    char *rse_ns_firmware;
    char *scp_firmware;
    char *zephyr_firmware;
    Error *migration_blocker;
};

static void zena_full_parse_smp(MachineState *ms,
                                 const SMPConfiguration *config, Error **errp)
{
    SMPConfiguration topology = *config;
    int64_t ncpu = config->has_cpus ? config->cpus : 22;

    if (config->has_drawers || config->has_books || config->has_sockets ||
        config->has_dies || config->has_clusters || config->has_modules ||
        config->has_cores || config->has_threads) {
        error_setg(errp, "zena-css-full requires a total CPU count without "
                   "symmetric topology options");
        return;
    }
    if ((ncpu != 10 && ncpu != 22) ||
        (config->has_maxcpus && config->maxcpus != ncpu)) {
        error_setg(errp, "zena-css-full requires 10 or 22 total CPUs "
                   "(4 or 16 AP CPUs), without CPU hotplug");
        return;
    }
    topology.has_cpus = topology.has_sockets = topology.has_cores = true;
    topology.has_threads = true;
    topology.cpus = ncpu;
    topology.sockets = topology.threads = 1;
    topology.cores = ncpu;
    machine_parse_smp_config(ms, &topology, errp);
}

static const CPUArchIdList *zena_full_possible_cpus(MachineState *ms)
{
    unsigned nap = ms->smp.cpus - ZENA_FULL_AUX_CPUS;

    if (!ms->possible_cpus) {
        ms->possible_cpus = g_malloc0(sizeof(CPUArchIdList) +
                                     ms->smp.cpus * sizeof(CPUArchId));
        ms->possible_cpus->len = ms->smp.cpus;
        for (unsigned i = 0; i < ms->smp.cpus; i++) {
            CPUArchId *id = &ms->possible_cpus->cpus[i];
            unsigned cluster, core;

            if (i < nap) {
                id->type = ARM_CPU_TYPE_NAME("cortex-a720ae");
                cluster = i / 4;
                core = i % 4;
                id->arch_id = ((uint64_t)cluster << 16) | (core << 8);
            } else if (i < nap + 5) {
                unsigned si = i - nap;

                id->type = ARM_CPU_TYPE_NAME("cortex-r82ae");
                cluster = nap / 4 + (si != 0);
                core = si ? si - 1 : 0;
                id->arch_id = si ? 0x10000 + (core << 8) : 0;
            } else {
                id->type = ARM_CPU_TYPE_NAME("cortex-m55");
                cluster = nap / 4 + 2;
                core = 0;
                /* M-profile does not expose an architectural MPIDR. */
                id->arch_id = i;
            }
            id->vcpus_count = 1;
            id->props.has_socket_id = true;
            id->props.socket_id = 0;
            id->props.has_cluster_id = true;
            id->props.cluster_id = cluster;
            id->props.has_core_id = true;
            id->props.core_id = core;
            id->props.has_thread_id = true;
            id->props.thread_id = 0;
        }
    }
    return ms->possible_cpus;
}

static CpuInstanceProperties zena_full_cpu_props(MachineState *ms,
                                                  unsigned index)
{
    return zena_full_possible_cpus(ms)->cpus[index].props;
}

static void zena_full_create_mailboxes(ZenaFullState *s)
{
    static const struct {
        const char *name;
        hwaddr ap_base, si_base;
        unsigned ap_spi, si_intid;
        bool ap_sender;
    } links[] = {
        { "ap-to-si", 0x40020000, 0x38040000, 112, 97, true },
        { "si-to-ap", 0x40050000, 0x38000000, 113, 96, false },
    };

    /* Development apertures: no programmable ATU or APU is implied. */
    for (unsigned i = 0; i < ARRAY_SIZE(links); i++) {
        DeviceState *dev = qdev_new(TYPE_ARM_MHUV3);
        SysBusDevice *bus = SYS_BUS_DEVICE(dev);
        unsigned ap_frame = links[i].ap_sender ? 0 : 1;

        object_property_add_child(OBJECT(s), links[i].name, OBJECT(dev));
        sysbus_realize_and_unref(bus, &error_fatal);
        memory_region_add_subregion(get_system_memory(), links[i].ap_base,
                                    sysbus_mmio_get_region(bus, ap_frame));
        memory_region_add_subregion(&s->si_root, links[i].si_base,
                                    sysbus_mmio_get_region(bus, 1 - ap_frame));
        sysbus_connect_irq(bus, ap_frame,
                            zena_ap_irq(s->ap, links[i].ap_spi));
        sysbus_connect_irq(bus, 1 - ap_frame,
                            zena_si_get_irq(s->si, links[i].si_intid));
    }
}

static void zena_full_init(MachineState *ms)
{
    ZenaFullState *s = ZENA_FULL_MACHINE(ms);
    unsigned nap = ms->smp.cpus - ZENA_FULL_AUX_CPUS;

    if ((!tcg_enabled() && !qtest_enabled()) ||
        (nap != 4 && nap != 16) || ms->smp.max_cpus != ms->smp.cpus) {
        error_report("zena-css-full requires TCG and 10 or 22 total CPUs");
        exit(1);
    }
    if (ms->ram_size != ZENA_FULL_RAM_SIZE ||
        ms->maxram_size != ms->ram_size) {
        error_report("zena-css-full requires 2 GiB AP RAM without hotplug");
        exit(1);
    }
    if (ms->firmware || ms->dtb) {
        error_report("zena-css-full integrated-runtime uses an AP Linux "
                     "-kernel and generated DT; -bios/-dtb are unsupported");
        exit(1);
    }
    if (!qtest_enabled() &&
        (!ms->kernel_filename || !s->rse_firmware || !s->rse_ns_firmware ||
         !s->scp_firmware || !s->zephyr_firmware)) {
        error_report("zena-css-full integrated-runtime requires -kernel, "
                     "rse-firmware, rse-ns-firmware, scp-firmware and "
                     "zephyr-firmware");
        exit(1);
    }

    error_setg(&s->migration_blocker,
               "zena-css-full migration is not supported");
    migrate_add_blocker(&s->migration_blocker, &error_fatal);

    s->ap_root = object_new(TYPE_CONTAINER);
    object_property_add_child(OBJECT(s), "ap", s->ap_root);
    object_unref(s->ap_root);
    memory_region_init(&s->si_root, OBJECT(s), "zena-full.si", 1ULL << 40);
    memory_region_init(&s->rse_root, OBJECT(s), "zena-full.rse", 1ULL << 32);

    s->ap = zena_ap_create(ms, s->ap_root, get_system_memory(), nap, 0, true);
    s->si = zena_si_create(OBJECT(s), &s->si_root, nap, nap / 4, 1,
                           s->scp_firmware, s->zephyr_firmware, false);
    /* Development-only shared payload storage; both views share SI SRAM. */
    memory_region_init_alias(&s->ap_si_mailbox, OBJECT(s), "ap-si-mailbox",
                             &s->si_root, 0x40000000, 0x1000);
    memory_region_add_subregion(get_system_memory(), 0x180000,
                                &s->ap_si_mailbox);
    s->rse = zena_rse_create(OBJECT(s), &s->rse_root, nap / 4 + 2, 3,
                             s->rse_firmware, s->rse_ns_firmware);
    assert(CPU(zena_rse_get_cpu(s->rse))->cpu_index == nap + 5);
    assert(qemu_get_cpu(nap + 5));
    assert(!qemu_get_cpu(nap + 6));

    zena_full_create_mailboxes(s);

    /* Explicit development exports; this does not model NI APU programming. */
    s->fabric = zena_fabric_create(OBJECT(s));
    zena_fabric_export(s->fabric, "ap-dram", 0x80000000,
                       get_system_memory(), 0x80000000, 2 * GiB,
                       ZENA_FABRIC_SECURE | ZENA_FABRIC_NONSECURE);
    zena_fabric_export(s->fabric, "si-cl0-llram", 0x4000120000000ULL,
                       &s->si_root, 0x120000000ULL, 8 * MiB,
                       ZENA_FABRIC_SECURE);
    zena_fabric_export(s->fabric, "si-cl1-llram", 0x4000140000000ULL,
                       &s->si_root, 0x140000000ULL, 8 * MiB,
                       ZENA_FABRIC_SECURE);
    zena_fabric_export(s->fabric, "si-sram0", 0x4000040000000ULL,
                       &s->si_root, 0x40000000, 8 * MiB,
                       ZENA_FABRIC_SECURE | ZENA_FABRIC_NONSECURE);
    zena_fabric_export(s->fabric, "si-sram1", 0x4000048000000ULL,
                       &s->si_root, 0x48000000, 8 * MiB,
                       ZENA_FABRIC_SECURE);
    zena_fabric_export(s->fabric, "si-uart0", 0x400002a400000ULL,
                       &s->si_root, 0x2a400000, 0x1000,
                       ZENA_FABRIC_SECURE);
    zena_rse_register_reset_device(s->rse, DEVICE(zena_rse_atu_create(
        OBJECT(s), &s->rse_root, s->fabric, zena_rse_get_irq(s->rse, 39))));

    /* All other CPUs exist here: AP boot must stay inside its domain. */
    zena_ap_load_kernel(s->ap);
}

static char *zena_full_get_mode(Object *obj, Error **errp)
{
    return g_strdup("integrated-runtime");
}

static void zena_full_set_mode(Object *obj, const char *value, Error **errp)
{
    if (strcmp(value, "integrated-runtime")) {
        error_setg(errp, "zena-css-full only supports boot-mode="
                   "integrated-runtime; the RSE ROM boot chain is unsupported");
    }
}

#define ZENA_FULL_FIRMWARE_PROPERTY(name, member)                           \
    static char *zena_full_get_##name(Object *obj, Error **errp)            \
    {                                                                    \
        return g_strdup(ZENA_FULL_MACHINE(obj)->member);                  \
    }                                                                    \
    static void zena_full_set_##name(Object *obj, const char *value,        \
                                      Error **errp)                        \
    {                                                                    \
        ZenaFullState *s = ZENA_FULL_MACHINE(obj);                         \
        g_free(s->member);                                                \
        s->member = g_strdup(value);                                      \
    }

ZENA_FULL_FIRMWARE_PROPERTY(rse, rse_firmware)
ZENA_FULL_FIRMWARE_PROPERTY(rse_ns, rse_ns_firmware)
ZENA_FULL_FIRMWARE_PROPERTY(scp, scp_firmware)
ZENA_FULL_FIRMWARE_PROPERTY(zephyr, zephyr_firmware)

static void zena_full_instance_init(Object *obj)
{
    MACHINE(obj)->smp.cores = 22;
}

static void zena_full_finalize(Object *obj)
{
    ZenaFullState *s = ZENA_FULL_MACHINE(obj);

    migrate_del_blocker(&s->migration_blocker);
    zena_ap_destroy(s->ap);
    g_free(s->rse_firmware);
    g_free(s->rse_ns_firmware);
    g_free(s->scp_firmware);
    g_free(s->zephyr_firmware);
}

static void zena_full_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const cpus[] = {
        ARM_CPU_TYPE_NAME("cortex-a720ae"), NULL,
    };

    mc->desc = "Zena CSS AP/RSE/SI integrated runtime development";
    mc->init = zena_full_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a720ae");
    mc->valid_cpu_types = cpus;
    mc->default_cpus = mc->max_cpus = 22;
    mc->min_cpus = 10;
    mc->default_ram_size = ZENA_FULL_RAM_SIZE;
    mc->default_ram_id = "zena-css-full.ap-ram";
    mc->minimum_page_bits = 10;
    mc->no_cdrom = true;
    mc->block_default_type = IF_NONE;
    mc->smp_parse = zena_full_parse_smp;
    mc->possible_cpu_arch_ids = zena_full_possible_cpus;
    mc->cpu_index_to_instance_props = zena_full_cpu_props;
    object_class_property_add_str(oc, "boot-mode", zena_full_get_mode,
                                   zena_full_set_mode);
    object_class_property_add_str(oc, "rse-firmware", zena_full_get_rse,
                                   zena_full_set_rse);
    object_class_property_add_str(oc, "rse-ns-firmware", zena_full_get_rse_ns,
                                   zena_full_set_rse_ns);
    object_class_property_add_str(oc, "scp-firmware", zena_full_get_scp,
                                   zena_full_set_scp);
    object_class_property_add_str(oc, "zephyr-firmware", zena_full_get_zephyr,
                                   zena_full_set_zephyr);
}

static const TypeInfo zena_full_type = {
    .name = TYPE_ZENA_FULL_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(ZenaFullState),
    .instance_init = zena_full_instance_init,
    .instance_finalize = zena_full_finalize,
    .class_init = zena_full_class_init,
};

static void zena_full_register_types(void)
{
    type_register_static(&zena_full_type);
}

type_init(zena_full_register_types)
