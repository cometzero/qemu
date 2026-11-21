/*
 * Zena RSE boot control, lifecycle/OTP and security alarm manager.
 * Register contracts: Zena CSS guide 110125 and TF-M rse/common,
 * drivers/lcm/lcm_drv.c, drivers/sam/sam_drv.c and sam_reg_map.h.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/misc/zena-rse-bootctrl.h"
#include "target/arm/cpu.h"
#include "system/system.h"

#define OTP_BYTES 0x10000
#define LCS_CM 0xcccc3c3cU
#define LCS_DM 0xdddd5a5aU
#define LCS_SE 0xeeeea5a5U
#define LCS_RMA 0xffffc3c3U
#define LCS_INVALID 0xdeadbeefU
#define SAM_CFG_FIRST (0x14 / 4)
#define SAM_CFG_WORDS ((0x70 - 0x14) / 4)

typedef struct RSEBootRegion {
    MemoryRegion mr;
    ZenaRSEBootCtrl *s;
    unsigned index;
} RSEBootRegion;

struct ZenaRSEBootCtrl {
    SysBusDevice parent_obj;
    RSEBootRegion region[ZENA_RSE_BOOT_NUM_REGIONS];
    qemu_irq irq[6];
    bool dma_boot;
    bool fvp_secure_unprivileged;
    uint32_t sam_event_counters;
    uint32_t dma_gpo;
    qemu_irq dma_trigger[6];
    bool integrity_success;
    bool sam_config_valid;
    ARMCPU *cpu;
    char *otp_image;
    char *otp_output;
    Notifier exit_notifier;
    uint32_t init_svtor;
    uint32_t initial_lcs;
    uint32_t lcs;
    uint32_t sys[0x260 / 4];
    uint32_t lcm[0x140 / 4];
    uint32_t sam[0xbc / 4];
    uint32_t sam_shadow[SAM_CFG_WORDS];
    uint32_t ilcu[0x6c / 4];
    uint32_t integ_sys[0x14 / 4];
    uint32_t dcsu[0x154 / 4];
    uint64_t dcsu_written;
    uint32_t otpw_gp[2];
    bool reset_seen;
    uint8_t otp[OTP_BYTES];
    uint32_t watchdog_levels;
    uint32_t pending_syndrome;
    uint32_t cpupwrcfg;
    bool cm_keys_committed;
    bool dm_keys_committed;
};

static bool rse_boot_access(RSEBootRegion *r, MemTxAttrs attrs)
{
    bool fvp_region = r->index == ZENA_RSE_BOOT_SYSCTRL ||
                      r->index == ZENA_RSE_BOOT_LCM ||
                      r->index == ZENA_RSE_BOOT_SAM ||
                      r->index == ZENA_RSE_BOOT_INTEGRATION;

    /* FVP permits these Secure unprivileged accesses; CRSAS specifies SP. */
    return attrs.unspecified || (attrs.secure &&
           (!attrs.user || (r->s->fvp_secure_unprivileged && fvp_region)));
}

static uint32_t boot_id(hwaddr addr, uint8_t part)
{
    static const uint8_t id[] = {
        4, 0, 0, 0, 0, 0xb8, 0x0b, 0, 0x0d, 0xf0, 5, 0xb1,
    };

    return addr == 0xfe0 ? part : id[(addr - 0xfd0) / 4];
}

static uint32_t otp_word(ZenaRSEBootCtrl *s, unsigned offset)
{
    return ldl_le_p(s->otp + offset);
}

bool zena_rse_bootctrl_otp_read(ZenaRSEBootCtrl *s, unsigned offset,
                              void *buffer, size_t size)
{
    if (offset > OTP_BYTES || size > OTP_BYTES - offset) {
        return false;
    }
    memcpy(buffer, s->otp + offset, size);
    return true;
}

static uint32_t otp_tp_mode(ZenaRSEBootCtrl *s)
{
    switch (otp_word(s, 0xe0)) {
    case 0:
        return 0x000033cc;
    case 0x0000ffff:
        return 0x111155aa;
    case 0xffff0000:
        return 0x2222aa55;
    default:
        return LCS_INVALID;
    }
}

static void boot_dma_triggers(ZenaRSEBootCtrl *s)
{
    bool ready = s->ilcu[0x68 / 4] & 1;
    bool diagnostic = s->lcs == LCS_RMA ||
                      (s->lcs == LCS_CM && !otp_word(s, 0xe0));
    bool mission = s->lcs == LCS_CM || s->lcs == LCS_DM || s->lcs == LCS_SE;

    /* TF-M dma_config.yaml trigger assignments and LCM seed-valid gating. */
    qemu_set_irq(s->dma_trigger[0], ready && diagnostic);
    qemu_set_irq(s->dma_trigger[1], ready && mission && !diagnostic);
    qemu_set_irq(s->dma_trigger[2], ready && !diagnostic &&
                  (s->lcs == LCS_CM || s->lcs == LCS_DM));
    qemu_set_irq(s->dma_trigger[3], ready && s->lcs == LCS_SE);
    qemu_set_irq(s->dma_trigger[4], s->sam_config_valid);
    qemu_set_irq(s->dma_trigger[5], s->ilcu[4 / 4] == 2 && s->integrity_success);
}

static void boot_integrity_success(void *opaque, int n, int level)
{
    ZenaRSEBootCtrl *s = opaque;

    s->integrity_success = level;
    boot_dma_triggers(s);
}

static unsigned otp_key_zeros(ZenaRSEBootCtrl *s, unsigned key)
{
    unsigned zeros = 0;

    for (unsigned i = key * 32; i < (key + 1) * 32; i++) {
        zeros += 8 - ctpop8(s->otp[i]);
    }
    return zeros;
}

static uint32_t otp_key_errors(ZenaRSEBootCtrl *s)
{
    uint32_t errors = 0;

    for (unsigned i = 0; i < 7; i++) {
        unsigned off = i < 4 ? 0xe4 : i < 6 ? 0xec : 0xe8;
        unsigned byte = i < 4 ? i : i < 6 ? i - 4 : 0;
        bool committed = i < 4 ? s->cm_keys_committed :
                         i < 6 ? s->dm_keys_committed : s->lcs != LCS_CM;
        unsigned count = otp_key_zeros(s, i);

        /* ROTPK may be blank: CM_CONFIG2 stores its zero count modulo 256. */
        if (committed && ((i < 6 && count == 256) ||
            (count & 0xff) != extract32(otp_word(s, off), byte * 8, 8))) {
            errors |= 1U << i;
        }
    }
    return errors;
}

static void boot_set_vtor(ZenaRSEBootCtrl *s, uint32_t value)
{
    if (s->cpu) {
        object_property_set_uint(OBJECT(s->cpu), "init-svtor", value & ~0x7fU,
                                 &error_abort);
    }
}

uint32_t zena_rse_bootctrl_reset_vector(ZenaRSEBootCtrl *s)
{
    return s->sys[0x110 / 4] & ~0x7fU;
}

static void boot_reset_request(ZenaRSEBootCtrl *s, uint32_t syndrome)
{
    s->pending_syndrome = syndrome;
    /* SWRESET is system cold reset; other sources retain their local route. */
    qemu_irq_pulse(s->irq[syndrome & (1 << 5) ? 4 : 0]);
}

/* Guide table 9-755/756: only the non-secure watchdog reset is maskable. */
uint32_t zena_rse_bootctrl_dma_boot(ZenaRSEBootCtrl *s, uint32_t *attributes)
{
    *attributes = s->sys[0x254 / 4] >> 8;
    return (s->sys[0x254 / 4] & 1) ?
           0x10000000 | s->sys[0x258 / 4] : 0;
}

bool zena_rse_bootctrl_cpu_wait(ZenaRSEBootCtrl *s)
{
    return s->sys[0x120 / 4] & 1;
}

static void boot_dma_gpo(void *opaque, int n, int level)
{
    ZenaRSEBootCtrl *s = opaque;

    s->dma_gpo = deposit32(s->dma_gpo, n, 1, !!level);
}

static void boot_watchdog_reset(void *opaque, int n, int level)
{
    ZenaRSEBootCtrl *s = opaque;

    s->watchdog_levels = deposit32(s->watchdog_levels, n, 1, !!level);
    if (level && (n || (s->sys[0x104 / 4] & (1 << 1)))) {
        boot_reset_request(s, 1U << (n + 1));
    }
}

static void sam_update(ZenaRSEBootCtrl *s)
{
    unsigned responses = 0;

    for (unsigned n = 0; n < 64; n++) {
        unsigned bank = n / 32;
        unsigned route = extract32(s->sam[0x24 / 4 + n / 8],
                                   (n % 8) * 4, 4);

        if ((s->sam[1 + bank] & s->sam[0x14 / 4 + bank] &
             (1U << (n % 32))) && (route & 8)) {
            responses |= 1U << (route & 7);
        }
    }
    qemu_set_irq(s->irq[1], !!(responses & (1 << 4)));
    qemu_set_irq(s->irq[2], !!(responses & (1 << 3)));
    qemu_set_irq(s->irq[3], !!(responses & (1 << 2)));
    if (responses & 3) {
        boot_reset_request(s, responses & 1 ? 1 : 2);
    }
}

static void sam_event(void *opaque, int n, int level)
{
    ZenaRSEBootCtrl *s = opaque;

    if (level && (s->sam[0x1c / 4 + n / 32] & (1U << (n % 32)))) {
        s->sam[1 + n / 32] |= 1U << (n % 32);
        sam_update(s);
    }
}

static MemTxResult sys_write(ZenaRSEBootCtrl *s, hwaddr addr, uint32_t value)
{
    switch (addr) {
    case 0:
    case 0x128:
        break;
    case 4:
        s->sys[0] |= value;
        break;
    case 8:
        s->sys[0] &= ~value;
        break;
    case 0xc:
        s->sys[addr / 4] |= value & 1;
        break;
    case 0x10:
    case 0x14:
        if (!(s->sys[0xc / 4] & 1)) {
            /* shortcut: instantaneous clock handshake, no clock switching. */
            s->sys[addr / 4] = (value & 0xff) | ((value & 0xff) << 16);
        }
        break;
    case 0x108:
        if (value & (1 << 5)) {
            boot_reset_request(s, (value & 0xff000000) | (1 << 5));
        }
        break;
    case 0x110:
        if (!(s->sys[addr / 4] & 1)) {
            s->sys[addr / 4] = value & 0xffffff81;
            boot_set_vtor(s, value);
        }
        break;
    case 0x104:
        s->sys[addr / 4] = value & 0x102;
        if ((value & 2) && (s->watchdog_levels & 1)) {
            boot_reset_request(s, 2);
        }
        break;
    case 0x120:
        s->sys[addr / 4] = value & 0xf;
        qemu_set_irq(s->irq[5], value & 1);
        break;
    case 0x18:
    case 0x100:
    case 0x10c:
    case 0x124:
    case 0x1fc:
    case 0x250:
    case 0x258:
    case 0x25c:
        s->sys[addr / 4] = value;
        break;
    case 0x254:
        s->sys[addr / 4] = value & 0x3ff01;
        break;
    default:
        break;
    }
    return MEMTX_OK;
}

static bool otp_write_allowed(ZenaRSEBootCtrl *s, unsigned addr, unsigned size)
{
    if (s->lcm[0xc / 4] || addr + size > OTP_BYTES) {
        return false;
    }
    if (addr < 0x80) {
        return s->lcs == LCS_CM && !s->cm_keys_committed;
    }
    if (addr < 0xc0) {
        return s->lcs == LCS_DM && !s->dm_keys_committed;
    }
    if (addr < 0xe0) {
        return s->lcs == LCS_CM;
    }
    if (addr == 0xe0) {
        return s->lcs == LCS_CM && otp_word(s, 0xe0) == 0;
    }
    if (addr == 0xe4 || addr == 0xe8 || addr == 0xf0) {
        return s->lcs == LCS_CM;
    }
    if (addr == 0xec || addr == 0xf4) {
        if (addr == 0xf4 && s->lcm[0x10 / 4]) {
            return false;
        }
        return s->lcs == LCS_DM || s->lcs == LCS_SE;
    }
    /* User OTP includes monotonically programmed runtime NV counters. */
    return addr >= 0xf8;
}

static MemTxResult lcm_write(ZenaRSEBootCtrl *s, hwaddr addr,
                             uint64_t value, unsigned size)
{
    if (addr >= 0x1000) {
        unsigned off = addr - 0x1000;

        if (s->lcs == LCS_RMA && off < 0xc0 &&
            size == 4 && value == UINT32_MAX) {
            stl_le_p(s->otp + off, UINT32_MAX);
            return MEMTX_OK;
        }
        if (!otp_write_allowed(s, off, size)) {
            return MEMTX_ERROR;
        }
        if (off == 0xe4 || off == 0xec) {
            uint32_t counts = 0;
            unsigned first = off == 0xe4 ? 0 : 4;
            unsigned last = off == 0xe4 ? 4 : 6;

            /* These command words read back the hardware key-check result. */
            if (size != 4 || value != UINT32_MAX) {
                return MEMTX_ERROR;
            }
            for (unsigned i = first; i < last; i++) {
                unsigned count = otp_key_zeros(s, i);

                if (count == 256) {
                    s->lcm[4 / 4] |= 1U << i;
                    return MEMTX_ERROR;
                }
                counts |= count << ((i - first) * 8);
            }
            stl_le_p(s->otp + off, counts);
            if (off == 0xe4) {
                s->cm_keys_committed = true;
            } else {
                s->dm_keys_committed = true;
                s->lcs = LCS_SE;
            }
            return MEMTX_OK;
        }
        for (unsigned i = 0; i < size; i++) {
            s->otp[off + i] |= value >> (i * 8);
        }
        if (off == 0xe8 && s->cm_keys_committed) {
            unsigned zeros = otp_key_zeros(s, 6);
            if ((zeros & 0xff) != (value & 0xff)) {
                s->lcm[4 / 4] |= 1 << 6;
                return MEMTX_ERROR;
            }
            s->lcs = LCS_DM;
        }
        if (off == 0xf0 || off == 0xf4) {
            if (value == UINT32_MAX) {
                s->lcs = LCS_RMA;
            }
        }
        return MEMTX_OK;
    }
    if (size != 4) {
        return MEMTX_ERROR;
    }
    switch (addr) {
    case 0xc:
        if (value == 0xfa7a1eee) {
            s->lcm[addr / 4] = UINT32_MAX;
        }
        break;
    case 0x10:
        s->lcm[addr / 4] |= value;
        break;
    case 0x14:
        if (value == 0x5ec10e1e && !s->lcm[0xc / 4] &&
            !s->lcm[addr / 4] &&
            otp_tp_mode(s) != 0x33cc && otp_tp_mode(s) != LCS_INVALID) {
            s->lcm[addr / 4] = UINT32_MAX;
            /* TF-M waits for this reset before consuming the true value. */
            boot_reset_request(s, 1 << 6);
        }
        break;
    case 0x100 ... 0x10c:
        value &= ~s->lcm[(addr + 0x10) / 4];
        s->lcm[addr / 4] = (s->lcm[addr / 4] &
                            s->lcm[(addr + 0x10) / 4]) | value;
        break;
    case 0x110 ... 0x11c:
        s->lcm[addr / 4] |= value;
        break;
    default:
        break;
    }
    return MEMTX_OK;
}

static bool sam_reserved_counter(ZenaRSEBootCtrl *s, hwaddr addr)
{
    return addr >= 0x44 + 4 * s->sam_event_counters && addr <= 0x60;
}

static MemTxResult sam_write(ZenaRSEBootCtrl *s, hwaddr addr, uint32_t value)
{
    if (sam_reserved_counter(s, addr)) {
        return MEMTX_OK;
    }
    if (addr == 0xc || addr == 0x10) {
        s->sam[(addr - 8) / 4] &= ~value;
    } else if (addr >= 0x14 && addr < 0x70) {
        if (!(s->sam[0x6c / 4] & 1)) {
            s->sam_shadow[addr / 4 - SAM_CFG_FIRST] = value;
        }
    } else if (addr == 0x70) {
        unsigned zeros = 0;

        for (unsigned i = 0; i < SAM_CFG_WORDS; i++) {
            if (!sam_reserved_counter(s, 4 * (SAM_CFG_FIRST + i))) {
                zeros += 32 - ctpop32(s->sam_shadow[i]);
            }
        }
        if (value == zeros && !(s->sam[0x6c / 4] & 1)) {
            memcpy(s->sam + SAM_CFG_FIRST, s->sam_shadow,
                   sizeof(s->sam_shadow));
            s->sam[addr / 4] = value;
            s->sam_config_valid = true;
            boot_dma_triggers(s);
        } else if (value != zeros) {
            sam_event(s, 0, 1);
        }
    } else if (addr >= 0x74 && addr <= 0xb8) {
        s->sam[addr / 4] &= ~value;
    }
    sam_update(s);
    return MEMTX_OK;
}

static uint32_t dcsu_status(ZenaRSEBootCtrl *s, hwaddr addr)
{
    switch (addr) {
    case 0x34:
        /* The in-memory OTP backend is ready after device realization. */
        return (1 << 7) | (s->ilcu[0x68 / 4] << 6) |
               (s->ilcu[4 / 4] << 4) | (s->ilcu[8 / 4] << 3);
    case 0x48:
    case 0x4c:
        return s->sam[1 + (addr - 0x48) / 4];
    case 0x50:
        return s->dma_gpo;
    case 0x60:
        return s->ilcu[0xc / 4] & 0x700;
    default:
        /* Unconnected PSI and physical OTP debug signals remain low. */
        return 0;
    }
}

static MemTxResult integration_read(ZenaRSEBootCtrl *s, hwaddr addr,
                                    uint64_t *value)
{
    if (addr < 0x1000) {
        if (addr >= 0xfd0) {
            *value = addr == 0xfe4 ? 0xb7 : boot_id(addr, 0xeb);
        } else if (addr < sizeof(s->ilcu) && addr != 0x60 && addr != 0x64) {
            *value = s->ilcu[addr / 4];
        }
        return MEMTX_OK;
    }
    if (addr < 0x2000) {
        /* GP_AON_0/1: TF-M +0x8; FVP reset parameters confirm +0xc. */
        if (addr == 0x1008 || addr == 0x100c) {
            *value = s->otpw_gp[(addr - 0x1008) / 4];
            return MEMTX_OK;
        }
        qemu_log_mask(LOG_UNIMP, "RSE OTP wrapper read at 0x%" HWADDR_PRIx
                      " is not implemented\n", addr - 0x1000);
        return MEMTX_ERROR;
    }
    addr -= 0x2000;
    if (addr >= 0xfd0) {
        *value = addr == 0xfe4 ? 0xb7 : addr == 0xff4 ? 0x90 :
                 boot_id(addr, 0x76);
    } else if (addr >= 0x34 && addr <= 0x60) {
        *value = dcsu_status(s, addr);
    } else if (addr < sizeof(s->dcsu)) {
        *value = s->dcsu[addr / 4];
    }
    return MEMTX_OK;
}

static MemTxResult integration_write(ZenaRSEBootCtrl *s, hwaddr addr,
                                     uint32_t value)
{
    if (addr < 0x1000) {
        switch (addr) {
        case 4:
            if ((value & 3) == 3) {
                return MEMTX_ERROR; /* Reserved trigger source. */
            }
            s->ilcu[addr / 4] = value & 3;
            break;
        case 8:
            s->ilcu[addr / 4] = value & 1;
            break;
        case 0xc:
            if ((value & 7) > 3) {
                return MEMTX_ERROR; /* Reserved clock divider. */
            }
            /* No clock latency: selected divider becomes current. */
            s->ilcu[addr / 4] = (value & 7) | ((value & 7) << 8);
            break;
        case 0x10:
            s->ilcu[addr / 4] = value & 0xffff;
            break;
        case 0x60:
        case 0x64:
            s->ilcu[addr / 4] = value;
            break;
        case 0x68:
            s->ilcu[addr / 4] |= value & 1;
            break;
        }
        boot_dma_triggers(s);
        return MEMTX_OK;
    }
    if (addr < 0x2000) {
        if (addr == 0x1008 || addr == 0x100c) {
            s->otpw_gp[(addr - 0x1008) / 4] = value;
            return MEMTX_OK;
        }
        qemu_log_mask(LOG_UNIMP, "RSE OTP wrapper write at 0x%" HWADDR_PRIx
                      " is not implemented\n", addr - 0x1000);
        return MEMTX_ERROR;
    }
    addr -= 0x2000;
    if (addr <= 0x14 || addr == 0x30 || addr == 0xf0) {
        uint64_t mask = BIT_ULL(addr / 4);

        if (!(s->dcsu_written & mask)) {
            s->dcsu_written |= mask;
            s->dcsu[addr / 4] = value;
        }
        return MEMTX_OK;
    }
    switch (addr) {
    case 0x84:
        s->dcsu[addr / 4] = value & 3;
        break;
    case 0x88:
        s->dcsu[0x80 / 4] &= ~(value & 3);
        break;
    case 0x90:
        /* Control APB can acknowledge RX but cannot create host commands. */
        s->dcsu[addr / 4] = (s->dcsu[addr / 4] & 0xffffff) |
                           (value & 0xff000000);
        if (value & 0xff000000) {
            s->dcsu[addr / 4] &= ~0xff;
        }
        break;
    case 0xc0:
        /* No diagnostic host is attached: requests remain unacknowledged. */
        s->dcsu[addr / 4] = value & 0xffffff;
        break;
    case 0xc4 ... 0xd4:
    case 0xf8:
    case 0xfc:
        s->dcsu[addr / 4] = value;
        break;
    case 0xf4:
        s->dcsu[addr / 4] = value & 0x1fffffff;
        break;
    }
    return MEMTX_OK;
}

static MemTxResult integration_sys_write(ZenaRSEBootCtrl *s, hwaddr addr,
                                         uint32_t value)
{
    /*
     * Guide 9.4.15.2: source/divider acknowledgements follow the request.
     * The board clock remains fixed at 100 MHz; this does not model a PLL
     * or change the execution rate of the CPU or its attached peripherals.
     */
    switch (addr) {
    case 0:
        value &= 0xff;
        if (value != 1 && value != 2) {
            return MEMTX_ERROR; /* Other clock selections are reserved. */
        }
        s->integ_sys[0] = value | (value << 8);
        break;
    case 4:
        value &= 0x1f;
        s->integ_sys[1] = value | (value << 16);
        break;
    case 0x10:
        /* Single chip; SCP/MCP reset and error-clear outputs are unused. */
        s->integ_sys[4] = value & 0x1b;
        break;
    }
    return MEMTX_OK;
}

static MemTxResult boot_read(void *opaque, hwaddr addr, uint64_t *value,
                             unsigned size, MemTxAttrs attrs)
{
    RSEBootRegion *r = opaque;
    ZenaRSEBootCtrl *s = r->s;

    *value = 0;
    if (!rse_boot_access(r, attrs)) {
        return MEMTX_ERROR;
    }
    if (r->index == ZENA_RSE_BOOT_LCM && addr >= 0x1000) {
        unsigned off = addr - 0x1000;

        if (off + size > OTP_BYTES) {
            return MEMTX_DECODE_ERROR;
        }
        if (off < 0xc0 && (s->lcs == LCS_SE || s->lcs == LCS_RMA)) {
            return MEMTX_OK;
        }
        if ((off == 0xe4 && s->cm_keys_committed) ||
            (off == 0xec && s->dm_keys_committed)) {
            *value = s->lcm[4 / 4];
            return MEMTX_OK;
        }
        for (unsigned i = 0; i < size; i++) {
            *value |= (uint64_t)s->otp[off + i] << (i * 8);
        }
        return MEMTX_OK;
    }
    if (size != 4) {
        return MEMTX_ERROR;
    }
    switch (r->index) {
    case ZENA_RSE_BOOT_SYSCTRL:
        if (addr >= 0xfd0) {
            *value = boot_id(addr, 0xc2);
        } else if (addr < sizeof(s->sys)) {
            *value = s->sys[addr / 4];
        }
        break;
    case ZENA_RSE_BOOT_CPUCTRL:
        if ((addr & 0xfff) >= 0xfd0) {
            *value = boot_id(addr & 0xfff, addr < 0x2000 ? 0xc6 : 0x5a);
        } else if (addr == 0x2000) {
            *value = s->cpupwrcfg;
        } else if (addr == 0x1000 && s->cpu) {
            *value = s->cpu->env.v7m.security_locks;
        }
        break;
    case ZENA_RSE_BOOT_LCM:
        switch (addr) {
        case 0:
            *value = s->lcs;
            break;
        case 8:
            *value = otp_tp_mode(s);
            break;
        case 0x18:
            *value = 16;
            break;
        case 0x1c:
            *value = OTP_BYTES;
            break;
        case 0x20:
            *value = extract32(otp_word(s, 0xe8), 8, 16);
            break;
        default:
            if (addr < sizeof(s->lcm)) {
                *value = s->lcm[addr / 4];
            }
            break;
        }
        break;
    case ZENA_RSE_BOOT_SAM:
        if (addr >= 0xfd0) {
            *value = addr == 0xfe4 ? 0xb0 : boot_id(addr, 0xf4);
        } else if (addr < sizeof(s->sam)) {
            *value = s->sam[addr / 4];
        }
        break;
    case ZENA_RSE_BOOT_INTEGRATION:
        return integration_read(s, addr, value);
    case ZENA_RSE_BOOT_INTEGRATION_SYSCTRL:
        if (addr >= 0xfd0) {
            *value = addr == 0xfe4 ? 0xb7 : boot_id(addr, 0xef);
        } else if (addr < sizeof(s->integ_sys)) {
            *value = s->integ_sys[addr / 4];
        }
        break;
    }
    return MEMTX_OK;
}

static MemTxResult boot_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size, MemTxAttrs attrs)
{
    RSEBootRegion *r = opaque;
    ZenaRSEBootCtrl *s = r->s;

    if (!rse_boot_access(r, attrs)) {
        return MEMTX_ERROR;
    }
    if (r->index == ZENA_RSE_BOOT_LCM) {
        return lcm_write(s, addr, value, size);
    }
    if (size != 4) {
        return MEMTX_OK; /* Control frames ignore narrow writes. */
    }
    switch (r->index) {
    case ZENA_RSE_BOOT_SYSCTRL:
        return sys_write(s, addr, value);
    case ZENA_RSE_BOOT_CPUCTRL:
        if (addr == 0x1000 && s->cpu) {
            s->cpu->env.v7m.security_locks |= value & 0x3f;
        }
        if (addr == 0x2000) {
            s->cpupwrcfg = value;
        }
        break;
    case ZENA_RSE_BOOT_SAM:
        return sam_write(s, addr, value);
    case ZENA_RSE_BOOT_INTEGRATION:
        return integration_write(s, addr, value);
    case ZENA_RSE_BOOT_INTEGRATION_SYSCTRL:
        return integration_sys_write(s, addr, value);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps boot_ops = {
    .read_with_attrs = boot_read,
    .write_with_attrs = boot_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void boot_reset_enter(Object *obj, ResetType type)
{
    ZenaRSEBootCtrl *s = ZENA_RSE_BOOTCTRL(obj);
    uint32_t gret = s->sys[0x10c / 4];
    uint32_t gretex = s->sys[0x250 / 4];
    uint32_t vector = s->sys[0x110 / 4];
    uint32_t cpuwait = s->sys[0x120 / 4];
    uint32_t dma_enable = s->sys[0x254 / 4];
    uint32_t dma_address = s->sys[0x258 / 4];
    bool warm = s->pending_syndrome &&
                !(s->pending_syndrome & ((1 << 5) | (7 << 1)));
    bool provisioning = s->pending_syndrome & (1 << 6);
    uint32_t dcu[8];

    memcpy(dcu, s->lcm + 0x100 / 4, sizeof(dcu));

    if (!warm) {
        uint32_t previous[13] = { 0 };

        if (s->reset_seen) {
            previous[0] = s->dcsu[0x30 / 4];
            for (unsigned i = 1; i < ARRAY_SIZE(previous); i++) {
                previous[i] = dcsu_status(s, 0x30 + i * 4);
            }
        }
        memset(s->ilcu, 0, sizeof(s->ilcu));
        memset(s->dcsu, 0, sizeof(s->dcsu));
        memcpy(s->dcsu + 0x120 / 4, previous, sizeof(previous));
        s->dcsu_written = 0;
        s->ilcu[0x60 / 4] = 0x5eed3100;
        s->ilcu[0x64 / 4] = 0x63325eed;
    }
    s->reset_seen = true;
    memset(s->sys, 0, sizeof(s->sys));
    memset(s->lcm, 0, sizeof(s->lcm));
    memset(s->sam, 0, sizeof(s->sam));
    memset(s->sam_shadow, 0, sizeof(s->sam_shadow));
    memset(s->integ_sys, 0, sizeof(s->integ_sys));
    s->integ_sys[0] = 0x101;
    s->integ_sys[1] = 0xf000f;
    s->integ_sys[4] = 3;
    s->cpupwrcfg = 0;
    s->watchdog_levels = 0;
    s->sam_config_valid = false;
    s->integrity_success = false;
    s->lcm[4 / 4] = otp_key_errors(s);
    /* Keep the existing CPU-release profile unless DMA boot is selected. */
    s->sys[0x100 / 4] = s->pending_syndrome ?: 0x80000000;
    s->sys[0x104 / 4] = 0x100;
    s->sys[0x110 / 4] = warm ? vector : s->init_svtor;
    s->sys[0x120 / 4] = warm && s->dma_boot ? cpuwait : s->dma_boot ? 0xf : 0xe;
    s->sys[0x254 / 4] = warm && s->dma_boot ? dma_enable : s->dma_boot ? 1 : 0;
    s->sys[0x258 / 4] = warm && s->dma_boot ? dma_address : 0x0101f000;
    s->sys[0x1fc / 4] = 3;
    s->sys[0x25c / 4] = 0xaaaaaaaa;
    if (warm) {
        s->sys[0x10c / 4] = gret;
        s->sys[0x250 / 4] = gretex;
    }
    s->sam[0] = (s->sam_event_counters - 1) << 8;
    for (unsigned i = 0; i < 4; i++) {
        s->lcm[0x100 / 4 + i] = UINT32_MAX;
    }
    if (provisioning) {
        s->lcm[0x14 / 4] = UINT32_MAX;
        memcpy(s->lcm + 0x100 / 4, dcu, sizeof(dcu));
    }
    s->pending_syndrome = 0;
}

static void boot_reset_hold(Object *obj, ResetType type)
{
    ZenaRSEBootCtrl *s = ZENA_RSE_BOOTCTRL(obj);

    for (unsigned i = 0; i < ARRAY_SIZE(s->irq); i++) {
        qemu_set_irq(s->irq[i], 0);
    }
    boot_dma_triggers(s);
}

static void boot_otp_save(Notifier *notifier, void *data)
{
    ZenaRSEBootCtrl *s = container_of(notifier, ZenaRSEBootCtrl, exit_notifier);
    g_autoptr(GError) error = NULL;

    if (!g_file_set_contents(s->otp_output, (const char *)s->otp,
                             sizeof(s->otp), &error)) {
        error_report("Cannot save RSE OTP image '%s': %s",
                     s->otp_output, error->message);
    }
}

static void boot_unrealize(DeviceState *dev)
{
    ZenaRSEBootCtrl *s = ZENA_RSE_BOOTCTRL(dev);

    if (s->otp_output) {
        qemu_remove_exit_notifier(&s->exit_notifier);
    }
}

static void boot_realize(DeviceState *dev, Error **errp)
{
    ZenaRSEBootCtrl *s = ZENA_RSE_BOOTCTRL(dev);

    if (s->sam_event_counters < 1 || s->sam_event_counters > 8) {
        error_setg(errp, "RSE SAM requires 1..8 event counters");
        return;
    }
    if (s->otp_image && s->otp_output) {
        g_autofree char *input = g_canonicalize_filename(s->otp_image, NULL);
        g_autofree char *output = g_canonicalize_filename(s->otp_output, NULL);
        struct stat input_stat, output_stat;

        if (!strcmp(input, output) ||
            (stat(input, &input_stat) == 0 && stat(output, &output_stat) == 0 &&
             input_stat.st_dev == output_stat.st_dev &&
             input_stat.st_ino == output_stat.st_ino)) {
            error_setg(errp, "RSE OTP output must differ from its input image");
            return;
        }
    }
    if (s->otp_image) {
        g_autofree char *data = NULL;
        g_autoptr(GError) error = NULL;
        gsize size;

        if (!g_file_get_contents(s->otp_image, &data, &size, &error)) {
            error_setg(errp, "Cannot load RSE OTP image: %s", error->message);
            return;
        }
        if (size > OTP_BYTES) {
            error_setg(errp, "RSE OTP image exceeds 64 KiB");
            return;
        }
        memcpy(s->otp, data, size);
    }
    if (s->initial_lcs) {
        if (s->initial_lcs != LCS_CM && s->initial_lcs != LCS_DM &&
            s->initial_lcs != LCS_SE && s->initial_lcs != LCS_RMA) {
            error_setg(errp, "Invalid RSE lifecycle state");
            return;
        }
        s->lcs = s->initial_lcs;
    } else {
        s->lcs = otp_word(s, 0xec) ? LCS_SE :
                 otp_word(s, 0xe8) ? LCS_DM : LCS_CM;
    }
    s->cm_keys_committed = s->lcs != LCS_CM;
    s->dm_keys_committed = s->lcs == LCS_SE || s->lcs == LCS_RMA;
    if (s->otp_output) {
        s->exit_notifier.notify = boot_otp_save;
        qemu_add_exit_notifier(&s->exit_notifier);
    }
}

static const Property boot_props[] = {
    DEFINE_PROP_UINT32("sam-event-counters", ZenaRSEBootCtrl,
                       sam_event_counters, 8),
    DEFINE_PROP_BOOL("fvp-secure-unprivileged", ZenaRSEBootCtrl,
                     fvp_secure_unprivileged, false),
    DEFINE_PROP_BOOL("dma-boot", ZenaRSEBootCtrl, dma_boot, false),
    DEFINE_PROP_STRING("otp-image", ZenaRSEBootCtrl, otp_image),
    DEFINE_PROP_STRING("otp-output", ZenaRSEBootCtrl, otp_output),
    DEFINE_PROP_UINT32("lcs", ZenaRSEBootCtrl, initial_lcs, 0),
    DEFINE_PROP_UINT32("init-svtor", ZenaRSEBootCtrl, init_svtor, 0x11000000),
    DEFINE_PROP_LINK("cpu", ZenaRSEBootCtrl, cpu, TYPE_ARM_CPU, ARMCPU *),
};

static bool boot_cm_committed(Object *obj, Error **errp)
{
    return ZENA_RSE_BOOTCTRL(obj)->cm_keys_committed;
}

static bool boot_dm_committed(Object *obj, Error **errp)
{
    return ZENA_RSE_BOOTCTRL(obj)->dm_keys_committed;
}

static void boot_init(Object *obj)
{
    ZenaRSEBootCtrl *s = ZENA_RSE_BOOTCTRL(obj);
    static const char *const names[] = {
        "sysctrl", "cpuctrl", "lcm", "sam", "integration",
        "integration-sysctrl",
    };
    static const uint32_t sizes[] = {
        0x1000, 0x10000, 0x11000, 0x1000, 0x3000, 0x1000,
    };

    for (unsigned i = 0; i < ARRAY_SIZE(s->region); i++) {
        s->region[i].s = s;
        s->region[i].index = i;
        memory_region_init_io(&s->region[i].mr, obj, &boot_ops, &s->region[i],
                              names[i], sizes[i]);
        sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->region[i].mr);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->irq); i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
    qdev_init_gpio_out_named(DEVICE(s), s->dma_trigger, "dma-trigger", 6);
    qdev_init_gpio_in_named(DEVICE(s), boot_integrity_success,
                            "integrity-success", 1);
    qdev_init_gpio_in_named(DEVICE(s), boot_dma_gpo, "dma-gpo", 20);
    qdev_init_gpio_in_named(DEVICE(s), sam_event, "event", 64);
    qdev_init_gpio_in_named(DEVICE(s), boot_watchdog_reset, "watchdog-reset", 3);
    object_property_add_uint32_ptr(obj, "lifecycle-state", &s->lcs,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_bool(obj, "cm-keys-committed", boot_cm_committed, NULL);
    object_property_add_bool(obj, "dm-keys-committed", boot_dm_committed, NULL);
}

static void boot_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = boot_realize;
    dc->unrealize = boot_unrealize;
    rc->phases.enter = boot_reset_enter;
    rc->phases.hold = boot_reset_hold;
    device_class_set_props(dc, boot_props);
    dc->user_creatable = false;
}

static const TypeInfo boot_info = {
    .name = TYPE_ZENA_RSE_BOOTCTRL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ZenaRSEBootCtrl),
    .instance_init = boot_init,
    .class_init = boot_class_init,
};

static void boot_register_types(void)
{
    type_register_static(&boot_info);
}

type_init(boot_register_types);
