/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

#define CC 0x50154000
#define KMU 0x5009e000
#define TRAM 0x5015d000
#define IC 0x5015c000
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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-rse-crypto/sha256", sha256);
    qtest_add_func("zena-rse-crypto/aes", aes);
    qtest_add_func("zena-rse-crypto/cmac", cmac);
    qtest_add_func("zena-rse-crypto/rng-tram", rng_tram);
    qtest_add_func("zena-rse-crypto/kmu", kmu);
    qtest_add_func("zena-rse-crypto/dma-error", dma_error);
    qtest_add_func("zena-rse-crypto/nonsecure-dma", nonsecure_dma);
    qtest_add_func("zena-rse-crypto/integrity", integrity);
    qtest_add_func("zena-rse-crypto/readonly-status", readonly_status);
    qtest_add_func("zena-rse-crypto/dma-attributes", dma_attributes);
    return g_test_run();
}
