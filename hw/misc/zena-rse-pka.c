/*
 * Functional CryptoCell PKA register engine for Zena RSE firmware.
 * Register/opcode contracts follow the TF-M CC3XX low-level driver.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/misc/zena-rse-pka.h"

#define R(s, off) ((s)->regs[(off) / 4])
#define WORDS ZENA_RSE_PKA_MAX_WORDS

static bool is_zero(const uint32_t *a, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        if (a[i]) {
            return false;
        }
    }
    return true;
}

static int compare(const uint32_t *a, const uint32_t *b, unsigned n)
{
    for (unsigned i = n; i-- > 0;) {
        if (a[i] != b[i]) {
            return a[i] > b[i] ? 1 : -1;
        }
    }
    return 0;
}

static bool add(uint32_t *r, const uint32_t *a, const uint32_t *b,
                unsigned n)
{
    uint64_t carry = 0;

    for (unsigned i = 0; i < n; i++) {
        uint64_t v = (uint64_t)a[i] + b[i] + carry;

        r[i] = v;
        carry = v >> 32;
    }
    return carry;
}

static bool subtract(uint32_t *r, const uint32_t *a, const uint32_t *b,
                     unsigned n)
{
    uint64_t borrow = 0;

    for (unsigned i = 0; i < n; i++) {
        uint64_t v = (uint64_t)b[i] + borrow;

        borrow = a[i] < v;
        r[i] = a[i] - v;
    }
    return borrow;
}

static void multiply(uint32_t *r, const uint32_t *a, const uint32_t *b,
                     unsigned n)
{
    memset(r, 0, 2 * n * sizeof(*r));
    for (unsigned i = 0; i < n; i++) {
        uint64_t carry = 0;

        for (unsigned j = 0; j < n; j++) {
            uint64_t v = (uint64_t)a[i] * b[j] + r[i + j] + carry;

            r[i + j] = v;
            carry = v >> 32;
        }
        r[i + n] = carry;
    }
}

static bool divide(uint32_t *quotient, uint32_t *remainder,
                   const uint32_t *a, unsigned an,
                   const uint32_t *b, unsigned n)
{
    uint32_t rem[WORDS + 1] = { 0 };

    if (is_zero(b, n)) {
        return false;
    }
    if (quotient) {
        memset(quotient, 0, an * sizeof(*quotient));
    }
    for (unsigned bit = an * 32; bit-- > 0;) {
        uint32_t carry = (a[bit / 32] >> (bit % 32)) & 1;

        for (unsigned i = 0; i <= n; i++) {
            uint32_t next = rem[i] >> 31;

            rem[i] = (rem[i] << 1) | carry;
            carry = next;
        }
        if (rem[n] || compare(rem, b, n) >= 0) {
            rem[n] -= subtract(rem, rem, b, n);
            if (quotient) {
                quotient[bit / 32] |= 1U << (bit % 32);
            }
        }
    }
    memcpy(remainder, rem, n * sizeof(*remainder));
    return true;
}

static bool mod_multiply(uint32_t *r, const uint32_t *a,
                         const uint32_t *b, const uint32_t *mod, unsigned n)
{
    uint32_t product[2 * WORDS];

    multiply(product, a, b, n);
    return divide(NULL, r, product, 2 * n, mod, n);
}

static bool mod_exp(uint32_t *r, const uint32_t *a,
                    const uint32_t *b, const uint32_t *mod, unsigned n)
{
    uint32_t value[WORDS], result[WORDS] = { 1 };

    if (!divide(NULL, value, a, n, mod, n) ||
        !divide(NULL, result, result, n, mod, n)) {
        return false;
    }
    for (unsigned bit = 0; bit < n * 32; bit++) {
        if ((b[bit / 32] >> (bit % 32)) & 1) {
            mod_multiply(result, result, value, mod, n);
        }
        mod_multiply(value, value, value, mod, n);
    }
    memcpy(r, result, n * sizeof(*r));
    return true;
}

static bool mod_inverse(uint32_t *out, const uint32_t *a,
                        const uint32_t *mod, unsigned n)
{
    uint32_t old_r[WORDS], r[WORDS], old_t[WORDS] = { 0 }, t[WORDS] = { 1 };
    uint32_t q[WORDS], next_r[WORDS], next_t[WORDS], product[WORDS];

    if (mod[0] <= 1 && is_zero(mod + 1, n - 1)) {
        return false;
    }
    memcpy(old_r, mod, n * sizeof(*mod));
    if (!divide(NULL, r, a, n, mod, n)) {
        return false;
    }
    /* Euclid needs fewer than twice the operand bit count iterations. */
    for (unsigned step = 0; step < 2 * n * 32 && !is_zero(r, n); step++) {
        divide(q, next_r, old_r, n, r, n);
        mod_multiply(product, q, t, mod, n);
        if (subtract(next_t, old_t, product, n)) {
            add(next_t, next_t, mod, n);
        }
        memcpy(old_r, r, n * sizeof(*r));
        memcpy(r, next_r, n * sizeof(*r));
        memcpy(old_t, t, n * sizeof(*t));
        memcpy(t, next_t, n * sizeof(*t));
    }
    if (!is_zero(r, n) || old_r[0] != 1 || !is_zero(old_r + 1, n - 1)) {
        return false;
    }
    memcpy(out, old_t, n * sizeof(*out));
    return true;
}

static bool load_operand(ZenaRSEPKAState *s, uint32_t *v, unsigned id,
                         bool immediate, bool sign, unsigned n)
{
    if (immediate) {
        int32_t value = sign && (id & 16) ? (int32_t)id - 32 : id;

        for (unsigned i = 0; i < n; i++) {
            v[i] = value < 0 ? UINT32_MAX : 0;
        }
        v[0] = value;
        return true;
    }
    if (s->regs[id] > ZENA_RSE_PKA_SRAM_WORDS - n) {
        return false;
    }
    memcpy(v, s->sram + s->regs[id], n * sizeof(*v));
    return true;
}

static void mod_immediate(uint32_t *a, unsigned id, bool immediate,
                          const uint32_t *mod, unsigned n)
{
    if (immediate && (id & 16) && !is_zero(mod, n)) {
        memset(a, 0, n * sizeof(*a));
        a[0] = 32 - id;
        divide(NULL, a, a, n, mod, n);
        if (!is_zero(a, n)) {
            subtract(a, mod, a, n);
        }
    }
}

static bool execute(ZenaRSEPKAState *s, uint32_t command)
{
    unsigned op = command >> 27;
    unsigned bits = R(s, 0x90 + ((command >> 24) & 7) * 4);
    unsigned n;
    unsigned ai = (command >> 18) & 31, bi = (command >> 12) & 31;
    unsigned dest = (command >> 6) & 31;
    bool aim = command & (1U << 23), bim = command & (1U << 17);
    bool discard = command & (1U << 11);
    bool shift = op >= 12 && op <= 15;
    bool sign_imm = op >= 4 && op <= 7;
    bool carry = false, sign = false, arithmetic_ok = true;
    uint32_t a[WORDS], b[WORDS] = { 0 }, mod[WORDS], result[WORDS] = { 0 };
    uint32_t wide[2 * WORDS] = { 0 };

    if (!op) {
        return true;
    }
    /* shortcut: cap operands at 2048 bits; extend for larger PKA clients. */
    if (bits > WORDS * 32) {
        return false;
    }
    n = MAX(1U, (bits + 31) / 32);
    if (!load_operand(s, a, ai, aim, sign_imm, n) ||
        (!shift && !load_operand(s, b, bi, bim, sign_imm, n)) ||
        (!discard && s->regs[dest] > ZENA_RSE_PKA_SRAM_WORDS - n)) {
        return false;
    }
    if ((op == 6 || op == 7 || op == 17 || op == 19 || op == 21 || op == 27) &&
        !load_operand(s, mod, 0, false, false, n)) {
        return false;
    }
    if (op == 6 || op == 7) {
        mod_immediate(a, ai, aim, mod, n);
        mod_immediate(b, bi, bim, mod, n);
    }
    switch (op) {
    case 4: /* ADD */
        carry = add(result, a, b, n);
        break;
    case 5: /* SUB */
        sign = carry = subtract(result, a, b, n);
        break;
    case 6: /* MODADD */
        wide[n] = add(wide, a, b, n);
        carry = wide[n] || compare(wide, mod, n) >= 0;
        arithmetic_ok = divide(NULL, result, wide, n + 1, mod, n);
        break;
    case 7: /* MODSUB */
        sign = carry = compare(a, b, n) < 0;
        if (sign) {
            subtract(wide, b, a, n);
        } else {
            subtract(wide, a, b, n);
        }
        arithmetic_ok = divide(NULL, result, wide, n, mod, n);
        if (arithmetic_ok && sign && !is_zero(result, n)) {
            subtract(result, mod, result, n);
        }
        break;
    case 8: /* AND */
    case 9: /* OR */
    case 10: /* XOR */
        for (unsigned i = 0; i < n; i++) {
            result[i] = op == 8 ? a[i] & b[i] :
                        op == 9 ? a[i] | b[i] : a[i] ^ b[i];
        }
        break;
    case 12: /* SHR0 */
    case 13: /* SHR1 */
    case 14: /* SHL0 */
    case 15: /* SHL1 */
        memcpy(result, a, n * sizeof(*a));
        for (unsigned count = 0; count <= bi; count++) {
            uint32_t fill = op & 1;

            for (unsigned j = 0; j < n; j++) {
                unsigned i = op >= 14 ? j : n - 1 - j;
                uint32_t next = op >= 14 ? result[i] >> 31 : result[i] & 1;

                result[i] = op >= 14 ? (result[i] << 1) | fill :
                                      (result[i] >> 1) | (fill << 31);
                fill = next;
            }
        }
        break;
    case 16: /* MULLOW */
    case 23: /* MULHIGH */
        multiply(wide, a, b, n);
        carry = op == 16 && !is_zero(wide + n, n);
        memcpy(result, wide + (op == 23 ? n : 0), n * sizeof(*result));
        break;
    case 17: /* MODMUL */
        arithmetic_ok = mod_multiply(result, a, b, mod, n);
        break;
    case 19: /* MODEXP */
        arithmetic_ok = mod_exp(result, a, b, mod, n);
        break;
    case 20: /* DIV leaves the remainder in operand A. */
        arithmetic_ok = divide(result, wide, a, n, b, n);
        if (arithmetic_ok && !aim) {
            memcpy(s->sram + s->regs[ai], wide, n * sizeof(*wide));
        }
        break;
    case 21: /* MODINV uses operand B. */
        arithmetic_ok = mod_inverse(result, b, mod, n);
        break;
    case 27: /* REDUCTION */
        arithmetic_ok = divide(NULL, result, a, n, mod, n);
        break;
    default:
        return false;
    }
    if (!discard) {
        memcpy(s->sram + s->regs[dest], result, n * sizeof(*result));
    }
    R(s, 0x88) = 1 | (sign << 8) | (carry << 9) |
                  (is_zero(result, n) << 12) | (!arithmetic_ok << 14);
    R(s, 0xb0) = R(s, 0xb4) = 1;
    return true;
}

void zena_rse_pka_reset(ZenaRSEPKAState *s)
{
    memset(s, 0, sizeof(*s));
    R(s, 0x88) = R(s, 0xb0) = R(s, 0xb4) = 1;
}

uint32_t zena_rse_pka_read(ZenaRSEPKAState *s, unsigned offset)
{
    if (offset >= 0x100 || (offset & 3)) {
        return 0;
    }
    if (offset == 0xdc) {
        return s->read_addr < ZENA_RSE_PKA_SRAM_WORDS ?
               s->sram[s->read_addr++] : 0;
    }
    return R(s, offset);
}

bool zena_rse_pka_write(ZenaRSEPKAState *s, unsigned offset, uint32_t value)
{
    if (offset >= 0x100 || (offset & 3)) {
        return false;
    }
    switch (offset) {
    case 0x80:
        if (!execute(s, value)) {
            return false;
        }
        break;
    case 0x8c:
        zena_rse_pka_reset(s);
        break;
    case 0xd4:
    case 0xe4:
        if (value >= ZENA_RSE_PKA_SRAM_WORDS) {
            return false;
        }
        if (offset == 0xd4) {
            s->write_addr = value;
        } else {
            s->read_addr = value;
        }
        break;
    case 0xd8:
        if (s->write_addr >= ZENA_RSE_PKA_SRAM_WORDS) {
            return false;
        }
        s->sram[s->write_addr++] = value;
        break;
    case 0x88: /* Status registers are read-only. */
    case 0xb0:
    case 0xb4:
    case 0xdc:
        return true;
    }
    R(s, offset) = value;
    return true;
}
