/*
 * UFS factory provisioning of initially invisible, AU-aligned backing slots.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/crc32c.h"
#include "qemu/cutils.h"
#include "system/block-backend.h"
#include "ufs.h"

/* An all-zero sector is blank. A torn write fails closed on next power-up. */
typedef struct QEMU_PACKED UfsConfigSector {
    uint8_t magic[4];
    UfsConfigDescriptor page;
    uint8_t selected;
    uint8_t reserved[512 - 9 - sizeof(UfsConfigDescriptor)];
    uint32_t crc;
} UfsConfigSector;

static bool ufs_config_save(UfsHc *u, const UfsConfigDescriptor *page,
                            uint8_t selected)
{
    UfsConfigSector record = {
        .magic = { 'U', 'F', 'S', '1' },
        .page = *page,
        .selected = selected,
    };

    if (u->config_failed) {
        return false;
    }
    record.crc = cpu_to_be32(crc32c(0, (uint8_t *)&record,
                                    offsetof(UfsConfigSector, crc)));
    if (blk_pwrite(u->config_blk, 0, sizeof(record), &record,
                   BDRV_REQ_FUA) < 0) {
        u->config_failed = true;
        return false;
    }
    u->config = *page;
    u->attributes.boot_lun_en = selected;
    return true;
}

bool ufs_config_select(UfsHc *u, uint8_t selected)
{
    return !u->config_blk || selected == u->attributes.boot_lun_en ||
           ufs_config_save(u, &u->config, selected);
}

static bool valid_page(UfsHc *u, const UfsConfigDescriptor *page,
                       uint8_t selected, bool check_slots)
{
    UfsConfigDescriptor expected;
    unsigned used = 0;
    bool any = false;

    /* Preserve device-wide fields, including RPMB and WriteBooster policy. */
    ufs_config_descriptor(u, 0, &expected);
    expected.boot_enable = page->boot_enable;
    if (page->boot_enable > 1 || selected > 2) {
        return false;
    }
    for (int i = 0; i < UFS_CONFIG_LUS_PER_DESC; i++) {
        const UfsUnitConfig *unit = &page->units[i];
        UfsLu *lu = u->lus[i];
        unsigned id = unit->boot_lun_id;
        uint32_t count = be32_to_cpu(unit->num_alloc_units);

        if (check_slots) {
            if (!!lu != !!unit->lu_enable) {
                return false;
            }
            if (lu && ufs_unit_to_byte(u, count) / UFS_BLOCK_SIZE !=
                be64_to_cpu(lu->unit_desc.logical_block_count)) {
                return false;
            }
        }
        if (!unit->lu_enable) {
            continue;
        }
        if (!count || id > 2 || (id && (used & (1u << id)))) {
            return false;
        }
        any = true;
        used |= 1u << id;
        expected.units[i] = (UfsUnitConfig) {
            .lu_enable = 1,
            .boot_lun_id = id,
            .num_alloc_units = unit->num_alloc_units,
            .logical_block_size = UFS_BLOCK_SIZE_SHIFT,
        };
    }
    return any && !!(used & 6) == page->boot_enable &&
           (!selected || (used & (1u << selected))) &&
           !memcmp(page, &expected, sizeof(expected));
}

bool ufs_config_load(UfsHc *u, Error **errp)
{
    UfsConfigSector record;

    if (!u->config_blk) {
        return true;
    }
    if (u->params.boot_lun || blk_getlength(u->config_blk) != sizeof(record)) {
        error_setg(errp, "lu-config needs a 512-byte drive and boot-lun=0");
        return false;
    }
    if (blk_set_perm(u->config_blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_CONSISTENT_READ, errp) < 0) {
        return false;
    }
    if (blk_pread(u->config_blk, 0, sizeof(record), &record, 0) < 0) {
        error_setg(errp, "cannot read UFS lu-config");
        return false;
    }
    u->geometry_desc.max_number_lu = 0; /* One configuration page, eight LUs */
    u->attributes.config_descr_lock = 0;
    if (buffer_is_zero(&record, sizeof(record))) {
        return true;
    }
    if (memcmp(record.magic, "UFS1", 4) ||
        be32_to_cpu(record.crc) != crc32c(0, (uint8_t *)&record,
                                         offsetof(UfsConfigSector, crc)) ||
        !valid_page(u, &record.page, record.selected, false)) {
        error_setg(errp, "invalid UFS lu-config");
        return false;
    }
    u->config = record.page;
    u->device_desc.boot_enable = record.page.boot_enable;
    u->attributes.boot_lun_en = record.selected;
    return true;
}

QueryRespCode ufs_config_write(UfsRequest *req)
{
    UfsHc *u = req->hc;
    UtpUpiuQuery *qr = &req->req_upiu.qr;
    UfsConfigDescriptor page;

    if (!u->config_blk || u->attributes.config_descr_lock) {
        return UFS_QUERY_RESULT_NOT_WRITEABLE;
    }
    if (qr->idn != UFS_QUERY_DESC_IDN_CONFIGURATION) {
        return UFS_QUERY_RESULT_INVALID_IDN;
    }
    if (qr->index) {
        return UFS_QUERY_RESULT_INVALID_INDEX;
    }
    if (qr->selector) {
        return UFS_QUERY_RESULT_INVALID_SELECTOR;
    }
    if (be16_to_cpu(qr->length) != sizeof(page) ||
        be16_to_cpu(req->req_upiu.header.data_segment_length) != sizeof(page)) {
        return UFS_QUERY_RESULT_INVALID_LENGTH;
    }
    memcpy(&page, qr->data, sizeof(page));
    /* No destructive reconfiguration of a provisioned device. */
    if (u->config.length) {
        return !memcmp(&u->config, &page, sizeof(page)) ?
               UFS_QUERY_RESULT_SUCCESS : UFS_QUERY_RESULT_NOT_WRITEABLE;
    }
    if (!valid_page(u, &page, 0, true)) {
        return UFS_QUERY_RESULT_INVALID_VALUE;
    }
    if (!ufs_config_save(u, &page, 0)) {
        return UFS_QUERY_RESULT_GENERAL_FAILURE;
    }
    u->device_desc.boot_enable = page.boot_enable;
    if (page.boot_enable) {
        u->device_desc.device_sub_class = 0;
    }
    for (int i = 0; i < UFS_CONFIG_LUS_PER_DESC; i++) {
        UfsLu *lu = u->lus[i];

        if (lu) {
            lu->unit_desc.lu_enable = 1;
            lu->boot_id = page.units[i].boot_lun_id;
            lu->unit_desc.boot_lun_id = lu->boot_id;
            u->device_desc.number_lu++;
        }
    }
    return UFS_QUERY_RESULT_SUCCESS;
}
