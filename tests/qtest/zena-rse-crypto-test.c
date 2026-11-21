/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bitops.h"

#define CC 0x50154000
#define KMU 0x5009e000
#define TRAM 0x5015d000
#define IC 0x5015c000
#define SAM 0x5009f000
#define SRC 0x31010000
#define DST 0x31011000

static void put_bytes(QTestState *q, uint64_t addr, const uint8_t *data,
                      unsigned size)
{
    for (unsigned i = 0; i < size; i += 4) {
        qtest_writel(q, addr + i, data[i] | data[i + 1] << 8 |
                     data[i + 2] << 16 | (uint32_t)data[i + 3] << 24);
    }
}

static void hash_init(QTestState *q)
{
    static const uint32_t iv[] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };
    qtest_writel(q, CC + 0x900, 7);
    qtest_writel(q, CC + 0x7c0, 2);
    qtest_writel(q, CC + 0x7cc, 0);
    qtest_writel(q, CC + 0x7d0, 0);
    qtest_writel(q, CC + 0x684, 0);
    for (unsigned i = 0; i < 8; i++) {
        qtest_writel(q, CC + 0x640 + i * 4, iv[i]);
    }
}

static void hash_input(QTestState *q, uint64_t addr, unsigned len, bool final)
{
    qtest_writel(q, CC + 0x684, final);
    qtest_writel(q, CC + 0xc28, addr);
    qtest_writel(q, CC + 0xc2c, len);
    g_assert_cmphex(qtest_readl(q, CC + 0xa00) & 0x800, ==, 0x800);
    qtest_writel(q, CC + 0xa08, UINT32_MAX);
}

static void hash_check(QTestState *q, const uint8_t *data, size_t len)
{
    g_autofree char *expected = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                                           data, len);
    char actual[65];
    for (unsigned i = 0; i < 8; i++) {
        snprintf(actual + i * 8, 9, "%08x", qtest_readl(q, CC + 0x640 + i * 4));
    }
    g_assert_cmpstr(actual, ==, expected);
}

static void sha256(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    uint8_t data[1000];
    uint32_t chain[8];

    hash_init(q);
    qtest_memwrite(q, SRC, "abc", 3);
    hash_input(q, SRC, 3, true);
    hash_check(q, (const uint8_t *)"abc", 3);
    hash_init(q);
    qtest_writel(q, CC + 0x7c8, 4);
    hash_check(q, (const uint8_t *)"", 0);

    for (unsigned i = 0; i < sizeof(data); i++) {
        data[i] = i ^ (i >> 8);
    }
    qtest_memwrite(q, SRC, data, sizeof(data));
    hash_init(q);
    hash_input(q, SRC, 64, false);
    for (unsigned i = 0; i < 8; i++) {
        chain[i] = qtest_readl(q, CC + 0x640 + i * 4);
    }
    /* Restore chaining state as in a TF-M context switch. */
    hash_init(q);
    for (unsigned i = 0; i < 8; i++) {
        qtest_writel(q, CC + 0x640 + i * 4, chain[i]);
    }
    qtest_writel(q, CC + 0x7cc, 64);
    hash_input(q, SRC + 64, 700, false);
    hash_input(q, SRC + 764, sizeof(data) - 764, true);
    hash_check(q, data, sizeof(data));
    g_assert_cmpuint(qtest_readl(q, CC + 0x7cc), ==, sizeof(data));
    qtest_quit(q);
}

static const uint8_t key[16] = {
    0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
    0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c,
};
static const uint8_t plain[16] = {
    0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
    0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
};
static const uint8_t ecb[16] = {
    0x3a, 0xd7, 0x7b, 0xb4, 0x0d, 0x7a, 0x36, 0x60,
    0xa8, 0x9e, 0xca, 0xf3, 0x24, 0x66, 0xef, 0x97,
};

static void cipher_input(QTestState *q, const uint8_t *input,
                         const uint8_t *expected)
{
    uint8_t output[16];
    qtest_memwrite(q, SRC, input, 16);
    qtest_memset(q, DST, 0, 16);
    qtest_writel(q, CC + 0xd28, DST);
    qtest_writel(q, CC + 0xd2c, 16);
    qtest_writel(q, CC + 0xc28, SRC);
    qtest_writel(q, CC + 0xc2c, 16);
    g_assert_cmphex(qtest_readl(q, CC + 0xa00) & 0x8c0, ==, 0x8c0);
    qtest_memread(q, DST, output, sizeof(output));
    g_assert_cmpmem(output, sizeof(output), expected, 16);
    qtest_writel(q, CC + 0xa08, UINT32_MAX);
}

static void aes(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    static const uint8_t cbc[16] = {
        0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46,
        0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d,
    };
    static const uint8_t ctr[16] = {
        0x87, 0x4d, 0x61, 0x91, 0xb6, 0x20, 0xe3, 0x26,
        0x1b, 0xef, 0x68, 0x64, 0x99, 0x0d, 0xb6, 0xce,
    };
    uint8_t iv[16];
    put_bytes(q, CC + 0x400, key, sizeof(key));
    qtest_writel(q, CC + 0x900, 1);
    qtest_writel(q, CC + 0x4c0, 0);
    cipher_input(q, plain, ecb);
    qtest_writel(q, CC + 0x4c0, 1);
    cipher_input(q, ecb, plain);
    for (unsigned i = 0; i < sizeof(iv); i++) {
        iv[i] = i;
    }
    put_bytes(q, CC + 0x440, iv, sizeof(iv));
    qtest_writel(q, CC + 0x4c0, 1 << 2);
    cipher_input(q, plain, cbc);
    put_bytes(q, CC + 0x440, iv, sizeof(iv));
    qtest_writel(q, CC + 0x4c0, (1 << 2) | 1);
    cipher_input(q, cbc, plain);
    for (unsigned i = 0; i < sizeof(iv); i++) {
        iv[i] = 0xf0 + i;
    }
    put_bytes(q, CC + 0x460, iv, sizeof(iv));
    qtest_writel(q, CC + 0x4c0, 2 << 2);
    cipher_input(q, plain, ctr);
    /* Non-tunneled CCM uses this CBC-MAC state and the tested CTR primitive. */
    memset(iv, 0, sizeof(iv));
    put_bytes(q, CC + 0x440, iv, sizeof(iv));
    qtest_writel(q, CC + 0x4c0, 3 << 2);
    qtest_memwrite(q, SRC, plain, sizeof(plain));
    qtest_writel(q, CC + 0xc28, SRC);
    qtest_writel(q, CC + 0xc2c, sizeof(plain));
    qtest_memread(q, CC + 0x440, iv, sizeof(iv));
    g_assert_cmpmem(iv, sizeof(iv), ecb, sizeof(ecb));
    qtest_quit(q);
}

static void cbc_mac_tail(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    /* AES-CBC with key 00..0f, zero IV, zero-padded input 00..(len-1). */
    static const uint8_t expected[2][16] = {
        { 0xfa, 0xbd, 0x53, 0xc9, 0xa7, 0xc1, 0x6b, 0x66,
          0x2c, 0x18, 0xb0, 0xb1, 0xf5, 0x42, 0x1e, 0xf3 },
        { 0xeb, 0x71, 0xfa, 0x7f, 0xb8, 0xc3, 0x1d, 0x28,
          0x75, 0x76, 0x14, 0x4a, 0x46, 0x1a, 0x78, 0x94 },
    };
    uint8_t data[32], iv[16], zero[16] = { 0 };

    for (unsigned i = 0; i < sizeof(data); i++) {
        data[i] = i;
    }
    put_bytes(q, CC + 0x400, data, 16);
    qtest_memwrite(q, SRC, data, sizeof(data));
    qtest_writel(q, CC + 0x900, 1);
    qtest_writel(q, CC + 0x4c0, 3 << 2);
    qtest_writel(q, CC + 0xd28, DST);
    qtest_writel(q, DST, 0xa5a5a5a5);

    for (unsigned i = 0; i < 3; i++) {
        put_bytes(q, CC + 0x440, zero, sizeof(zero));
        qtest_writel(q, CC + 0x4bc, 7);
        qtest_writel(q, CC + 0xc28, SRC);
        qtest_writel(q, CC + 0xa08, UINT32_MAX);
        qtest_writel(q, CC + 0xc2c, i == 0 ? 7 : i == 1 ? 23 : 16);
        if (i == 2) {
            /* A full block and the final tail in separate DMA requests. */
            qtest_writel(q, CC + 0xa08, UINT32_MAX);
            qtest_writel(q, CC + 0xc28, SRC + 16);
            qtest_writel(q, CC + 0xc2c, 7);
        }
        g_assert_cmphex(qtest_readl(q, CC + 0xa00), ==, 0x840);
        qtest_memread(q, CC + 0x440, iv, sizeof(iv));
        g_assert_cmpmem(iv, sizeof(iv), expected[i != 0], sizeof(iv));
        g_assert_cmphex(qtest_readl(q, DST), ==, 0xa5a5a5a5);
    }

    /* An unmarked or mismatched partial block remains an invalid request. */
    for (unsigned remain = 0; remain < 2; remain++) {
        put_bytes(q, CC + 0x440, zero, sizeof(zero));
        qtest_writel(q, CC + 0x4bc, remain);
        qtest_writel(q, CC + 0xa08, UINT32_MAX);
        qtest_writel(q, CC + 0xc2c, 7);
        g_assert_cmphex(qtest_readl(q, CC + 0xa00), ==, 0x100);
        qtest_memread(q, CC + 0x440, iv, sizeof(iv));
        g_assert_cmpmem(iv, sizeof(iv), zero, sizeof(zero));
    }
    qtest_quit(q);
}

static void cmac(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    static const uint32_t empty[4] = {
        0x29691dbb, 0x283759e9, 0x127da37f, 0x4667759b,
    };
    static const uint32_t full[4] = {
        0xb4160a07, 0x44414d6b, 0x9ddd9bf7, 0x7c284ad0,
    };
    put_bytes(q, CC + 0x400, key, sizeof(key));
    qtest_writel(q, CC + 0x900, 1);
    qtest_writel(q, CC + 0x4c0, 7 << 2);
    for (unsigned len = 0; len <= 16; len += 16) {
        qtest_writel(q, CC + 0x47c, 1);
        if (len) {
            qtest_memwrite(q, SRC, plain, len);
            qtest_writel(q, CC + 0xc28, SRC);
            qtest_writel(q, CC + 0xc2c, len);
        }
        qtest_writel(q, CC + 0x4bc, 0);
        for (unsigned i = 0; i < 4; i++) {
            g_assert_cmphex(qtest_readl(q, CC + 0x440 + 4 * i), ==,
                            len ? full[i] : empty[i]);
        }
    }
    qtest_quit(q);
}

static void rng_tram(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    uint32_t a[6], b[6];
    qtest_writel(q, CC + 0x12c, 1);
    g_assert_cmphex(qtest_readl(q, CC + 0x104), ==, 1);
    for (unsigned i = 0; i < 6; i++) {
        a[i] = qtest_readl(q, CC + 0x114 + i * 4);
    }
    qtest_writel(q, CC + 0x108, 1);
    g_assert_cmphex(qtest_readl(q, CC + 0x104), ==, 0);
    qtest_writel(q, CC + 0x12c, 0);
    qtest_writel(q, CC + 0x12c, 1);
    for (unsigned i = 0; i < 6; i++) {
        b[i] = qtest_readl(q, CC + 0x114 + i * 4);
    }
    g_assert_true(memcmp(a, b, sizeof(a)) != 0);
    /* ROM requests consecutive samples without toggling source enable. */
    for (unsigned sample = 0; sample < 4; sample++) {
        g_assert_cmphex(qtest_readl(q, CC + 0x104), ==, 1);
        qtest_writel(q, CC + 0x1bc, 1);
        qtest_writel(q, CC + 0x108, UINT32_MAX);
        memcpy(a, b, sizeof(a));
        for (unsigned i = 0; i < 6; i++) {
            b[i] = qtest_readl(q, CC + 0x114 + i * 4);
        }
        g_assert_true(memcmp(a, b, sizeof(a)) != 0);
    }
    qtest_writel(q, CC + 0x140, 1);
    g_assert_cmphex(qtest_readl(q, CC + 0x104), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x12c), ==, 0);
    qtest_writel(q, TRAM + 8, 0x12345678);
    g_assert_cmphex(qtest_readl(q, TRAM + 8), ==, 0);
    qtest_writel(q, TRAM + 4, 1);
    g_assert_cmphex(qtest_readl(q, TRAM + 4), ==, 1);
    qtest_writel(q, TRAM + 4, 2);
    g_assert_cmphex(qtest_readl(q, TRAM + 4), ==, 0);
    qtest_quit(q);
}

static void kmu(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    unsigned slot = 7;
    uint64_t cfg = KMU + 0x30 + slot * 4;
    uint32_t conf = 0x00c60100;
    qtest_writel(q, KMU + 0xb0 + slot * 4, CC + 0x400);
    put_bytes(q, KMU + 0x130 + slot * 32, key, sizeof(key));
    qtest_writel(q, cfg, conf);
    qtest_writel(q, KMU + 0x130 + slot * 32, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, KMU + 0x130 + slot * 32), ==, 0);
    qtest_writel(q, cfg, conf | (1U << 24));
    g_assert_cmphex(qtest_readl(q, cfg) & (1U << 25), ==, 1U << 25);
    qtest_writel(q, cfg, qtest_readl(q, cfg) | (1U << 28));
    g_assert_cmphex(qtest_readl(q, KMU + 4), ==, 1);
    /* Exported secrets remain unavailable through either AES key bank. */
    put_bytes(q, CC + 0x420, key, sizeof(key));
    for (unsigned i = 0; i < 16; i++) {
        g_assert_cmphex(qtest_readl(q, CC + 0x400 + 4 * i), ==, 0);
    }
    qtest_writel(q, CC + 0x900, 1);
    qtest_writel(q, CC + 0x4c0, 0);
    cipher_input(q, plain, ecb);
    qtest_writel(q, KMU + 0xc, 1);
    g_assert_cmphex(qtest_readl(q, KMU + 4), ==, 0);
    qtest_writel(q, cfg, qtest_readl(q, cfg) | (1U << 26));
    g_assert_cmphex(qtest_readl(q, cfg), ==, 0);
    qtest_writel(q, KMU + 0x130 + slot * 32, 0x12345678);
    g_assert_cmphex(qtest_readl(q, KMU + 0x130 + slot * 32), ==, 0x12345678);
    /* Hardware keys, unlike software slots, remain invalid until reset. */
    cfg = KMU + 0x34;
    qtest_writel(q, cfg, qtest_readl(q, cfg) | (1U << 26));
    g_assert_cmphex(qtest_readl(q, cfg) & (1U << 27), ==, 1U << 27);
    qtest_quit(q);
}

static void dma_error(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    qtest_irq_intercept_out_named(q, "/machine/crypto", "sysbus-irq");
    qtest_writel(q, CC + 0xa04, 0);
    hash_init(q);
    hash_input(q, SRC, 0, false);
    qtest_writel(q, CC + 0xc28, 0xdead0000);
    qtest_writel(q, CC + 0xc2c, 64);
    g_assert_cmphex(qtest_readl(q, CC + 0xa00), ==, 0x100);
    g_assert_true(qtest_get_irq(q, 0));
    qtest_writel(q, CC + 0xa08, 0x100);
    g_assert_false(qtest_get_irq(q, 0));
    qtest_quit(q);
}

static void nonsecure_dma(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    static const uint64_t sources[] = {
        CC + 0xfe0, KMU, TRAM + 4, IC, 0xb0000000,
    };
    uint64_t ch = 0x50003000;

    qtest_writel(q, 0x5000210c, 1);
    qtest_writel(q, TRAM + 4, 1);
    g_assert_cmphex(qtest_readl(q, 0xb0000000), ==, UINT32_MAX);
    for (unsigned i = 0; i < ARRAY_SIZE(sources); i++) {
        for (unsigned ns = 0; ns < 2; ns++) {
            qtest_writel(q, DST, 0xaabbccdd);
            qtest_writel(q, ch, 2);
            qtest_writel(q, ch + 8, 3);
            qtest_writel(q, ch + 12, 0x00200202);
            qtest_writel(q, ch + 16, sources[i]);
            qtest_writel(q, ch + 24, DST);
            qtest_writel(q, ch + 32, 0x00010001);
            qtest_writel(q, ch + 40, ns ? 0x400 : 0);
            qtest_writel(q, ch + 44, 0);
            qtest_writel(q, ch + 48, 0x00010001);
            qtest_writel(q, ch, 1);
            qtest_clock_step(q, 10);
            if (ns) {
                g_assert_cmphex(qtest_readl(q, ch + 0x90), ==, 0x10001);
                g_assert_cmphex(qtest_readl(q, DST), ==, 0xaabbccdd);
            } else {
                g_assert_cmphex(qtest_readl(q, ch + 0x90), ==, 0);
                g_assert_cmphex(qtest_readl(q, DST), ==,
                                qtest_readl(q, sources[i]));
            }
        }
    }
    qtest_quit(q);
}

static void integrity(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    uint8_t data[520];
    uint32_t zeros = 0;

    qtest_irq_intercept_out_named(q, "/machine/crypto", "sysbus-irq");
    for (unsigned i = 0; i < sizeof(data); i++) {
        data[i] = i ^ (i >> 8);
        for (unsigned bit = 0; bit < 8; bit++) {
            zeros += !(data[i] & (1 << bit));
        }
    }
    qtest_memwrite(q, SRC, data, sizeof(data));
    g_assert_cmphex(qtest_readl(q, IC), ==, 0x109);
    qtest_writel(q, IC + 0xc, 0xff);
    qtest_writel(q, IC + 0x18, SRC);
    qtest_writel(q, IC + 0x1c, sizeof(data) / 8);
    qtest_writel(q, IC + 0x24, DST);
    qtest_writel(q, IC + 4, 0x2f1);
    g_assert_cmphex(qtest_readl(q, IC + 8), ==, 1);
    g_assert_cmpuint(qtest_readl(q, DST), ==, zeros);
    g_assert_cmpuint(qtest_readl(q, IC + 0x28), ==, zeros);
    g_assert_true(qtest_get_irq(q, 1));
    qtest_writel(q, IC + 0x14, 0xff);
    g_assert_false(qtest_get_irq(q, 1));

    qtest_writel(q, IC + 0x20, DST);
    qtest_writel(q, IC + 4, 0x2e1);
    g_assert_cmphex(qtest_readl(q, IC + 8), ==, 1);
    qtest_writel(q, IC + 0x14, 0xff);
    qtest_writel(q, DST, zeros + 1);
    qtest_writel(q, IC + 0x10, 2);
    qtest_writel(q, IC + 4, 0x2e1);
    g_assert_cmphex(qtest_readl(q, IC + 8), ==, 3);
    g_assert_true(qtest_get_irq(q, 2));
    qtest_writel(q, IC + 0x14, 0xff);
    g_assert_false(qtest_get_irq(q, 2));

    qtest_writel(q, IC + 0x18, 0xdead0000);
    qtest_writel(q, IC + 4, 0x2f1);
    g_assert_cmphex(qtest_readl(q, IC + 8), ==, 4);
    g_assert_cmpuint(qtest_readl(q, DST), ==, zeros + 1);
    qtest_writel(q, IC + 0x14, 0xff);
    /* Unsupported algorithms fail instead of reporting successful checks. */
    qtest_writel(q, IC + 4, 0x2f3);
    g_assert_cmphex(qtest_readl(q, IC + 8), ==, 4);
    qtest_quit(q);
}

/* Commit the SAM shadow configuration using its zero-count integrity check. */
static void sam_configure(QTestState *q, unsigned response, bool input,
                          bool output)
{
    uint32_t config[(0x70 - 0x14) / 4] = { 0 };
    unsigned zeros = 0;

    /* TF-M event 35: integrity checker alarm, bank 1 bit 3. */
    config[1] = output ? 1U << 3 : 0;
    config[3] = input ? 1U << 3 : 0;
    config[8] = (8 | response) << 12;
    for (unsigned i = 0; i < ARRAY_SIZE(config); i++) {
        qtest_writel(q, SAM + 0x14 + 4 * i, config[i]);
        zeros += 32 - ctpop32(config[i]);
    }
    qtest_writel(q, SAM + 0x70, zeros);
}

static void integrity_mismatch(QTestState *q)
{
    qtest_writel(q, IC + 0x14, 0xff);
    qtest_writel(q, IC + 4, 0x2e1);
    g_assert_cmphex(qtest_readl(q, IC + 8), ==, 3);
}

static void integrity_sam(gconstpointer opaque)
{
    unsigned response = GPOINTER_TO_UINT(opaque);
    unsigned irq = response == 4 ? 1 : response == 3 ? 2 : 3;
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");

    /* Observe the final SAM response without bypassing the IC -> SAM wire. */
    qtest_irq_intercept_out_named(q, "/machine/bootctrl", "sysbus-irq");
    qtest_writeq(q, SRC, UINT64_MAX); /* Zero count is zero. */
    qtest_writel(q, DST, 1); /* Deliberately incorrect expected count. */
    qtest_writel(q, IC + 0x18, SRC);
    qtest_writel(q, IC + 0x1c, 1);
    qtest_writel(q, IC + 0x20, DST);
    qtest_writel(q, IC + 0x10, 2);

    sam_configure(q, response, false, true);
    integrity_mismatch(q);
    g_assert_cmphex(qtest_readl(q, SAM + 8), ==, 0);
    g_assert_false(qtest_get_irq(q, irq));

    sam_configure(q, response, true, false);
    integrity_mismatch(q);
    g_assert_cmphex(qtest_readl(q, SAM + 8), ==, 1 << 3);
    g_assert_false(qtest_get_irq(q, irq));
    qtest_writel(q, IC + 0x14, 0xff);
    qtest_writel(q, SAM + 0x10, 1 << 3);

    sam_configure(q, response, true, true);
    qtest_writel(q, IC + 0x10, 0);
    integrity_mismatch(q);
    g_assert_cmphex(qtest_readl(q, SAM + 8), ==, 0);
    g_assert_false(qtest_get_irq(q, irq));
    qtest_writel(q, IC + 0x10, 2); /* Unmask an existing mismatch. */
    g_assert_cmphex(qtest_readl(q, SAM + 8), ==, 1 << 3);
    g_assert_true(qtest_get_irq(q, irq));
    for (unsigned i = 1; i <= 3; i++) {
        g_assert_cmpint(qtest_get_irq(q, i), ==, i == irq);
    }
    qtest_writel(q, IC + 0x14, 0xff); /* Leaf clear preserves SAM latch. */
    g_assert_true(qtest_get_irq(q, irq));
    qtest_writel(q, SAM + 0x10, 1 << 3);
    g_assert_false(qtest_get_irq(q, irq));
    integrity_mismatch(q);
    g_assert_true(qtest_get_irq(q, irq));
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, SAM + 8), ==, 0);
    g_assert_false(qtest_get_irq(q, irq));
    qtest_quit(q);
}

static void readonly_status(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    static const unsigned offsets[] = {
        0x104, 0x110, 0x114, 0x118, 0x11c, 0x120, 0x124, 0x128,
        0x1b8, 0x1c0, 0x1dc, 0x470, 0x4c8, 0x4f8, 0x4fc,
        0x824, 0x910, 0x91c, 0xa00, 0xa28, 0xa7c, 0xa84, 0xa88,
        0xc20, 0xc50, 0xd20, 0xd50, 0xfe0, 0xff0, 0x1f0c, 0x1f14,
    };

    qtest_irq_intercept_out_named(q, "/machine/crypto", "sysbus-irq");
    for (unsigned i = 0; i < ARRAY_SIZE(offsets); i++) {
        uint32_t before = qtest_readl(q, CC + offsets[i]);
        qtest_writel(q, CC + offsets[i], ~before);
        g_assert_cmphex(qtest_readl(q, CC + offsets[i]), ==, before);
    }
    g_assert_false(qtest_get_irq(q, 0));
    for (unsigned i = 0; i < 5; i++) {
        qtest_writel(q, CC + 0x1f18 + 4 * i, 0xdeadbeef);
        g_assert_cmphex(qtest_readl(q, CC + 0x1f18 + 4 * i), ==, 0);
    }
    qtest_quit(q);
}

static void dma_attributes(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    static const struct {
        uint32_t source, hprot, hnonsec;
        bool allowed;
    } transfers[] = {
        { 0x10001000, 2, 0, true },  /* Secure TCM. */
        { 0x10001000, 2, 1, false }, /* Non-secure TCM denied. */
        { 0x50083fe0, 2, 0, true },  /* Privileged MPC frame. */
        { 0x50083fe0, 0, 0, false }, /* Unprivileged MPC denied. */
    };

    qtest_writel(q, 0x10001000, 0x13579bdf);
    qtest_writel(q, CC + 0x900, 0);
    for (unsigned i = 0; i < ARRAY_SIZE(transfers); i++) {
        uint32_t status = transfers[i].allowed ? 0x8c0 : 0x100;
        uint32_t output = transfers[i].allowed ?
                          qtest_readl(q, transfers[i].source) : 0xaabbccdd;

        qtest_writel(q, DST, 0xaabbccdd);
        qtest_writel(q, CC + 0xa08, UINT32_MAX);
        qtest_writel(q, CC + 0xb04, transfers[i].hprot);
        qtest_writel(q, CC + 0xb0c, transfers[i].hnonsec);
        qtest_writel(q, CC + 0xd28, DST);
        qtest_writel(q, CC + 0xd2c, 4);
        qtest_writel(q, CC + 0xc28, transfers[i].source);
        qtest_writel(q, CC + 0xc2c, 4);
        g_assert_cmphex(qtest_readl(q, CC + 0xa00), ==, status);
        g_assert_cmphex(qtest_readl(q, DST), ==, output);
    }
    qtest_quit(q);
}

/* RFC 8439 sections 2.3.2 and 2.4.2, independent block/cipher vectors. */
static void chacha_init(QTestState *q, uint32_t nonce0)
{
    qtest_writel(q, CC + 0x900, 16);
    qtest_writel(q, CC + 0x858, 1);
    for (unsigned i = 0; i < 8; i++) {
        qtest_writel(q, CC + 0x388 + 4 * i, 0x03020100 + i * 0x04040404);
        g_assert_cmphex(qtest_readl(q, CC + 0x388 + 4 * i), ==, 0);
    }
    qtest_writel(q, CC + 0x3b8, 1);
    qtest_writel(q, CC + 0x3bc, nonce0);
    qtest_writel(q, CC + 0x3a8, 0x4a000000);
    qtest_writel(q, CC + 0x3ac, 0);
    qtest_writel(q, CC + 0x380, 0x402);
}

static void chacha_dma(QTestState *q, uint32_t src, uint32_t dst, unsigned size)
{
    qtest_writel(q, CC + 0xa08, UINT32_MAX);
    qtest_writel(q, CC + 0xd28, dst);
    qtest_writel(q, CC + 0xd2c, size);
    qtest_writel(q, CC + 0xc28, src);
    qtest_writel(q, CC + 0xc2c, size);
    g_assert_cmphex(qtest_readl(q, CC + 0xa00), ==, 0x8c0);
}

static void chacha(void)
{
    static const uint32_t block[] = {
        0xe4e7f110, 0x15593bd1, 0x1fdd0f50, 0xc47120a3,
        0xc7f4d1c7, 0x0368c033, 0x9aaa2204, 0x4e6cd4c3,
        0x466482d2, 0x09aa9f07, 0x05d7c214, 0xa2028bd9,
        0xd19c12b5, 0xb94e16de, 0xe883d0cb, 0x4e3c50a2,
    };
    static const uint8_t input[] =
        "Ladies and Gentlemen of the class of '99: If I could offer you only "
        "one tip for the future, sunscreen would be it.";
    static const uint8_t cipher[] = {
        0x6e, 0x2e, 0x35, 0x9a, 0x25, 0x68, 0xf9, 0x80,
        0x41, 0xba, 0x07, 0x28, 0xdd, 0x0d, 0x69, 0x81,
        0xe9, 0x7e, 0x7a, 0xec, 0x1d, 0x43, 0x60, 0xc2,
        0x0a, 0x27, 0xaf, 0xcc, 0xfd, 0x9f, 0xae, 0x0b,
        0xf9, 0x1b, 0x65, 0xc5, 0x52, 0x47, 0x33, 0xab,
        0x8f, 0x59, 0x3d, 0xab, 0xcd, 0x62, 0xb3, 0x57,
        0x16, 0x39, 0xd6, 0x24, 0xe6, 0x51, 0x52, 0xab,
        0x8f, 0x53, 0x0c, 0x35, 0x9f, 0x08, 0x61, 0xd8,
        0x07, 0xca, 0x0d, 0xbf, 0x50, 0x0d, 0x6a, 0x61,
        0x56, 0xa3, 0x8e, 0x08, 0x8a, 0x22, 0xb6, 0x5e,
        0x52, 0xbc, 0x51, 0x4d, 0x16, 0xcc, 0xf8, 0x06,
        0x81, 0x8c, 0xe9, 0x1a, 0xb7, 0x79, 0x37, 0x36,
        0x5a, 0xf9, 0x0b, 0xbf, 0x74, 0xa3, 0x5b, 0xe6,
        0xb4, 0x0b, 0x8e, 0xed, 0xf2, 0x78, 0x5e, 0x42,
        0x87, 0x4d,
    };
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    uint8_t actual[sizeof(cipher)];

    g_assert_cmphex(qtest_readl(q, CC + 0xa88), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x384), ==, 1);
    g_assert_cmphex(qtest_readl(q, CC + 0x3b4), ==, 1);
    chacha_init(q, 0x09000000);
    qtest_memset(q, SRC, 0, 64);
    chacha_dma(q, SRC, DST, 64);
    for (unsigned i = 0; i < G_N_ELEMENTS(block); i++) {
        g_assert_cmphex(qtest_readl(q, DST + 4 * i), ==, block[i]);
    }
    g_assert_cmphex(qtest_readl(q, CC + 0x3b8), ==, 2);

    chacha_init(q, 0);
    qtest_memwrite(q, SRC, input, sizeof(input) - 1);
    chacha_dma(q, SRC, DST, 17);
    chacha_dma(q, SRC + 17, DST + 17, 47);
    chacha_dma(q, SRC + 64, DST + 64, sizeof(cipher) - 64);
    qtest_memread(q, DST, actual, sizeof(actual));
    g_assert_cmpmem(actual, sizeof(actual), cipher, sizeof(cipher));
    /* Decrypt in place after restoring key, nonce and counter context. */
    chacha_init(q, 0);
    chacha_dma(q, DST, DST, sizeof(cipher));
    qtest_memread(q, DST, actual, sizeof(actual));
    g_assert_cmpmem(actual, sizeof(actual), input, sizeof(input) - 1);
    qtest_quit(q);
}

static void chacha_control(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    const uint32_t unsupported[] = { 1, 8, 0x10, 0x20 };

    chacha_init(q, 0x12345678);
    qtest_writel(q, CC + 0x3b8, UINT32_MAX);
    chacha_dma(q, SRC, DST, 64);
    g_assert_cmphex(qtest_readl(q, CC + 0x3b8), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x3bc), ==, 0x12345678);
    qtest_writel(q, CC + 0x380, 2); /* 64-bit nonce, 64-bit counter. */
    qtest_writel(q, CC + 0x3b8, UINT32_MAX);
    chacha_dma(q, SRC, DST, 64);
    g_assert_cmphex(qtest_readl(q, CC + 0x3b8), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x3bc), ==, 0x12345679);
    /* Counter-zero output provides the software Poly1305 key. */
    qtest_writel(q, CC + 0x380, 0x606);
    chacha_dma(q, SRC, DST, 64);
    for (unsigned i = 0; i < 8; i++) {
        g_assert_cmphex(qtest_readl(q, CC + 0x3c4 + 4 * i), ==,
                        qtest_readl(q, DST + 4 * i));
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(unsupported); i++) {
        qtest_writel(q, CC + 0x380, 0x402 | unsupported[i]);
        qtest_writel(q, CC + 0xa08, UINT32_MAX);
        qtest_writel(q, DST, 0xdeadbeef);
        qtest_writel(q, CC + 0xc2c, 64);
        g_assert_cmphex(qtest_readl(q, CC + 0xa00), ==, 0x100);
        g_assert_cmphex(qtest_readl(q, DST), ==, 0xdeadbeef);
    }
    chacha_init(q, 0);
    qtest_writel(q, CC + 0xd2c, 63);
    qtest_writel(q, CC + 0xa08, UINT32_MAX);
    qtest_writel(q, CC + 0xc2c, 64);
    g_assert_cmphex(qtest_readl(q, CC + 0xa00), ==, 0x100);
    g_assert_cmphex(qtest_readl(q, CC + 0x3b8), ==, 1);
    qtest_writel(q, CC + 0x3c0, 1);
    g_assert_cmphex(qtest_readl(q, CC + 0x380), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x3b8), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x3bc), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x3c4), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x3b4), ==, 1);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, CC + 0xa88), ==, 0);
    qtest_quit(q);
}

static size_t unhex(const char *hex, uint8_t *buf)
{
    size_t len = strlen(hex) / 2;

    for (size_t i = 0; i < len; i++) {
        buf[i] = g_ascii_xdigit_value(hex[2 * i]) * 16 +
                 g_ascii_xdigit_value(hex[2 * i + 1]);
    }
    return len;
}

static void gcm_dma(QTestState *q, unsigned engine, uint32_t src,
                     uint32_t dst, unsigned len)
{
    qtest_writel(q, CC + 0x900, engine);
    qtest_writel(q, CC + 0xa08, UINT32_MAX);
    qtest_writel(q, CC + 0xd28, dst);
    qtest_writel(q, CC + 0xd2c, len);
    qtest_writel(q, CC + 0xc28, src);
    qtest_writel(q, CC + 0xc2c, len);
    g_assert_cmphex(qtest_readl(q, CC + 0xa00), ==,
                    engine == 7 ? 0x840 : 0x8c0);
}

static void gcm_init(QTestState *q, const uint8_t *key, const uint8_t *nonce)
{
    uint8_t h[16], ctr[16] = { 0 };

    put_bytes(q, CC + 0x400, key, 16);
    qtest_writel(q, CC + 0x4c0, 0xa);
    qtest_writel(q, CC + 0x4bc, 0);
    put_bytes(q, CC + 0x460, ctr, 16);
    qtest_memset(q, SRC, 0, 16);
    gcm_dma(q, 1, SRC, DST, 16); /* H = AES(K, zero). */
    qtest_memread(q, DST, h, 16);
    put_bytes(q, CC + 0x960, h, 16);
    put_bytes(q, CC + 0x970, ctr, 16);
    qtest_writel(q, CC + 0x984, 1);
    qtest_writel(q, CC + 0x6a4, 2);
    memcpy(ctr, nonce, 12);
    ctr[15] = 2;
    put_bytes(q, CC + 0x460, ctr, 16);
}

static void gcm_finish(QTestState *q, const uint8_t *nonce,
                        unsigned aadlen, unsigned len, uint8_t *tag)
{
    uint8_t lengths[16] = { 0 }, ctr[16] = { 0 }, field[16];
    uint64_t bits[2] = { (uint64_t)aadlen * 8, (uint64_t)len * 8 };

    for (unsigned i = 0; i < 16; i++) {
        lengths[i] = bits[i / 8] >> (56 - 8 * (i % 8));
    }
    qtest_memwrite(q, SRC, lengths, 16);
    gcm_dma(q, 7, SRC, DST, 16);
    qtest_memread(q, CC + 0x970, field, 16);
    qtest_memwrite(q, SRC, field, 16);
    memcpy(ctr, nonce, 12);
    ctr[15] = 1;
    put_bytes(q, CC + 0x460, ctr, 16);
    gcm_dma(q, 1, SRC, DST + 128, 16);
    qtest_memread(q, DST + 128, tag, 16);
}

static void gcm(void)
{
    /* Standard AES-GCM vectors, including the 60-byte/20-byte-AAD case. */
    static const struct {
        const char *key, *nonce, *aad, *plain, *cipher, *tag;
    } cases[] = {
        {
            "00000000000000000000000000000000", "000000000000000000000000",
            "", "", "", "58e2fccefa7e3061367f1d57a4e7455a",
        }, {
            "00000000000000000000000000000000", "000000000000000000000000",
            "", "00000000000000000000000000000000",
            "0388dace60b6a392f328c2b971b2fe78",
            "ab6e47d42cec13bdf53a67b21257bddf",
        }, {
            "feffe9928665731c6d6a8f9467308308", "cafebabefacedbaddecaf888",
            "feedfacedeadbeeffeedfacedeadbeefabaddad2",
            "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
            "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39",
            "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e"
            "21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091",
            "5bc94fbc3221a5db94fae95ae7121a47",
        },
    };
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");

    g_assert_cmphex(qtest_readl(q, CC + 0xa84), ==, 0);
    for (unsigned c = 0; c < G_N_ELEMENTS(cases); c++) {
        uint8_t key[16], nonce[12], aad[32] = { 0 };
        uint8_t plain[64], cipher[64], expected_tag[16];
        unsigned len = unhex(cases[c].plain, plain);
        unsigned aadlen = unhex(cases[c].aad, aad);

        unhex(cases[c].key, key);
        unhex(cases[c].nonce, nonce);
        unhex(cases[c].cipher, cipher);
        unhex(cases[c].tag, expected_tag);
        for (unsigned direction = 0; direction < (len ? 3 : 2); direction++) {
            uint8_t input[64], output[64], tag[16], field[16];
            unsigned full = len & ~15;

            gcm_init(q, key, nonce);
            qtest_memwrite(q, SRC, aad, sizeof(aad));
            for (unsigned off = 0; off < aadlen; off += 16) {
                gcm_dma(q, 7, SRC + off, DST, 16);
            }
            /* GHASH state is visible and supports firmware context restore. */
            qtest_memread(q, CC + 0x970, field, 16);
            qtest_memset(q, CC + 0x970, 0, 16);
            put_bytes(q, CC + 0x970, field, 16);
            memcpy(input, direction ? cipher : plain, len);
            if (direction == 2) {
                input[0] ^= 1;
            }
            qtest_memwrite(q, DST, input, len);
            if (full) {
                gcm_dma(q, direction ? 3 : 10, DST, DST, full);
            }
            if (len != full) {
                qtest_writel(q, CC + 0x4bc, len - full);
                gcm_dma(q, direction ? 3 : 10, DST + full, DST + full,
                        len - full);
            }
            qtest_memread(q, DST, output, len);
            qtest_writel(q, CC + 0x4bc, 0);
            gcm_finish(q, nonce, aadlen, len, tag);
            if (direction == 2) {
                /* The firmware must reject this independently computed tag. */
                g_assert_cmpint(memcmp(tag, expected_tag, 16), !=, 0);
            } else {
                g_assert_cmpmem(output, len, direction ? plain : cipher, len);
                g_assert_cmpmem(tag, sizeof(tag), expected_tag,
                                sizeof(expected_tag));
            }
        }
    }
    qtest_quit(q);
}

static void gcm_errors(void)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");
    const uint8_t zero[16] = { 0 };
    const struct {
        unsigned engine, select, control, len, remain, outlen;
    } invalid[] = {
        { 10, 0, 0xa, 16, 0, 16 }, /* Not routed to GHASH. */
        { 3, 2, 0, 16, 0, 16 },    /* GCM requires AES CTR. */
        { 10, 2, 0xa, 13, 0, 16 }, /* Tail without remaining-byte indication. */
        { 10, 2, 0xa, 16, 0, 15 }, /* Output too small. */
        { 7, 2, 0xa, 13, 0, 16 },  /* GHASH input must be block padded. */
        { 7, 1, 0xa, 16, 0, 16 },  /* Unsupported AES-MAC hash selector. */
        { 2, 2, 0xa, 16, 0, 16 },  /* Unsupported engine route. */
    };

    gcm_init(q, zero, zero);
    for (unsigned i = 0; i < G_N_ELEMENTS(invalid); i++) {
        qtest_writel(q, CC + 0xa08, UINT32_MAX);
        qtest_writel(q, CC + 0x900, invalid[i].engine);
        qtest_writel(q, CC + 0x6a4, invalid[i].select);
        qtest_writel(q, CC + 0x4c0, invalid[i].control);
        qtest_writel(q, CC + 0x4bc, invalid[i].remain);
        qtest_writel(q, CC + 0xd2c, invalid[i].outlen);
        qtest_writel(q, DST, 0xdeadbeef);
        qtest_writel(q, CC + 0xc2c, invalid[i].len);
        g_assert_cmphex(qtest_readl(q, CC + 0xa00), ==, 0x100);
        g_assert_cmphex(qtest_readl(q, DST), ==, 0xdeadbeef);
        g_assert_cmphex(qtest_readl(q, CC + 0x970), ==, 0);
    }
    gcm_init(q, zero, zero);
    qtest_writel(q, CC + 0x970, 0x12345678);
    qtest_writel(q, CC + 0x984, 1);
    g_assert_cmphex(qtest_readl(q, CC + 0x970), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(q, CC + 0x960), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x984), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0x6a4), ==, 0);
    qtest_writel(q, CC + 0x980, UINT32_MAX);
    g_assert_cmphex(qtest_readl(q, CC + 0x980), ==, 0);
    qtest_system_reset(q);
    g_assert_cmphex(qtest_readl(q, CC + 0x970), ==, 0);
    g_assert_cmphex(qtest_readl(q, CC + 0xa84), ==, 0);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-rse-crypto/gcm", gcm);
    qtest_add_func("zena-rse-crypto/gcm-errors", gcm_errors);
    qtest_add_func("zena-rse-crypto/chacha", chacha);
    qtest_add_func("zena-rse-crypto/chacha-control", chacha_control);
    qtest_add_func("zena-rse-crypto/sha256", sha256);
    qtest_add_func("zena-rse-crypto/aes", aes);
    qtest_add_func("zena-rse-crypto/cbc-mac-tail", cbc_mac_tail);
    qtest_add_func("zena-rse-crypto/cmac", cmac);
    qtest_add_func("zena-rse-crypto/rng-tram", rng_tram);
    qtest_add_func("zena-rse-crypto/kmu", kmu);
    qtest_add_func("zena-rse-crypto/dma-error", dma_error);
    qtest_add_func("zena-rse-crypto/nonsecure-dma", nonsecure_dma);
    qtest_add_func("zena-rse-crypto/integrity", integrity);
    qtest_add_data_func("zena-rse-crypto/integrity-sam-severe",
                        GUINT_TO_POINTER(4), integrity_sam);
    qtest_add_data_func("zena-rse-crypto/integrity-sam-critical",
                        GUINT_TO_POINTER(3), integrity_sam);
    qtest_add_data_func("zena-rse-crypto/integrity-sam-nmi",
                        GUINT_TO_POINTER(2), integrity_sam);
    qtest_add_func("zena-rse-crypto/readonly-status", readonly_status);
    qtest_add_func("zena-rse-crypto/dma-attributes", dma_attributes);
    return g_test_run();
}
