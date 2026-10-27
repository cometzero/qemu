/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

#define PKA 0x50154000
#define SRAM_WORDS (0x1800 / 4)

static void write_reg(QTestState *q, unsigned offset, uint32_t value)
{
    qtest_writel(q, PKA + offset, value);
}

static uint32_t read_reg(QTestState *q, unsigned offset)
{
    return qtest_readl(q, PKA + offset);
}

static QTestState *start(unsigned bits)
{
    QTestState *q = qtest_init("-M zena-css-rse -nodefaults");

    for (unsigned i = 0; i < 4; i++) {
        write_reg(q, i * 4, i * 64);
    }
    write_reg(q, 0x90, bits);
    return q;
}

static void put(QTestState *q, unsigned reg, const uint32_t *data, unsigned n)
{
    write_reg(q, 0xd4, reg * 64);
    for (unsigned i = 0; i < n; i++) {
        write_reg(q, 0xd8, data[i]);
    }
}

static void expect(QTestState *q, unsigned reg,
                   const uint32_t *data, unsigned n)
{
    write_reg(q, 0xe4, reg * 64);
    for (unsigned i = 0; i < n; i++) {
        g_assert_cmphex(read_reg(q, 0xdc), ==, data[i]);
    }
}

static void execute(QTestState *q, unsigned op)
{
    write_reg(q, 0x80, (op << 27) | (1 << 18) | (2 << 12) | (3 << 6));
    g_assert_cmphex(read_reg(q, 0xb0), ==, 1);
    g_assert_cmphex(read_reg(q, 0xb4), ==, 1);
}

static void arithmetic(void)
{
    QTestState *q = start(32);
    uint32_t seed = 0x350;

    for (unsigned i = 0; i < 24; i++) {
        uint32_t a, b, mod, result;

        seed = seed * 1664525U + 1013904223U;
        a = seed;
        seed = seed * 1664525U + 1013904223U;
        b = seed | 1;
        mod = (b >> 1) | 1;
        put(q, 0, &mod, 1);
        put(q, 1, &a, 1);
        put(q, 2, &b, 1);
        execute(q, 4);
        result = a + b;
        expect(q, 3, &result, 1);
        g_assert_cmphex(read_reg(q, 0x88) & (1 << 9), ==,
                        ((uint64_t)a + b > UINT32_MAX) << 9);
        execute(q, 5);
        result = a - b;
        expect(q, 3, &result, 1);
        g_assert_cmphex(read_reg(q, 0x88) & 0x300, ==, a < b ? 0x300 : 0);
        execute(q, 6);
        result = ((uint64_t)a + b) % mod;
        expect(q, 3, &result, 1);
        execute(q, 7);
        result = ((uint64_t)(a % mod) + mod - (b % mod)) % mod;
        expect(q, 3, &result, 1);
        for (unsigned op = 8; op <= 10; op++) {
            execute(q, op);
            result = op == 8 ? a & b : op == 9 ? a | b : a ^ b;
            expect(q, 3, &result, 1);
        }
        execute(q, 16);
        result = (uint64_t)a * b;
        expect(q, 3, &result, 1);
        execute(q, 23);
        result = ((uint64_t)a * b) >> 32;
        expect(q, 3, &result, 1);
        execute(q, 17);
        result = ((uint64_t)a * b) % mod;
        expect(q, 3, &result, 1);
        execute(q, 20);
        result = a / b;
        expect(q, 3, &result, 1);
        result = a % b;
        expect(q, 1, &result, 1);
    }
    qtest_quit(q);
}

static void long_operands(void)
{
    QTestState *q = start(2048);
    uint32_t full[64], one[64] = { 1 }, zero[64] = { 0 };

    memset(full, 0xff, sizeof(full));
    put(q, 1, full, 64);
    put(q, 2, one, 64);
    execute(q, 4);
    expect(q, 3, zero, 64);
    g_assert_cmphex(read_reg(q, 0x88), ==, 0x1201);
    put(q, 1, zero, 64);
    execute(q, 5);
    expect(q, 3, full, 64);
    g_assert_cmphex(read_reg(q, 0x88), ==, 0x301);
    /* A signed immediate of -1 must propagate across all limbs. */
    write_reg(q, 0x80, (4U << 27) | (1 << 18) | (1 << 17) |
                       (31 << 12) | (3 << 6));
    expect(q, 3, full, 64);
    /* Shift left by 32 with zero fill across limb boundaries. */
    put(q, 1, full, 64);
    write_reg(q, 0x80, (14U << 27) | (1 << 18) | (31 << 12) | (3 << 6));
    full[0] = 0;
    expect(q, 3, full, 64);
    qtest_quit(q);
}

static void p256(void)
{
    /* NIST P-256 field modulus and published generator x-coordinate. */
    static const uint32_t prime[8] = {
        0xffffffff, 0xffffffff, 0xffffffff, 0, 0, 0, 1, 0xffffffff,
    };
    static const uint32_t x[8] = {
        0xd898c296, 0xf4a13945, 0x2deb33a0, 0x77037d81,
        0x63a440f2, 0xf8bce6e5, 0xe12c4247, 0x6b17d1f2,
    };
    static const uint32_t square[8] = {
        0x426b3f8c, 0x002ae56c, 0x5d694dd1, 0x33b69949,
        0x0e3690d8, 0x81819a5e, 0x29bef2b2, 0x98f6b84d,
    };
    static const uint32_t inverse[8] = {
        0x77f35238, 0x664c49e5, 0x73744b65, 0x707d6562,
        0xb69b16ab, 0x24936933, 0x88706d5d, 0xe060cbb0,
    };
    static const uint32_t one[8] = { 1 };
    QTestState *q = start(256);

    put(q, 0, prime, 8);
    put(q, 1, x, 8);
    put(q, 2, x, 8);
    execute(q, 17);
    expect(q, 3, square, 8);
    execute(q, 21);
    expect(q, 3, inverse, 8);
    g_assert_cmphex(read_reg(q, 0x88) & (1 << 14), ==, 0);
    put(q, 2, inverse, 8);
    execute(q, 17);
    expect(q, 3, one, 8);
    qtest_quit(q);
}

static void errors_and_reset(void)
{
    QTestState *q = start(32);
    uint32_t a = 123, zero = 0, modulus = 12, divisor = 6;
    uint32_t opcode, result = 0x12345678;

    put(q, 1, &a, 1);
    put(q, 2, &zero, 1);
    execute(q, 20);
    g_assert_cmphex(read_reg(q, 0x88) & (1 << 14), ==, 1 << 14);
    expect(q, 1, &a, 1);
    put(q, 0, &modulus, 1);
    put(q, 2, &divisor, 1);
    execute(q, 21);
    g_assert_cmphex(read_reg(q, 0x88) & (1 << 14), ==, 1 << 14);
    put(q, 3, &result, 1);
    opcode = read_reg(q, 0x80);
    write_reg(q, 0x80, 31U << 27);
    g_assert_cmphex(read_reg(q, 0x80), ==, opcode);
    expect(q, 3, &result, 1);
    write_reg(q, 0x90, 4096);
    execute(q, 4);
    g_assert_cmphex(read_reg(q, 0x80), ==, opcode);
    expect(q, 3, &result, 1);
    write_reg(q, 0x90, 32);
    write_reg(q, 4, SRAM_WORDS);
    execute(q, 4);
    expect(q, 3, &result, 1);
    write_reg(q, 0xd4, SRAM_WORDS - 1);
    write_reg(q, 0xd8, result);
    write_reg(q, 0xd8, 0);
    write_reg(q, 0xe4, SRAM_WORDS - 1);
    g_assert_cmphex(read_reg(q, 0xdc), ==, result);
    g_assert_cmphex(read_reg(q, 0xdc), ==, 0);
    qtest_system_reset(q);
    g_assert_cmphex(read_reg(q, 0x88), ==, 1);
    g_assert_cmphex(read_reg(q, 0xb4), ==, 1);
    write_reg(q, 0xe4, SRAM_WORDS - 1);
    g_assert_cmphex(read_reg(q, 0xdc), ==, 0);
    qtest_quit(q);
}

static void modular_immediates(void)
{
    QTestState *q = start(64);
    uint32_t modulus[2] = { 17 }, a[2] = { 2 }, result[2] = { 14 };
    uint32_t command = (1 << 18) | (1 << 17) | (27 << 12) | (3 << 6);

    put(q, 0, modulus, 2);
    put(q, 1, a, 2);
    /* Signed immediate -5, including a result that wraps modulo 17. */
    write_reg(q, 0x80, (6U << 27) | command);
    expect(q, 3, result, 2);
    result[0] = 7;
    write_reg(q, 0x80, (7U << 27) | command);
    expect(q, 3, result, 2);
    qtest_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("zena-rse-pka/arithmetic", arithmetic);
    qtest_add_func("zena-rse-pka/long-operands", long_operands);
    qtest_add_func("zena-rse-pka/p256", p256);
    qtest_add_func("zena-rse-pka/errors-reset", errors_and_reset);
    qtest_add_func("zena-rse-pka/modular-immediates", modular_immediates);
    return g_test_run();
}
