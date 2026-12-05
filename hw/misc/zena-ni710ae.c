/*
 * Zena SI NI-710AE discovery and APU configuration state.
 *
 * Topology: FVP RD-Aspen Cfg2 reset discovery, including dormant clock domains.
 * Register protocol: Arm NI-710AE TRM 102756_0001_04, sections 16.5-16.10.
 * Confirmed board requester ports can attach an APU transaction filter.
 * APU faults can report to a board-connected NI-local FMU.
 * PMU and interconnect timing are not modeled.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/bswap.h"
#include "hw/misc/zena-ni710ae.h"
#include "hw/misc/zena-ni710ae-fmu.h"
#include "qapi/error.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(ZenaNI710AE, ZENA_NI710AE)
#define TYPE_ZENA_NI_APU_FILTER "zena-ni710ae-apu-filter"
#define NI_ADDRESS_SIZE (1ULL << 52)

typedef struct NIAPUFilter {
    IOMMUMemoryRegion iommu;
    ZenaNI710AE *ni;
    unsigned apu;
    int output_secure; /* -1 uses incoming transaction attributes. */
    uint32_t node_id;
    int apuid; /* Immutable per path; -1 means the identity is unknown. */
    MemoryRegion blocked;
    AddressSpace downstream, blocked_as;
} NIAPUFilter;

typedef struct NINode {
    uint32_t offset;
    uint8_t words;
    uint32_t value[28];
} NINode;

typedef struct NIAPU {
    uint32_t offset;
    uint8_t regions;
} NIAPU;

static const NINode primary_nodes[] = {
    { 0x00000, 3, {
        0x0, 0x1, 0x1000,
    } },
    { 0x01000, 3, {
        0x1, 0x1, 0x2000,
    } },
    { 0x02000, 7, {
        0x2, 0x5, 0x3000, 0xe000, 0x12000, 0x16000, 0x1c000,
    } },
    { 0x03000, 10, {
        0x3, 0x8, 0x4000, 0x6000, 0x7000, 0x9000, 0xa000, 0xb000,
        0xc000, 0xd000,
    } },
    { 0x04000, 12, {
        0x4, 0x52, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x5000,
    } },
    { 0x06000, 10, {
        0x10004, 0x52, 0x0, 0x0, 0x0, 0x1, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x07000, 12, {
        0x20004, 0x52, 0x0, 0x0, 0x0, 0x2, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x8000,
    } },
    { 0x09000, 10, {
        0x30004, 0x52, 0x0, 0x0, 0x0, 0x3, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0a000, 10, {
        0x40005, 0x52, 0x0, 0x0, 0x0, 0x4, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0b000, 10, {
        0x60005, 0x52, 0x0, 0x0, 0x0, 0x6, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0c000, 10, {
        0x160009, 0x4, 0x0, 0x0, 0x0, 0x16, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0d000, 1, {
        0x280006,
    } },
    { 0x0e000, 5, {
        0x10003, 0x3, 0xf000, 0x10000, 0x11000,
    } },
    { 0x0f000, 10, {
        0x40004, 0x52, 0x0, 0x0, 0x0, 0x4, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x10000, 10, {
        0x190009, 0x1, 0x0, 0x0, 0x0, 0x19, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x11000, 1, {
        0x290006,
    } },
    { 0x12000, 5, {
        0x20003, 0x3, 0x13000, 0x14000, 0x15000,
    } },
    { 0x13000, 10, {
        0x80005, 0x52, 0x0, 0x0, 0x0, 0x8, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x14000, 10, {
        0x1a0009, 0x1, 0x0, 0x0, 0x0, 0x1a, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x15000, 1, {
        0x2a0006,
    } },
    { 0x16000, 6, {
        0x30003, 0x4, 0x17000, 0x19000, 0x1a000, 0x1b000,
    } },
    { 0x17000, 12, {
        0x60004, 0x52, 0x0, 0x0, 0x0, 0x6, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x18000,
    } },
    { 0x19000, 10, {
        0xc0005, 0x52, 0x0, 0x0, 0x0, 0xc, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x1a000, 10, {
        0x1d0009, 0x1, 0x0, 0x0, 0x0, 0x1d, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x1b000, 1, {
        0x2b0006,
    } },
    { 0x1c000, 28, {
        0x40003, 0x1a, 0x1d000, 0x1f000, 0x21000, 0x23000, 0x24000, 0x25000,
        0x26000, 0x27000, 0x28000, 0x29000, 0x2a000, 0x2b000, 0x2c000, 0x2d000,
        0x2f000, 0x31000, 0x32000, 0x33000, 0x34000, 0x35000, 0x36000, 0x37000,
        0x38000, 0x39000, 0x3a000, 0x3b000,
    } },
    { 0x1d000, 12, {
        0x50004, 0x52, 0x0, 0x0, 0x0, 0x5, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x1e000,
    } },
    { 0x1f000, 12, {
        0x70004, 0x52, 0x0, 0x0, 0x0, 0x7, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x20000,
    } },
    { 0x21000, 12, {
        0x80004, 0x52, 0x0, 0x0, 0x0, 0x8, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x22000,
    } },
    { 0x23000, 10, {
        0x5, 0x52, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x24000, 10, {
        0x10005, 0x52, 0x0, 0x0, 0x0, 0x1, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x25000, 10, {
        0x20005, 0x52, 0x0, 0x0, 0x0, 0x2, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x26000, 10, {
        0x30005, 0x52, 0x0, 0x0, 0x0, 0x3, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x27000, 10, {
        0x50005, 0x52, 0x0, 0x0, 0x0, 0x5, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x28000, 10, {
        0x70005, 0x52, 0x0, 0x0, 0x0, 0x7, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x29000, 10, {
        0x90005, 0x52, 0x0, 0x0, 0x0, 0x9, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x2a000, 10, {
        0xa0005, 0x52, 0x0, 0x0, 0x0, 0xa, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x2b000, 10, {
        0xb0005, 0x52, 0x0, 0x0, 0x0, 0xb, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x2c000, 10, {
        0xd0005, 0x52, 0x0, 0x0, 0x0, 0xd, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x2d000, 12, {
        0xe0005, 0x52, 0x0, 0x0, 0x0, 0xe, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x2e000,
    } },
    { 0x2f000, 12, {
        0xf0005, 0x52, 0x0, 0x0, 0x0, 0xf, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x30000,
    } },
    { 0x31000, 10, {
        0x100005, 0x52, 0x0, 0x0, 0x0, 0x10, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x32000, 10, {
        0x110009, 0x2, 0x0, 0x0, 0x0, 0x11, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x33000, 10, {
        0x120009, 0x3, 0x0, 0x0, 0x0, 0x12, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x34000, 10, {
        0x130009, 0x3, 0x0, 0x0, 0x0, 0x13, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x35000, 10, {
        0x140009, 0x8, 0x0, 0x0, 0x0, 0x14, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x36000, 10, {
        0x150009, 0x2, 0x0, 0x0, 0x0, 0x15, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x37000, 10, {
        0x170009, 0x4, 0x0, 0x0, 0x0, 0x17, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x38000, 10, {
        0x180009, 0x1, 0x0, 0x0, 0x0, 0x18, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x39000, 10, {
        0x1b0009, 0x1, 0x0, 0x0, 0x0, 0x1b, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x3a000, 10, {
        0x1c0009, 0x1, 0x0, 0x0, 0x0, 0x1c, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x3b000, 1, {
        0x2c0006,
    } },
};

static const NIAPU primary_apus[] = {
    { 0x05000, 8 },
    { 0x08000, 8 },
    { 0x18000, 32 },
    { 0x1e000, 8 },
    { 0x20000, 8 },
    { 0x22000, 8 },
    { 0x2e000, 16 },
    { 0x30000, 16 },
};

static const NINode secondary_nodes[] = {
    { 0x00000, 3, {
        0x0, 0x1, 0x1000,
    } },
    { 0x01000, 3, {
        0x1, 0x1, 0x2000,
    } },
    { 0x02000, 3, {
        0x2, 0x1, 0x3000,
    } },
    { 0x03000, 7, {
        0x3, 0x5, 0x4000, 0x5000, 0x7000, 0x8000, 0x9000,
    } },
    { 0x04000, 10, {
        0x4, 0x52, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x05000, 12, {
        0x10004, 0x52, 0x0, 0x0, 0x0, 0x1, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x6000,
    } },
    { 0x07000, 10, {
        0x5, 0x52, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x08000, 10, {
        0x10009, 0x2, 0x0, 0x0, 0x0, 0x1, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x09000, 1, {
        0x50006,
    } },
};

static const NIAPU secondary_apus[] = {
    { 0x06000, 4 },
};

static const NINode mhu_nodes[] = {
    { 0x00000, 3, {
        0x0, 0x1, 0x1000,
    } },
    { 0x01000, 3, {
        0x1, 0x1, 0x2000,
    } },
    { 0x02000, 4, {
        0x2, 0x2, 0x3000, 0x7000,
    } },
    { 0x03000, 4, {
        0x3, 0x2, 0x4000, 0x6000,
    } },
    { 0x04000, 12, {
        0x40004, 0x52, 0x0, 0x0, 0x0, 0x4, 0x0, 0x0,
        0x0, 0x1, 0x0, 0x5000,
    } },
    { 0x06000, 1, {
        0x110006,
    } },
    { 0x07000, 18, {
        0x10003, 0x10, 0x8000, 0x9000, 0xa000, 0xb000, 0xc000, 0xd000,
        0xe000, 0xf000, 0x10000, 0x11000, 0x12000, 0x13000, 0x14000, 0x15000,
        0x16000, 0x17000,
    } },
    { 0x08000, 10, {
        0x4, 0x52, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x09000, 10, {
        0x10004, 0x52, 0x0, 0x0, 0x0, 0x1, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0a000, 10, {
        0x20004, 0x52, 0x0, 0x0, 0x0, 0x2, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0b000, 10, {
        0x30004, 0x52, 0x0, 0x0, 0x0, 0x3, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0c000, 10, {
        0x9, 0x6, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0d000, 10, {
        0x10009, 0x6, 0x0, 0x0, 0x0, 0x1, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0e000, 10, {
        0x20009, 0x6, 0x0, 0x0, 0x0, 0x2, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x0f000, 10, {
        0x30009, 0x6, 0x0, 0x0, 0x0, 0x3, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x10000, 10, {
        0x40009, 0x6, 0x0, 0x0, 0x0, 0x4, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x11000, 10, {
        0x50009, 0x6, 0x0, 0x0, 0x0, 0x5, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x12000, 10, {
        0x60009, 0x6, 0x0, 0x0, 0x0, 0x6, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x13000, 10, {
        0x70009, 0x6, 0x0, 0x0, 0x0, 0x7, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x14000, 10, {
        0x80009, 0x6, 0x0, 0x0, 0x0, 0x8, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x15000, 10, {
        0x90009, 0x6, 0x0, 0x0, 0x0, 0x9, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x16000, 10, {
        0xa0009, 0x6, 0x0, 0x0, 0x0, 0xa, 0x0, 0x0,
        0x0, 0x0,
    } },
    { 0x17000, 1, {
        0x120006,
    } },
};

static const NIAPU mhu_apus[] = {
    { 0x05000, 16 },
};

/* Reset topology of the RSE-managed Cfg2 NI configuration frames. */
static const NINode sysctrl_nodes[] = {
    { 0x00000, 3, { 0, 1, 0x1000 } },
    { 0x01000, 3, { 1, 1, 0x2000 } },
    { 0x02000, 6, { 2, 4, 0x3000, 0x13000, 0x16000, 0x1a000 } },
    { 0x03000, 16, { 3, 0xe, 0x4000, 0x5000, 0x6000, 0x7000, 0x8000, 0x9000,
        0xa000, 0xb000, 0xc000, 0xd000, 0xe000, 0x10000, 0x11000, 0x12000 } },
    { 0x04000, 10, { 4, 0x52 } },
    { 0x05000, 10, { 0x10004, 0x52, [5] = 1 } },
    { 0x06000, 10, { 5, 0x52 } },
    { 0x07000, 10, { 0x10005, 0x52, [5] = 1 } },
    { 0x08000, 10, { 0x20005, 0x52, [5] = 2 } },
    { 0x09000, 10, { 0x30005, 0x52, [5] = 3 } },
    { 0x0a000, 10, { 0x40005, 0x52, [5] = 4 } },
    { 0x0b000, 10, { 0x50005, 0x52, [5] = 5 } },
    { 0x0c000, 10, { 0x60005, 0x52, [5] = 6 } },
    { 0x0d000, 10, { 0x70005, 0x52, [5] = 7 } },
    { 0x0e000, 12, { 0x90005, 0x52, [5] = 9, [9] = 1, 0, 0xf000 } },
    { 0x10000, 10, { 0xa0005, 0x52, [5] = 10 } },
    { 0x11000, 10, { 0xb0005, 0x52, [5] = 11 } },
    { 0x12000, 1, { 0x110006 } },
    { 0x13000, 4, { 0x10003, 2, 0x14000, 0x15000 } },
    { 0x14000, 10, { 0x20004, 0x52, [5] = 2 } },
    { 0x15000, 1, { 0x120006 } },
    { 0x16000, 4, { 0x20003, 2, 0x17000, 0x19000 } },
    { 0x17000, 12, { 0x80005, 0x52, [5] = 8, [9] = 1, 0, 0x18000 } },
    { 0x19000, 1, { 0x130006 } },
    { 0x1a000, 4, { 0x30003, 2, 0x1b000, 0x1d000 } },
    { 0x1b000, 12, { 0xc0009, 1, [5] = 12, [9] = 1, 0, 0x1c000 } },
    { 0x1d000, 1, { 0x140006 } },
};

static const NIAPU sysctrl_apus[] = {
    { 0x0f000, 8 },
    { 0x18000, 8 },
    { 0x1c000, 8 },
};

static const NINode peripheral_nodes[] = {
    { 0x00000, 3, { 0, 1, 0x1000 } },
    { 0x01000, 3, { 1, 1, 0x2000 } },
    { 0x02000, 6, { 2, 4, 0x3000, 0x6000, 0xb000, 0xe000 } },
    { 0x03000, 4, { 3, 2, 0x4000, 0x5000 } },
    { 0x04000, 10, { 0x10009, 4, [5] = 1 } },
    { 0x05000, 1, { 0x60006 } },
    { 0x06000, 5, { 0x10003, 3, 0x7000, 0x9000, 0xa000 } },
    { 0x07000, 12, { 0x10004, 0x52, [5] = 1, [9] = 1, 0, 0x8000 } },
    { 0x09000, 10, { 5, 0x52 } },
    { 0x0a000, 1, { 0x70006 } },
    { 0x0b000, 4, { 0x20003, 2, 0xc000, 0xd000 } },
    { 0x0c000, 10, { 4, 0x52 } },
    { 0x0d000, 1, { 0x80006 } },
    { 0x0e000, 4, { 0x30003, 2, 0xf000, 0x10000 } },
    { 0x0f000, 10, { 0x20009, 5, [5] = 2 } },
    { 0x10000, 1, { 0x90006 } },
};

static const NIAPU peripheral_apus[] = {
    { 0x08000, 8 },
};

static const NINode dsu_nodes[] = {
    { 0x00000, 3, { 0, 1, 0x1000 } },
    { 0x01000, 3, { 1, 1, 0x2000 } },
    { 0x02000, 6, { 2, 4, 0x3000, 0x6000, 0xf000, 0x12000 } },
    { 0x03000, 4, { 3, 2, 0x4000, 0x5000 } },
    { 0x04000, 10, { 0x20009, 2, [5] = 2 } },
    { 0x05000, 1, { 0x80006 } },
    { 0x06000, 7, { 0x10003, 5, 0x7000, 0x8000, 0xa000, 0xc000, 0xe000 } },
    { 0x07000, 10, { 0x10004, 0x52, [5] = 1 } },
    { 0x08000, 12, { 5, 0x52, [9] = 1, 0, 0x9000 } },
    { 0x0a000, 12, { 0x10005, 0x52, [5] = 1, [9] = 1, 0, 0xb000 } },
    { 0x0c000, 12, { 0x30009, 1, [5] = 3, [9] = 1, 0, 0xd000 } },
    { 0x0e000, 1, { 0x90006 } },
    { 0x0f000, 4, { 0x20003, 2, 0x10000, 0x11000 } },
    { 0x10000, 10, { 0x20004, 0x52, [5] = 2 } },
    { 0x11000, 1, { 0xa0006 } },
    { 0x12000, 4, { 0x30003, 2, 0x13000, 0x14000 } },
    { 0x13000, 10, { 4, 0x52 } },
    { 0x14000, 1, { 0xb0006 } },
};

static const NIAPU dsu_apus[] = {
    { 0x09000, 8 },
    { 0x0b000, 8 },
    { 0x0d000, 8 },
};

static const NINode smd_nodes[] = {
    { 0x00000, 3, { 0, 1, 0x1000 } },
    { 0x01000, 3, { 1, 1, 0x2000 } },
    { 0x02000, 8, { 2, 6, 0x3000, 0x7000, 0xa000, 0x11000, 0x16000, 0x23000 } },
    { 0x03000, 5, { 3, 3, 0x4000, 0x5000, 0x6000 } },
    { 0x04000, 10, { 0x80009, 0xc, [5] = 8 } },
    { 0x05000, 10, { 0xc0009, 9, [5] = 12 } },
    { 0x06000, 1, { 0x150006 } },
    { 0x07000, 4, { 0x10003, 2, 0x8000, 0x9000 } },
    { 0x08000, 10, { 0xd0009, 3, [5] = 13 } },
    { 0x09000, 1, { 0x160006 } },
    { 0x0a000, 7, { 0x20003, 5, 0xb000, 0xd000, 0xe000, 0xf000, 0x10000 } },
    { 0x0b000, 12, { 0x20004, 0x52, [5] = 2, [9] = 1, 0, 0xc000 } },
    { 0x0d000, 10, { 0x10005, 0x52, [5] = 1 } },
    { 0x0e000, 10, { 0x20005, 0x52, [5] = 2 } },
    { 0x0f000, 10, { 0x90009, 0xa, [5] = 9 } },
    { 0x10000, 1, { 0x170006 } },
    { 0x11000, 5, { 0x30003, 3, 0x12000, 0x14000, 0x15000 } },
    { 0x12000, 12, { 0x30004, 0x52, [5] = 3, [9] = 1, 0, 0x13000 } },
    { 0x14000, 10, { 0x30005, 0x52, [5] = 3 } },
    { 0x15000, 1, { 0x180006 } },
    { 0x16000, 11, { 0x40003, 9, 0x17000, 0x18000, 0x19000, 0x1a000, 0x1c000,
        0x1e000, 0x1f000, 0x21000, 0x22000 } },
    { 0x17000, 10, { 4, 0x52 } },
    { 0x18000, 10, { 0x10004, 0x52, [5] = 1 } },
    { 0x19000, 10, { 0x50004, 0x52, [5] = 5 } },
    { 0x1a000, 12, { 5, 0x52, [9] = 1, 0, 0x1b000 } },
    { 0x1c000, 12, { 0x50005, 0x52, [5] = 5, [9] = 1, 0, 0x1d000 } },
    { 0x1e000, 10, { 0x60005, 0x52, [5] = 6 } },
    { 0x1f000, 12, { 0x70009, 1, [5] = 7, [9] = 1, 0, 0x20000 } },
    { 0x21000, 10, { 0xb0009, 2, [5] = 11 } },
    { 0x22000, 1, { 0x190006 } },
    { 0x23000, 6, { 0x50003, 4, 0x24000, 0x26000, 0x28000, 0x29000 } },
    { 0x24000, 12, { 0x40004, 0x52, [5] = 4, [9] = 1, 0, 0x25000 } },
    { 0x26000, 12, { 0x40005, 0x52, [5] = 4, [9] = 1, 0, 0x27000 } },
    { 0x28000, 10, { 0xa0009, 1, [5] = 10 } },
    { 0x29000, 1, { 0x1a0006 } },
};

static const NIAPU smd_apus[] = {
    { 0x0c000, 8 },
    { 0x13000, 8 },
    { 0x1b000, 8 },
    { 0x1d000, 8 },
    { 0x20000, 8 },
    { 0x25000, 8 },
    { 0x27000, 8 },
};

struct ZenaNI710AE {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    const NINode *nodes;
    const NIAPU *apus;
    unsigned num_nodes, num_apus;
    uint8_t pid4;
    uint32_t region[8][32][6];
    uint32_t control[8];
    GSList *filters;
    DeviceState *fmu;
};

void zena_ni710ae_set_fmu(DeviceState *dev, DeviceState *fmu)
{
    ZENA_NI710AE(dev)->fmu = fmu;
}

static MemTxResult ni_denied(NIAPUFilter *f)
{
    uint32_t control = f->ni->control[f->apu];

    if ((control & 2) && f->ni->fmu) {
        /* NI-710AE SMEN bit 10 is the endpoint APU safety mechanism. */
        zena_ni710ae_fmu_report(f->ni->fmu, f->node_id, 10);
    }
    return control & 4 ? MEMTX_ACCESS_ERROR : MEMTX_OK;
}

/* All configured regions are 4 KiB aligned in this integration. */
static IOMMUAccessFlags ni_permissions(NIAPUFilter *f, hwaddr addr, bool secure)
{
    ZenaNI710AE *s = f->ni;
    int match[2] = { -1, -1 };
    uint32_t *r, permissions;
    IOMMUAccessFlags result = IOMMU_NONE;

    if (f->output_secure >= 0) {
        secure = f->output_secure;
    }
    if (!(s->control[f->apu] & 1)) {
        return IOMMU_RW;
    }
    for (unsigned i = 0; i < s->apus[f->apu].regions; i++) {
        uint64_t base, limit;
        unsigned background;

        r = s->region[f->apu][i];
        base = ((uint64_t)r[1] << 32) | (r[0] & 0xfffff000U);
        limit = ((uint64_t)r[3] << 32) | r[2] | 0xfff;
        if (!(r[0] & 1) || addr < base || addr > limit) {
            continue;
        }
        background = (r[0] >> 1) & 1;
        if (match[background] >= 0) {
            return IOMMU_NONE; /* Same-type overlaps fault, even under FG. */
        }
        match[background] = i;
    }
    if (match[0] < 0 && match[1] < 0) {
        return IOMMU_NONE;
    }
    r = s->region[f->apu][match[0] >= 0 ? match[0] : match[1]];
    if (f->apuid < 0) {
        /* Unknown integration: only the identity-independent policy is safe. */
        if (r[2] & 15) {
            return IOMMU_NONE;
        }
        permissions = (r[4] >> 8) & 15;
    } else {
        bool matched = false;

        permissions = 0;
        for (unsigned i = 0; i < 4; i++) {
            uint32_t entity = r[4 + i / 2] >> (16 * (i % 2));

            if ((r[2] & (1U << i)) && (entity & 0xff) == (unsigned)f->apuid) {
                matched = true;
                permissions |= (entity >> 8) & 15;
            }
        }
        /* Entity zero supplies the default only when no valid ID matches. */
        if (!matched && !(r[2] & 1)) {
            permissions = (r[4] >> 8) & 15;
        }
    }
    if (permissions & (secure ? 8 : 4)) {
        result |= IOMMU_RO;
    }
    if (permissions & (secure ? 2 : 1)) {
        result |= IOMMU_WO;
    }
    return result;
}

static void ni_invalidate(ZenaNI710AE *s)
{
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = { .addr_mask = NI_ADDRESS_SIZE - 1, .perm = IOMMU_NONE },
    };

    for (GSList *it = s->filters; it; it = it->next) {
        NIAPUFilter *f = it->data;

        for (unsigned index = 0; index < 2; index++) {
            memory_region_notify_iommu(&f->iommu, index, event);
        }
    }
}

static MemTxResult ni_blocked_read(void *opaque, hwaddr addr, uint64_t *value,
                                   unsigned size, MemTxAttrs attrs)
{
    NIAPUFilter *f = opaque;

    *value = 0;
    if ((addr & 0xfff) + size > 4096) {
        unsigned first = 4096 - (addr & 0xfff);
        uint64_t upper;
        MemTxResult result = ni_blocked_read(opaque, addr, value, first, attrs);

        result |= ni_blocked_read(opaque, addr + first, &upper,
                                  size - first, attrs);
        *value |= upper << (first * 8);
        return result;
    }
    if (ni_permissions(f, addr, attrs.unspecified || attrs.secure) & IOMMU_RO) {
        uint8_t data[8] = { 0 };
        MemTxResult result = address_space_read(&f->downstream, addr, attrs,
                                                data, size);

        *value = ldq_le_p(data);
        return result;
    }
    return ni_denied(f);
}

static MemTxResult ni_blocked_write(void *opaque, hwaddr addr, uint64_t value,
                                    unsigned size, MemTxAttrs attrs)
{
    NIAPUFilter *f = opaque;

    if ((addr & 0xfff) + size > 4096) {
        unsigned first = 4096 - (addr & 0xfff);
        MemTxResult result = ni_blocked_write(opaque, addr, value, first,
                                              attrs);

        return result | ni_blocked_write(opaque, addr + first,
                                          value >> (first * 8), size - first,
                                          attrs);
    }
    if (ni_permissions(f, addr, attrs.unspecified || attrs.secure) & IOMMU_WO) {
        uint8_t data[8];

        stq_le_p(data, value);
        return address_space_write(&f->downstream, addr, attrs, data, size);
    }
    return ni_denied(f);
}

static const MemoryRegionOps ni_blocked_ops = {
    .read_with_attrs = ni_blocked_read,
    .write_with_attrs = ni_blocked_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8,
               .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8,
              .unaligned = true },
};

static IOMMUTLBEntry ni_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                  IOMMUAccessFlags flags, int index)
{
    NIAPUFilter *f = container_of(iommu, NIAPUFilter, iommu);
    IOMMUAccessFlags permissions = ni_permissions(f, addr, index == 0);
    IOMMUTLBEntry entry = {
        .target_as = &f->downstream,
        .iova = addr & ~0xfffULL,
        .translated_addr = addr & ~0xfffULL,
        .addr_mask = 0xfff,
        .perm = permissions,
    };

    /*
     * CPU IOTLB fills request both access types (IOMMU_NONE). A partial
     * permission needs per-transaction dispatch for silent read-zero/drop-write
     * responses. Full RW keeps direct RAM and instruction fetch available.
     */
    if (permissions != IOMMU_RW) {
        entry.target_as = &f->blocked_as;
        entry.perm = IOMMU_RW;
    }
    return entry;
}

static int ni_attrs_to_index(IOMMUMemoryRegion *iommu, MemTxAttrs attrs)
{
    /* APU permissions contain S/NS R/W, with no privilege permission bit. */
    return attrs.unspecified || attrs.secure ? 0 : 1;
}

static int ni_num_indexes(IOMMUMemoryRegion *iommu)
{
    return 2;
}

static uint64_t ni_min_page_size(IOMMUMemoryRegion *iommu)
{
    return 4096;
}

static const NINode *ni_node(ZenaNI710AE *s, hwaddr addr)
{
    for (unsigned i = 0; i < s->num_nodes; i++) {
        if (addr >= s->nodes[i].offset &&
            addr < s->nodes[i].offset + 4 * s->nodes[i].words) {
            return &s->nodes[i];
        }
    }
    return NULL;
}

static int ni_apu(ZenaNI710AE *s, hwaddr addr)
{
    for (unsigned i = 0; i < s->num_apus; i++) {
        if ((addr & ~0xfffULL) == s->apus[i].offset) {
            return i;
        }
    }
    return -1;
}

static MemTxResult ni_read(void *opaque, hwaddr addr, uint64_t *value,
                           unsigned size, MemTxAttrs attrs)
{
    ZenaNI710AE *s = opaque;
    const NINode *node;
    unsigned off = addr & 0xfff;
    int apu;

    *value = 0;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    /* Peripheral and component identification registers in the global page. */
    if (addr >= 0xfd0 && addr <= 0xffc) {
        static const uint8_t id[] = {
            0, 0, 0, 0, 0x3d, 0xb4, 0x1b, 0, 0x0d, 0xf0, 0x05, 0xb1,
        };

        *value = addr == 0xfd0 ? s->pid4 : id[(addr - 0xfd0) / 4];
        return MEMTX_OK;
    }
    node = ni_node(s, addr);
    if (node) {
        *value = node->value[(addr - node->offset) / 4];
        return MEMTX_OK;
    }
    apu = ni_apu(s, addr);
    if (apu < 0) {
        return MEMTX_ERROR;
    }
    if (off == 0xff8) {
        *value = s->control[apu];
    } else if (off == 0xffc) {
        *value = 1;
    } else if (off < s->apus[apu].regions * 32 && (off & 31) < 24) {
        *value = s->region[apu][off / 32][(off & 31) / 4];
    } else {
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult ni_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size, MemTxAttrs attrs)
{
    ZenaNI710AE *s = opaque;
    unsigned off = addr & 0xfff;
    uint32_t *region;
    int apu;

    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if ((addr >= 0xfd0 && addr <= 0xffc) || ni_node(s, addr)) {
        return MEMTX_OK; /* Read-only discovery. */
    }
    apu = ni_apu(s, addr);
    if (apu < 0) {
        return MEMTX_ERROR;
    }
    if (off == 0xffc) {
        return MEMTX_OK;
    }
    if (off == 0xff8) {
        /* APU enable is sticky; 4KiB granularity is a read-only strap. */
        s->control[apu] = 8 | (s->control[apu] & 1) | (value & 7);
        ni_invalidate(s);
        return MEMTX_OK;
    }
    if (off >= s->apus[apu].regions * 32 || (off & 31) >= 24) {
        return MEMTX_ERROR;
    }
    region = s->region[apu][off / 32];
    if (region[0] & 4) {
        return MEMTX_OK; /* Every register of a locked region is immutable. */
    }
    switch (off & 31) {
    case 0:
        value &= 0xfffff007U;
        break;
    case 4:
    case 12:
        /* FVP configuration retains all address bits. */
        break;
    case 8:
        value &= 0xfffff00fU;
        break;
    case 16:
    case 20:
        value &= 0x0fff0fffU;
        break;
    }
    region[(off & 31) / 4] = value;
    ni_invalidate(s);
    return MEMTX_OK;
}

static const MemoryRegionOps ni_ops = {
    .read_with_attrs = ni_read,
    .write_with_attrs = ni_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void ni_reset(Object *obj, ResetType type)
{
    ZenaNI710AE *s = ZENA_NI710AE(obj);

    memset(s->region, 0, sizeof(s->region));
    for (unsigned i = 0; i < ARRAY_SIZE(s->control); i++) {
        s->control[i] = 8;
    }
    ni_invalidate(s);
}

static void ni_init(Object *obj)
{
    ZenaNI710AE *s = ZENA_NI710AE(obj);

    memory_region_init_io(&s->mmio, obj, &ni_ops, s, TYPE_ZENA_NI710AE,
                          0x100000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static const VMStateDescription vmstate_ni = {
    .name = TYPE_ZENA_NI710AE,
    .unmigratable = 1,
};

static void ni_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->user_creatable = false;
    dc->vmsd = &vmstate_ni;
    rc->phases.enter = ni_reset;
}

MemoryRegion *zena_ni710ae_filter_io(DeviceState *dev, unsigned apu_offset,
                                    MemoryRegion *downstream)
{
    MemoryRegion *mr = zena_ni710ae_filter(dev, apu_offset, downstream);
    NIAPUFilter *f = container_of(IOMMU_MEMORY_REGION(mr), NIAPUFilter, iommu);

    return &f->blocked;
}

static void ni_finalize(Object *obj)
{
    ZenaNI710AE *s = ZENA_NI710AE(obj);

    for (GSList *it = s->filters; it; it = it->next) {
        NIAPUFilter *f = it->data;

        address_space_destroy(&f->downstream);
        address_space_destroy(&f->blocked_as);
    }
    g_slist_free_full(s->filters, g_free);
}

static void ni_filter_class_init(ObjectClass *oc, const void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(oc);

    imrc->translate = ni_translate;
    imrc->attrs_to_index = ni_attrs_to_index;
    imrc->num_indexes = ni_num_indexes;
    imrc->get_min_page_size = ni_min_page_size;
}

static const TypeInfo ni_filter_type = {
    .name = TYPE_ZENA_NI_APU_FILTER,
    .parent = TYPE_IOMMU_MEMORY_REGION,
    .instance_size = sizeof(IOMMUMemoryRegion),
    .class_init = ni_filter_class_init,
};

MemoryRegion *zena_ni710ae_filter_id(DeviceState *dev, unsigned apu_offset,
                                    MemoryRegion *downstream, int apuid,
                                    int output_secure)
{
    ZenaNI710AE *s = ZENA_NI710AE(dev);
    int apu = ni_apu(s, apu_offset);
    NIAPUFilter *f;
    g_autofree char *name = g_strdup_printf("apu-filter-%x", apu_offset);

    g_assert(apu >= 0);
    f = g_new0(NIAPUFilter, 1);
    s->filters = g_slist_prepend(s->filters, f);
    f->output_secure = output_secure;
    f->ni = s;
    f->apu = apu;
    f->apuid = apuid;
    for (unsigned i = 0; i < s->num_nodes; i++) {
        if (s->nodes[i].words >= 12 &&
            s->nodes[i].value[11] == apu_offset) {
            f->node_id = s->nodes[i].value[0];
            break;
        }
    }
    g_assert(f->node_id);
    memory_region_init_iommu(&f->iommu, sizeof(f->iommu),
                             TYPE_ZENA_NI_APU_FILTER, OBJECT(s), name,
                             NI_ADDRESS_SIZE);
    address_space_init(&f->downstream, downstream, name);
    memory_region_init_io(&f->blocked, OBJECT(s), &ni_blocked_ops, f,
                          "apu-blocked", NI_ADDRESS_SIZE);
    /* ASNI -> AMNI and NI register accesses must re-enter this device. */
    f->blocked.disable_reentrancy_guard = true;
    address_space_init(&f->blocked_as, &f->blocked, "apu-blocked");
    return MEMORY_REGION(&f->iommu);
}

MemoryRegion *zena_ni710ae_filter(DeviceState *dev, unsigned apu_offset,
                                 MemoryRegion *downstream)
{
    ZenaNI710AE *s = ZENA_NI710AE(dev);
    int apuid = -1;

    /*
     * Installed Cfg2 primary NI: apu_subsystem_id="" assigns APUID zero to
     * every xSNI. Bind only the confirmed CL0/CL1, DMA and shared-RAM paths.
     * This is an FVP integration choice, not a silicon requester-ID mapping.
     * Keeping identity immutable per filter also keeps its IOTLB independent
     * of MemTxAttrs.requester_id, which does not carry an Arm APUID contract.
     */
    if (s->apus == primary_apus &&
        (apu_offset == 0x5000 || apu_offset == 0x8000 ||
         apu_offset == 0x20000 || apu_offset == 0x2e000 ||
         apu_offset == 0x30000)) {
        apuid = 0;
    }
    return zena_ni710ae_filter_id(dev, apu_offset, downstream, apuid, -1);
}

static const TypeInfo ni_type = {
    .name = TYPE_ZENA_NI710AE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaNI710AE),
    .instance_init = ni_init,
    .instance_finalize = ni_finalize,
    .class_init = ni_class_init,
};

static void ni_register_types(void)
{
    type_register_static(&ni_type);
    type_register_static(&ni_filter_type);
}

type_init(ni_register_types)

DeviceState *zena_ni710ae_create(Object *parent, const char *name,
                                ZenaNI710AEProfile profile)
{
    static const struct {
        const NINode *nodes;
        const NIAPU *apus;
        unsigned num_nodes, num_apus;
        uint8_t pid4;
    } profiles[] = {
        { primary_nodes, primary_apus,
          ARRAY_SIZE(primary_nodes), ARRAY_SIZE(primary_apus), 0x74 },
        { secondary_nodes, secondary_apus,
          ARRAY_SIZE(secondary_nodes), ARRAY_SIZE(secondary_apus), 0x44 },
        { mhu_nodes, mhu_apus,
          ARRAY_SIZE(mhu_nodes), ARRAY_SIZE(mhu_apus), 0x74 },
        [ZENA_NI710AE_SYSCTRL] = { sysctrl_nodes, sysctrl_apus,
          ARRAY_SIZE(sysctrl_nodes), ARRAY_SIZE(sysctrl_apus), 0x54 },
        [ZENA_NI710AE_PERIPHERAL] = { peripheral_nodes, peripheral_apus,
          ARRAY_SIZE(peripheral_nodes), ARRAY_SIZE(peripheral_apus), 0x54 },
        [ZENA_NI710AE_DSU] = { dsu_nodes, dsu_apus,
          ARRAY_SIZE(dsu_nodes), ARRAY_SIZE(dsu_apus), 0x54 },
        [ZENA_NI710AE_SMD] = { smd_nodes, smd_apus,
          ARRAY_SIZE(smd_nodes), ARRAY_SIZE(smd_apus), 0x74 },
    };
    DeviceState *dev = qdev_new(TYPE_ZENA_NI710AE);
    ZenaNI710AE *s = ZENA_NI710AE(dev);

    g_assert((unsigned)profile < ARRAY_SIZE(profiles));
    s->pid4 = profiles[profile].pid4;
    s->nodes = profiles[profile].nodes;
    s->apus = profiles[profile].apus;
    s->num_nodes = profiles[profile].num_nodes;
    s->num_apus = profiles[profile].num_apus;
    object_property_add_child(parent, name, OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    return dev;
}
