/*
 * UFS normal RPMB, region zero (JESD220).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "block/rpmb.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "system/block-backend.h"
#include "ufs-rpmb.h"

#define RPMB_UNIT_BLOCKS 512
#define RPMB_UNIT_SIZE (RPMB_UNIT_BLOCKS * RPMB_DATA_LEN)
#define RPMB_MAGIC "QEMURPM1"
#define RPMB_PROTO 0xec
#define RPMB_SPSP_REGION0 1

/*
 * Private on-disk format. All integers are big endian. Publish a new bank
 * by writing its header after its data has reached stable storage. A fresh
 * pair of all-zero banks denotes a device whose key has never been set.
 */
typedef struct RpmbBank {
    struct {
        uint8_t magic[8];
        uint32_t counter;
        uint8_t key[RPMB_KEY_MAC_LEN];
        uint8_t digest[32];
        uint8_t reserved[436];
    } header;
    uint8_t data[][RPMB_DATA_LEN];
} RpmbBank;

QEMU_BUILD_BUG_ON(offsetof(RpmbBank, data) != 512);
QEMU_BUILD_BUG_ON(sizeof(RpmbBank) != 512);

typedef struct UfsRpmb {
    RpmbBank *bank[2];
    size_t bank_size;
    uint32_t blocks;
    int active;
    bool busy;
    bool io_failed;
    bool ready;
    uint16_t op;
    uint16_t result;
    uint16_t address;
    uint16_t read_count;
    uint8_t nonce[RPMB_NONCE_LEN];
    uint8_t storage[] QEMU_ALIGNED(8);
} UfsRpmb;

static void rpmb_bank_digest(const UfsRpmb *s, const RpmbBank *bank,
                             uint8_t *digest)
{
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
    size_t len = sizeof(bank->header.digest);

    g_checksum_update(sum, bank->header.magic,
                      offsetof(RpmbBank, header.digest));
    g_checksum_update(sum, (const uint8_t *)bank->data,
                      s->blocks * RPMB_DATA_LEN);
    g_checksum_get_digest(sum, digest, &len);
}

static bool rpmb_bank_valid(const UfsRpmb *s, const RpmbBank *bank)
{
    uint8_t digest[sizeof(bank->header.digest)];

    if (memcmp(bank->header.magic, RPMB_MAGIC, sizeof(bank->header.magic))) {
        return false;
    }
    rpmb_bank_digest(s, bank, digest);
    return !memcmp(bank->header.digest, digest, sizeof(digest));
}

bool ufs_rpmb_realize(UfsHc *u, Error **errp)
{
    BlockBackend *blk = u->rpmb_blk;
    g_autofree UfsRpmb *s = NULL;
    int64_t size, payload;
    int ret;

    if (!blk) {
        return true;
    }
    if (blk_set_perm(blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_CONSISTENT_READ, errp) < 0) {
        return false;
    }
    size = blk_getlength(blk);
    if (size < 0) {
        error_setg_errno(errp, -size, "Cannot get UFS RPMB backend size");
        return false;
    }
    /* Each bank has a header and whole 128 KiB units, with 16-bit LBAs. */
    payload = size - 2 * (int64_t)sizeof(RpmbBank);
    if (payload <= 0 || payload % (2 * RPMB_UNIT_SIZE) ||
        payload > 2LL * 65536 * RPMB_DATA_LEN) {
        error_setg(errp, "Invalid UFS RPMB backend size: %" PRId64, size);
        return false;
    }
    s = g_malloc0(sizeof(*s) + size);
    s->bank_size = size / 2;
    s->blocks = payload / (2 * RPMB_DATA_LEN);
    s->bank[0] = (RpmbBank *)s->storage;
    s->bank[1] = (RpmbBank *)(s->storage + s->bank_size);
    ret = blk_pread(blk, 0, size, s->storage, 0);
    if (ret < 0) {
        error_setg_errno(errp, -ret, "Cannot read UFS RPMB backend");
        return false;
    }
    s->active = -1;
    for (int i = 0; i < 2; i++) {
        const RpmbBank *bank = s->bank[i];

        if (rpmb_bank_valid(s, bank)) {
            if (s->active < 0 || be32_to_cpu(bank->header.counter) >
                    be32_to_cpu(s->bank[s->active]->header.counter)) {
                s->active = i;
            }
        }
    }
    if (s->active < 0 && !buffer_is_zero(s->storage, size)) {
        error_setg(errp, "UFS RPMB backend has no valid bank");
        return false;
    }
    if (s->active >= 0) {
        const RpmbBank *active = s->bank[s->active];
        const RpmbBank *other = s->bank[s->active ^ 1];

        /*
         * After an interrupted update, the older bank may contain new
         * data under its old header. Never roll back past a newer header
         * whose contents cannot be verified, or mix two different keys.
         */
        if (!buffer_is_zero(&other->header, sizeof(other->header)) &&
            (memcmp(other->header.magic, RPMB_MAGIC,
                    sizeof(other->header.magic)) ||
             (uint64_t)be32_to_cpu(other->header.counter) + 1 !=
                 be32_to_cpu(active->header.counter) ||
             memcmp(other->header.key, active->header.key,
                    sizeof(active->header.key)))) {
            error_setg(errp, "UFS RPMB backend has inconsistent bank headers");
            return false;
        }
    }
    u->rpmb = g_steal_pointer(&s);
    return true;
}

void ufs_rpmb_unit_desc(UfsHc *u, RpmbUnitDescriptor *desc)
{
    *desc = (RpmbUnitDescriptor) {
        .length = sizeof(*desc),
        .descriptor_idn = UFS_QUERY_DESC_IDN_UNIT,
        .unit_index = UFS_UPIU_RPMB_WLUN,
    };
    if (u->rpmb) {
        desc->lu_enable = 1;
        desc->lu_queue_depth = 1;
        desc->region_enable = 1;
        desc->logical_block_size = 8;
        desc->logical_block_count = cpu_to_be64(u->rpmb->blocks);
        desc->region_size[0] = u->rpmb->blocks / RPMB_UNIT_BLOCKS;
    }
}

void ufs_rpmb_reset(UfsHc *u)
{
    if (u->rpmb) {
        u->rpmb->ready = false;
        u->rpmb->op = 0;
    }
}

static uint32_t rpmb_counter(const UfsRpmb *s)
{
    return s->active < 0 ? 0 : be32_to_cpu(s->bank[s->active]->header.counter);
}

static uint16_t rpmb_commit(UfsHc *u, int next)
{
    UfsRpmb *s = u->rpmb;
    RpmbBank *bank = s->bank[next];
    int64_t offset = next * s->bank_size;

    rpmb_bank_digest(s, bank, bank->header.digest);
    if (blk_pwrite(u->rpmb_blk, offset + offsetof(RpmbBank, data),
                   s->blocks * RPMB_DATA_LEN, bank->data, BDRV_REQ_FUA) < 0 ||
        blk_pwrite(u->rpmb_blk, offset, sizeof(bank->header),
                   &bank->header, BDRV_REQ_FUA) < 0) {
        /*
         * A failed flush may already have published the counter. Reopen
         * the image before accepting another operation with that counter.
         */
        s->io_failed = true;
        return RPMB_RESULT_WRITE_FAILURE;
    }
    s->active = next;
    return RPMB_RESULT_OK;
}

static bool rpmb_hmac(const UfsRpmb *s, RPMBDataFrame *frames, unsigned n,
                      uint8_t *mac)
{
    g_autoptr(GHmac) hmac = g_hmac_new(G_CHECKSUM_SHA256,
                                       s->bank[s->active]->header.key,
                                       RPMB_KEY_MAC_LEN);
    gsize len = RPMB_KEY_MAC_LEN;

    for (unsigned i = 0; i < n; i++) {
        g_hmac_update(hmac, frames[i].data, RPMB_HASH_LEN);
    }
    g_hmac_get_digest(hmac, mac, &len);
    return len == RPMB_KEY_MAC_LEN;
}

static bool rpmb_mac_equal(const uint8_t *a, const uint8_t *b)
{
    uint8_t diff = 0;

    for (size_t i = 0; i < RPMB_KEY_MAC_LEN; i++) {
        diff |= a[i] ^ b[i];
    }
    return diff == 0;
}

static uint16_t rpmb_program_key(UfsHc *u, const RPMBDataFrame *frame)
{
    UfsRpmb *s = u->rpmb;
    RpmbBank *bank = s->bank[0];

    if (s->active >= 0) {
        return RPMB_RESULT_GENERAL_FAILURE;
    }
    memcpy(bank->header.magic, RPMB_MAGIC, sizeof(bank->header.magic));
    memcpy(bank->header.key, frame->key_mac, sizeof(bank->header.key));
    return rpmb_commit(u, 0);
}

static uint16_t rpmb_write(UfsHc *u, RPMBDataFrame *frames, unsigned n)
{
    UfsRpmb *s = u->rpmb;
    uint16_t start = be16_to_cpu(frames[0].address);
    uint32_t counter = rpmb_counter(s);
    uint8_t mac[RPMB_KEY_MAC_LEN];
    int next = s->active ^ 1;
    RpmbBank *bank = s->bank[next];

    if (!rpmb_hmac(s, frames, n, mac)) {
        return RPMB_RESULT_GENERAL_FAILURE;
    }
    if (!rpmb_mac_equal(mac, frames[n - 1].key_mac)) {
        return RPMB_RESULT_AUTH_FAILURE;
    }
    if (start + n > s->blocks) {
        return RPMB_RESULT_ADDRESS_FAILURE;
    }
    for (unsigned i = 0; i < n; i++) {
        if (frames[i].req_resp != cpu_to_be16(RPMB_REQ_AUTH_DATA_WRITE) ||
            frames[i].address != frames[0].address ||
            be16_to_cpu(frames[i].block_count) != n) {
            return RPMB_RESULT_GENERAL_FAILURE;
        }
        if (be32_to_cpu(frames[i].write_counter) != counter ||
            counter == UINT32_MAX) {
            return RPMB_RESULT_COUNTER_FAILURE;
        }
    }
    memcpy(bank, s->bank[s->active], s->bank_size);
    for (unsigned i = 0; i < n; i++) {
        memcpy(bank->data[start + i], frames[i].data, RPMB_DATA_LEN);
    }
    bank->header.counter = cpu_to_be32(counter + 1);
    return rpmb_commit(u, next);
}

/* PROGRAM KEY and DATA WRITE publish their result through RESULT READ. */
static bool rpmb_needs_result(uint16_t op)
{
    return op == RPMB_REQ_PROGRAM_AUTH_KEY || op == RPMB_REQ_AUTH_DATA_WRITE;
}

static bool rpmb_out(UfsHc *u, RPMBDataFrame *frames, unsigned n)
{
    UfsRpmb *s = u->rpmb;
    RPMBDataFrame *frame = &frames[0];
    uint16_t op = be16_to_cpu(frame->req_resp);

    if ((op != RPMB_REQ_AUTH_DATA_WRITE && n != 1) ||
        op < RPMB_REQ_PROGRAM_AUTH_KEY || op > RPMB_REQ_READ_RESULT) {
        return false;
    }
    if (op == RPMB_REQ_READ_RESULT) {
        if (!rpmb_needs_result(s->op)) {
            return false;
        }
        s->ready = true;
        return true;
    }
    if (s->io_failed) {
        return false;
    }
    s->op = op;
    s->ready = !rpmb_needs_result(op);
    s->address = be16_to_cpu(frame->address);
    s->read_count = be16_to_cpu(frame->block_count);
    memcpy(s->nonce, frame->nonce, sizeof(s->nonce));
    if (op == RPMB_REQ_PROGRAM_AUTH_KEY) {
        s->result = rpmb_program_key(u, frame);
    } else if (s->active < 0) {
        s->result = RPMB_RESULT_NO_AUTH_KEY;
    } else if (op == RPMB_REQ_AUTH_DATA_WRITE) {
        s->result = rpmb_write(u, frames, n);
    } else {
        s->result = RPMB_RESULT_OK;
    }
    return true;
}

static bool rpmb_in(UfsRpmb *s, RPMBDataFrame *frames, unsigned n)
{
    bool read_data = s->op == RPMB_REQ_AUTH_DATA_READ;
    uint16_t result = s->result;
    uint32_t counter = rpmb_counter(s);

    if (!s->ready || (!read_data && n != 1) ||
        (read_data && s->read_count && n != s->read_count)) {
        return false;
    }
    if (read_data && result == RPMB_RESULT_OK && s->address + n > s->blocks) {
        result = RPMB_RESULT_ADDRESS_FAILURE;
    }

    for (unsigned i = 0; i < n; i++) {
        RPMBDataFrame *f = &frames[i];

        f->req_resp = cpu_to_be16(RPMB_RESP(s->op));
        f->result = cpu_to_be16(result | (counter == UINT32_MAX ?
                                          RPMB_RESULT_COUNTER_EXPIRED : 0));
        if (read_data || s->op == RPMB_REQ_READ_WRITE_COUNTER) {
            memcpy(f->nonce, s->nonce, sizeof(f->nonce));
        }
        if (s->op == RPMB_REQ_READ_WRITE_COUNTER ||
            s->op == RPMB_REQ_AUTH_DATA_WRITE) {
            f->write_counter = cpu_to_be32(counter);
        }
        if (s->op == RPMB_REQ_AUTH_DATA_WRITE || read_data) {
            f->address = cpu_to_be16(s->address);
        }
        if (read_data) {
            f->block_count = cpu_to_be16(n);
            if (result == RPMB_RESULT_OK) {
                memcpy(f->data, s->bank[s->active]->data[s->address + i],
                       sizeof(f->data));
            }
        }
    }
    return s->active < 0 || s->op == RPMB_REQ_PROGRAM_AUTH_KEY ||
        rpmb_hmac(s, frames, n, frames[n - 1].key_mac);
}

static UfsReqResult rpmb_check_condition(UfsRequest *req, SCSISense sense)
{
    uint8_t buf[UFS_SENSE_SIZE];
    int n = scsi_build_sense_buf(buf, sizeof(buf), sense, false);

    ufs_build_scsi_response_upiu(req, buf, n, 0, CHECK_CONDITION);
    return UFS_REQUEST_SUCCESS;
}

UfsReqResult ufs_rpmb_scsi(UfsRequest *req)
{
    UfsRpmb *s = req->hc->rpmb;
    const uint8_t *cdb = req->req_upiu.sc.cdb;
    bool out = cdb[0] == SECURITY_PROTOCOL_OUT;
    uint8_t dir = out ? UFS_UPIU_CMD_FLAGS_WRITE : UFS_UPIU_CMD_FLAGS_READ;
    uint8_t dir_mask = UFS_UPIU_CMD_FLAGS_READ | UFS_UPIU_CMD_FLAGS_WRITE;
    uint32_t len = ldl_be_p(cdb + 6);
    unsigned n = len / sizeof(RPMBDataFrame);
    g_autofree RPMBDataFrame *frames = NULL;
    MemTxResult tx = MEMTX_OK;
    bool ok = false;

    if (cdb[1] != RPMB_PROTO || lduw_be_p(cdb + 2) != RPMB_SPSP_REGION0 ||
        cdb[4] || cdb[5] || cdb[10] || cdb[11] ||
        req->req_upiu.header.ehs_len ||
        len != be32_to_cpu(req->req_upiu.sc.exp_data_transfer_len) ||
        (req->req_upiu.header.flags & dir_mask) != dir ||
        !n || n > UFS_RPMB_MAX_FRAMES || len % sizeof(*frames)) {
        return rpmb_check_condition(req, SENSE_CODE(INVALID_FIELD));
    }
    if (!req->sg || req->sg->size < len) {
        return UFS_REQUEST_FAIL;
    }
    if (s->busy) {
        ufs_build_scsi_response_upiu(req, NULL, 0, 0, BUSY);
        return UFS_REQUEST_SUCCESS;
    }
    s->busy = true;
    frames = g_new0(RPMBDataFrame, n);
    if (out) {
        tx = dma_buf_write(frames, len, NULL, req->sg, MEMTXATTRS_UNSPECIFIED);
        if (tx == MEMTX_OK) {
            ok = rpmb_out(req->hc, frames, n);
        }
    } else if (rpmb_in(s, frames, n)) {
        tx = dma_buf_read(frames, len, NULL, req->sg, MEMTXATTRS_UNSPECIFIED);
        if (tx == MEMTX_OK) {
            s->ready = false;
            ok = true;
        }
    }
    s->busy = false;
    if (tx != MEMTX_OK) {
        return UFS_REQUEST_FAIL;
    }
    if (!ok) {
        /* ILLEGAL REQUEST / COMMAND SEQUENCE ERROR */
        SCSISense seq_error = { .key = ILLEGAL_REQUEST, .asc = 0x2c };

        return rpmb_check_condition(req, s->io_failed ?
                                    SENSE_CODE(LUN_NOT_READY) : seq_error);
    }
    ufs_build_scsi_response_upiu(req, NULL, 0, len, GOOD);
    return UFS_REQUEST_SUCCESS;
}
