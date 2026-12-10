/*
 * Functional single-lane UFS interconnect.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "ufs.h"
#include "trace.h"

enum {
    PA_FAST = 1,
    PA_SLOW = 2,
    PA_FASTAUTO = 4,
    PA_SLOWAUTO = 5,
    PA_INITIAL_ADAPT = 1,
    PA_NO_ADAPT = 3,
};

static unsigned pa_max_hs_gear(const UfsHc *u)
{
    return u->params.unipro_version == UFS_UNIPRO_2_0 ? 5 : 4;
}

static unsigned pa_max_pwm_gear(const UfsHc *u)
{
    return u->params.unipro_version == UFS_UNIPRO_2_0 ? 1 : 4;
}

void ufs_link_reset(UfsHc *u)
{
    unsigned mode = u->params.hs_lss ? PA_FAST : PA_SLOWAUTO;
    UfsPaPower start = {
        .tx = { .lanes = 1, .gear = 1, .termination = u->params.hs_lss },
        .rx = { .lanes = 1, .gear = 1, .termination = u->params.hs_lss },
        .hs_series = 1,
        .tx_hs_adapt_type = PA_NO_ADAPT,
        .power_mode = mode << 4 | mode,
    };

    timer_del(&u->power_mode_timer);
    u->link_state = UFS_LINK_DOWN;
    u->local = (UfsPaEndpoint) { .active = start, .requested = start };
    u->peer = u->local;
}

static void pa_resume_queues(UfsHc *u)
{
    if (u->reg.utrldbr) {
        qemu_bh_schedule(u->doorbell_bh);
    }
    for (int i = 0; i < ARRAY_SIZE(u->sq); i++) {
        if (u->sq[i] && !ufs_mcq_sq_empty(u, i)) {
            qemu_bh_schedule(u->sq[i]->bh);
        }
    }
}

static void pa_complete_power(void *opaque)
{
    UfsHc *u = opaque;
    UfsPaPower *local = &u->local.active, *peer = &u->peer.active;

    *local = u->local.requested;
    *peer = u->peer.requested;
    peer->power_mode = (local->power_mode & 15) << 4 | (local->power_mode >> 4);
    peer->rx = local->tx;
    peer->tx = local->rx;
    peer->hs_series = local->hs_series;
    u->peer.requested = *peer;
    u->link_state = UFS_LINK_ACTIVE;
    trace_ufs_link_power(true, local->power_mode, local->tx.gear,
                         local->rx.gear, local->hs_series,
                         local->tx_hs_adapt_type);
    u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UPMCRS, UFS_PWR_LOCAL);
    u->reg.is |= R_IS_UPMS_MASK;
    ufs_irq_check(u);
    pa_resume_queues(u);
}

void ufs_link_init(UfsHc *u)
{
    timer_init_ns(&u->power_mode_timer, QEMU_CLOCK_VIRTUAL,
                  pa_complete_power, u);
    ufs_link_reset(u);
}

static bool pa_direction_valid(const UfsHc *u, const UfsPaDirection *d,
                               unsigned mode)
{
    if (d->lanes != 1 || !d->gear) {
        return false;
    }
    switch (mode) {
    case PA_FAST:
    case PA_FASTAUTO:
        return d->termination && d->gear <= pa_max_hs_gear(u);
    case PA_SLOW:
    case PA_SLOWAUTO:
        return !d->termination && d->gear <= pa_max_pwm_gear(u);
    default:
        return false;
    }
}

static uint32_t pa_change_power(UfsHc *u, uint32_t value)
{
    UfsPaPower *request = &u->local.requested;

    trace_ufs_link_power(false, value, request->tx.gear, request->rx.gear,
                         request->hs_series, request->tx_hs_adapt_type);
    if (value > UINT8_MAX ||
        !pa_direction_valid(u, &request->tx, value & 15) ||
        !pa_direction_valid(u, &request->rx, value >> 4)) {
        return UFS_UIC_CMD_RESULT_INVALID_ATTR_VALUE;
    }
    request->power_mode = value;
    u->link_state = UFS_LINK_POWER_CHANGE;
    u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UPMCRS, UFS_PWR_OK);
    /* Separate UIC command completion and PA power indication in virtual time. */
    timer_mod(&u->power_mode_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_US);
    return UFS_UIC_CMD_RESULT_SUCCESS;
}

static uint32_t pa_attribute(UfsHc *u, uint32_t cmd)
{
    uint32_t id = u->reg.ucmdarg1 >> 16;
    bool peer = cmd == UFS_UIC_CMD_DME_PEER_GET ||
                cmd == UFS_UIC_CMD_DME_PEER_SET;
    bool write = cmd == UFS_UIC_CMD_DME_SET || cmd == UFS_UIC_CMD_DME_PEER_SET;
    UfsPaEndpoint *endpoint = peer ? &u->peer : &u->local;
    UfsPaPower *pa = write ? &endpoint->requested : &endpoint->active;
    uint16_t *field = NULL;
    uint32_t value = 0, min = 0, max = UINT16_MAX;

    if ((uint16_t)u->reg.ucmdarg1) {
        return UFS_UIC_CMD_RESULT_BAD_INDEX;
    }
    if (peer && (u->link_state == UFS_LINK_DOWN ||
                 u->link_state == UFS_LINK_HIBERN8)) {
        return UFS_UIC_CMD_RESULT_PEER_COMM_FAILURE;
    }
    switch (id) {
    case UFS_ATTR_PA_AVAILTXDATALANES:
    case UFS_ATTR_PA_AVAILRXDATALANES:
        value = 1;
        break;
    case UFS_ATTR_PA_CONNECTEDTXDATALANES:
    case UFS_ATTR_PA_CONNECTEDRXDATALANES:
        value = u->link_state != UFS_LINK_DOWN;
        break;
    case UFS_ATTR_PA_MAXRXPWMGEAR:
        value = pa_max_pwm_gear(u);
        break;
    case UFS_ATTR_PA_MAXRXHSGEAR:
        value = pa_max_hs_gear(u);
        break;
    case UFS_ATTR_PA_LOCALVERINFO:
    case UFS_ATTR_PA_REMOTEVERINFO:
        value = u->params.unipro_version == UFS_UNIPRO_2_0 ? 6 : 5;
        break;
    case UFS_ATTR_PA_ACTIVETXDATALANES:
    case UFS_ATTR_PA_ACTIVERXDATALANES:
        field = id == UFS_ATTR_PA_ACTIVETXDATALANES ?
                &pa->tx.lanes : &pa->rx.lanes;
        min = max = 1;
        break;
    case UFS_ATTR_PA_TXGEAR:
    case UFS_ATTR_PA_RXGEAR:
        field = id == UFS_ATTR_PA_TXGEAR ? &pa->tx.gear :
                                           &pa->rx.gear;
        min = 1;
        max = pa_max_hs_gear(u);
        break;
    case UFS_ATTR_PA_TXHSADAPTTYPE:
        field = &pa->tx_hs_adapt_type;
        if (write && u->reg.ucmdarg3 != PA_NO_ADAPT &&
            u->reg.ucmdarg3 > PA_INITIAL_ADAPT) {
            return UFS_UIC_CMD_RESULT_INVALID_ATTR_VALUE;
        }
        break;
    case UFS_ATTR_PA_TXTERMINATION:
    case UFS_ATTR_PA_RXTERMINATION:
        field = id == UFS_ATTR_PA_TXTERMINATION ? &pa->tx.termination :
                                                  &pa->rx.termination;
        max = 1;
        break;
    case UFS_ATTR_PA_HSSERIES:
        field = &pa->hs_series;
        min = 1;
        max = 2;
        break;
    case UFS_ATTR_PA_PWRMODE:
        value = pa->power_mode;
        if (write && !peer) {
            if (u->link_state != UFS_LINK_ACTIVE || u->reg.utrldbr ||
                u->reg.utmrldbr || !ufs_mcq_check_idle(u)) {
                return UFS_UIC_CMD_RESULT_BUSY;
            }
            return pa_change_power(u, u->reg.ucmdarg3);
        }
        break;
    case UFS_ATTR_PA_PWRMODEUSERDATA0 ... UFS_ATTR_PA_PWRMODEUSERDATA0 + 5:
        field = &endpoint->power_userdata[id - UFS_ATTR_PA_PWRMODEUSERDATA0];
        break;
    case UFS_ATTR_DME_LOCALFC0PROTECTIONTIMEOUT ...
         UFS_ATTR_DME_LOCALFC0PROTECTIONTIMEOUT + 2:
        field = &endpoint->local_timeout[
            id - UFS_ATTR_DME_LOCALFC0PROTECTIONTIMEOUT];
        break;
    default:
        return UFS_UIC_CMD_RESULT_INVALID_ATTR;
    }
    if (write) {
        if (!field) {
            return UFS_UIC_CMD_RESULT_READ_ONLY_ATTR;
        }
        if (u->reg.ucmdarg3 < min || u->reg.ucmdarg3 > max) {
            return UFS_UIC_CMD_RESULT_INVALID_ATTR_VALUE;
        }
        *field = u->reg.ucmdarg3;
    } else {
        u->reg.ucmdarg3 = field ? *field : value;
    }
    return UFS_UIC_CMD_RESULT_SUCCESS;
}

uint32_t ufs_link_uic(UfsHc *u, uint32_t cmd)
{
    uint32_t result = UFS_UIC_CMD_RESULT_SUCCESS;
    uint32_t event = 0;

    if (u->link_state == UFS_LINK_POWER_CHANGE &&
        cmd != UFS_UIC_CMD_DME_GET && cmd != UFS_UIC_CMD_DME_PEER_GET) {
        return UFS_UIC_CMD_RESULT_BUSY;
    }
    switch (cmd) {
    case UFS_UIC_CMD_DME_LINK_STARTUP:
        if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < u->phy_ready_ns ||
            u->link_state == UFS_LINK_HIBERN8) {
            return UFS_UIC_CMD_RESULT_BUSY;
        }
        trace_ufs_link_power(true, u->local.active.power_mode,
                             u->local.active.tx.gear, u->local.active.rx.gear,
                             u->local.active.hs_series,
                             u->local.active.tx_hs_adapt_type);
        u->link_state = UFS_LINK_ACTIVE;
        u->reg.hcs |= R_HCS_DP_MASK | R_HCS_UTRLRDY_MASK | R_HCS_UTMRLRDY_MASK;
        break;
    case UFS_UIC_CMD_DME_GET:
    case UFS_UIC_CMD_DME_PEER_GET:
    case UFS_UIC_CMD_DME_SET:
    case UFS_UIC_CMD_DME_PEER_SET:
        result = pa_attribute(u, cmd);
        if (result != UFS_UIC_CMD_RESULT_SUCCESS &&
            cmd == UFS_UIC_CMD_DME_SET &&
            (u->reg.ucmdarg1 >> 16) == UFS_ATTR_PA_PWRMODE) {
            event = R_IS_UPMS_MASK;
        }
        break;
    case UFS_UIC_CMD_DME_HIBER_ENTER:
        event = R_IS_UHES_MASK;
        if (u->link_state != UFS_LINK_ACTIVE) {
            result = UFS_UIC_CMD_RESULT_DME_FAILURE;
        } else if (u->reg.utrldbr || u->reg.utmrldbr ||
                   !ufs_mcq_check_idle(u)) {
            result = UFS_UIC_CMD_RESULT_BUSY;
        } else {
            u->link_state = UFS_LINK_HIBERN8;
        }
        break;
    case UFS_UIC_CMD_DME_HIBER_EXIT:
        event = R_IS_UHXS_MASK;
        if (u->link_state != UFS_LINK_HIBERN8) {
            result = UFS_UIC_CMD_RESULT_DME_FAILURE;
        } else {
            u->link_state = UFS_LINK_ACTIVE;
            pa_resume_queues(u);
        }
        break;
    default:
        return UFS_UIC_CMD_RESULT_DME_FAILURE;
    }
    if (event) {
        unsigned status = UFS_PWR_LOCAL;

        if (result == UFS_UIC_CMD_RESULT_BUSY) {
            status = UFS_PWR_BUSY;
        } else if (result != UFS_UIC_CMD_RESULT_SUCCESS) {
            status = UFS_PWR_ERROR_CAP;
        }
        u->reg.is |= event;
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UPMCRS, status);
    }
    return result;
}
