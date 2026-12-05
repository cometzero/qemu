/*
 * RD-Aspen CMN S3(AE) discovery and functional RN SAM routing model.
 * Register contract: TRM 107858_0001, sections 7.2 and 7.4.16.
 * Topology: rd_asd_cmn_cyprus.yml, checked against FVP 11.31 Iris reads.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/arm/arm-security.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/misc/arm-cmn-s3.h"
#include "migration/vmstate.h"

#define CMN_REGIONS 32
#define CMN_RNSAMS 21
#define CMN_HASH_REGIONS 8
#define CMN_HN_TARGETS 128
#define CMN_ADDR_MASK MAKE_64BIT_MASK(22, 26)
#define CMN_REG_ADDR_MASK MAKE_64BIT_MASK(16, 36)

/* Immutable custom-mesh discovery data, not emulated cache/CHI state. */
typedef struct CMNNode {
    uint32_t offset;
    uint64_t info;
    uint64_t unit[2];
    uint64_t ports[4];
    unsigned children;
    uint32_t child[24];
} CMNNode;

static const CMNNode cmn_nodes[] = {
    { .offset = 0x0, .info = 0x40002ULL,
      .ports = { 0xb40000003eULL, 0x3b, 0xc4 },
      .unit = { 0xf417008007303010ULL, 0x1e0000000120205ULL },
      .children = 24, .child = {
          0xac20000, 0xa820000, 0xa420000, 0xa020000,
          0x8c20000, 0x8820000, 0x8420000, 0x8020000,
          0x6c20000, 0x6820000, 0x6420000, 0x6020000,
          0x4c20000, 0x4820000, 0x4420000, 0x4020000,
          0x2c20000, 0x2820000, 0x2420000, 0x2020000,
          0xc20000, 0x820000, 0x420000, 0x20000,
      },
    },
    { .offset = 0xac20000, .info = 0x4001701580006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0x1, 0xb, 0xb, 0x2 },
      .children = 6, .child = {
          0xae90000, 0xad90000, 0xaf10000, 0xaf80000,
          0xae00000, 0xad00000,
      },
    },
    { .offset = 0xa820000, .info = 0x3001101500006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0x1, 0x9, 0x2, 0x0 },
      .children = 5, .child = {
          0xaa10000, 0xa910000, 0xab80000, 0xaa00000,
          0xa900000,
      },
    },
    { .offset = 0xa420000, .info = 0x3000b01480006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0x1, 0x9, 0x2, 0x0 },
      .children = 5, .child = {
          0xa610000, 0xa510000, 0xa780000, 0xa600000,
          0xa500000,
      },
    },
    { .offset = 0xa020000, .info = 0x2000501400006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0x1, 0xb, 0x0, 0x0 },
      .children = 3, .child = {
          0xa0d0000, 0xa080000, 0xa040000,
      },
    },
    { .offset = 0x8c20000, .info = 0x1001601180006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0xd, 0x0, 0x0, 0x0 },
      .children = 1, .child = {
          0x8c40000,
      },
    },
    { .offset = 0x8820000, .info = 0x2001001100006ULL,
      .unit = { 0xc1311ULL, 0x0ULL },
      .ports = { 0x19, 0x1a, 0x0, 0x0 },
      .children = 4, .child = {
          0x8890000, 0x8850000, 0x88d0000, 0x88a0000,
      },
    },
    { .offset = 0x8420000, .info = 0x2000a01080006ULL,
      .unit = { 0xa1311ULL, 0x0ULL },
      .ports = { 0x19, 0x1a, 0x0, 0x0 },
      .children = 4, .child = {
          0x8490000, 0x8450000, 0x84d0000, 0x84a0000,
      },
    },
    { .offset = 0x8020000, .info = 0x1000401000006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0xd, 0x0, 0x0, 0x0 },
      .children = 1, .child = {
          0x8040000,
      },
    },
    { .offset = 0x6c20000, .info = 0x1001500d80006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0xd, 0x0, 0x0, 0x0 },
      .children = 1, .child = {
          0x6c40000,
      },
    },
    { .offset = 0x6820000, .info = 0x2000f00d00006ULL,
      .unit = { 0x310000311ULL, 0x0ULL },
      .ports = { 0x19, 0x1a, 0x0, 0x0 },
      .children = 4, .child = {
          0x6890000, 0x6850000, 0x68d0000, 0x68a0000,
      },
    },
    { .offset = 0x6420000, .info = 0x2000900c80006ULL,
      .unit = { 0x110000311ULL, 0x0ULL },
      .ports = { 0x19, 0x1a, 0x0, 0x0 },
      .children = 4, .child = {
          0x6490000, 0x6450000, 0x64d0000, 0x64a0000,
      },
    },
    { .offset = 0x6020000, .info = 0x1000300c00006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0xd, 0x0, 0x0, 0x0 },
      .children = 1, .child = {
          0x6040000,
      },
    },
    { .offset = 0x4c20000, .info = 0x1001400980006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0xd, 0x0, 0x0, 0x0 },
      .children = 1, .child = {
          0x4c40000,
      },
    },
    { .offset = 0x4820000, .info = 0x2000e00900006ULL,
      .unit = { 0x81311ULL, 0x0ULL },
      .ports = { 0x19, 0x1a, 0x0, 0x0 },
      .children = 4, .child = {
          0x4890000, 0x4850000, 0x48d0000, 0x48a0000,
      },
    },
    { .offset = 0x4420000, .info = 0x2000800880006ULL,
      .unit = { 0x61311ULL, 0x0ULL },
      .ports = { 0x19, 0x1a, 0x0, 0x0 },
      .children = 4, .child = {
          0x4490000, 0x4450000, 0x44d0000, 0x44a0000,
      },
    },
    { .offset = 0x4020000, .info = 0x1000200800006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0xd, 0x0, 0x0, 0x0 },
      .children = 1, .child = {
          0x4040000,
      },
    },
    { .offset = 0x2c20000, .info = 0x1001300580006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0xd, 0x0, 0x0, 0x0 },
      .children = 1, .child = {
          0x2c40000,
      },
    },
    { .offset = 0x2820000, .info = 0x2000d00500006ULL,
      .unit = { 0x210000311ULL, 0x0ULL },
      .ports = { 0x19, 0x1a, 0x0, 0x0 },
      .children = 4, .child = {
          0x2890000, 0x2850000, 0x28d0000, 0x28a0000,
      },
    },
    { .offset = 0x2420000, .info = 0x2000700480006ULL,
      .unit = { 0x10000311ULL, 0x0ULL },
      .ports = { 0x19, 0x1a, 0x0, 0x0 },
      .children = 4, .child = {
          0x2490000, 0x2450000, 0x24d0000, 0x24a0000,
      },
    },
    { .offset = 0x2020000, .info = 0x1000100400006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0xd, 0x0, 0x0, 0x0 },
      .children = 1, .child = {
          0x2040000,
      },
    },
    { .offset = 0xc20000, .info = 0x4001200180006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0x1, 0x1, 0x9, 0x9 },
      .children = 6, .child = {
          0xf90000, 0xf10000, 0xe80000, 0xd80000,
          0xe00000, 0xd00000,
      },
    },
    { .offset = 0x820000, .info = 0x1000c00100006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0x1e, 0x0, 0x0, 0x0 },
      .children = 6, .child = {
          0x880000, 0x840000, 0xbc0000, 0xb80000,
          0xb00000, 0xb40000,
      },
    },
    { .offset = 0x420000, .info = 0x1000600080006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0x1e, 0x0, 0x0, 0x0 },
      .children = 6, .child = {
          0x480000, 0x440000, 0x7c0000, 0x780000,
          0x700000, 0x740000,
      },
    },
    { .offset = 0x20000, .info = 0x2000000000006ULL,
      .unit = { 0x311ULL, 0x0ULL },
      .ports = { 0xd, 0xa, 0x0, 0x0 },
      .children = 4, .child = {
          0x350000, 0x3d0000, 0x390000, 0x40000,
      },
    },
    { .offset = 0xae90000, .info = 0x15e000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0xad90000, .info = 0x2015e000dULL,
      .unit = { 0xfffff00000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0xaf10000, .info = 0x6015c0011ULL,
      .unit = { 0x202000000020ULL, 0x100802010ULL },
    },
    { .offset = 0xaf80000, .info = 0x5015a0011ULL,
      .unit = { 0x202000000020ULL, 0x100802010ULL },
    },
    { .offset = 0xae00000, .info = 0x158000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0xad00000, .info = 0x70158000aULL,
      .unit = { 0x1140000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0xaa10000, .info = 0x154000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0xa910000, .info = 0x10154000dULL,
      .unit = { 0xfffff00000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0xab80000, .info = 0x101520004ULL,
      .unit = { 0x202000000020ULL, 0x100802010ULL },
    },
    { .offset = 0xaa00000, .info = 0x150000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0xa900000, .info = 0x40150000aULL,
      .unit = { 0x1040000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0xa610000, .info = 0x14c000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0xa510000, .info = 0x14c000dULL,
      .unit = { 0xfffff00000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0xa780000, .info = 0x14a0004ULL,
      .unit = { 0x202000000020ULL, 0x100802010ULL },
    },
    { .offset = 0xa600000, .info = 0x148000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0xa500000, .info = 0x20148000aULL,
      .unit = { 0xf40000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0xa0d0000, .info = 0x401440011ULL,
      .unit = { 0x202000000020ULL, 0x100802010ULL },
    },
    { .offset = 0xa080000, .info = 0x140000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0xa040000, .info = 0x140000aULL,
      .unit = { 0xe40000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0x8c40000, .info = 0x801180007ULL,
      .unit = { 0x400010082011ULL, 0x0ULL },
    },
    { .offset = 0x8890000, .info = 0x701140202ULL,
    },
    { .offset = 0x8850000, .info = 0x701140201ULL,
    },
    { .offset = 0x88d0000, .info = 0x701140200ULL,
      .unit = { 0x2508332000221043ULL, 0x400005b4100901ULL },
    },
    { .offset = 0x88a0000, .info = 0x110000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0x8490000, .info = 0x3010c0202ULL,
    },
    { .offset = 0x8450000, .info = 0x3010c0201ULL,
    },
    { .offset = 0x84d0000, .info = 0x3010c0200ULL,
      .unit = { 0x2508332000221043ULL, 0x400005b4100901ULL },
    },
    { .offset = 0x84a0000, .info = 0x108000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0x8040000, .info = 0x401000007ULL,
      .unit = { 0x400010082011ULL, 0x0ULL },
    },
    { .offset = 0x6c40000, .info = 0x700d80007ULL,
      .unit = { 0x400010082011ULL, 0x0ULL },
    },
    { .offset = 0x6890000, .info = 0x600d40202ULL,
    },
    { .offset = 0x6850000, .info = 0x600d40201ULL,
    },
    { .offset = 0x68d0000, .info = 0x600d40200ULL,
      .unit = { 0x2508332000221043ULL, 0x400005b4100901ULL },
    },
    { .offset = 0x68a0000, .info = 0xd0000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0x6490000, .info = 0x200cc0202ULL,
    },
    { .offset = 0x6450000, .info = 0x200cc0201ULL,
    },
    { .offset = 0x64d0000, .info = 0x200cc0200ULL,
      .unit = { 0x2508332000221043ULL, 0x400005b4100901ULL },
    },
    { .offset = 0x64a0000, .info = 0xc8000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0x6040000, .info = 0x300c00007ULL,
      .unit = { 0x400010082011ULL, 0x0ULL },
    },
    { .offset = 0x4c40000, .info = 0x600980007ULL,
      .unit = { 0x400010082011ULL, 0x0ULL },
    },
    { .offset = 0x4890000, .info = 0x500940202ULL,
    },
    { .offset = 0x4850000, .info = 0x500940201ULL,
    },
    { .offset = 0x48d0000, .info = 0x500940200ULL,
      .unit = { 0x2508332000221043ULL, 0x400005b4100901ULL },
    },
    { .offset = 0x48a0000, .info = 0x90000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0x4490000, .info = 0x1008c0202ULL,
    },
    { .offset = 0x4450000, .info = 0x1008c0201ULL,
    },
    { .offset = 0x44d0000, .info = 0x1008c0200ULL,
      .unit = { 0x2508332000221043ULL, 0x400005b4100901ULL },
    },
    { .offset = 0x44a0000, .info = 0x88000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0x4040000, .info = 0x200800007ULL,
      .unit = { 0x400010082011ULL, 0x0ULL },
    },
    { .offset = 0x2c40000, .info = 0x500580007ULL,
      .unit = { 0x400010082011ULL, 0x0ULL },
    },
    { .offset = 0x2890000, .info = 0x400540202ULL,
    },
    { .offset = 0x2850000, .info = 0x400540201ULL,
    },
    { .offset = 0x28d0000, .info = 0x400540200ULL,
      .unit = { 0x2508332000221043ULL, 0x400005b4100901ULL },
    },
    { .offset = 0x28a0000, .info = 0x50000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0x2490000, .info = 0x4c0202ULL,
    },
    { .offset = 0x2450000, .info = 0x4c0201ULL,
    },
    { .offset = 0x24d0000, .info = 0x4c0200ULL,
      .unit = { 0x2508332000221043ULL, 0x400005b4100901ULL },
    },
    { .offset = 0x24a0000, .info = 0x48000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0x2040000, .info = 0x100400007ULL,
      .unit = { 0x400010082011ULL, 0x0ULL },
    },
    { .offset = 0xf90000, .info = 0x3001e0004ULL,
      .unit = { 0x202000000020ULL, 0x100802010ULL },
    },
    { .offset = 0xf10000, .info = 0x2001c0004ULL,
      .unit = { 0x202000000020ULL, 0x100802010ULL },
    },
    { .offset = 0xe80000, .info = 0x1a000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0xd80000, .info = 0x6001a000aULL,
      .unit = { 0x540000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0xe00000, .info = 0x18000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0xd00000, .info = 0x50018000aULL,
      .unit = { 0x2c0000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0x880000, .info = 0x11000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0x840000, .info = 0x30011000aULL,
      .unit = { 0xfffff00000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0xbc0000, .info = 0x100100103ULL,
      .unit = { 0x101010081000100ULL, 0x8008000ULL },
    },
    { .offset = 0xb80000, .info = 0x100100105ULL,
    },
    { .offset = 0xb00000, .info = 0x10000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0xb40000, .info = 0x100100104ULL,
      .unit = { 0x402060181010080ULL, 0x8040100410040ULL },
    },
    { .offset = 0x480000, .info = 0x9000fULL,
      .unit = { 0x10000208c001010ULL, 0x16d6ULL },
    },
    { .offset = 0x440000, .info = 0x10009000aULL,
      .unit = { 0xfffff00000000000ULL, 0x1a2000020bULL },
    },
    { .offset = 0x7c0000, .info = 0x80103ULL,
      .unit = { 0x101010081000000ULL, 0x8008000ULL },
    },
    { .offset = 0x780000, .info = 0x80105ULL,
    },
    { .offset = 0x700000, .info = 0x8000fULL,
      .unit = { 0x1000020ac001010ULL, 0x48082016d6ULL },
    },
    { .offset = 0x740000, .info = 0x80104ULL,
      .unit = { 0x402060181010080ULL, 0x8040100410040ULL },
    },
    { .offset = 0x350000, .info = 0x700040004ULL,
      .unit = { 0x202000000020ULL, 0x100802010ULL },
    },
    { .offset = 0x3d0000, .info = 0x40003ULL,
    },
    { .offset = 0x390000, .info = 0x40001ULL,
      .unit = { 0x9ULL, 0x0ULL },
    },
    { .offset = 0x40000, .info = 0x7ULL,
      .unit = { 0x400010082011ULL, 0x0ULL },
    },
};

typedef struct CMNSAM {
    uint64_t region[CMN_REGIONS];
    uint64_t end[CMN_REGIONS];
    uint64_t target[CMN_REGIONS / 4];
    uint64_t hash_region[CMN_HASH_REGIONS];
    uint64_t hash_end[CMN_HASH_REGIONS];
    uint64_t hash_control[CMN_HASH_REGIONS];
    uint64_t hn_target[CMN_HN_TARGETS / 4];
    uint64_t hn_count;
    uint64_t hash_mask;
    uint64_t cal_mode[CMN_HASH_REGIONS / 4];
    uint64_t status;
    uint64_t rcr;
    uint64_t scr;
} CMNSAM;

typedef struct CMNRequester {
    MemoryRegion mr;
    ARMCMNS3State *cmn;
    unsigned index;
    bool boot_default;
} CMNRequester;

/* Secure and Non-secure HN-S/HN-I banks on the Cfg2 mesh. */
typedef struct CMNRASBank {
    uint32_t ctrl;
    uint32_t status;
    uint32_t pfgctl;
    uint32_t countdown;
    uint32_t count;
} CMNRASBank;

typedef struct CMNRAS {
    CMNRASBank bank[2][8][2]; /* HN-S/HN-I, LDID, Secure/Non-secure */
    uint32_t sra[2][8];
    qemu_irq irq[4]; /* ERRS, FAULTS, ERRNS, FAULTNS to System FMU1 */
} CMNRAS;

/* The Cfg2 DTC clock uses the same functional 1 GHz timebase as the DSU. */
typedef struct CMNDTC {
    uint64_t cycles;
    int64_t last_ns;
    uint32_t ctl;
    uint32_t pmcr;
    bool overflow;
    QEMUTimer *timer;
    qemu_irq irq;
} CMNDTC;

#define CMN_DTC_CTL         0x0a00
#define CMN_DTC_PMCCNTR     0xd940
#define CMN_DTC_PMCR        0xda00
#define CMN_DTC_PMOVSR      0xda18
#define CMN_DTC_PMOVSR_CLR  0xda20
#define CMN_DTC_WRAP        (1ULL << 40)

struct ARMCMNS3State {

    SysBusDevice parent_obj;
    MemoryRegion iomem;
    MemoryRegion *downstream;
    AddressSpace downstream_as;
    CMNRAS *ras;
    CMNDTC *dtc;
    CMNSAM sam[CMN_RNSAMS];
    CMNRequester requester[CMN_RNSAMS];
};

static bool cmn_privileged(MemTxAttrs attrs)
{
    /* This model fixes LEGACY_TZ_EN: Secure accesses own Root registers. */
    return attrs.unspecified || attrs.secure || attrs.space == ARMSS_Root;
}

static const CMNNode *cmn_node(hwaddr offset, int *sam_index)
{
    int index = 0;

    *sam_index = -1;
    for (unsigned i = 0; i < ARRAY_SIZE(cmn_nodes); i++) {
        const CMNNode *node = &cmn_nodes[i];
        bool is_sam = (node->info & 0xffff) == 0xf;

        if (node->offset == offset) {
            if (is_sam) {
                *sam_index = index;
            }
            return node;
        }
        index += is_sam;
    }
    return NULL;
}

static uint64_t *cmn_register(CMNSAM *s, unsigned reg,
                             uint64_t *mask, bool *range)
{
    *range = false;
    if ((reg >= 0xc00 && reg < 0xcc0) ||
        (reg >= 0x20c0 && reg < 0x2100)) {
        unsigned index = reg < 0xcc0 ? (reg - 0xc00) / 8 :
                                      (reg - 0x2000) / 8;

        *mask = MAKE_64BIT_MASK(56, 7) | CMN_REG_ADDR_MASK |
                MAKE_64BIT_MASK(9, 6) | MAKE_64BIT_MASK(6, 2) |
                MAKE_64BIT_MASK(2, 3) | 1;
        *range = true;
        return &s->region[index];
    }
    if ((reg >= 0xcc0 && reg < 0xd80) ||
        (reg >= 0x24c0 && reg < 0x2500)) {
        unsigned index = reg < 0xd80 ? (reg - 0xcc0) / 8 :
                                      (reg - 0x2400) / 8;

        *mask = CMN_REG_ADDR_MASK;
        *range = true;
        return &s->end[index];
    }
    if (reg >= 0xd80 && reg < 0xdc0) {
        *mask = 0x00007ff7ff7ff7ffULL;
        return &s->target[(reg - 0xd80) / 8];
    }
    if (reg >= 0xe00 && reg < 0xe40) {
        *mask = 0x7f0fffffffff7edfULL;
        *range = true;
        return &s->hash_region[(reg - 0xe00) / 8];
    }
    if (reg >= 0x3100 && reg < 0x3140) {
        *mask = CMN_REG_ADDR_MASK;
        *range = true;
        return &s->hash_end[(reg - 0x3100) / 8];
    }
    if (reg >= 0xf00 && reg < 0x1000) {
        *mask = 0x00007ff7ff7ff7ffULL;
        return &s->hn_target[(reg - 0xf00) / 8];
    }
    if (reg >= 0x3400 && reg < 0x3440) {
        *mask = 0x9fbf3f3f;
        *range = true;
        return &s->hash_control[(reg - 0x3400) / 8];
    }
    if (reg == 0x1120 || reg == 0x1128) {
        *mask = 0xfffbfffbfffbfffbULL;
        return &s->cal_mode[(reg - 0x1120) / 8];
    }
    switch (reg) {
    case 0xe80:
        *mask = MAKE_64BIT_MASK(6, 46);
        return &s->hash_mask;
    case 0xea0:
        *mask = UINT64_MAX;
        return &s->hn_count;
    case 0x980:
        *mask = 1;
        return &s->scr;
    case 0x988:
        *mask = 1;
        return &s->rcr;
    case 0x1100:
        *mask = MAKE_64BIT_MASK(60, 3) | MAKE_64BIT_MASK(48, 11) |
                MAKE_64BIT_MASK(8, 11) | 3;
        return &s->status;
    default:
        return NULL;
    }
}

static int cmn_ras_type(const CMNNode *node)
{
    switch (node->info & 0xffff) {
    case 0x200: return 0; /* HN-S */
    case 4: return 1;     /* HN-I */
    default: return -1;
    }
}

static void cmn_ras_update_irq(CMNRAS *ras)
{
    bool level[4] = {};

    for (unsigned type = 0; type < 2; type++) {
        for (unsigned id = 0; id < 8; id++) {
            for (unsigned ns = 0; ns < 2; ns++) {
                CMNRASBank *b = &ras->bank[type][id][ns];

                if (!(b->status & BIT(30))) {
                    continue;
                }
                level[ns * 2] |= (b->status & BIT(29)) && (b->ctrl & BIT(2));
                level[ns * 2 + 1] |= !!(b->ctrl & BIT(3));
            }
        }
    }
    for (unsigned i = 0; i < 4; i++) {
        qemu_set_irq(ras->irq[i], level[i]);
    }
}

static uint64_t cmn_ras_sra(CMNRAS *ras, unsigned reg, uint32_t clear)
{
    unsigned group = reg >> 12;
    unsigned type = group == 10;
    unsigned id = (reg & 0xfff) / 64;

    /* This Cfg2 mesh has eight HN-S and five HN-I, all LDIDs below 8. */
    if (group != 7 && group != 10) {
        return 0;
    }
    if ((reg & 0xfff) == 0xe00) {
        unsigned bits = 0;

        for (id = 0; id < 8; id++) {
            if (ras->sra[type][id] & BIT(30)) {
                bits |= BIT(id);
            }
        }
        return bits;
    }
    if (id < 8 && (reg & 63) == 0x10) {
        ras->sra[type][id] &= ~clear;
        return ras->sra[type][id];
    }
    return 0;
}

static uint64_t cmn_ras_access(ARMCMNS3State *s, const CMNNode *node,
                               unsigned reg, MemTxAttrs attrs, bool write,
                               uint64_t value)
{
    CMNRAS *ras = s->ras;
    unsigned id = extract64(node->info, 32, 16);
    int type = cmn_ras_type(node);
    unsigned ns = !!(reg & 0x40);
    CMNRASBank *b;
    uint32_t pfg = type == 0 ? 0x30001e65 : 0x30001e25;

    if (!node->offset) {
        return cmn_privileged(attrs) ? cmn_ras_sra(ras, reg, value) : 0;
    }
    if (type < 0 || id >= 8 || (!ns && !cmn_privileged(attrs))) {
        return 0;
    }
    b = &ras->bank[type][id][ns];
    switch (reg & ~0x40) {
    case 0xe000:
        return type == 0 ? 0x5200008012c9a2ULL : 0x120000801201a2ULL;
    case 0xe008:
        if (write) {
            b->ctrl = value & 0x50d;
            cmn_ras_update_irq(ras);
        }
        return b->ctrl;
    case 0xe010:
        if (write) {
            b->status &= ~(uint32_t)value;
            cmn_ras_update_irq(ras);
        }
        return b->status;
    case 0xe020:
        return (uint64_t)b->count << 32;
    case 0xe800:
        return pfg;
    case 0xe808:
        if (write) {
            uint32_t status = 0;

            b->pfgctl = value & (BIT(31) | pfg);
            if (!(value & BIT(31)) || !(b->ctrl & 1)) {
                return 0;
            }
            /* The Cfg2 FVP generates immediately on the PFGCTL write. */
            if (value & BIT(2)) {
                status = BIT(30) | BIT(29) | BIT(20);
            } else if (value & BIT(5)) {
                status = BIT(30) | BIT(23);
            } else if ((value & BIT(6)) && type == 0) {
                status = BIT(30) | BIT(24);
                b->count++;
            }
            if (value & BIT(9)) {
                status |= BIT(28);
            }
            if (b->status & BIT(30)) {
                status |= BIT(27);
            }
            b->status |= status;
            if (status & BIT(30)) {
                ras->sra[type][id] |= BIT(30) | ((status & BIT(29)) &&
                    (b->ctrl & BIT(2)) ? BIT(29) : BIT(24));
                cmn_ras_update_irq(ras);
            }
        }
        return b->pfgctl;
    case 0xe810:
        if (write) {
            b->countdown = value;
        }
        return b->countdown;
    }
    return 0;
}

void arm_cmn_s3_enable_ras(ARMCMNS3State *s, qemu_irq irq[4])
{
    s->ras = g_new0(CMNRAS, 1);
    memcpy(s->ras->irq, irq, sizeof(s->ras->irq));
}

static bool cmn_dtc_counting(CMNDTC *d)
{
    /* With clock gating enabled the idle mesh has no free-running clock. */
    return (d->ctl & 0x401) == 0x401 && (d->pmcr & 1);
}

static void cmn_dtc_sync(CMNDTC *d)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (cmn_dtc_counting(d)) {
        d->cycles += now - d->last_ns;
        d->overflow |= d->cycles >= CMN_DTC_WRAP;
        d->cycles &= CMN_DTC_WRAP - 1;
    }
    d->last_ns = now;
}

static void cmn_dtc_schedule(CMNDTC *d)
{
    uint64_t left = CMN_DTC_WRAP - d->cycles;

    qemu_set_irq(d->irq, d->overflow && (d->pmcr & BIT(6)));
    if (cmn_dtc_counting(d) && !d->overflow && (d->pmcr & BIT(6)) &&
        left <= INT64_MAX - d->last_ns) {
        timer_mod_ns(d->timer, d->last_ns + left);
    } else {
        timer_del(d->timer);
    }
}

static void cmn_dtc_tick(void *opaque)
{
    CMNDTC *d = opaque;

    cmn_dtc_sync(d);
    cmn_dtc_schedule(d);
}

void arm_cmn_s3_enable_dtc(ARMCMNS3State *s, qemu_irq irq)
{
    CMNDTC *d = s->dtc = g_new0(CMNDTC, 1);

    d->irq = irq;
    d->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cmn_dtc_tick, d);
}

static uint64_t cmn_dtc_read(CMNDTC *d, unsigned reg)
{
    switch (reg) {
    case CMN_DTC_CTL:
        return d->ctl;
    case CMN_DTC_PMCR:
        return d->pmcr;
    case CMN_DTC_PMCCNTR:
    case CMN_DTC_PMOVSR:
        cmn_dtc_sync(d);
        return reg == CMN_DTC_PMCCNTR ? d->cycles : d->overflow << 8;
    default:
        return 0;
    }
}

static void cmn_dtc_write(CMNDTC *d, unsigned offset, uint64_t val,
                          unsigned size)
{
    cmn_dtc_sync(d);
    switch (offset & ~7) {
    case CMN_DTC_PMCCNTR:
        d->cycles = deposit64(d->cycles, (offset & 4) * 8, size * 8, val) &
                    (CMN_DTC_WRAP - 1);
        break;
    case CMN_DTC_CTL:
        if (!(offset & 4)) {
            d->ctl = val & 0x401;
        }
        break;
    case CMN_DTC_PMCR:
        if (!(offset & 4)) {
            d->pmcr = val & 0x41;
            if (val & BIT(5)) {
                d->cycles = 0;
            }
        }
        break;
    case CMN_DTC_PMOVSR_CLR:
        if (!(offset & 4) && (val & BIT(8))) {
            d->overflow = false;
        }
        break;
    }
    cmn_dtc_schedule(d);
}

static uint64_t cmn_read_register(ARMCMNS3State *s, hwaddr addr,
                                  MemTxAttrs attrs)
{
    unsigned reg = addr & 0xfff8;
    uint64_t mask, *value;
    bool range;
    int index;
    const CMNNode *node = cmn_node(addr & ~0xffffULL, &index);

    if (!node) {
        return 0;
    }
    if (s->ras && ((!node->offset && reg >= 0x7000 && reg < 0xb000) ||
                   (reg >= 0xe000 && reg <= 0xee00))) {
        return cmn_ras_access(s, node, reg, attrs, false, 0);
    }
    if (s->dtc && (node->info & 0xffff) == 3 &&
        (reg == CMN_DTC_CTL || (reg >= CMN_DTC_PMCCNTR &&
                                reg <= CMN_DTC_PMOVSR_CLR))) {
        return cmn_dtc_read(s->dtc, reg);
    }
    if (reg == 0) {
        return node->info;
    }
    if (reg == 0x80) {
        return node->children ? (0x100U << 16) | node->children : 0;
    }
    if (reg >= 0x100 && reg < 0x100 + node->children * 8) {
        return node->child[(reg - 0x100) / 8];
    }
    if (((node->info & 0xffff) == 6 || (node->info & 0xffff) == 2) &&
        reg >= 8 && reg <= 32) {
        return node->ports[(reg - 8) / 8];
    }
    if (reg == 0x900 || reg == 0x908) {
        return node->unit[(reg - 0x900) / 8];
    }
    if (node->offset == 0 && reg >= 0xffd0) {
        static const uint64_t id[] = {
            4, 0, 0xb000000000ULL, 0xb, 0xf00000000dULL, 0xb100000005ULL,
        };

        return id[(reg - 0xffd0) / 8];
    }
    if (index >= 0) {
        CMNSAM *sam = &s->sam[index];

        value = cmn_register(sam, reg, &mask, &range);
        if (value && (cmn_privileged(attrs) ||
                      (range && sam->rcr && sam->scr))) {
            return *value;
        }
    }
    return 0;
}

static MemTxResult cmn_read(void *opaque, hwaddr addr, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    *value = cmn_read_register(opaque, addr, attrs) >> ((addr & 7) * 8);
    return MEMTX_OK;
}

static MemTxResult cmn_write(void *opaque, hwaddr addr, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    ARMCMNS3State *s = opaque;
    uint64_t mask, *reg;
    bool range;
    int index;
    CMNSAM *sam;

    const CMNNode *node = cmn_node(addr & ~0xffffULL, &index);
    unsigned offset = addr & 0xffff;

    if (s->dtc && node && (node->info & 0xffff) == 3) {
        cmn_dtc_write(s->dtc, offset, value, size);
        return MEMTX_OK;
    }
    if (s->ras && node && ((!node->offset && offset >= 0x7000 &&
                            offset < 0xb000) ||
                           (offset >= 0xe000 && offset <= 0xee00))) {
        if (!(offset & 7)) {
            cmn_ras_access(s, node, offset, attrs, true, value);
        }
        return MEMTX_OK;
    }
    if (index < 0) {
        return MEMTX_OK;
    }
    sam = &s->sam[index];
    reg = cmn_register(sam, addr & 0xfff8, &mask, &range);
    if (!reg || (!cmn_privileged(attrs) &&
                 !(range && sam->rcr && sam->scr))) {
        return MEMTX_OK;
    }
    if (size == 4) {
        value = deposit64(*reg, (addr & 7) * 8, 32, value);
    }
    *reg = value & mask;
    return MEMTX_OK;
}

static const MemoryRegionOps cmn_ops = {
    .read_with_attrs = cmn_read,
    .write_with_attrs = cmn_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static bool cmn_target_valid(unsigned id, unsigned type)
{
    for (unsigned i = 0; i < ARRAY_SIZE(cmn_nodes); i++) {
        const CMNNode *node = &cmn_nodes[i];
        unsigned node_type = node->info & 0xffff;

        if (extract64(node->info, 16, 16) != id) {
            continue;
        }
        if ((type == 0 && node_type == 0x200) ||
            (type == 1 && (node_type == 3 || node_type == 4 ||
                           node_type == 7)) ||
            (type == 3 && node_type == 0x11) ||
            (type == 5 && node_type == 0x200)) {
            return true;
        }
    }
    return false;
}

static bool cmn_hash_target_valid(CMNSAM *sam, unsigned group, hwaddr addr)
{
    unsigned count = extract64(sam->hn_count, group * 8, 8);
    unsigned first = 0, select = 0, bits, id;
    uint64_t hash;

    /* Only local HN-F, power-of-two hashing without CAL is implemented. */
    if ((sam->hash_region[group] & 0x1e) ||
        extract64(sam->hash_region[group], 6, 2) == 3 ||
        (sam->hash_control[group] & 0x81000007) ||
        extract64(sam->cal_mode[group / 4], (group % 4) * 16, 1) ||
        !is_power_of_2(count) || count > CMN_HN_TARGETS) {
        return false;
    }
    for (unsigned i = 0; i < group; i++) {
        first += extract64(sam->hn_count, i * 8, 8);
    }
    if (first + count > CMN_HN_TARGETS) {
        return false;
    }

    /* TRM 2.4.6: XOR successive log2(count)-bit address slices from bit 6. */
    bits = ctz32(count);
    hash = (addr & sam->hash_mask) >> 6;
    if (bits) {
        while (hash) {
            select ^= hash & (count - 1);
            hash >>= bits;
        }
    }
    select += first;
    id = extract64(sam->hn_target[select / 4], (select % 4) * 12, 11);
    return cmn_target_valid(id, 0);
}

static bool cmn_route(CMNRequester *req, hwaddr addr, unsigned size)
{
    CMNSAM *sam = &req->cmn->sam[req->index];
    unsigned id, type;

    if (!req->cmn->downstream || !(sam->status & 2) ||
        addr >= (1ULL << 48) || size > (1ULL << 48) - addr) {
        return false;
    }
    if (sam->status & 1) {
        return cmn_target_valid(extract64(sam->status, 48, 11),
                                extract64(sam->status, 60, 3));
    }
    for (unsigned i = 0; i < CMN_REGIONS; i++) {
        uint64_t base = sam->region[i] & CMN_ADDR_MASK;
        uint64_t end = (sam->end[i] & CMN_ADDR_MASK) | (4 * MiB - 1);

        if (!(sam->region[i] & 1) || end < base ||
            addr > end || addr + size - 1 < base) {
            continue;
        }
        /* A partial match must not fall through to a lower-priority route. */
        if (addr < base || size - 1 > end - addr) {
            return false;
        }
        id = extract64(sam->target[i / 4], (i % 4) * 12, 11);
        type = extract64(sam->region[i], 2, 3);
        /* Reserved trust encoding cannot establish a usable route. */
        return extract64(sam->region[i], 6, 2) != 3 &&
               cmn_target_valid(id, type);
    }
    /* Non-hashed matches take priority over the system-cache ranges. */
    for (unsigned i = 0; i < CMN_HASH_REGIONS; i++) {
        uint64_t base = sam->hash_region[i] & CMN_ADDR_MASK;
        uint64_t end = (sam->hash_end[i] & CMN_ADDR_MASK) | (4 * MiB - 1);

        if (!(sam->hash_region[i] & 1) || end < base || addr > end ||
            addr + size - 1 < base) {
            continue;
        }
        if (addr < base || size - 1 > end - addr) {
            return false;
        }
        /* A sub-cacheline transaction can straddle two target hash slices. */
        return cmn_hash_target_valid(sam, i, addr) &&
               cmn_hash_target_valid(sam, i, addr + size - 1);
    }
    return false;
}

static MemTxResult cmn_request_read(void *opaque, hwaddr addr, uint64_t *value,
                                    unsigned size, MemTxAttrs attrs)
{
    CMNRequester *req = opaque;
    uint8_t bytes[8];
    MemTxResult result;

    *value = 0;
    if (!cmn_route(req, addr, size)) {
        return MEMTX_ERROR;
    }
    result = address_space_read(&req->cmn->downstream_as, addr, attrs,
                                bytes, size);
    if (result == MEMTX_OK) {
        *value = ldn_le_p(bytes, size);
    }
    return result;
}

static MemTxResult cmn_request_write(void *opaque, hwaddr addr, uint64_t value,
                                     unsigned size, MemTxAttrs attrs)
{
    CMNRequester *req = opaque;
    uint8_t bytes[8];

    if (!cmn_route(req, addr, size)) {
        return MEMTX_ERROR;
    }
    stn_le_p(bytes, size, value);
    return address_space_write(&req->cmn->downstream_as, addr, attrs,
                               bytes, size);
}

static const MemoryRegionOps cmn_request_ops = {
    .read_with_attrs = cmn_request_read,
    .write_with_attrs = cmn_request_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

MemoryRegion *arm_cmn_s3_requester(ARMCMNS3State *s, unsigned nodeid)
{
    unsigned index = 0;

    for (unsigned i = 0; i < ARRAY_SIZE(cmn_nodes); i++) {
        const CMNNode *node = &cmn_nodes[i];

        if ((node->info & 0xffff) != 0xf) {
            continue;
        }
        if (extract64(node->info, 16, 16) == nodeid) {
            return &s->requester[index].mr;
        }
        index++;
    }
    return NULL;
}

void arm_cmn_s3_boot_default(ARMCMNS3State *s, unsigned nodeid)
{
    MemoryRegion *mr = arm_cmn_s3_requester(s, nodeid);

    assert(mr);
    for (unsigned i = 0; i < CMN_RNSAMS; i++) {
        if (mr == &s->requester[i].mr) {
            s->requester[i].boot_default = true;
            s->sam[i].status = (1ULL << 60) | (4ULL << 48) | 3;
        }
    }
}

static void cmn_hash_reset(CMNSAM *sam)
{
    memset(sam->hash_end, 0, sizeof(sam->hash_end));
    memset(sam->hn_target, 0, sizeof(sam->hn_target));
    sam->hn_count = 0;
    for (unsigned i = 0; i < CMN_HASH_REGIONS; i++) {
        sam->hash_region[i] = 0x80;
        sam->hash_control[i] = 0x1e000000;
    }
    sam->hash_mask = MAKE_64BIT_MASK(6, 46);
    for (unsigned i = 0; i < ARRAY_SIZE(sam->cal_mode); i++) {
        sam->cal_mode[i] = 0x6880688068806880ULL;
    }
}

static void cmn_reset(DeviceState *dev)
{
    ARMCMNS3State *s = ARM_CMN_S3(dev);

    if (s->dtc) {
        s->dtc->ctl = 0;
        s->dtc->pmcr = 0;
        s->dtc->cycles = 0;
        s->dtc->overflow = false;
        cmn_dtc_schedule(s->dtc);
    }

    if (s->ras) {
        memset(s->ras->bank, 0, sizeof(s->ras->bank));
        memset(s->ras->sra, 0, sizeof(s->ras->sra));
        cmn_ras_update_irq(s->ras);
    }
    memset(s->sam, 0, sizeof(s->sam));
    for (unsigned n = 0; n < CMN_RNSAMS; n++) {
        for (unsigned i = 0; i < CMN_REGIONS; i++) {
            s->sam[n].region[i] = 0x80;
        }
        cmn_hash_reset(&s->sam[n]);
        s->sam[n].status = (1ULL << 60) | (4ULL << 48) | 1 |
                          (s->requester[n].boot_default ? 2 : 0);
    }
}

static const VMStateDescription vmstate_sam = {
    .name = TYPE_ARM_CMN_S3 "/sam",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(region, CMNSAM, CMN_REGIONS),
        VMSTATE_UINT64_ARRAY(end, CMNSAM, CMN_REGIONS),
        VMSTATE_UINT64_ARRAY(target, CMNSAM, CMN_REGIONS / 4),
        VMSTATE_UINT64(status, CMNSAM),
        VMSTATE_UINT64(rcr, CMNSAM),
        VMSTATE_UINT64(scr, CMNSAM),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_sam_hash = {
    .name = TYPE_ARM_CMN_S3 "/sam-hash",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(hash_region, CMNSAM, CMN_HASH_REGIONS),
        VMSTATE_UINT64_ARRAY(hash_end, CMNSAM, CMN_HASH_REGIONS),
        VMSTATE_UINT64_ARRAY(hash_control, CMNSAM, CMN_HASH_REGIONS),
        VMSTATE_UINT64_ARRAY(hn_target, CMNSAM, CMN_HN_TARGETS / 4),
        VMSTATE_UINT64(hn_count, CMNSAM),
        VMSTATE_UINT64(hash_mask, CMNSAM),
        VMSTATE_UINT64_ARRAY(cal_mode, CMNSAM, CMN_HASH_REGIONS / 4),
        VMSTATE_END_OF_LIST()
    },
};

static bool cmn_hash_needed(void *opaque)
{
    return true;
}

static const VMStateDescription vmstate_cmn_hash = {
    .name = TYPE_ARM_CMN_S3 "/hash",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cmn_hash_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(sam, ARMCMNS3State, CMN_RNSAMS, 0,
                             vmstate_sam_hash, CMNSAM),
        VMSTATE_END_OF_LIST()
    },
};

static int cmn_pre_load(void *opaque)
{
    ARMCMNS3State *s = opaque;

    /* Older streams have no hashed configuration subsection. */
    for (unsigned i = 0; i < CMN_RNSAMS; i++) {
        cmn_hash_reset(&s->sam[i]);
    }
    return 0;
}

static const VMStateDescription vmstate_cmn = {
    .name = TYPE_ARM_CMN_S3,
    .version_id = 2,
    .minimum_version_id = 2,
    .pre_load = cmn_pre_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(sam, ARMCMNS3State, CMN_RNSAMS, 0,
                             vmstate_sam, CMNSAM),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cmn_hash,
        NULL
    },
};

static void cmn_realize(DeviceState *dev, Error **errp)
{
    ARMCMNS3State *s = ARM_CMN_S3(dev);

    if (s->downstream) {
        address_space_init(&s->downstream_as, s->downstream,
                           "cmn-downstream");
    }
}

static const Property cmn_properties[] = {
    DEFINE_PROP_LINK("downstream", ARMCMNS3State, downstream,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static void cmn_init(Object *obj)
{
    ARMCMNS3State *s = ARM_CMN_S3(obj);

    memory_region_init_io(&s->iomem, obj, &cmn_ops, s,
                          TYPE_ARM_CMN_S3, GiB);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (unsigned i = 0; i < CMN_RNSAMS; i++) {
        CMNRequester *req = &s->requester[i];
        g_autofree char *name = g_strdup_printf("cmn-requester%u", i);

        req->cmn = s;
        req->index = i;
        memory_region_init_io(&req->mr, obj, &cmn_request_ops, req,
                              name, 1ULL << 48);
        /* A requester can reach this device's own GPV downstream. */
        req->mr.disable_reentrancy_guard = true;
    }
}

static void cmn_finalize(Object *obj)
{
    ARMCMNS3State *s = ARM_CMN_S3(obj);

    if (s->dtc) {
        timer_free(s->dtc->timer);
        g_free(s->dtc);
    }
    g_free(s->ras);

    if (s->downstream_as.root) {
        address_space_destroy(&s->downstream_as);
    }
}

static void cmn_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = cmn_realize;
    device_class_set_props(dc, cmn_properties);
    device_class_set_legacy_reset(dc, cmn_reset);
    dc->vmsd = &vmstate_cmn;
}

static const TypeInfo cmn_type = {
    .name = TYPE_ARM_CMN_S3,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMCMNS3State),
    .instance_init = cmn_init,
    .instance_finalize = cmn_finalize,
    .class_init = cmn_class_init,
};

static void cmn_register_types(void)
{
    type_register_static(&cmn_type);
}

type_init(cmn_register_types);
