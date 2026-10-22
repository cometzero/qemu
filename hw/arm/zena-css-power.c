/*
 * Synthetic SCMI service for local AP Linux power-policy development.
 * No SCP firmware, physical frequency, voltage or temperature is emulated.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "qemu/module.h"
#include "qemu/cutils.h"
#include "hw/core/irq.h"
#include "hw/arm/zena-css-power.h"
#include "hw/arm/bsa.h"
#include "hw/arm/fdt.h"
#include "hw/misc/arm-mhuv3.h"
#include "system/device_tree.h"
#include "migration/vmstate.h"
#include "trace.h"
#include <libfdt.h>

#define TYPE_ZENA_SCMI "zena-scmi"
OBJECT_DECLARE_SIMPLE_TYPE(ZenaSCMIState, ZENA_SCMI)
#define DOMAINS 4
#define TX_BASE 0x2a000000
#define RX_BASE 0x2a010000
#define SHMEM_BASE 0x2a020000
#define TX_SPI 60
#define RX_SPI 61
#define SHMEM_SIZE 0x1000

struct ZenaSCMIState {
    SysBusDevice parent_obj;
    MemoryRegion shmem;
    ARMMHUv3State *tx, *rx;
    unsigned domains;
    uint32_t level[DOMAINS], minimum[DOMAINS], maximum[DOMAINS];
    uint32_t config[DOMAINS];
    int64_t temperature[DOMAINS];
};

static const uint32_t levels[] = { 1800, 2000, 2500 };
static const uint32_t costs[] = { 501, 715, 1116 }; /* Abstract, not mW. */

static bool valid_level(uint32_t level)
{
    return level == 1800 || level == 2000 || level == 2500;
}

static bool supported(unsigned proto, unsigned cmd)
{
    switch (proto) {
    case 0x10:
        return cmd <= 7;
    case 0x13:
        return cmd <= 8;
    case 0x15:
        return cmd <= 3 || cmd == 6 || cmd == 9 || cmd == 10;
    default:
        return false;
    }
}

/* Response payload excludes status and header, all fields little-endian. */
static int scmi_command(ZenaSCMIState *s, unsigned proto, unsigned cmd,
                        const uint8_t *in, unsigned len, uint8_t *out,
                        unsigned *outlen)
{
    uint32_t id = len >= 4 ? ldl_le_p(in) : 0;
    uint32_t arg = len >= 8 ? ldl_le_p(in + 4) : 0;
    unsigned expected = 0;

    if (!supported(proto, cmd)) {
        return -1; /* NOT_SUPPORTED */
    }
    if (cmd == 2 || (proto == 0x10 && cmd >= 6) ||
        (proto != 0x10 && cmd >= 3)) {
        expected = 4;
    }
    if ((proto == 0x13 && (cmd == 4 || cmd == 7)) ||
        (proto == 0x15 && (cmd == 6 || cmd == 10))) {
        expected = 8;
    }
    if (proto == 0x13 && cmd == 5) {
        expected = 12;
    }
    if (len != expected) {
        return -2; /* INVALID_PARAMETERS */
    }
    *outlen = 4;
    if (cmd == 0) {
        stl_le_p(out, proto == 0x10 ? 0x20000 : 0x30000);
        return 0;
    }
    if (cmd == 2) {
        stl_le_p(out, 0);
        return supported(proto, id) ? 0 : -4;
    }
    if (cmd == 1) {
        stl_le_p(out, proto == 0x10 ? 0x102 : s->domains);
        *outlen = proto == 0x10 ? 4 : 16;
        return 0;
    }
    if (proto == 0x10) {
        switch (cmd) {
        case 3:
        case 4:
            pstrcpy((char *)out, 16, "Zena synthetic");
            *outlen = 16;
            break;
        case 5:
            stl_le_p(out, 1);
            break;
        case 6:
            if (id > 2) {
                return -5;
            }
            stl_le_p(out, 2 - id);
            out[4] = id == 0 ? 0x13 : 0x15;
            out[5] = 0x15;
            *outlen = 8;
            break;
        case 7:
            if (id != 0 && id != 1 && id != UINT32_MAX) {
                return -5;
            }
            stl_le_p(out, id == UINT32_MAX ? 1 : id);
            pstrcpy((char *)out + 4, 16, "Linux");
            *outlen = 20;
            break;
        }
        return 0;
    }
    if (id >= s->domains) {
        return -4; /* NOT_FOUND */
    }
    if (proto == 0x13) {
        switch (cmd) {
        case 3:
            stl_le_p(out, (1U << 31) | (1U << 30));
            stl_le_p(out + 4, 0);
            stl_le_p(out + 8, 2000000);
            stl_le_p(out + 12, 2000);
            snprintf((char *)out + 16, 16, "cluster%u", id % DOMAINS);
            *outlen = 32;
            break;
        case 4:
            if (arg >= ARRAY_SIZE(levels)) {
                return -5;
            }
            stl_le_p(out, ARRAY_SIZE(levels) - arg);
            for (unsigned i = arg; i < ARRAY_SIZE(levels); i++) {
                uint8_t *opp = out + 4 + (i - arg) * 12;
                stl_le_p(opp, levels[i]);
                stl_le_p(opp + 4, costs[i]);
                stl_le_p(opp + 8, 1200);
            }
            *outlen = 4 + (ARRAY_SIZE(levels) - arg) * 12;
            break;
        case 5:
            if (!valid_level(arg) || !valid_level(ldl_le_p(in + 8)) ||
                arg < ldl_le_p(in + 8)) {
                return -2;
            }
            s->maximum[id] = arg;
            s->minimum[id] = ldl_le_p(in + 8);
            s->level[id] = CLAMP(s->level[id], s->minimum[id], s->maximum[id]);
            *outlen = 0;
            break;
        case 6:
            stl_le_p(out, s->maximum[id]);
            stl_le_p(out + 4, s->minimum[id]);
            *outlen = 8;
            break;
        case 7:
            if (!valid_level(arg) || arg < s->minimum[id] ||
                arg > s->maximum[id]) {
                return -2;
            }
            s->level[id] = arg;
            trace_zena_scmi_level(id, arg);
            *outlen = 0;
            break;
        case 8:
            stl_le_p(out, s->level[id]);
            break;
        }
    } else {
        switch (cmd) {
        case 3:
            stl_le_p(out, 1 | ((s->domains - id - 1) << 16));
            stl_le_p(out + 4, id);
            stl_le_p(out + 8, 0);
            stl_le_p(out + 12, (29 << 11) | 2); /* -3, Celsius. */
            snprintf((char *)out + 16, 16, "cluster%u", id % DOMAINS);
            *outlen = 32;
            break;
        case 6:
            if (arg) {
                return -2; /* Only synchronous scalar reads. */
            }
            if (!(s->config[id] & 1)) {
                return -3;
            }
            stq_le_p(out, s->temperature[id]);
            *outlen = 8;
            break;
        case 9:
            stl_le_p(out, s->config[id]);
            break;
        case 10:
            if (arg & ~1U) {
                return -2;
            }
            s->config[id] = arg;
            *outlen = 0;
            break;
        }
    }
    return 0;
}

static void scmi_request(void *opaque, int n, int level)
{
    ZenaSCMIState *s = opaque;
    uint8_t *mem = memory_region_get_ram_ptr(&s->shmem);
    uint8_t out[128] = {};
    unsigned outlen = 0;
    uint32_t header, length;
    int status;

    if (!level) {
        return;
    }
    header = ldl_le_p(mem + 24);
    length = ldl_le_p(mem + 20);
    if (length < 4 || length > 128 || (header & 0x300)) {
        status = -2;
    } else {
        status = scmi_command(s, (header >> 10) & 0xff, header & 0xff,
                              mem + 28, length - 4, out, &outlen);
    }
    if (status) {
        outlen = 0;
    }
    stl_le_p(mem + 28, status);
    memcpy(mem + 32, out, outlen);
    stl_le_p(mem + 20, 8 + outlen);
    stl_le_p(mem + 4, 1);
    trace_zena_scmi_command((header >> 10) & 0xff, header & 0xff, status);
    arm_mhuv3_doorbell(s->tx, false);
    if (ldl_le_p(mem + 16) & 1) {
        arm_mhuv3_doorbell(s->rx, true);
    }
}

static void scmi_reset(DeviceState *dev)
{
    ZenaSCMIState *s = ZENA_SCMI(dev);

    memset(memory_region_get_ram_ptr(&s->shmem), 0, SHMEM_SIZE);
    stl_le_p(memory_region_get_ram_ptr(&s->shmem) + 4, 1);
    for (unsigned i = 0; i < DOMAINS; i++) {
        s->level[i] = 2000;
        s->minimum[i] = 1800;
        s->maximum[i] = 2500;
        s->config[i] = 1;
        s->temperature[i] = 40000;
    }
}

static void temperature_get(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    int64_t value = ZENA_SCMI(obj)->temperature[GPOINTER_TO_UINT(opaque)];
    visit_type_int64(v, name, &value, errp);
}

static void temperature_set(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    int64_t value;
    unsigned id = GPOINTER_TO_UINT(opaque);

    if (!visit_type_int64(v, name, &value, errp)) {
        return;
    }
    if (value < -40000 || value > 150000) {
        error_setg(errp, "synthetic temperature must be -40000..150000 mC");
        return;
    }
    ZENA_SCMI(obj)->temperature[id] = value;
    trace_zena_scmi_temperature(id, value);
}

static void scmi_init(Object *obj)
{
    ZenaSCMIState *s = ZENA_SCMI(obj);

    memory_region_init_ram(&s->shmem, obj, "scmi.shmem", SHMEM_SIZE,
                           &error_fatal);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->shmem);
    qdev_init_gpio_in(DEVICE(obj), scmi_request, 1);
    for (unsigned i = 0; i < DOMAINS; i++) {
        g_autofree char *name = g_strdup_printf("temperature%u", i);
        object_property_add(obj, name, "int", &int_type_info, temperature_get,
                            temperature_set, NULL, GUINT_TO_POINTER(i));
    }
}

static const VMStateDescription scmi_vmstate = {
    .name = TYPE_ZENA_SCMI,
    .unmigratable = true,
};

static void scmi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    device_class_set_legacy_reset(dc, scmi_reset);
    dc->vmsd = &scmi_vmstate;
}

static const TypeInfo scmi_type = {
    .name = TYPE_ZENA_SCMI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaSCMIState),
    .instance_init = scmi_init,
    .class_init = scmi_class_init,
};

static void scmi_register(void)
{
    type_register_static(&scmi_type);
}

type_init(scmi_register);

void zena_css_power_create(MachineState *ms, Object *parent, MemoryRegion *root,
                           DeviceState *gic, unsigned ncpu)
{
    DeviceState *dev = qdev_new(TYPE_ZENA_SCMI);
    ZenaSCMIState *s = ZENA_SCMI(dev);
    void *fdt = ms->fdt;
    uint32_t mhu_ph[2], perf_ph, sensor_ph, shmem_ph;
    const char *scmi = "/firmware/scmi";
    const char *perf = "/firmware/scmi/protocol@13";
    const char *sensor = "/firmware/scmi/protocol@15";
    const char *shmem = "/scmi-shmem@2a020000";

    object_property_add_child(parent, "scmi", OBJECT(dev));
    s->domains = ncpu / 4;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(root, SHMEM_BASE, &s->shmem);
    for (unsigned i = 0; i < 2; i++) {
        DeviceState *mhu = qdev_new(TYPE_ARM_MHUV3);
        unsigned addr = i ? RX_BASE : TX_BASE;
        g_autofree char *name = g_strdup_printf("scmi-mhu%u", i);
        g_autofree char *node = g_strdup_printf("/mailbox@%x", addr);

        object_property_add_child(parent, name, OBJECT(mhu));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(mhu), &error_fatal);
        memory_region_add_subregion(root, addr,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(mhu), i));
        sysbus_connect_irq(SYS_BUS_DEVICE(mhu), i,
                            qdev_get_gpio_in(gic, i ? RX_SPI : TX_SPI));
        if (i) {
            s->rx = ARM_MHUV3(mhu);
        } else {
            s->tx = ARM_MHUV3(mhu);
            sysbus_connect_irq(SYS_BUS_DEVICE(mhu), 1,
                                qdev_get_gpio_in(dev, 0));
        }
        mhu_ph[i] = qemu_fdt_alloc_phandle(fdt);
        qemu_fdt_add_subnode(fdt, node);
        qemu_fdt_setprop_string(fdt, node, "compatible", "arm,mhuv3");
        qemu_fdt_setprop_sized_cells(fdt, node, "reg", 2, addr, 2, 0x10000);
        qemu_fdt_setprop_cell(fdt, node, "phandle", mhu_ph[i]);
        qemu_fdt_setprop_cell(fdt, node, "#mbox-cells", 3);
        qemu_fdt_setprop_cells(fdt, node, "interrupts", GIC_FDT_IRQ_TYPE_SPI,
                               i ? RX_SPI : TX_SPI, GIC_FDT_IRQ_FLAGS_LEVEL_HI);
        /* SCMI owns TX completion; only RX uses the combined IRQ. */
        qemu_fdt_setprop_string(fdt, node, "interrupt-names",
                                i ? "combined" : "pbx-dbch-xfer-ack-0");
    }
    shmem_ph = qemu_fdt_alloc_phandle(fdt);
    perf_ph = qemu_fdt_alloc_phandle(fdt);
    sensor_ph = qemu_fdt_alloc_phandle(fdt);
    qemu_fdt_add_subnode(fdt, shmem);
    qemu_fdt_setprop_string(fdt, shmem, "compatible", "arm,scmi-shmem");
    qemu_fdt_setprop_sized_cells(fdt, shmem, "reg",
                                2, SHMEM_BASE, 2, SHMEM_SIZE);
    qemu_fdt_setprop_cell(fdt, shmem, "phandle", shmem_ph);
    qemu_fdt_add_subnode(fdt, "/firmware");
    qemu_fdt_add_subnode(fdt, scmi);
    qemu_fdt_setprop_string(fdt, scmi, "compatible", "arm,scmi");
    qemu_fdt_setprop_cell(fdt, scmi, "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, scmi, "#size-cells", 0);
    qemu_fdt_setprop_cells(fdt, scmi, "mboxes",
                           mhu_ph[0], 0, 0, 0, mhu_ph[1], 0, 0, 0);
    qemu_fdt_setprop(fdt, scmi, "mbox-names", "tx\0tx_reply", 12);
    qemu_fdt_setprop_cell(fdt, scmi, "shmem", shmem_ph);
    qemu_fdt_add_subnode(fdt, perf);
    qemu_fdt_setprop_cell(fdt, perf, "reg", 0x13);
    qemu_fdt_setprop_cell(fdt, perf, "#clock-cells", 1);
    qemu_fdt_setprop_cell(fdt, perf, "phandle", perf_ph);
    qemu_fdt_add_subnode(fdt, sensor);
    qemu_fdt_setprop_cell(fdt, sensor, "reg", 0x15);
    qemu_fdt_setprop_cell(fdt, sensor, "#thermal-sensor-cells", 1);
    qemu_fdt_setprop_cell(fdt, sensor, "phandle", sensor_ph);
    for (unsigned i = 0; i < ncpu; i++) {
        g_autofree char *cpu = g_strdup_printf("/cpus/cpu@%x",
                                                (i / 4 << 16) | (i % 4 << 8));
        qemu_fdt_setprop_cells(fdt, cpu, "clocks", perf_ph, i / 4);
        qemu_fdt_setprop_cell(fdt, cpu, "#cooling-cells", 2);
    }
    qemu_fdt_add_subnode(fdt, "/thermal-zones");
    for (unsigned i = 0; i < s->domains; i++) {
        g_autofree char *zone = g_strdup_printf(
            "/thermal-zones/cluster%u-thermal", i);
        g_autofree char *trips = g_strdup_printf("%s/trips", zone);
        g_autofree char *trip = g_strdup_printf("%s/passive", trips);
        g_autofree char *maps = g_strdup_printf("%s/cooling-maps", zone);
        g_autofree char *map = g_strdup_printf("%s/map0", maps);
        g_autofree char *cpu = g_strdup_printf("/cpus/cpu@%x", i << 16);
        uint32_t cpu_ph = fdt_get_phandle(fdt, fdt_path_offset(fdt, cpu));
        uint32_t trip_ph = qemu_fdt_alloc_phandle(fdt);

        qemu_fdt_add_subnode(fdt, zone);
        qemu_fdt_setprop_cell(fdt, zone, "polling-delay", 100);
        qemu_fdt_setprop_cell(fdt, zone, "polling-delay-passive", 100);
        qemu_fdt_setprop_cells(fdt, zone, "thermal-sensors", sensor_ph, i);
        qemu_fdt_add_subnode(fdt, trips);
        qemu_fdt_add_subnode(fdt, trip);
        qemu_fdt_setprop_cell(fdt, trip, "phandle", trip_ph);
        qemu_fdt_setprop_string(fdt, trip, "type", "passive");
        qemu_fdt_setprop_cell(fdt, trip, "temperature", 75000);
        qemu_fdt_setprop_cell(fdt, trip, "hysteresis", 5000);
        qemu_fdt_add_subnode(fdt, maps);
        qemu_fdt_add_subnode(fdt, map);
        qemu_fdt_setprop_cell(fdt, map, "trip", trip_ph);
        qemu_fdt_setprop_cells(fdt, map, "cooling-device", cpu_ph, 0, 2);
    }
}
