/*
 * CryptoCell, KMU, TRAM and integrity interfaces used by the Zena RSE ROM.
 * Register contracts follow the TF-M RSE native and CC3XX low-level drivers.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/bitops.h"
#include "qemu/units.h"
#include "crypto/aes.h"
#include "hw/arm/arm-security.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/zena-rse-crypto.h"
#include "hw/misc/zena-rse-bootctrl.h"
#include "hw/misc/zena-rse-pka.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"

#define CC_SIZE 0x2000
#define R(s, a) ((s)->regs[(a) / 4])
#define RNG_ISR 0x104
#define RNG_ICR 0x108
#define EHR 0x114
#define RNG_ENABLE 0x12c
#define RNG_RESET 0x140
#define CHACHA_CTL 0x380
#define CHACHA_KEY 0x388
#define CHACHA_IV 0x3a8
#define CHACHA_CTR_LO 0x3b8
#define CHACHA_CTR_HI 0x3bc
#define CHACHA_RESET 0x3c0
#define CHACHA_POLY_KEY 0x3c4
#define CHACHA_ORDER 0x3e4
#define AES_KEY0 0x400
#define AES_IV 0x440
#define AES_CTR 0x460
#define AES_CMAC_INIT 0x47c
#define AES_REMAIN 0x4bc
#define AES_CTL 0x4c0
#define HASH_H 0x640
#define HASH_AUTO 0x684
#define HASH_XOR 0x688
#define HASH_SEL 0x6a4
#define HASH_CTL 0x7c0
#define HASH_PAD 0x7c8
#define HASH_LEN0 0x7cc
#define HASH_LEN1 0x7d0
#define ENGINE 0x900
#define GHASH_KEY 0x960
#define GHASH_IV 0x970
#define GHASH_BUSY 0x980
#define GHASH_INIT 0x984
#define IRR 0xa00
#define IMR 0xa04
#define ICR 0xa08
#define DIN_ADDR 0xc28
#define DIN_LEN 0xc2c
#define DOUT_ADDR 0xd28
#define DOUT_LEN 0xd2c
#define DMA_DONE (1U << 11)
#define DMA_DIN (1U << 6)
#define DMA_DOUT (1U << 7)
#define DMA_ERR (1U << 8)

struct ZenaRSECryptoState {
    SysBusDevice parent_obj;
    MemoryRegion mmio, tram, integrity;
    MemoryRegion *memory;
    AddressSpace as;
    qemu_irq irq;
    qemu_irq integrity_irq;
    qemu_irq integrity_alarm;
    qemu_irq integrity_success;
    uint32_t regs[CC_SIZE / 4];
    ZenaRSEPKAState pka;
    uint8_t chacha_block[64];
    unsigned chacha_used;
    uint8_t hash_block[64];
    uint32_t hash_used;
    bool hash_final;
    uint8_t cmac_block[16];
    uint32_t cmac_used;
    bool cmac_final;
    uint32_t tram_ctl;
    uint32_t tram_key[8];
    uint32_t ic_regs[0x48 / 4];
};

static const MemTxAttrs secure = { .secure = true };

static void crypto_irq(ZenaRSECryptoState *s)
{
    qemu_set_irq(s->irq, R(s, IRR) & ~R(s, IMR));
}

/* Hash chaining words are visible and restorable by the guest. */
static void sha_block(ZenaRSECryptoState *s, const uint8_t *data)
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
        0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
        0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
        0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
        0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };
    uint32_t w[64], v[8];

    for (unsigned i = 0; i < 16; i++) {
        w[i] = ldl_be_p(data + 4 * i);
    }
    for (unsigned i = 16; i < 64; i++) {
        uint32_t x = w[i - 15], y = w[i - 2];
        w[i] = w[i - 16] + (ror32(x, 7) ^ ror32(x, 18) ^ (x >> 3)) +
               w[i - 7] + (ror32(y, 17) ^ ror32(y, 19) ^ (y >> 10));
    }
    memcpy(v, &R(s, HASH_H), sizeof(v));
    for (unsigned i = 0; i < 64; i++) {
        uint32_t a = v[0], e = v[4];
        uint32_t t1 = v[7] + (ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25)) +
                      ((e & v[5]) ^ (~e & v[6])) + k[i] + w[i];
        uint32_t t2 = (ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22)) +
                      ((a & v[1]) ^ (a & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof(*v));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (unsigned i = 0; i < 8; i++) {
        R(s, HASH_H + 4 * i) += v[i];
    }
}

static void sha_update(ZenaRSECryptoState *s, const uint8_t *p, size_t len)
{
    uint64_t total = R(s, HASH_LEN0) | (uint64_t)R(s, HASH_LEN1) << 32;
    total += len;
    R(s, HASH_LEN0) = total;
    R(s, HASH_LEN1) = total >> 32;
    while (len) {
        size_t n = MIN(len, 64 - s->hash_used);
        memcpy(s->hash_block + s->hash_used, p, n);
        s->hash_used += n;
        p += n;
        len -= n;
        if (s->hash_used == 64) {
            sha_block(s, s->hash_block);
            s->hash_used = 0;
        }
    }
}

static void sha_finish(ZenaRSECryptoState *s)
{
    uint64_t total = R(s, HASH_LEN0) | (uint64_t)R(s, HASH_LEN1) << 32;
    uint8_t pad[72] = { 0x80 };
    unsigned n = s->hash_used < 56 ? 56 - s->hash_used : 120 - s->hash_used;
    if (s->hash_final) {
        return;
    }
    stq_be_p(pad + n, total * 8);
    sha_update(s, pad, n + 8);
    R(s, HASH_LEN0) = total;
    R(s, HASH_LEN1) = total >> 32;
    s->hash_final = true;
}

static bool aes_key(ZenaRSECryptoState *s, AES_KEY *key, bool decrypt)
{
    uint8_t bytes[32];
    unsigned size = (R(s, AES_CTL) >> 12) & 3;
    if (size == 3) {
        return false;
    }
    for (unsigned i = 0; i < 8; i++) {
        stl_le_p(bytes + i * 4, R(s, AES_KEY0 + i * 4));
    }
    return (decrypt ? AES_set_decrypt_key(bytes, 128 + 64 * size, key) :
                      AES_set_encrypt_key(bytes, 128 + 64 * size, key)) == 0;
}

static void get_iv(ZenaRSECryptoState *s, unsigned reg, uint8_t *iv)
{
    for (unsigned i = 0; i < 4; i++) {
        stl_le_p(iv + 4 * i, R(s, reg + 4 * i));
    }
}

static void put_iv(ZenaRSECryptoState *s, unsigned reg, const uint8_t *iv)
{
    for (unsigned i = 0; i < 4; i++) {
        R(s, reg + 4 * i) = ldl_le_p(iv + 4 * i);
    }
}

static void mac_block(ZenaRSECryptoState *s, AES_KEY *key, const uint8_t *in)
{
    uint8_t block[16], iv[16];
    get_iv(s, AES_IV, iv);
    for (unsigned i = 0; i < 16; i++) {
        block[i] = in[i] ^ iv[i];
    }
    AES_encrypt(block, iv, key);
    put_iv(s, AES_IV, iv);
}

static void cmac_update(ZenaRSECryptoState *s, AES_KEY *key,
                        const uint8_t *p, unsigned len)
{
    while (len) {
        if (s->cmac_used == 16) {
            mac_block(s, key, s->cmac_block);
            s->cmac_used = 0;
        }
        unsigned n = MIN(len, 16 - s->cmac_used);
        memcpy(s->cmac_block + s->cmac_used, p, n);
        s->cmac_used += n;
        p += n;
        len -= n;
    }
}

static void cmac_double(uint8_t *b)
{
    unsigned carry = b[0] >> 7;
    for (unsigned i = 0; i < 15; i++) {
        b[i] = (b[i] << 1) | (b[i + 1] >> 7);
    }
    b[15] = (b[15] << 1) ^ (carry ? 0x87 : 0);
}

static void cmac_finish(ZenaRSECryptoState *s)
{
    AES_KEY key;
    uint8_t subkey[16] = { 0 }, block[16] = { 0 };
    if (s->cmac_final || !aes_key(s, &key, false)) {
        return;
    }
    AES_encrypt(subkey, subkey, &key);
    cmac_double(subkey);
    memcpy(block, s->cmac_block, s->cmac_used);
    if (s->cmac_used < 16) {
        cmac_double(subkey);
        block[s->cmac_used] = 0x80;
    }
    for (unsigned i = 0; i < 16; i++) {
        block[i] ^= subkey[i];
    }
    mac_block(s, &key, block);
    s->cmac_final = true;
}

/* RFC 8439, section 2.3. The register layout also supports 64-bit nonces. */
static void chacha_quarter(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    *a += *b;
    *d = rol32(*d ^ *a, 16);
    *c += *d;
    *b = rol32(*b ^ *c, 12);
    *a += *b;
    *d = rol32(*d ^ *a, 8);
    *c += *d;
    *b = rol32(*b ^ *c, 7);
}

static void chacha_block(ZenaRSECryptoState *s)
{
    uint32_t initial[16] = { 0x61707865, 0x3320646e,
                            0x79622d32, 0x6b206574 };
    uint32_t x[16];

    memcpy(initial + 4, &R(s, CHACHA_KEY), 32);
    initial[12] = R(s, CHACHA_CTR_LO);
    initial[13] = R(s, CHACHA_CTR_HI);
    initial[14] = R(s, CHACHA_IV);
    initial[15] = R(s, CHACHA_IV + 4);
    memcpy(x, initial, sizeof(x));
    for (unsigned i = 0; i < 10; i++) {
        for (unsigned j = 0; j < 4; j++) {
            chacha_quarter(&x[j], &x[j + 4], &x[j + 8], &x[j + 12]);
        }
        for (unsigned j = 0; j < 4; j++) {
            chacha_quarter(&x[j], &x[4 + (j + 1) % 4],
                          &x[8 + (j + 2) % 4], &x[12 + (j + 3) % 4]);
        }
    }
    for (unsigned i = 0; i < 16; i++) {
        stl_le_p(s->chacha_block + 4 * i, x[i] + initial[i]);
    }
    if ((R(s, CHACHA_CTL) & BIT(2)) && !initial[12] &&
        ((R(s, CHACHA_CTL) & BIT(10)) || !initial[13])) {
        for (unsigned i = 0; i < 8; i++) {
            R(s, CHACHA_POLY_KEY + 4 * i) = ldl_le_p(s->chacha_block + 4 * i);
        }
    }
    s->chacha_used = 0;
}

static void chacha_update(ZenaRSECryptoState *s, const uint8_t *in,
                           uint8_t *out, unsigned len)
{
    for (unsigned i = 0; i < len; i++) {
        if (s->chacha_used == sizeof(s->chacha_block)) {
            chacha_block(s);
        }
        out[i] = in[i] ^ s->chacha_block[s->chacha_used++];
        if (s->chacha_used == sizeof(s->chacha_block) &&
            ++R(s, CHACHA_CTR_LO) == 0 && !(R(s, CHACHA_CTL) & BIT(10))) {
            R(s, CHACHA_CTR_HI)++;
        }
    }
}

/* SP 800-38D algorithm 1, polynomial x^128 + x^7 + x^2 + x + 1. */
static void ghash_block(ZenaRSECryptoState *s, const uint8_t *data,
                         unsigned len)
{
    uint8_t x[16], v[16], z[16] = { 0 };

    get_iv(s, GHASH_IV, x);
    get_iv(s, GHASH_KEY, v);
    for (unsigned i = 0; i < len; i++) {
        x[i] ^= data[i];
    }
    for (unsigned bit = 0; bit < 128; bit++) {
        bool low = v[15] & 1;

        if (x[bit / 8] & (0x80 >> (bit % 8))) {
            for (unsigned i = 0; i < 16; i++) {
                z[i] ^= v[i];
            }
        }
        for (int i = 15; i >= 0; i--) {
            v[i] = (v[i] >> 1) | (i ? v[i - 1] << 7 : 0);
        }
        if (low) {
            v[0] ^= 0xe1;
        }
    }
    put_iv(s, GHASH_IV, z);
}

static bool crypto_dma(ZenaRSECryptoState *s)
{
    uint32_t engine = R(s, ENGINE) & 0x1f;
    unsigned mode = (R(s, AES_CTL) >> 2) & 7;
    uint64_t src = R(s, DIN_ADDR), dst = R(s, DOUT_ADDR);
    uint32_t len = R(s, DIN_LEN);
    AES_KEY key;
    bool decrypt = R(s, AES_CTL) & 1;
    bool gcm = engine == 3 || engine == 10;
    bool aes = engine == 1 || gcm;
    bool ghash = R(s, HASH_SEL) == 2;
    uint8_t in[64], out[64], iv[16];
    MemTxAttrs attrs = {
        .secure = !(R(s, 0xb0c) & 1),
        .user = !(R(s, 0xb04) & 2),
    };

    attrs.space = arm_secure_to_space(attrs.secure);

    /* Bound synchronous work even if malformed firmware supplies a huge DMA. */
    if (len > 16 * 1024 * 1024 ||
        (engine != 0 && engine != 1 && engine != 7 && engine != 16 && !gcm)) {
        return false;
    }
    /* TF-M uses ChaCha20 with a 256-bit key and native little-endian data. */
    if (engine == 16 && ((R(s, CHACHA_CTL) & ~0x606) ||
                         R(s, CHACHA_ORDER))) {
        return false;
    }
    if (gcm && (!ghash || mode != 2 ||
        ((len & 15) && R(s, AES_REMAIN) != (len & 15)))) {
        return false;
    }
    if (engine == 7 && (ghash ? (len & 15) : R(s, HASH_SEL) != 0)) {
        return false;
    }
    if (engine == 7 && !ghash && ((R(s, HASH_CTL) & 0xf) != 2 &&
                       (R(s, HASH_CTL) & 0xf) != 10)) {
        return false;
    }
    if (aes) {
        if (!aes_key(s, &key, decrypt && mode < 2) ||
            (mode != 0 && mode != 1 && mode != 2 && mode != 3 && mode != 7)) {
            return false;
        }
        if ((mode == 0 || mode == 1) && (len & 15)) {
            return false;
        }
        if (mode == 3 && (len & 15) && R(s, AES_REMAIN) != (len & 15)) {
            return false;
        }
        get_iv(s, mode == 2 ? AES_CTR : AES_IV, iv);
    }
    if ((engine == 0 || engine == 16 || gcm || (engine == 1 && mode < 3)) &&
        len > R(s, DOUT_LEN)) {
        return false;
    }
    while (len) {
        unsigned n = MIN(len,
                         (engine == 7 && !ghash) || engine == 16 ? 64 : 16);
        if (address_space_read(&s->as, src, attrs, in, n) != MEMTX_OK) {
            return false;
        }
        if (engine == 7 && ghash) {
            ghash_block(s, in, n);
        } else if (engine == 7) {
            for (unsigned i = 0; i < n; i++) {
                in[i] ^= R(s, HASH_XOR) >> (8 * (i % 4));
            }
            sha_update(s, in, n);
        } else if (engine == 1 && mode == 7) {
            cmac_update(s, &key, in, n);
        } else if (engine == 1 && mode == 3) {
            /*
             * The non-tunneled CC3XX CCM driver marks its final partial
             * CBC-MAC block with AES_REMAINING_BYTES. CCM authenticates
             * that tail padded with zeroes to the AES block boundary.
             */
            memset(in + n, 0, 16 - n);
            mac_block(s, &key, in);
        } else {
            if (engine == 16) {
                chacha_update(s, in, out, n);
            } else if (engine == 0) {
                memcpy(out, in, n);
            } else if (mode == 2) {
                int first = (R(s, AES_CTL) & 2) ? 12 : 0;

                AES_encrypt(iv, out, &key);
                for (unsigned i = 0; i < n; i++) {
                    out[i] ^= in[i];
                }
                for (int i = 15; i >= first && ++iv[i] == 0; i--) {
                    /* GCTR increments only the low 32 bits (inc32). */
                }
            } else if (decrypt) {
                AES_decrypt(in, out, &key);
                if (mode == 1) {
                    for (unsigned i = 0; i < 16; i++) {
                        out[i] ^= iv[i];
                    }
                    memcpy(iv, in, 16);
                }
            } else {
                if (mode == 1) {
                    for (unsigned i = 0; i < 16; i++) {
                        in[i] ^= iv[i];
                    }
                }
                AES_encrypt(in, out, &key);
                if (mode == 1) {
                    memcpy(iv, out, 16);
                }
            }
            if (gcm) {
                /* Encryption hashes output; decryption hashes ciphertext. */
                ghash_block(s, engine == 10 ? out : in, n);
            }
            if (address_space_write(&s->as, dst, attrs, out, n) != MEMTX_OK) {
                return false;
            }
            dst += n;
        }
        src += n;
        len -= n;
    }
    if (engine == 7 && !ghash && R(s, HASH_AUTO) & 1) {
        sha_finish(s);
    }
    if (aes && (mode == 1 || mode == 2)) {
        put_iv(s, mode == 2 ? AES_CTR : AES_IV, iv);
    }
    return true;
}

static void entropy(ZenaRSECryptoState *s)
{
    uint8_t bytes[24];
    if (qemu_guest_getrandom(bytes, sizeof(bytes), NULL) < 0) {
        R(s, RNG_ISR) |= 2;
        return;
    }
    for (unsigned i = 0; i < 6; i++) {
        R(s, EHR + 4 * i) = ldl_le_p(bytes + 4 * i);
    }
    R(s, RNG_ISR) |= 1;
    R(s, 0x110) = 1;
}

static MemTxResult crypto_read(void *opaque, hwaddr addr, uint64_t *value,
                               unsigned size, MemTxAttrs attrs)
{
    ZenaRSECryptoState *s = opaque;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if ((addr >= CHACHA_KEY && addr < CHACHA_IV) ||
        addr == CHACHA_RESET || addr == GHASH_INIT || addr == HASH_SEL ||
        (addr >= GHASH_KEY && addr < GHASH_IV) ||
        (addr >= AES_KEY0 && addr < AES_KEY0 + 0x40) ||
        (addr >= 0x1f18 && addr <= 0x1f28)) {
        /* Key banks and NVM shadow key registers are write-only. */
        *value = 0;
    } else {
        *value = addr < 0x100 ? zena_rse_pka_read(&s->pka, addr) : R(s, addr);
    }
    if (addr == EHR + 20) {
        /* Reading the complete EHR sample restarts the enabled generator. */
        R(s, 0x110) = 0;
        if (R(s, RNG_ENABLE)) {
            entropy(s);
        }
    }
    return MEMTX_OK;
}

static bool crypto_readonly(hwaddr addr)
{
    switch (addr) {
    case RNG_ISR:
    case 0x110: /* TRNG_VALID */
    case EHR ... EHR + 20:
    case 0x1b4: /* RNG_DEBUG_EN_INPUT */
    case 0x1b8: /* RNG_BUSY */
    case 0x1c0: /* RNG_VERSION */
    case 0x1dc: /* RNG_DMA_STATUS */
    case 0x384: /* CHACHA_VERSION */
    case 0x3b0: /* CHACHA_BUSY */
    case 0x3b4: /* CHACHA_HW_FLAGS */
    case CHACHA_POLY_KEY ... CHACHA_POLY_KEY + 28:
    case 0x3e8: /* CHACHA_DEBUG */
    case 0x470: /* AES_BUSY */
    case 0x4c8: /* AES_HW_FLAGS */
    case 0x4f8: /* AES_DFA_ERR_STATUS */
    case 0x4fc: /* AES_RBG_SEEDING_RDY */
    case 0x7b0: /* HASH_VERSION */
    case 0x7dc: /* HASH_PARAM */
    case 0x824: /* CLK_STATUS */
    case GHASH_BUSY:
    case 0x910: /* CRYPTO_BUSY */
    case 0x91c: /* HASH_BUSY */
    case IRR:
    case 0xa24: /* HOST_RGF_SIGNATURE */
    case 0xa28: /* HOST_BOOT */
    case 0xa7c: /* HOST_CC_IS_IDLE */
    case 0xa84: /* HOST_REMOVE_GHASH_ENGINE */
    case 0xa88: /* HOST_REMOVE_CHACHA_ENGINE */
    case 0xa90: /* HOST_SF_READY */
    case 0xc20: /* DIN_MEM_DMA_BUSY */
    case 0xc38: /* DIN_SRAM_DMA_BUSY */
    case 0xc50: /* FIFO_IN_EMPTY */
    case 0xd00: /* DOUT_BUFFER */
    case 0xd20: /* DOUT_MEM_DMA_BUSY */
    case 0xd38: /* DOUT_SRAM_DMA_BUSY */
    case 0xd50: /* DOUT_FIFO_EMPTY */
    case 0xf08: /* SRAM_DATA_READY */
    case 0xfd0 ... 0xffc: /* Peripheral and component IDs */
    case 0x1e20 ... 0x1e30: /* Debug restriction inputs */
    case 0x1e3c: /* AO_CC_GPPC */
    case 0x1e44 ... 0x1e60: /* Debug and permanent disable inputs */
    case 0x1f04 ... 0x1f14: /* NVM status and lifecycle */
    case 0x1f2c: /* OTP_ADDR_WIDTH_DEF */
    case 0x1f30: /* GP_PARAM */
        return true;
    default:
        return false;
    }
}

static MemTxResult crypto_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    ZenaRSECryptoState *s = opaque;
    uint32_t v = value;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr < 0x100) {
        return zena_rse_pka_write(&s->pka, addr, v) ? MEMTX_OK : MEMTX_ERROR;
    }
    if (crypto_readonly(addr)) {
        return MEMTX_OK;
    }
    switch (addr) {
    case RNG_ICR:
        R(s, RNG_ISR) &= ~v;
        break;
    case RNG_RESET:
        R(s, RNG_ISR) = 0;
        R(s, RNG_ENABLE) = 0;
        R(s, 0x110) = 0;
        memset(&R(s, EHR), 0, 24);
        break;
    case RNG_ENABLE:
        R(s, addr) = v & 1;
        if (v & 1) {
            entropy(s);
        }
        break;
    case ICR:
        R(s, IRR) &= ~v;
        break;
    case CHACHA_CTL:
        R(s, addr) = v & 0x63f;
        if (v & BIT(1)) {
            s->chacha_used = sizeof(s->chacha_block);
            if (v & BIT(9)) {
                R(s, CHACHA_CTR_LO) = 0;
                if (!(v & BIT(10))) {
                    R(s, CHACHA_CTR_HI) = 0;
                }
            }
        }
        break;
    case CHACHA_RESET:
        if (v & 1) {
            memset(&R(s, CHACHA_KEY), 0, 32);
            memset(&R(s, CHACHA_POLY_KEY), 0, 32);
            R(s, CHACHA_IV) = R(s, CHACHA_IV + 4) = 0;
            R(s, CHACHA_CTL) = R(s, CHACHA_ORDER) = 0;
            R(s, CHACHA_CTR_LO) = R(s, CHACHA_CTR_HI) = 0;
            memset(s->chacha_block, 0, sizeof(s->chacha_block));
            s->chacha_used = sizeof(s->chacha_block);
        }
        break;
    case GHASH_INIT:
        /* The multiplier uses the programmed key; IV is separately writable. */
        break;
    case HASH_CTL:
        R(s, addr) = v;
        s->hash_used = 0;
        s->hash_final = false;
        break;
    case HASH_LEN0:
    case HASH_LEN1:
        R(s, addr) = v;
        s->hash_used = 0;
        s->hash_final = false;
        break;
    case HASH_PAD:
        R(s, addr) = v;
        if (v & 4) {
            sha_finish(s);
        }
        break;
    case AES_CMAC_INIT:
        R(s, addr) = v;
        if (v & 1) {
            memset(&R(s, AES_IV), 0, 16);
            s->cmac_used = 0;
            s->cmac_final = false;
        }
        break;
    case AES_REMAIN:
        R(s, addr) = v;
        if (v == 0 && ((R(s, AES_CTL) >> 2) & 7) == 7) {
            cmac_finish(s);
        }
        break;
    case DIN_LEN:
        R(s, addr) = v;
        if (crypto_dma(s)) {
            R(s, IRR) |= DMA_DONE | DMA_DIN;
            if ((R(s, ENGINE) & 0x1f) == 0 ||
                (R(s, ENGINE) & 0x1f) == 16 ||
                (R(s, ENGINE) & 0x1f) == 3 ||
                (R(s, ENGINE) & 0x1f) == 10 ||
                ((R(s, ENGINE) & 0x1f) == 1 &&
                 ((R(s, AES_CTL) >> 2) & 7) < 3)) {
                R(s, IRR) |= DMA_DOUT;
            }
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "Zena CC3XX: DMA rejected\n");
            R(s, IRR) |= DMA_ERR;
        }
        break;
    case 0xc34:
    case 0xd34:
        qemu_log_mask(LOG_UNIMP, "Zena CC3XX: internal SRAM DMA unsupported\n");
        return MEMTX_ERROR;
    default:
        R(s, addr) = v;
        break;
    }
    crypto_irq(s);
    return MEMTX_OK;
}

static const MemoryRegionOps crypto_ops = {
    .read_with_attrs = crypto_read,
    .write_with_attrs = crypto_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static MemTxResult tram_read(void *opaque, hwaddr addr, uint64_t *value,
                             unsigned size, MemTxAttrs attrs)
{
    ZenaRSECryptoState *s = opaque;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    *value = addr == 4 ? s->tram_ctl : 0;
    return MEMTX_OK;
}

static MemTxResult tram_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size, MemTxAttrs attrs)
{
    ZenaRSECryptoState *s = opaque;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr == 4) {
        s->tram_ctl = value & 1;
        if (value & 2) {
            memset(s->tram_key, 0, sizeof(s->tram_key));
        }
    } else if (addr >= 8 && addr < 0x28) {
        s->tram_key[(addr - 8) / 4] = value;
    }
    /* shortcut: no physical TRAM masking; add it for memory-fault modeling. */
    return MEMTX_OK;
}

static const MemoryRegionOps tram_ops = {
    .read_with_attrs = tram_read,
    .write_with_attrs = tram_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

#define IC(s, a) ((s)->ic_regs[(a) / 4])
#define IC_CONFIG 0x04
#define IC_STATUS 0x08
#define IC_ENABLE 0x0c
#define IC_ALARM 0x10
#define IC_CLEAR 0x14
#define IC_DATA 0x18
#define IC_LENGTH 0x1c
#define IC_EXPECTED 0x20
#define IC_OUTPUT 0x24
#define IC_VALUE 0x28
#define IC_DONE BIT(0)
#define IC_MISMATCH BIT(1)
/* TF-M treats every status bit above bit 1 as an operation failure. */
#define IC_ERROR BIT(2)

static void integrity_irq(ZenaRSECryptoState *s)
{
    qemu_set_irq(s->integrity_irq, IC(s, IC_STATUS) & IC(s, IC_ENABLE));
    qemu_set_irq(s->integrity_alarm, IC(s, IC_STATUS) & IC(s, IC_ALARM));
    qemu_set_irq(s->integrity_success,
                 (IC(s, IC_STATUS) & (IC_DONE | IC_MISMATCH | IC_ERROR)) == IC_DONE);
}

static void integrity_start(ZenaRSECryptoState *s)
{
    uint32_t config = IC(s, IC_CONFIG);
    uint64_t address = IC(s, IC_DATA);
    uint64_t length = (uint64_t)IC(s, IC_LENGTH) * 8;
    uint32_t count = 0;
    uint8_t buf[256];
    MemTxAttrs input = {
        .secure = !(config & BIT(8)), .user = !(config & BIT(7)),
    };
    MemTxAttrs output = {
        .secure = !(config & BIT(10)), .user = !(config & BIT(9)),
    };

    IC(s, IC_CONFIG) &= ~1U;
    /* Only the zero-count algorithm is present in this configuration. */
    if ((config & 0xe) || (address & 7) || length > 16 * MiB ||
        address + length > (1ULL << 32)) {
        goto error;
    }
    while (length) {
        unsigned n = MIN(length, sizeof(buf));
        if (address_space_read(&s->as, address, input, buf, n) != MEMTX_OK) {
            goto error;
        }
        for (unsigned i = 0; i < n; i++) {
            count += 8 - ctpop8(buf[i]);
        }
        address += n;
        length -= n;
    }
    IC(s, IC_VALUE) = count;
    if (config & BIT(4)) {
        if (config & BIT(6)) {
            stl_le_p(buf, count);
            if ((IC(s, IC_OUTPUT) & 7) ||
                address_space_write(&s->as, IC(s, IC_OUTPUT), output,
                                    buf, 4) != MEMTX_OK) {
                goto error;
            }
        }
    } else {
        if ((IC(s, IC_EXPECTED) & 7) ||
            address_space_read(&s->as, IC(s, IC_EXPECTED), output,
                               buf, 4) != MEMTX_OK) {
            goto error;
        }
        if (count != ldl_le_p(buf)) {
            IC(s, IC_STATUS) |= IC_MISMATCH;
        }
    }
    IC(s, IC_STATUS) |= IC_DONE;
    return;
error:
    IC(s, IC_STATUS) |= IC_ERROR;
}

static MemTxResult integrity_read(void *opaque, hwaddr addr, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    ZenaRSECryptoState *s = opaque;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    *value = 0;
    if (addr < sizeof(s->ic_regs)) {
        *value = IC(s, addr);
    } else {
        switch (addr) {
        case 0xfd0:
            *value = 4;
            break;
        case 0xfe0:
            *value = 0xfd;
            break;
        case 0xfe4:
            *value = 0xb0;
            break;
        case 0xfe8:
            *value = 0x0b;
            break;
        case 0xff0:
            *value = 0x0d;
            break;
        case 0xff4:
            *value = 0xf0;
            break;
        case 0xff8:
            *value = 5;
            break;
        case 0xffc:
            *value = 0xb1;
            break;
        }
    }
    return MEMTX_OK;
}

static MemTxResult integrity_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    ZenaRSECryptoState *s = opaque;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr == IC_CLEAR) {
        IC(s, IC_STATUS) &= ~value;
    } else if (addr == IC_CONFIG) {
        IC(s, addr) = value & 0x7ff;
        if (value & 1) {
            integrity_start(s);
        }
    } else if (addr == IC_ENABLE || addr == IC_ALARM) {
        IC(s, addr) = value & 0xff;
    } else if (addr >= IC_DATA && addr <= IC_OUTPUT) {
        IC(s, addr) = value;
    }
    integrity_irq(s);
    return MEMTX_OK;
}

static const MemoryRegionOps integrity_ops = {
    .read_with_attrs = integrity_read,
    .write_with_attrs = integrity_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void crypto_reset(Object *obj, ResetType type)
{
    ZenaRSECryptoState *s = ZENA_RSE_CRYPTO(obj);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->chacha_block, 0, sizeof(s->chacha_block));
    s->chacha_used = sizeof(s->chacha_block);
    memset(s->hash_block, 0, sizeof(s->hash_block));
    memset(s->cmac_block, 0, sizeof(s->cmac_block));
    memset(s->tram_key, 0, sizeof(s->tram_key));
    memset(s->ic_regs, 0, sizeof(s->ic_regs));
    IC(s, 0) = 0x109; /* Zero-count check and compute. */
    s->tram_ctl = s->hash_used = s->cmac_used = 0;
    s->hash_final = s->cmac_final = false;
    zena_rse_pka_reset(&s->pka);
    R(s, 0x130) = 0xffff;
    R(s, 0x1c0) = 0x03120000;
    R(s, 0x4c8) = 0x1009;
    R(s, 0x4fc) = 1;
    R(s, 0x824) = UINT32_MAX;
    R(s, 0xa28) = BIT(30) | BIT(28) | BIT(25) | BIT(22) | BIT(21) |
                   BIT(17) | BIT(15) | BIT(11);
    R(s, 0xa7c) = R(s, 0xa90) = 1;
    R(s, 0x384) = R(s, 0x3b4) = 1; /* ChaCha version and presence. */
    R(s, 0xc50) = R(s, 0xd50) = 1;
    R(s, 0xfe0) = 0xc1;
    R(s, 0xfe4) = 0xb0;
    R(s, 0xfe8) = 0x0b;
    R(s, 0xff0) = 0x0d;
    R(s, 0xff4) = 0xf0;
    R(s, 0x1f04) = R(s, 0x1f0c) = R(s, 0x1f10) = 1;
    R(s, 0x1f14) = 5;
    crypto_irq(s);
    integrity_irq(s);
}

static void crypto_realize(DeviceState *dev, Error **errp)
{
    ZenaRSECryptoState *s = ZENA_RSE_CRYPTO(dev);
    if (!s->memory) {
        error_setg(errp, "Zena CC3XX requires a memory link");
        return;
    }
    address_space_init(&s->as, s->memory, "zena-cc3xx-dma");
}

static void crypto_unrealize(DeviceState *dev)
{
    address_space_destroy(&ZENA_RSE_CRYPTO(dev)->as);
}

static void crypto_init(Object *obj)
{
    ZenaRSECryptoState *s = ZENA_RSE_CRYPTO(obj);
    memory_region_init_io(&s->mmio, obj, &crypto_ops, s, "zena-cc3xx", CC_SIZE);
    memory_region_init_io(&s->tram, obj, &tram_ops, s, "zena-tram", 0x1000);
    memory_region_init_io(&s->integrity, obj, &integrity_ops, s,
                          "zena-integrity-checker", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->tram);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->integrity);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->integrity_irq);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->integrity_alarm);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->integrity_success);
}

static const VMStateDescription crypto_vmstate = {
    .name = TYPE_ZENA_RSE_CRYPTO,
    .unmigratable = true,
};

static const Property crypto_props[] = {
    DEFINE_PROP_LINK("memory", ZenaRSECryptoState, memory,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static void crypto_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = crypto_realize;
    dc->unrealize = crypto_unrealize;
    dc->user_creatable = false;
    dc->vmsd = &crypto_vmstate;
    device_class_set_props(dc, crypto_props);
    RESETTABLE_CLASS(oc)->phases.hold = crypto_reset;
}

#define KMU_CFG 0x30
#define KMU_DEST 0xb0
#define KMU_KEY 0x130
#define KMU_LKS BIT(22)
#define KMU_LOCK BIT(23)
#define KMU_VALIDATE BIT(24)
#define KMU_READY BIT(25)
#define KMU_INVALIDATE BIT(26)
#define KMU_INVALID BIT(27)
#define KMU_EXPORT BIT(28)

struct ZenaRSEKMUState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    MemoryRegion *memory;
    AddressSpace as;
    qemu_irq irq;
    char *otp_image;
    ZenaRSEBootCtrl *bootctrl;
    uint32_t regs[0x1000 / 4];
    uint8_t otp_keys[6 * 32];
};

static void kmu_irq(ZenaRSEKMUState *s)
{
    qemu_set_irq(s->irq, R(s, 4) & R(s, 8));
}

static bool kmu_ready(ZenaRSEKMUState *s, unsigned slot)
{
    uint32_t cfg = R(s, KMU_CFG + slot * 4);
    unsigned size = (1U << ((cfg >> 16) & 3)) *
                    (4U << ((cfg >> 18) & 3));
    if ((cfg & (KMU_LKS | KMU_LOCK)) != (KMU_LKS | KMU_LOCK) ||
        (cfg & KMU_INVALID)) {
        R(s, 4) |= BIT(7);
        return false;
    }
    if (size > 32 || ((cfg >> 16) & 3) == 3) {
        R(s, 4) |= BIT(8);
        return false;
    }
    if (R(s, KMU_DEST + slot * 4) == 0) {
        R(s, 4) |= BIT(9);
        return false;
    }
    return true;
}

static void kmu_export(ZenaRSEKMUState *s, unsigned slot)
{
    uint32_t cfg = R(s, KMU_CFG + slot * 4);
    unsigned width = 1U << ((cfg >> 16) & 3);
    unsigned count = 4U << ((cfg >> 18) & 3);
    unsigned increment = (cfg >> 8) & 0xff;
    uint64_t addr = R(s, KMU_DEST + slot * 4);
    uint8_t bytes[32];

    if (!kmu_ready(s, slot)) {
        return;
    }
    if (s->bootctrl && slot > 0 && slot < 7) {
        if (!zena_rse_bootctrl_otp_read(s->bootctrl, (slot - 1) * 32,
                                      bytes, sizeof(bytes))) {
            R(s, 4) |= BIT(1) | BIT(0);
            return;
        }
    } else {
        for (unsigned i = 0; i < 8; i++) {
            stl_le_p(bytes + i * 4, R(s, KMU_KEY + slot * 32 + i * 4));
        }
    }
    for (unsigned i = 0; i < count; i++) {
        if (address_space_write(&s->as, addr, secure,
                                bytes + i * width, width) != MEMTX_OK) {
            R(s, 4) |= BIT(1);
            break;
        }
        addr += increment * width;
    }
    R(s, 4) |= BIT(0);
}

static MemTxResult kmu_read(void *opaque, hwaddr addr, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    ZenaRSEKMUState *s = opaque;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr >= KMU_KEY && addr < KMU_KEY + 32 * 32 &&
        (R(s, KMU_CFG + ((addr - KMU_KEY) / 32) * 4) & KMU_LOCK)) {
        *value = 0;
    } else {
        *value = R(s, addr);
    }
    return MEMTX_OK;
}

static MemTxResult kmu_write(void *opaque, hwaddr addr, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    ZenaRSEKMUState *s = opaque;
    uint32_t v = value;
    if (!attrs.unspecified && !attrs.secure) {
        return MEMTX_ERROR;
    }
    if (addr == 0 || addr == 4 || addr >= 0xfd0) {
        return MEMTX_OK;
    }
    if (addr == 0xc) {
        R(s, 4) &= ~v;
    } else if (addr >= KMU_CFG && addr < KMU_CFG + 32 * 4) {
        unsigned slot = (addr - KMU_CFG) / 4;
        uint32_t old = R(s, addr);
        uint32_t commands = KMU_VALIDATE | KMU_INVALIDATE | KMU_EXPORT;
        uint32_t next = v & ~(commands | KMU_READY | KMU_INVALID);

        if (old & KMU_LKS) {
            next = (old & ~commands) | (v & KMU_LOCK);
        }
        next |= old & (KMU_LKS | KMU_LOCK | KMU_INVALID);
        R(s, addr) = next;
        if (v & KMU_INVALIDATE) {
            memset(&R(s, KMU_KEY + slot * 32), 0, 32);
            /* Hardware keys stay invalid; software slots become reusable. */
            R(s, addr) = slot < 7 ?
                         (next & ~KMU_READY) | KMU_INVALID : 0;
            if (slot >= 7) {
                R(s, KMU_DEST + slot * 4) = 0;
            }
        } else if ((v & KMU_VALIDATE) && kmu_ready(s, slot)) {
            R(s, addr) |= KMU_READY;
        }
        if ((v & KMU_EXPORT) && (R(s, addr) & KMU_READY)) {
            kmu_export(s, slot);
        }
    } else if (addr >= KMU_DEST && addr < KMU_DEST + 32 * 4) {
        unsigned slot = (addr - KMU_DEST) / 4;
        if (!(R(s, KMU_CFG + slot * 4) & KMU_LKS)) {
            R(s, addr) = v;
        }
    } else if (addr >= KMU_KEY && addr < KMU_KEY + 32 * 32) {
        unsigned slot = (addr - KMU_KEY) / 32;
        if (!(R(s, KMU_CFG + slot * 4) & (KMU_LOCK | KMU_INVALID))) {
            R(s, addr) = v;
        }
    } else if (addr < 0x30 && addr >= 0x10) {
        if (!(R(s, KMU_CFG) & BIT(31))) {
            R(s, addr) = v;
        }
    } else {
        R(s, addr) = v;
    }
    kmu_irq(s);
    return MEMTX_OK;
}

static const MemoryRegionOps kmu_ops = {
    .read_with_attrs = kmu_read,
    .write_with_attrs = kmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void kmu_reset(Object *obj, ResetType type)
{
    ZenaRSEKMUState *s = ZENA_RSE_KMU(obj);
    memset(s->regs, 0, sizeof(s->regs));
    R(s, 0) = 0x003d0005;
    for (unsigned i = 0; i < 7; i++) {
        R(s, KMU_CFG + i * 4) = 0x00d60100;
        R(s, KMU_DEST + i * 4) = 0x50154400;
        for (unsigned j = 0; i > 0 && j < 8; j++) {
            R(s, KMU_KEY + i * 32 + j * 4) =
                ldl_le_p(s->otp_keys + (i - 1) * 32 + j * 4);
        }
    }
    R(s, 0xfd0) = 4;
    R(s, 0xfe0) = 0xf3;
    R(s, 0xfe4) = 0xb0;
    R(s, 0xfe8) = 0x1b;
    R(s, 0xff0) = 0x0d;
    R(s, 0xff4) = 0xf0;
    R(s, 0xff8) = 0x05;
    R(s, 0xffc) = 0xb1;
    kmu_irq(s);
}

static void kmu_realize(DeviceState *dev, Error **errp)
{
    ZenaRSEKMUState *s = ZENA_RSE_KMU(dev);
    if (!s->memory) {
        error_setg(errp, "Zena KMU requires a memory link");
        return;
    }
    if (s->otp_image) {
        g_autofree char *buf = NULL;
        gsize size;
        g_autoptr(GError) err = NULL;
        if (!g_file_get_contents(s->otp_image, &buf, &size, &err)) {
            error_setg(errp, "Cannot read KMU OTP image: %s", err->message);
            return;
        }
        if (size < sizeof(s->otp_keys) || size > 0x10000) {
            error_setg(errp, "KMU OTP image must contain 192..65536 bytes");
            return;
        }
        memcpy(s->otp_keys, buf, sizeof(s->otp_keys));
    }
    address_space_init(&s->as, s->memory, "zena-kmu-export");
}

static void kmu_unrealize(DeviceState *dev)
{
    address_space_destroy(&ZENA_RSE_KMU(dev)->as);
}

static void kmu_init(Object *obj)
{
    ZenaRSEKMUState *s = ZENA_RSE_KMU(obj);
    memory_region_init_io(&s->mmio, obj, &kmu_ops, s, "zena-kmu", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription kmu_vmstate = {
    .name = TYPE_ZENA_RSE_KMU,
    .unmigratable = true,
};

static const Property kmu_props[] = {
    DEFINE_PROP_LINK("memory", ZenaRSEKMUState, memory,
                     TYPE_MEMORY_REGION, MemoryRegion *),
    DEFINE_PROP_STRING("otp-image", ZenaRSEKMUState, otp_image),
    DEFINE_PROP_LINK("bootctrl", ZenaRSEKMUState, bootctrl,
                     TYPE_ZENA_RSE_BOOTCTRL, ZenaRSEBootCtrl *),
};

static void kmu_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = kmu_realize;
    dc->unrealize = kmu_unrealize;
    dc->user_creatable = false;
    dc->vmsd = &kmu_vmstate;
    device_class_set_props(dc, kmu_props);
    RESETTABLE_CLASS(oc)->phases.hold = kmu_reset;
}

static const TypeInfo crypto_types[] = {
    {
        .name = TYPE_ZENA_RSE_CRYPTO,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(ZenaRSECryptoState),
        .instance_init = crypto_init,
        .class_init = crypto_class_init,
    }, {
        .name = TYPE_ZENA_RSE_KMU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(ZenaRSEKMUState),
        .instance_init = kmu_init,
        .class_init = kmu_class_init,
    },
};
DEFINE_TYPES(crypto_types)
