/*
 * QEMU UFS Logical Unit
 *
 * Copyright (c) 2023 Samsung Electronics Co., Ltd. All rights reserved.
 *
 * Written by Jeuk Kim <jeuk20.kim@samsung.com>
 *
 * This code is licensed under the GNU GPL v2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/memalign.h"
#include "hw/scsi/scsi.h"
#include "scsi/constants.h"
#include "system/block-backend.h"
#include "qemu/cutils.h"
#include "qemu/lockable.h"
#include "trace.h"
#include "ufs.h"
#include "ufs-rpmb.h"

#define SCSI_COMMAND_FAIL (-1)

static void ufs_build_upiu_sense_data(UfsRequest *req, uint8_t *sense,
                                      uint32_t sense_len)
{
    req->rsp_upiu.sr.sense_data_len = cpu_to_be16(sense_len);
    assert(sense_len <= SCSI_SENSE_LEN);
    memcpy(req->rsp_upiu.sr.sense_data, sense, sense_len);
}

void ufs_build_scsi_response_upiu(UfsRequest *req, uint8_t *sense,
                                  uint32_t sense_len, uint32_t transfered_len,
                                  int16_t status)
{
    uint32_t expected_len = be32_to_cpu(req->req_upiu.sc.exp_data_transfer_len);
    uint8_t flags = 0, response = UFS_COMMAND_RESULT_SUCCESS;
    uint16_t data_segment_length;

    if (expected_len > transfered_len) {
        req->rsp_upiu.sr.residual_transfer_count =
            cpu_to_be32(expected_len - transfered_len);
        flags |= UFS_UPIU_FLAG_UNDERFLOW;
    } else if (expected_len < transfered_len) {
        req->rsp_upiu.sr.residual_transfer_count =
            cpu_to_be32(transfered_len - expected_len);
        flags |= UFS_UPIU_FLAG_OVERFLOW;
    }

    if (status != 0) {
        if (sense_len) {
            ufs_build_upiu_sense_data(req, sense, sense_len);
        }
        response = UFS_COMMAND_RESULT_FAIL;
    }

    data_segment_length = sense_len + sizeof(req->rsp_upiu.sr.sense_data_len);
    ufs_build_upiu_header(req, UFS_UPIU_TRANSACTION_RESPONSE, flags, response,
                          status, data_segment_length);
}

#define UFS_GROUP_NUMBER_MASK 0x1F
#define UFS_WB_GROUP_NUMBER_DEFAULT 0x00 /* 00000b */
#define UFS_WB_GROUP_NUMBER_PINNED 0x18 /* 11000b */
static bool ufs_wb_check_write_pinned(UfsHc *u, UfsRequest *req)
{
    uint8_t cmd = req->req_upiu.sc.cdb[0];
    uint8_t group_number = UFS_WB_GROUP_NUMBER_DEFAULT;

    if (u->attributes.wb_buffer_partial_flush_mode != UFS_WB_FLUSH_PINNED) {
        return false;
    }

    if (cmd == WRITE_16) {
        group_number = req->req_upiu.sc.cdb[14] & UFS_GROUP_NUMBER_MASK;

    } else if (cmd == WRITE_10) {
        group_number = req->req_upiu.sc.cdb[6] & UFS_GROUP_NUMBER_MASK;
    }

    return (group_number == UFS_WB_GROUP_NUMBER_PINNED);
}

static void ufs_wb_process_write_normal(UfsHc *u, uint32_t transfered_len)
{
    UfsWb *wb = &u->wb;
    uint64_t curr_bytes, used_bytes, remain_bytes;

    if (!wb->curr_bytes) {
        return;
    }

    curr_bytes = wb->curr_bytes - wb->pinned_curr_bytes;
    used_bytes = wb->used_bytes - wb->pinned_used_bytes;

    if (used_bytes >= curr_bytes) {
        return;
    }

    remain_bytes = curr_bytes - used_bytes;
    wb->used_bytes += MIN(remain_bytes, transfered_len);
}

#define UFS_WB_TOTAL_WRITTEN_DIV (10 * 1024 * 1024) /* 10MiB */
static void ufs_wb_process_write_pinned(UfsHc *u, uint32_t transfered_len)
{
    UfsWb *wb = &u->wb;
    uint64_t remain_bytes, remain_data;
    uint32_t total_written;

    if (!wb->pinned_curr_bytes) {
        ufs_wb_process_write_normal(u, transfered_len);
        return;
    }

    if (wb->pinned_used_bytes >= wb->pinned_curr_bytes) {
        ufs_wb_process_write_normal(u, transfered_len);
        return;
    }

    remain_bytes = wb->pinned_curr_bytes - wb->pinned_used_bytes;
    if (remain_bytes >= transfered_len) {
        wb->pinned_total_written_bytes += transfered_len;
        wb->pinned_used_bytes += transfered_len;
        wb->used_bytes += transfered_len;
        remain_data = 0;

    } else {
        wb->pinned_total_written_bytes += remain_bytes;
        wb->pinned_used_bytes += remain_bytes;
        wb->used_bytes += remain_bytes;
        remain_data = transfered_len - remain_bytes;
    }

    total_written = wb->pinned_total_written_bytes / UFS_WB_TOTAL_WRITTEN_DIV;
    u->attributes.pinned_wb_cumm_written_size = cpu_to_be32(total_written);

    ufs_wb_process_write_normal(u, remain_data);
}

static void ufs_wb_process_write_req(UfsRequest *req, uint32_t transfered_len)
{
    UfsHc *u = req->hc;

    if (!u->flags.wb_en || !ufs_is_write_req(req)) {
        return;
    }

    if (ufs_wb_check_write_pinned(u, req)) {
        ufs_wb_process_write_pinned(u, transfered_len);
    } else {
        ufs_wb_process_write_normal(u, transfered_len);
    }

    ufs_wb_update_avail_buffer(u);
}

#define UFS_HID_MAX_FRAGMENTS 1024
static void ufs_hid_count_fragments(UfsRequest *req)
{
    UfsHc *u = req->hc;

    if (u->params.spec_version < UFS_SPEC_4_1 || !ufs_is_write_req(req)) {
        return;
    }

    u->hid_fragment_count =
        MIN(u->hid_fragment_count + 1, UFS_HID_MAX_FRAGMENTS);
}

static void ufs_scsi_command_complete(SCSIRequest *scsi_req, size_t resid)
{
    UfsRequest *req = scsi_req->hba_private;
    int16_t status = scsi_req->status;
    uint32_t transfered_len = scsi_req->cmd.xfer - resid;

    assert(req != NULL);
    req->sreq = NULL;

    /* WB / HID accounting should only happen for successful commands */
    if (status == GOOD) {
        ufs_wb_process_write_req(req, transfered_len);
        ufs_hid_count_fragments(req);
    }

    ufs_build_scsi_response_upiu(req, scsi_req->sense, scsi_req->sense_len,
                                 transfered_len, status);

    ufs_complete_req(req, UFS_REQUEST_SUCCESS);

    scsi_req->hba_private = NULL;
    scsi_req_unref(scsi_req);
}

static void ufs_scsi_command_cancelled(SCSIRequest *scsi_req)
{
    UfsRequest *req = scsi_req->hba_private;

    assert(req != NULL);
    req->sreq = NULL;
    scsi_req->hba_private = NULL;
    scsi_req_unref(scsi_req);
}

static QEMUSGList *ufs_get_sg_list(SCSIRequest *scsi_req)
{
    UfsRequest *req = scsi_req->hba_private;
    return req->sg;
}

static const struct SCSIBusInfo ufs_scsi_info = {
    .tcq = true,
    .max_target = 0,
    .max_lun = UFS_MAX_LUS,
    .max_channel = 0,

    .get_sg_list = ufs_get_sg_list,
    .complete = ufs_scsi_command_complete,
    .cancel = ufs_scsi_command_cancelled,
};

static bool ufs_append_lun(uint8_t *outbuf, uint32_t outbuf_len, int *len,
                           uint8_t lun, uint8_t lun_msb)
{
    if (*len + 8 > outbuf_len) {
        return false;
    }

    memset(outbuf + *len, 0, 8);
    outbuf[*len] = lun_msb;
    outbuf[*len + 1] = lun;
    *len += 8;

    return true;
}

static int ufs_emulate_report_luns(UfsRequest *req, uint8_t *outbuf,
                                   uint32_t outbuf_len)
{
    UfsHc *u = req->hc;
    int len = 0;

    uint8_t report_lun_cmd = req->req_upiu.sc.cdb[2];

    if (report_lun_cmd > 2) {
        return SCSI_COMMAND_FAIL;
    }

    if (outbuf_len < 8) {
        return SCSI_COMMAND_FAIL;
    }

    memset(outbuf, 0, 8);
    len += 8;

    if (report_lun_cmd == 2 || report_lun_cmd == 1) {
        ufs_append_lun(outbuf, outbuf_len, &len, u->report_wlu.lun & 0x7F,
                       UFS_WLUN_MSB);
        ufs_append_lun(outbuf, outbuf_len, &len, u->dev_wlu.lun & 0x7F,
                       UFS_WLUN_MSB);
        ufs_append_lun(outbuf, outbuf_len, &len, u->boot_wlu.lun & 0x7F,
                       UFS_WLUN_MSB);
        ufs_append_lun(outbuf, outbuf_len, &len, u->rpmb_wlu.lun & 0x7F,
                       UFS_WLUN_MSB);
    }

    if (report_lun_cmd == 0 || report_lun_cmd == 2) {
        for (uint8_t lun = 0; lun < UFS_MAX_LUS; ++lun) {
            if (u->lus[lun] && u->lus[lun]->unit_desc.lu_enable &&
                !ufs_append_lun(outbuf, outbuf_len, &len, lun, 0)) {
                break;
            }
        }
    }

    /* store the LUN list length */
    stl_be_p(outbuf, len - 8);

    return len;
}

static int ufs_scsi_emulate_vpd_page(UfsRequest *req, uint8_t *outbuf,
                                     uint32_t outbuf_len)
{
    uint8_t page_code = req->req_upiu.sc.cdb[2];
    int start, buflen = 0;

    outbuf[buflen++] = TYPE_WLUN;
    outbuf[buflen++] = page_code;
    outbuf[buflen++] = 0x00;
    outbuf[buflen++] = 0x00;
    start = buflen;

    switch (page_code) {
    case 0x00: /* Supported page codes, mandatory */
    {
        outbuf[buflen++] = 0x00; /* list of supported pages (this page) */
        outbuf[buflen++] = 0x87; /* mode page policy */
        break;
    }
    case 0x87: /* Mode Page Policy, mandatory */
    {
        outbuf[buflen++] = 0x3f; /* apply to all mode pages and subpages */
        outbuf[buflen++] = 0xff;
        outbuf[buflen++] = 0; /* shared */
        outbuf[buflen++] = 0;
        break;
    }
    default:
        return SCSI_COMMAND_FAIL;
    }
    /* done with EVPD */
    assert(buflen - start <= 255);
    outbuf[start - 1] = buflen - start;
    return buflen;
}

static int ufs_emulate_wlun_inquiry(UfsRequest *req, uint8_t *outbuf,
                                    uint32_t outbuf_len)
{
    if (outbuf_len < SCSI_INQUIRY_LEN) {
        return 0;
    }

    if (req->req_upiu.sc.cdb[1] & 0x1) {
        /* Vital product data */
        return ufs_scsi_emulate_vpd_page(req, outbuf, outbuf_len);
    }

    /* Standard INQUIRY data */
    if (req->req_upiu.sc.cdb[2] != 0) {
        return SCSI_COMMAND_FAIL;
    }

    outbuf[0] = TYPE_WLUN;
    outbuf[1] = 0;
    outbuf[2] = 0x6; /* SPC-4 */
    outbuf[3] = 0x2;
    outbuf[4] = 31;
    outbuf[5] = 0;
    outbuf[6] = 0;
    outbuf[7] = 0x2;
    strpadcpy((char *)&outbuf[8], 8, "QEMU", ' ');
    strpadcpy((char *)&outbuf[16], 16, "QEMU UFS", ' ');
    memset(&outbuf[32], 0, 4);

    return SCSI_INQUIRY_LEN;
}

/* LOGICAL UNIT NOT READY, INITIALIZING COMMAND REQUIRED */
static const SCSISense ufs_requires_active = {
    .key = NOT_READY, .asc = 0x04, .ascq = 0x02,
};

UfsReqResult ufs_lu_execute(UfsLu *lu, UfsRequest *req)
{
    uint8_t op = req->req_upiu.sc.cdb[0];

    if (req->hc->init_phase != UFS_INIT_COMPLETE && !is_wlun(lu->lun)) {
        uint8_t sense[UFS_SENSE_SIZE];
        SCSISense why = ufs_requires_active;
        int len;

        if (req->hc->init_phase == UFS_INIT_IN_PROGRESS) {
            why.ascq = 0x01; /* Logical unit is becoming ready. */
        }
        len = scsi_build_sense(sense, why);
        ufs_build_scsi_response_upiu(req, sense, len, 0, CHECK_CONDITION);
        return UFS_REQUEST_SUCCESS;
    }
    if (req->hc->power_busy) {
        ufs_build_scsi_response_upiu(req, NULL, 0, 0, BUSY);
        return UFS_REQUEST_SUCCESS;
    }
    if (req->hc->attributes.current_power_mode != UFS_CURRENT_ACTIVE &&
        !(lu->lun == UFS_UPIU_UFS_DEVICE_WLUN &&
          (op == START_STOP || op == REQUEST_SENSE))) {
        uint8_t sense[UFS_SENSE_SIZE];
        int n = scsi_build_sense(sense, ufs_requires_active);

        ufs_build_scsi_response_upiu(req, sense, n, 0, CHECK_CONDITION);
        return UFS_REQUEST_SUCCESS;
    }
    return lu->scsi_op(lu, req);
}

static uint8_t ufs_prepare_low_power(UfsHc *u, bool no_flush, uint8_t *sense)
{
    if (u->held_req) {
        return BUSY;
    }
    for (int i = 0; i < UFS_MAX_LUS; i++) {
        SCSIDevice *dev;

        if (!u->lus[i]) {
            continue;
        }
        dev = u->lus[i]->scsi_dev;
        WITH_QEMU_LOCK_GUARD(&dev->requests_lock) {
            if (!QTAILQ_EMPTY(&dev->requests)) {
                return BUSY;
            }
        }
        if (!no_flush && blk_flush(dev->conf.blk) < 0) {
            scsi_build_sense(sense, SENSE_CODE(TARGET_FAILURE));
            return CHECK_CONDITION;
        }
    }
    return GOOD;
}

static uint8_t ufs_set_device_power(UfsRequest *req, uint8_t *sense)
{
    UfsHc *u = req->hc;
    const uint8_t *cdb = req->req_upiu.sc.cdb;
    uint8_t current = u->attributes.current_power_mode;
    uint8_t condition = cdb[4] >> 4;
    uint8_t mode;

    /* Implement synchronous SSU. START is ignored for nonzero PC. */
    if (cdb[1] || cdb[2] || cdb[3] || (cdb[4] & 0x0a) || cdb[5] ||
        condition < UFS_ACTIVE_PWR_MODE || condition > UFS_POWERDOWN_PWR_MODE ||
        (current == UFS_CURRENT_POWERDOWN && condition == UFS_SLEEP_PWR_MODE)) {
        scsi_build_sense(sense, SENSE_CODE(INVALID_FIELD));
        return CHECK_CONDITION;
    }
    mode = condition << 4 | condition;
    if (current == mode) {
        return GOOD;
    }
    if (mode != UFS_CURRENT_ACTIVE) {
        uint8_t status;

        u->power_busy = true;
        status = ufs_prepare_low_power(u, cdb[4] & 0x04, sense);
        u->power_busy = false;
        if (status != GOOD) {
            return status;
        }
    }
    u->attributes.current_power_mode = mode;
    return GOOD;
}

static UfsReqResult ufs_emulate_scsi_cmd(UfsLu *lu, UfsRequest *req)
{
    uint8_t lun = lu->lun;
    QEMU_UNINITIALIZED uint8_t outbuf[4096];
    uint8_t sense_buf[UFS_SENSE_SIZE];
    uint8_t scsi_status;
    int len = 0;

    if (lun == UFS_UPIU_RPMB_WLUN && req->hc->rpmb &&
        (req->req_upiu.sc.cdb[0] == SECURITY_PROTOCOL_OUT ||
         req->req_upiu.sc.cdb[0] == SECURITY_PROTOCOL_IN)) {
        return ufs_rpmb_scsi(req);
    }

    switch (req->req_upiu.sc.cdb[0]) {
    case READ_6:
    case READ_10:
    case READ_16:
    case TEST_UNIT_READY:
        if (lun == UFS_UPIU_BOOT_WLUN) {
            UfsLu *backing = ufs_boot_lu(req->hc);

            if (backing) {
                return backing->scsi_op(backing, req);
            }
            scsi_build_sense(sense_buf, SENSE_CODE(LUN_NOT_SUPPORTED));
        } else {
            scsi_build_sense(sense_buf, SENSE_CODE(INVALID_OPCODE));
        }
        scsi_status = CHECK_CONDITION;
        break;
    case REPORT_LUNS:
        len = ufs_emulate_report_luns(req, outbuf, sizeof(outbuf));
        if (len == SCSI_COMMAND_FAIL) {
            scsi_build_sense(sense_buf, SENSE_CODE(INVALID_FIELD));
            scsi_status = CHECK_CONDITION;
        } else {
            scsi_status = GOOD;
        }
        break;
    case INQUIRY:
        len = ufs_emulate_wlun_inquiry(req, outbuf, sizeof(outbuf));
        if (len == SCSI_COMMAND_FAIL) {
            scsi_build_sense(sense_buf, SENSE_CODE(INVALID_FIELD));
            scsi_status = CHECK_CONDITION;
        } else {
            scsi_status = GOOD;
        }
        break;
    case REQUEST_SENSE: {
        SCSISense sense = req->hc->attributes.current_power_mode ==
                          UFS_CURRENT_ACTIVE ? SENSE_CODE(NO_SENSE) :
                                               ufs_requires_active;

        len = scsi_build_sense_buf(outbuf, req->req_upiu.sc.cdb[4], sense,
                                   !(req->req_upiu.sc.cdb[1] & 1));
        scsi_status = GOOD;
        break;
    }
    case START_STOP:
        if (lun == UFS_UPIU_UFS_DEVICE_WLUN) {
            scsi_status = ufs_set_device_power(req, sense_buf);
            break;
        }
        /* fallthrough */
    default:
        scsi_build_sense(sense_buf, SENSE_CODE(INVALID_OPCODE));
        scsi_status = CHECK_CONDITION;
    }

    len = MIN(len, (int)req->data_len);
    if (scsi_status == GOOD && len > 0 &&
        dma_buf_read(outbuf, len, NULL, req->sg, MEMTXATTRS_UNSPECIFIED) !=
            MEMTX_OK) {
        return UFS_REQUEST_FAIL;
    }

    ufs_build_scsi_response_upiu(req, sense_buf,
                                 scsi_status == CHECK_CONDITION ?
                                 sizeof(sense_buf) : 0, len, scsi_status);
    return UFS_REQUEST_SUCCESS;
}

static UfsReqResult ufs_process_scsi_cmd(UfsLu *lu, UfsRequest *req)
{
    uint8_t task_tag = req->req_upiu.header.task_tag;
    uint8_t *cdb = req->req_upiu.sc.cdb;
    uint8_t sync_cache_10[UFS_CDB_SIZE] = { SYNCHRONIZE_CACHE };
    SCSIRequest *scsi_req;
    uint32_t len;

    /*
     * Each ufs-lu has its own independent virtual SCSI bus. Therefore, we can't
     * use scsi_target_emulate_report_luns() which gets all lu information over
     * the SCSI bus. Therefore, we use ufs_emulate_scsi_cmd() like the
     * well-known lu.
     */
    if (req->req_upiu.sc.cdb[0] == REPORT_LUNS) {
        return ufs_emulate_scsi_cmd(lu, req);
    }

    /*
     * scsi-hd implements SYNCHRONIZE CACHE(10) only, while Linux sends the
     * 16-byte variant to zoned disks. scsi-hd flushes the whole medium for
     * SYNCHRONIZE CACHE(10) whatever its LBA range, so pass the 16-byte
     * command on as the 10-byte one, keeping IMMED.
     */
    if (cdb[0] == SYNCHRONIZE_CACHE_16) {
        sync_cache_10[1] = cdb[1] & 0x02;
        cdb = sync_cache_10;
    }

    scsi_req = scsi_req_new(lu->scsi_dev, task_tag, lu->lun, cdb, UFS_CDB_SIZE,
                            req);

    /*
     * scsi-hd moves as many bytes as the SG list holds, and without an SG
     * list it would call the transfer_data callback, which ufs-lu does not
     * set. A UFS device moves what the CDB asks for, so fit the PRDT to the
     * transfer length, and fail a request whose PRDT describes less, a
     * missing PRDT included, with OCS MISMATCH DATA BUFFER SIZE, as
     * virtio-scsi fails a buffer that does not match the command. The
     * response reports the rest of the Expected Data Transfer Length as a
     * residual. A request that reports a pending unit attention moves no
     * data; its sense is already set, so let it through and the guest sees
     * the UA.
     */
    if (!scsi_req->sense_len &&
        !ufs_fit_data_buffer(req, scsi_req->cmd.xfer)) {
        scsi_req_unref(scsi_req);
        return UFS_REQUEST_MISMATCH_DATA_BUF;
    }

    req->sreq = scsi_req;

    len = scsi_req_enqueue(scsi_req);
    if (len) {
        scsi_req_continue(scsi_req);
    }

    return UFS_REQUEST_NO_COMPLETE;
}

static const Property ufs_lu_props[] = {
    DEFINE_PROP_DRIVE("drive", UfsLu, conf.blk),
    DEFINE_PROP_UINT8("lun", UfsLu, lun, 0),
};

void ufs_init_wlu(UfsLu *wlu, uint8_t wlun)
{
    wlu->lun = wlun;
    wlu->scsi_op = &ufs_emulate_scsi_cmd;
}

static void ufs_init_lu(UfsLu *lu, int64_t size)
{
    lu->raw_sectors = size >> UFS_GEOMETRY_CAPACITY_SHIFT;
    memset(&lu->unit_desc, 0, sizeof(lu->unit_desc));
    lu->unit_desc.length = sizeof(UnitDescriptor);
    lu->unit_desc.descriptor_idn = UFS_QUERY_DESC_IDN_UNIT;
    lu->unit_desc.lu_enable = 0x01;
    lu->unit_desc.logical_block_size = UFS_BLOCK_SIZE_SHIFT;
    lu->unit_desc.unit_index = lu->lun;
    lu->unit_desc.logical_block_count =
        cpu_to_be64(size >> lu->unit_desc.logical_block_size);

    lu->scsi_op = &ufs_process_scsi_cmd;
}

static bool ufs_lu_check_constraints(UfsHc *u, UfsLu *lu, Error **errp)
{
    if (!lu->conf.blk) {
        error_setg(errp, "drive property not set");
        return false;
    }

    if (lu->lun >= UFS_MAX_LUS) {
        error_setg(errp, "lun must be between 0 and %d", UFS_MAX_LUS - 1);
        return false;
    }

    if (u->lus[lu->lun]) {
        error_setg(errp, "ufs logical unit %u already exists", lu->lun);
        return false;
    }
    return true;
}

static bool ufs_init_scsi_device(UfsLu *lu, BlockBackend *blk, Error **errp)
{
    DeviceState *scsi_dev;

    scsi_bus_init(&lu->bus, sizeof(lu->bus), DEVICE(lu), &ufs_scsi_info);

    blk_ref(blk);
    blk_detach_dev(blk, DEVICE(lu));
    lu->conf.blk = NULL;

    /*
     * The ufs-lu is the device that is wrapping the scsi-hd. It owns a virtual
     * SCSI bus that serves the scsi-hd.
     */
    scsi_dev = qdev_new("scsi-hd");
    object_property_add_child(OBJECT(&lu->bus), "ufs-scsi", OBJECT(scsi_dev));

    qdev_prop_set_uint32(scsi_dev, "physical_block_size", UFS_BLOCK_SIZE);
    qdev_prop_set_uint32(scsi_dev, "logical_block_size", UFS_BLOCK_SIZE);
    qdev_prop_set_uint32(scsi_dev, "scsi-id", 0);
    qdev_prop_set_uint32(scsi_dev, "lun", lu->lun);
    if (!qdev_prop_set_drive_err(scsi_dev, "drive", blk, errp)) {
        object_unparent(OBJECT(scsi_dev));
        object_unref(OBJECT(scsi_dev));
        blk_unref(blk);
        return false;
    }
    blk_unref(blk);

    if (!qdev_realize_and_unref(scsi_dev, &lu->bus.qbus, errp)) {
        object_unparent(OBJECT(scsi_dev));
        return false;
    }

    lu->scsi_dev = SCSI_DEVICE(scsi_dev);
    return true;
}

static void ufs_lu_realize(DeviceState *dev, Error **errp)
{
    UfsLu *lu = DO_UPCAST(UfsLu, qdev, dev);
    BusState *s = qdev_get_parent_bus(dev);
    UfsHc *u = UFS_BUS(s)->hc;
    BlockBackend *blk = lu->conf.blk;
    uint64_t sectors;
    int64_t size;

    if (!ufs_lu_check_constraints(u, lu, errp)) {
        return;
    }
    size = blk_getlength(blk);
    if (size < 0) {
        error_setg_errno(errp, -size, "cannot read UFS LUN %u size", lu->lun);
        return;
    }

    if (!blkconf_blocksizes(&lu->conf, errp)) {
        return;
    }

    if (!blkconf_apply_backend_options(&lu->conf, !blk_supports_write_perm(blk),
                                       true, errp)) {
        return;
    }

    ufs_init_lu(lu, size);
    if (!ufs_init_scsi_device(lu, blk, errp)) {
        return;
    }

    /* Publish this LUN only after the backing SCSI device is usable. */
    u->lus[lu->lun] = lu;
    ufs_config_apply(u);
    sectors = be64_to_cpu(u->geometry_desc.total_raw_device_capacity);
    u->geometry_desc.total_raw_device_capacity =
        cpu_to_be64(sectors + lu->raw_sectors);
    if (u->params.model_link && !dev->hotplugged) {
        ufs_wb_init(u);
    }
}

static void ufs_lu_unrealize(DeviceState *dev)
{
    UfsLu *lu = DO_UPCAST(UfsLu, qdev, dev);
    UfsHc *u = UFS_BUS(qdev_get_parent_bus(dev))->hc;
    uint64_t sectors = be64_to_cpu(u->geometry_desc.total_raw_device_capacity);

    u->lus[lu->lun] = NULL;
    ufs_config_apply(u);
    u->geometry_desc.total_raw_device_capacity =
        cpu_to_be64(sectors - lu->raw_sectors);
    lu->scsi_dev = NULL;
}

static void ufs_lu_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ufs_lu_realize;
    dc->unrealize = ufs_lu_unrealize;
    dc->bus_type = TYPE_UFS_BUS;
    device_class_set_props(dc, ufs_lu_props);
    dc->desc = "Virtual UFS logical unit";
}

static const TypeInfo ufs_lu_info = {
    .name = TYPE_UFS_LU,
    .parent = TYPE_DEVICE,
    .class_init = ufs_lu_class_init,
    .instance_size = sizeof(UfsLu),
};

static void ufs_lu_register_types(void)
{
    type_register_static(&ufs_lu_info);
}

type_init(ufs_lu_register_types)
