/*
 * QEMU UFS logical unit configuration and boot selection
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/crc32c.h"
#include "qemu/cutils.h"
#include "system/block-backend.h"
#include "ufs.h"

#define CONFIG_PAGES (UFS_MAX_LUS / UFS_CONFIG_LUS_PER_DESC)
#define CONFIG_SLOT_SIZE 2048

/*
 * The optional dedicated metadata backend holds two alternating records.
 * All multibyte fields are big endian. The magic includes the format version.
 * Never silently restore defaults or an older selection after corruption.
 */
typedef struct QEMU_PACKED UfsConfigRecord {
    uint8_t magic[8];
    uint64_t generation;
    UfsLuConfig state;
    uint8_t padding[CONFIG_SLOT_SIZE - 8 - 8 - sizeof(UfsLuConfig) - 4];
    uint32_t crc;
} UfsConfigRecord;

static const uint8_t config_magic[8] = "UFSCFG01";

static bool config_valid(const UfsLuConfig *state)
{
    unsigned used = 0;

    if (state->boot_enable > 1 || state->selected > 2 || state->locked > 1 ||
        state->descr_access_en > 1 || state->init_sleep > 1) {
        return false;
    }
    for (int i = 0; i < UFS_MAX_LUS; i++) {
        uint8_t id = state->boot_id[i];

        if (state->disabled[i] > 1 || id > 2) {
            return false;
        }
        if (id) {
            if (state->disabled[i] || (used & (1U << id))) {
                return false;
            }
            used |= 1U << id;
        }
    }
    return !state->boot_enable || !state->selected ||
           (used & (1U << state->selected));
}

static uint32_t record_crc(const UfsConfigRecord *record)
{
    return crc32c(0, (const uint8_t *)record, offsetof(UfsConfigRecord, crc));
}

bool ufs_config_load(UfsHc *u, Error **errp)
{
    UfsConfigRecord records[2];
    uint64_t generation[2] = {};
    unsigned newest;
    int ret;

    if (!u->lu_config) {
        return true;
    }
    if (blk_set_perm(u->lu_config, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_CONSISTENT_READ, errp) < 0) {
        return false;
    }
    if (blk_getlength(u->lu_config) != sizeof(records)) {
        error_setg(errp, "UFS lu-config must be a %zu-byte metadata backend",
                   sizeof(records));
        return false;
    }
    ret = blk_pread(u->lu_config, 0, sizeof(records), records, 0);
    if (ret < 0) {
        error_setg_errno(errp, -ret, "cannot read UFS lu-config");
        return false;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(records); i++) {
        UfsConfigRecord *r = &records[i];

        if (buffer_is_zero(r, sizeof(*r))) {
            continue;
        }
        generation[i] = be64_to_cpu(r->generation);
        if (!generation[i] || (generation[i] - 1) % 2 != i ||
            memcmp(r->magic, config_magic, sizeof(r->magic)) ||
            be32_to_cpu(r->crc) != record_crc(r) || !config_valid(&r->state)) {
            error_setg(errp, "invalid UFS lu-config record %u", i);
            return false;
        }
    }
    newest = generation[1] > generation[0];
    if (!generation[newest]) {
        return true; /* Fresh, zero-filled metadata backend. */
    }
    if (generation[newest] - generation[!newest] != 1) {
        error_setg(errp, "inconsistent generations in UFS lu-config");
        return false;
    }
    u->config_generation = generation[newest];
    u->config = records[newest].state;
    return true;
}

void ufs_config_apply(UfsHc *u)
{
    u->device_desc.boot_enable = u->config.boot_enable;
    u->device_desc.descr_access_en = u->config.descr_access_en;
    u->device_desc.init_power_mode = !u->config.init_sleep;
    u->attributes.boot_lun_en = u->config.selected;
    u->attributes.config_descr_lock = u->config.locked;
    u->device_desc.number_lu = 0;
    for (unsigned i = 0; i < UFS_MAX_LUS; i++) {
        UfsLu *lu = u->lus[i];

        if (lu) {
            lu->unit_desc.lu_enable = !u->config.disabled[i];
            lu->unit_desc.boot_lun_id = u->config.boot_id[i];
            u->device_desc.number_lu += lu->unit_desc.lu_enable;
        }
    }
}

UfsLu *ufs_boot_lu(UfsHc *u)
{
    if (u->config.boot_enable && u->config.selected) {
        for (unsigned i = 0; i < UFS_MAX_LUS; i++) {
            if (u->config.boot_id[i] == u->config.selected) {
                return u->lus[i];
            }
        }
    }
    return NULL;
}

static QueryRespCode config_commit(UfsHc *u, const UfsLuConfig *state)
{
    if (!config_valid(state)) {
        return UFS_QUERY_RESULT_INVALID_VALUE;
    }
    if (memcmp(&u->config, state, sizeof(*state)) == 0) {
        return UFS_QUERY_RESULT_SUCCESS;
    }
    if (u->lu_config) {
        UfsConfigRecord r = {};
        uint64_t generation = u->config_generation + 1;
        int ret;

        if (!generation) {
            return UFS_QUERY_RESULT_GENERAL_FAILURE;
        }
        memcpy(r.magic, config_magic, sizeof(r.magic));
        r.generation = cpu_to_be64(generation);
        r.state = *state;
        r.crc = cpu_to_be32(record_crc(&r));
        u->config_busy = true;
        ret = blk_pwrite(u->lu_config, (u->config_generation % 2) * sizeof(r),
                         sizeof(r), &r, BDRV_REQ_FUA);
        u->config_busy = false;
        if (ret < 0) {
            return UFS_QUERY_RESULT_GENERAL_FAILURE;
        }
        u->config_generation = generation;
    }
    u->config = *state;
    ufs_config_apply(u);
    return UFS_QUERY_RESULT_SUCCESS;
}

static void config_descriptor(UfsHc *u, unsigned index,
                              UfsConfigDescriptor *desc)
{
    const DeviceDescriptor *d = &u->device_desc;

    *desc = (UfsConfigDescriptor) {
        .length = sizeof(*desc),
        .descriptor_idn = UFS_QUERY_DESC_IDN_CONFIGURATION,
    };
    if (index == 0) {
        desc->boot_enable = d->boot_enable;
        desc->descr_access_en = d->descr_access_en;
        desc->init_power_mode = d->init_power_mode;
        desc->high_priority_lun = d->high_priority_lun;
        desc->secure_removal_type = d->secure_removal_type;
        desc->init_active_icc_level = d->init_active_icc_level;
        desc->periodic_rtc_update = d->periodic_rtc_update;
        desc->rpmb_region_enable = !!u->rpmb;
        desc->wb_preserve_user_space =
            d->write_booster_buffer_preserve_user_space_en;
        desc->wb_buffer_type = d->write_booster_buffer_type;
        desc->wb_alloc_units = d->num_shared_write_booster_buffer_alloc_units;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(desc->units); i++) {
        UfsLu *lu = u->lus[index * UFS_CONFIG_LUS_PER_DESC + i];
        UfsUnitConfig *unit = &desc->units[i];
        const UnitDescriptor *ud;
        uint64_t bytes, units;

        if (!lu) {
            continue;
        }
        ud = &lu->unit_desc;

        unit->lu_enable = ud->lu_enable;
        unit->boot_lun_id = ud->boot_lun_id;
        unit->logical_block_size = ud->logical_block_size;
        bytes = be64_to_cpu(ud->logical_block_count) << ud->logical_block_size;
        units = DIV_ROUND_UP(bytes, ufs_unit_to_byte(u, 1));
        unit->num_alloc_units = cpu_to_be32(MIN(units, UINT32_MAX));
        unit->lu_write_protect = ud->lu_write_protect;
        unit->memory_type = ud->memory_type;
        unit->data_reliability = ud->data_reliability;
        unit->provisioning_type = ud->provisioning_type;
        unit->context_capabilities = ud->context_capabilities;
        unit->wb_alloc_units = ud->lu_num_write_booster_buffer_alloc_units;
    }
}

QueryRespCode ufs_config_read(UfsRequest *req)
{
    UfsConfigDescriptor desc;
    uint8_t index = req->req_upiu.qr.index;

    if (index >= CONFIG_PAGES) {
        return UFS_QUERY_RESULT_INVALID_INDEX;
    }
    config_descriptor(req->hc, index, &desc);
    memcpy(req->rsp_upiu.qr.data, &desc, sizeof(desc));
    return UFS_QUERY_RESULT_SUCCESS;
}

QueryRespCode ufs_config_write(UfsRequest *req)
{
    UfsHc *u = req->hc;
    UfsConfigDescriptor request, expected;
    UfsLuConfig candidate;
    unsigned index = req->req_upiu.qr.index;
    unsigned next = u->config_next_index;

    if (u->config_busy) {
        return UFS_QUERY_RESULT_GENERAL_FAILURE;
    }
    if (u->config.locked) {
        return UFS_QUERY_RESULT_NOT_WRITEABLE;
    }
    /* A failed page discards the uncommitted sequence. */
    u->config_next_index = 0;
    if (req->req_upiu.qr.selector) {
        return UFS_QUERY_RESULT_INVALID_SELECTOR;
    }
    if (index >= CONFIG_PAGES || (index && index != next)) {
        return UFS_QUERY_RESULT_INVALID_INDEX;
    }
    candidate = index ? u->pending_config : u->config;
    if (req->req_upiu.header.data_segment_length !=
        cpu_to_be16(sizeof(request)) ||
        req->req_upiu.qr.length != cpu_to_be16(sizeof(request))) {
        return UFS_QUERY_RESULT_INVALID_LENGTH;
    }
    memcpy(&request, req->req_upiu.qr.data, sizeof(request));
    if (request.length != sizeof(request)) {
        return UFS_QUERY_RESULT_INVALID_LENGTH;
    }
    config_descriptor(u, index, &expected);
    if (request.conf_desc_continue > 1 ||
        (request.conf_desc_continue && index == CONFIG_PAGES - 1)) {
        return UFS_QUERY_RESULT_INVALID_VALUE;
    }
    expected.conf_desc_continue = request.conf_desc_continue;
    if (index == 0) {
        expected.boot_enable = candidate.boot_enable = request.boot_enable;
        expected.descr_access_en = candidate.descr_access_en =
            request.descr_access_en;
        if (request.init_power_mode > 1) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        expected.init_power_mode = request.init_power_mode;
        candidate.init_sleep = !request.init_power_mode;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(request.units); i++) {
        unsigned lun = index * UFS_CONFIG_LUS_PER_DESC + i;
        UfsUnitConfig *unit = &request.units[i];

        if (!u->lus[lun]) {
            continue; /* Unattached entries must stay zero. */
        }
        if (unit->lu_enable > 1 || unit->boot_lun_id > 2 ||
            (!unit->lu_enable && unit->boot_lun_id)) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        expected.units[i].lu_enable = unit->lu_enable;
        expected.units[i].boot_lun_id = unit->boot_lun_id;
        candidate.disabled[lun] = !unit->lu_enable;
        candidate.boot_id[lun] = unit->boot_lun_id;
    }
    /* Images define the LU geometry; no descriptor write may resize them. */
    if (memcmp(&request, &expected, sizeof(request)) ||
        candidate.boot_enable > 1 || candidate.descr_access_en > 1) {
        return UFS_QUERY_RESULT_INVALID_VALUE;
    }
    if (request.conf_desc_continue) {
        u->pending_config = candidate;
        u->config_next_index = index + 1;
        return UFS_QUERY_RESULT_SUCCESS;
    }
    return config_commit(u, &candidate);
}

QueryRespCode ufs_config_write_attr(UfsHc *u, uint8_t idn, uint32_t value)
{
    UfsLuConfig candidate = u->config;

    if (u->config_busy || u->config_next_index) {
        return UFS_QUERY_RESULT_GENERAL_FAILURE;
    }
    if (idn == UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK) {
        if (value > 1 || (candidate.locked && !value)) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        candidate.locked = value;
    } else {
        if (value > 2 || (value && !candidate.boot_enable)) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        candidate.selected = value;
    }
    return config_commit(u, &candidate);
}
