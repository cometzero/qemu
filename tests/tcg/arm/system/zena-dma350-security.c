/*
 * Execute DMA-350 accesses with real Secure/Non-secure and user attributes.
 * Build/run instructions: docs/system/arm/zena-dma350.rst.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>

/* Volatile accesses must reach the guest MMIO registers. */
#define REG(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define DMA 0x50002000u
#define NS_DMA 0x40002000u
#define UART 0x58101000u
#define NS_CODE __attribute__((section(".ns_text")))
#define NAKED __attribute__((naked))

static void puts_uart(const char *str)
{
    while (*str) {
        while (REG(UART + 0x18) & (1 << 5)) {
        }
        REG(UART) = *str++;
    }
}

static __attribute__((noreturn)) void finish(unsigned code)
{
    uint32_t args[] = { 0x20026, code };
    puts_uart(code ? "DMA350_SECURITY_FAIL\n" : "DMA350_SECURITY_PASS\n");
    register uint32_t r0 asm("r0") = 0x20;
    register uint32_t *r1 asm("r1") = args;
    asm volatile("bkpt 0xab" : "+r"(r0) : "r"(r1) : "memory");
    for (;;) {
        asm volatile("wfi");
    }
}

void unexpected_fault(void)
{
    finish(99);
}

NAKED void secure_svc(void)
{
    asm volatile("movs r0, #0\nmsr control, r0\nisb\nbx lr");
}

static NAKED uint32_t secure_user_access(uint32_t address, uint32_t value)
{
    asm volatile("movs r2, #1\nmsr control, r2\nisb\n"
                   "ldr r2, [r0]\nstr r1, [r0]\n"
                   "svc 0\nmov r0, r2\nbx lr");
}

NS_CODE NAKED void ns_svc(void)
{
    asm volatile("movs r0, #0\nmsr control, r0\nisb\nbx lr");
}

static NS_CODE NAKED uint32_t ns_user_access(uint32_t address, uint32_t value)
{
    asm volatile("movs r2, #1\nmsr control, r2\nisb\n"
                   "ldr r2, [r0]\nstr r1, [r0]\n"
                   "svc 0\nmov r0, r2\nbx lr");
}

__attribute__((noreturn)) void secure_result(unsigned ok)
{
    if (!ok || REG(DMA) != 2 || REG(DMA + 0x1010) != 0x12345678 ||
        REG(DMA + 0x1110) != 0x87654321 || REG(DMA + 8) != 0x20 ||
        REG(DMA + 0x44) != 0x10001 ||
        !(REG(0xe000e200) & (1 << 26))) {
        finish(3);
    }
    REG(DMA + 0x44) = 0x10000;
    if (REG(DMA + 0x44) != 0) {
        finish(4);
    }
    finish(0);
}

__attribute__((section(".nsc"), naked, noreturn))
void secure_entry(unsigned ok)
{
    asm volatile("sg\nb.w secure_result");
}

NS_CODE __attribute__((noreturn)) void ns_main(void)
{
    unsigned ok = 1;

    /* NS must neither see nor modify Secure configuration and channel 0. */
    ok &= REG(NS_DMA) == 0;
    REG(NS_DMA) = 15;
    ok &= REG(NS_DMA + 8) == 0;
    REG(NS_DMA + 8) = 0;
    ok &= REG(NS_DMA + 0x1010) == 0;
    REG(NS_DMA + 0x1010) = 0xdeadbeef;
    /* NS channel 1 is accessible to privileged code, denied to user code. */
    REG(NS_DMA + 0x1110) = 0x87654321;
    ok &= REG(NS_DMA + 0x1110) == 0x87654321;
    ok &= ns_user_access(NS_DMA + 0x1110, 0xbad) == 0;
    ok &= REG(NS_DMA + 0x1110) == 0x87654321;
    secure_entry(ok);
}

static void sau_region(unsigned index, uint32_t start, uint32_t limit)
{
    REG(0xe000edd8) = index;
    REG(0xe000eddc) = start;
    REG(0xe000ede0) = limit;
}

void Reset_Handler(void)
{
    REG(UART + 0x30) = 0x301;
    REG(UART + 0x2c) = 3 << 5;
    REG(DMA + 0x40) = 1; /* RAZ/WI security violations, with interrupt. */
    REG(DMA + 0x1010) = 0x12345678;
    REG(DMA + 0x118) = 1 << 17; /* Channel 0 is privileged Secure. */
    if (secure_user_access(DMA + 0x1010, 0xbad) ||
        REG(DMA + 0x1010) != 0x12345678) {
        finish(1);
    }
    REG(DMA + 8) = 0x20;
    if (secure_user_access(DMA + 8, 0) || REG(DMA + 8) != 0x20) {
        finish(5);
    }
    REG(DMA) = 2; /* Channel 1 belongs to Non-secure software. */
    REG(DMA + 0x214) = 1;
    REG(DMA + 0x218) = 1 << 17;

    /* Assign VM1 to NS, as in the standalone RSE TrustZone probe. */
    REG(0x50084000) = 0;
    for (unsigned i = 0; i <= REG(0x50084010); i++) {
        REG(0x50084018) = i;
        REG(0x5008401c) = 0xffffffff;
    }
    REG(0x50080014) = 2; /* IDAU region 3 permits an NSC veneer. */
    sau_region(0, 0x21040000, 0x2107ffe1);
    sau_region(1, 0x40000000, 0x4fffffe1);
    sau_region(2, 0x3103e000, 0x3103efe3);
    REG(0xe000edd0) = 1;
    REG(0xe002ed08) = 0x21040000;
    asm volatile("dsb\nisb\n"
                   "msr msp_ns, %0\n"
                   "bxns %1" :: "r"(0x2107f000u),
                   "r"((uintptr_t)ns_main & ~1u) : "memory");
    finish(2);
}

__attribute__((section(".vectors"), used))
const uintptr_t vectors[16] = {
    [0] = 0x3103d000,
    [1] = (uintptr_t)Reset_Handler,
    [3] = (uintptr_t)unexpected_fault,
    [7] = (uintptr_t)unexpected_fault,
    [11] = (uintptr_t)secure_svc,
};

__attribute__((section(".ns_vectors"), used))
const uintptr_t ns_vectors[16] = {
    [0] = 0x2107f000,
    [1] = (uintptr_t)ns_main,
    [11] = (uintptr_t)ns_svc,
};
