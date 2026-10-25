/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>

/* These are real guest MMIO and DMA-visible memory accesses. */
#define REG(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define DMA 0x50002000u
#define CH (DMA + 0x1000)
#define SRC 0x31010000u
#define DST 0x31011000u
#define DESC 0x31012000u
#define RESULT 0x3103c000u
#define UART 0x58101000u

static void out(const char *p)
{
    while (*p) {
        while (REG(UART + 0x18) & (1 << 5)) {
        }
        REG(UART) = *p++;
    }
}

static __attribute__((noreturn)) void finish(unsigned code)
{
    uint32_t args[] = { 0x20026, code };

    REG(RESULT) = 0x35000000 | code;
    out(code ? "DMA350_FUNCTIONAL_FAIL\n" : "DMA350_FUNCTIONAL_PASS\n");
    register uint32_t r0 asm("r0") = 0x20;
    register uint32_t *r1 asm("r1") = args;
    asm volatile("bkpt 0xab" : "+r"(r0) : "r"(r1) : "memory");
    for (;;) {
        asm volatile("wfi");
    }
}

static void wait_done(unsigned fail)
{
    for (unsigned i = 0; i < 1000000; i++) {
        if (!(REG(CH) & 1)) {
            if (REG(CH + 4) & 0x20000) {
                REG(RESULT + 4) = REG(CH + 0x90);
                finish(fail);
            }
            return;
        }
    }
    finish(fail + 100);
}

static void configure(uint32_t ctrl, uint32_t xsize)
{
    REG(CH) = 2;
    REG(CH + 8) = 3;
    REG(CH + 12) = ctrl;
    REG(CH + 16) = SRC;
    REG(CH + 24) = DST;
    REG(CH + 32) = xsize;
    REG(CH + 40) = 0;
    REG(CH + 44) = 0;
    REG(CH + 48) = 0x10001;
}

void Reset_Handler(void)
{
    REG(UART + 0x30) = 0x301;
    REG(UART + 0x2c) = 0x60;
    REG(RESULT) = 0x3500ffff;
    REG(SRC) = 0x44332211;
    REG(SRC + 8) = 0x88776655;
    configure(0x00201200, 0x00080004); /* 2D to 1D reshape. */
    REG(CH + 0x34) = 8;
    REG(CH + 0x3c) = 0x00010002;
    REG(CH) = 1;
    wait_done(1);
    if (REG(DST) != 0x44332211 || REG(DST + 4) != 0x88776655) {
        finish(2);
    }
    REG(RESULT + 8) = 1;

    configure(0x00200400, 0x00080004); /* Wrap four bytes twice. */
    REG(CH) = 1;
    wait_done(3);
    if (REG(DST) != 0x44332211 || REG(DST + 4) != 0x44332211) {
        finish(4);
    }
    REG(RESULT + 8) |= 2;

    configure(0x002c0202, 0x00010001); /* Reload source/sizes three times. */
    REG(CH + 0x74) = 3;
    REG(CH) = 1;
    wait_done(5);
    for (unsigned i = 0; i < 4; i++) {
        if (REG(DST + 4 * i) != 0x44332211) {
            finish(6);
        }
    }
    REG(RESULT + 8) |= 4;

    const uint32_t command[] = {
        1 | (1 << 3) | (1 << 6) | (1 << 8) | (1 << 11) |
        (1 << 12) | (1 << 14) | (1 << 30),
        0x00200602, DST, 4 << 16, 0, 1 << 16, 0x12345678, 0,
    };
    for (unsigned i = 0; i < sizeof(command) / sizeof(command[0]); i++) {
        REG(DESC + i * 4) = command[i];
    }
    configure(0, 0);
    REG(CH + 0x78) = DESC | 1;
    REG(CH) = 1;
    wait_done(7);
    for (unsigned i = 0; i < 4; i++) {
        if (REG(DST + 4 * i) != 0x12345678) {
            finish(8);
        }
    }
    REG(RESULT + 8) |= 8;

    configure(0x0e200202, 0x00010001);
    REG(DST) = 0;
    REG(CH) = 1;
    for (unsigned i = 0; i < 1000000; i++) {
        if ((REG(CH + 4) & 0x3000000) == 0x3000000) {
            break;
        }
        if (i == 999999) {
            finish(9);
        }
    }
    if (REG(DST) != 0) {
        finish(10);
    }
    REG(CH) = (1 << 16) | (1 << 20);
    for (unsigned i = 0; i < 1000000; i++) {
        if (REG(CH + 4) & 0x4000000) {
            break;
        }
        if (i == 999999) {
            finish(11);
        }
    }
    REG(CH) = 1 << 24;
    wait_done(12);
    if (REG(DST) != 0x44332211) {
        finish(13);
    }
    REG(RESULT + 8) |= 16;
    finish(0);
}

__attribute__((section(".vectors"), used))
const uintptr_t vectors[16] = {
    [0] = 0x3103d000,
    [1] = (uintptr_t)Reset_Handler,
};
