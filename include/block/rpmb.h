/*
 * JEDEC RPMB data frame shared by eMMC and UFS.
 *
 * Copyright (c) 2006 Andrzej Zaborowski  <balrog@zabor.org>
 * Copyright (c) 2007 CodeSourcery
 * Copyright (c) 2018 Philippe Mathieu-Daudé
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
 * PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef BLOCK_RPMB_H
#define BLOCK_RPMB_H

#define RPMB_STUFF_LEN      196
#define RPMB_KEY_MAC_LEN    32
#define RPMB_DATA_LEN       256     /* one RPMB block is half a sector */
#define RPMB_NONCE_LEN      16
#define RPMB_HASH_LEN       284

typedef struct QEMU_PACKED {
    uint8_t stuff_bytes[RPMB_STUFF_LEN];
    uint8_t key_mac[RPMB_KEY_MAC_LEN];
    uint8_t data[RPMB_DATA_LEN];
    uint8_t nonce[RPMB_NONCE_LEN];
    uint32_t write_counter;
    uint16_t address;
    uint16_t block_count;
    uint16_t result;
    uint16_t req_resp;
} RPMBDataFrame;

QEMU_BUILD_BUG_MSG(sizeof(RPMBDataFrame) != 512,
                   "invalid RPMBDataFrame size");

#define RPMB_REQ_PROGRAM_AUTH_KEY       (1)
#define RPMB_REQ_READ_WRITE_COUNTER     (2)
#define RPMB_REQ_AUTH_DATA_WRITE        (3)
#define RPMB_REQ_AUTH_DATA_READ         (4)
#define RPMB_REQ_READ_RESULT            (5)
#define RPMB_REQ_AUTH_CONFIG_WRITE      (6)
#define RPMB_REQ_AUTH_CONFIG_READ       (7)

#define RPMB_RESP(__req__)              ((__req__) << 8)

#define RPMB_RESULT_OK                  (0)
#define RPMB_RESULT_GENERAL_FAILURE     (1)
#define RPMB_RESULT_AUTH_FAILURE        (2)
#define RPMB_RESULT_COUNTER_FAILURE     (3)
#define RPMB_RESULT_ADDRESS_FAILURE     (4)
#define RPMB_RESULT_WRITE_FAILURE       (5)
#define RPMB_RESULT_READ_FAILURE        (6)
#define RPMB_RESULT_NO_AUTH_KEY         (7)

#define RPMB_RESULT_COUNTER_EXPIRED      (0x80)

#endif
