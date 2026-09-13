/*
 * GIC-720AE functional interrupt-delivery test on virt.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <minilib.h>
#include <stdint.h>

/* Volatile accesses reach hardware registers and DMA-updated tables. */
#define MMIO32(a) (*(volatile uint32_t *)(uintptr_t)(a))
/* Volatile 64-bit accesses preserve architected register access width. */
#define MMIO64(a) (*(volatile uint64_t *)(uintptr_t)(a))
#define READ_SYSREG(r) ({ uint64_t v; \
    asm volatile("mrs %0, " #r : "=r"(v)); v; })
#define WRITE_SYSREG(r, x) do { uint64_t v = (x); \
    asm volatile("msr " #r ", %0; isb" : : "r"(v) : "memory"); \
} while (0)
#define GICD 0x08000000
#define GICM 0x08010000
/* virt places four-frame GICv4 redistributors above its ITS vSGI frame. */
#define GICR ((MMIO32(GICD + 0xc) & 0x80) ? 0x080c0000 : 0x080a0000)
#define SGI (GICR + 0x10000)
#define ITS 0x08080000
#define FMU 0x090d0000
#define VALID (1ULL << 63)

static unsigned checks, failures;
/* Exception handlers update these asynchronously. */
static volatile uint64_t irq_count, irq_id;
/* Captured before the asynchronous handler clears the FMU source. */
static volatile uint64_t fmu_status;
static uint8_t prop[65536] __attribute__((aligned(65536)));
static uint8_t pending[65536] __attribute__((aligned(65536)));
static uint8_t device[65536] __attribute__((aligned(65536)));
static uint8_t collection[65536] __attribute__((aligned(65536)));
static uint8_t itt[256] __attribute__((aligned(256)));
static uint64_t queue[512] __attribute__((aligned(4096)));
static unsigned writer;

/* Keep Group 0 FIQ and Group 1 IRQ acknowledgements separate. */
asm(".pushsection .text\n .balign 2048\n gic_vectors:\n"
    ".set slot, 0\n .rept 16\n"
    ".if (slot % 4) == 1\n b gic_irq\n"
    ".elseif (slot % 4) == 2\n b gic_fiq\n"
    ".else\n b .\n .endif\n"
    ".balign 128\n .set slot, slot + 1\n .endr\n"
    "gic_fiq:\n stp x0, x1, [sp, #-32]!\n"
    "stp x2, x3, [sp, #16]\n mrs x2, nzcv\n"
    "mrs x1, S3_0_C12_C8_0\n"
    "cmp x1, #1021\n b.eq gic_group1\n"
    "cmp x1, #114\n b.eq gic_fmu0\n"
    "cmp x1, #115\n b.eq gic_fmu1\n"
    "cmp x1, #33\n b.ne 2f\n"
    "ldr x0, =0x08010058\n str w1, [x0]\n"
    "2:\n"
    "cmp x1, #30\n b.ne 1f\n"
    "mov x0, #2\n msr cntp_ctl_el0, x0\n"
    "1: dsb sy\n msr S3_0_C12_C8_1, x1\n b gic_record\n"
    "gic_irq:\n stp x0, x1, [sp, #-32]!\n"
    "stp x2, x3, [sp, #16]\n mrs x2, nzcv\n"
    "gic_group1:\n"
    "mrs x1, S3_0_C12_C12_0\n"
    "dsb sy\n msr S3_0_C12_C12_1, x1\n"
    "b gic_record\n"
    "gic_fmu0:\n ldr x0, =0x090d0010\n b gic_fmu\n"
    "gic_fmu1:\n ldr x0, =0x090d0050\n"
    "gic_fmu:\n ldr w3, [x0]\n"
    "adrp x0, fmu_status\n add x0, x0, :lo12:fmu_status\n str x3, [x0]\n"
    "ldr x0, =0x090d0f20\n mov w3, #0xbe\n str w3, [x0]\n"
    "cmp x1, #114\n b.ne 3f\n ldr x0, =0x090d0010\n b 4f\n"
    "3: ldr x0, =0x090d0050\n"
    "4: mov w3, #0x60000000\n str w3, [x0]\n"
    "dsb sy\n msr S3_0_C12_C8_1, x1\n"
    "gic_record:\n"
    "adrp x0, irq_id\n add x0, x0, :lo12:irq_id\n str x1, [x0]\n"
    "adrp x0, irq_count\n add x0, x0, :lo12:irq_count\n"
    "ldr x1, [x0]\n add x1, x1, #1\n str x1, [x0]\n"
    "msr nzcv, x2\n ldp x2, x3, [sp, #16]\n"
    "ldp x0, x1, [sp], #32\n eret\n .popsection\n");

static void check(const char *name, uint64_t actual, uint64_t expected)
{
    checks++;
    if (actual != expected) {
        ml_printf("FAIL: %s actual=%lx expected=%lx\n", name,
                  (unsigned long)actual, (unsigned long)expected);
        failures++;
    }
}

static void delivered(const char *name, unsigned id, unsigned count)
{
    unsigned n;

    for (n = 0; n < 100000 && irq_count < count; n++) {
        asm volatile("nop" : : : "memory");
    }
    check(name, irq_count, count);
    check("handler IAR reports requested INTID", irq_id, id);
}

static void command(uint64_t a, uint64_t b, uint64_t c)
{
    queue[writer++] = a;
    queue[writer++] = b;
    queue[writer++] = c;
    queue[writer++] = 0;
    asm volatile("dsb sy" : : : "memory");
    MMIO64(ITS + 0x88) = writer * 8;
    check("ITS consumes command without stall", MMIO64(ITS + 0x90),
          writer * 8);
}

static void fmu_write(unsigned offset, uint32_t value)
{
    MMIO32(FMU + 0xf20) = 0xbe;
    MMIO32(FMU + offset) = value;
}

static uint64_t fmu_read(unsigned offset)
{
    /* FMU APB supports 32-bit accesses, including halves of 64-bit records. */
    return MMIO32(FMU + offset) | (uint64_t)MMIO32(FMU + offset + 4) << 32;
}

static void test_fmu(void)
{
    WRITE_SYSREG(scr_el3, READ_SYSREG(scr_el3) & ~1ULL);
    asm volatile("msr daifset, #3" : : : "memory");
    check("FMU critical record feature", fmu_read(0) & 0xffffffff, 0x800002);
    check("FMU noncritical record feature", fmu_read(0x40) & 0xffffffff, 0x22);
    fmu_write(8, 0x2003);
    fmu_write(0xf04, 0x100);
    check("FMU critical injection status", fmu_read(0x10), 0x300060380101ULL);
    check("FMU GSR records critical error", MMIO32(FMU + 0xe00) & 1, 1);
    fmu_write(0xf04, 0x100);
    check("FMU repeated error sets overflow", MMIO32(FMU + 0x10) & (1U << 27),
          1U << 27);
    fmu_write(0x10, 0x60000000);
    check("FMU W1C requires overflow clear", MMIO32(FMU + 0x10) & (1U << 30),
          1U << 30);
    fmu_write(0x10, 0x68000000);
    check("FMU W1C clears live status", fmu_read(0x10), 1);
    MMIO32(GICD + 0x8c) &= ~((1U << 18) | (1U << 19));
    MMIO32(GICD + 0xd0c) &= ~((1U << 18) | (1U << 19));
    MMIO64(GICD + 0x6000 + 114 * 8) = 0;
    MMIO64(GICD + 0x6000 + 115 * 8) = 0;
    MMIO32(GICD + 0x10c) = (1U << 18) | (1U << 19);
    asm volatile("msr daifclr, #3" : : : "memory");
    fmu_write(0xf04, 0x100);
    delivered("FMU critical interrupt reaches handler", 114, 7);
    check("handler captures critical status", fmu_status, 0x60380101);
    check("handler clear deasserts critical interrupt",
          MMIO32(GICD + 0x20c) & (1U << 18), 0);
    fmu_write(0x48, 7);
    fmu_write(0xf04, 0x1800);
    delivered("FMU noncritical interrupt reaches handler", 115, 8);
    check("handler captures noncritical status", fmu_status, 0x60301801);
    check("handler clear deasserts noncritical interrupt",
          MMIO32(GICD + 0x20c) & (1U << 19), 0);
    MMIO32(FMU + 8) = 0;
    check("locked write does not change control", MMIO32(FMU + 8), 0x2003);
    check("locked write records FMU protection error",
          MMIO32(FMU + 0x290) & 0x4000ff00, 0x40000800);
    fmu_write(0x290, 0x68000000);
    check("FMU protection error is clearable", MMIO32(FMU + 0x290) &
          0x68000000, 0);
    MMIO32(FMU + 0xf20) = 0xbe;
    asm volatile("strb %w0, [%1]" : : "r"(0x12), "r"(FMU + 0xf24) :
                 "memory");
    check("byte strobe leaves TIMEOUT unchanged", MMIO32(FMU + 0xf24),
          UINT32_MAX);
    check("byte strobe preserves the valid unlock", MMIO32(FMU + 0xf20), 0xbe);
    check("byte strobe records SM12", MMIO32(FMU + 0x290) & 0x4000ff00,
          0x40000c00);
    MMIO32(FMU + 0xf24) = 0x12345678;
    check("valid word after bad strobe updates TIMEOUT", MMIO32(FMU + 0xf24),
          0x12345678);
    check("valid word consumes preserved unlock", MMIO32(FMU + 0xf20), 0);
    check("valid word does not add a bad-key error",
          MMIO32(FMU + 0x290) & 0x4800ff00, 0x40000c00);
    fmu_write(0x290, 0x68000000);
    MMIO32(FMU + 0xf20) = 0xbe;
    asm volatile("strh %w0, [%1]" : : "r"(0xabcd), "r"(FMU + 0xf24) :
                 "memory");
    check("halfword strobe leaves TIMEOUT unchanged", MMIO32(FMU + 0xf24),
          0x12345678);
    check("halfword strobe preserves unlock", MMIO32(FMU + 0xf20), 0xbe);
    check("halfword strobe records SM12", MMIO32(FMU + 0x290) & 0x4000ff00,
          0x40000c00);
    MMIO32(FMU + 0xf24) = UINT32_MAX;
    fmu_write(0x290, 0x68000000);
}

static void test_lpi(void)
{
    /* Physical LPIs are always Non-secure Group 1. */
    prop[0] = 0xa3;
    prop[1] = 0xa3;
    MMIO32((uintptr_t)itt + 8) = 0x5a5a5a5a;
    MMIO64(GICR + 0x70) = (uintptr_t)prop | 15;
    MMIO64(GICR + 0x78) = (uintptr_t)pending | (1ULL << 62);
    MMIO32(GICR) = 1;
    MMIO64(ITS + 0x100) = VALID | (uintptr_t)device | (2 << 8);
    MMIO64(ITS + 0x108) = VALID | (uintptr_t)collection | (2 << 8);
    MMIO64(ITS + 0x80) = VALID | (uintptr_t)queue;
    MMIO32(ITS) = 1;
    command(8, 0, VALID | (uintptr_t)itt); /* MAPD device 0, 2 events */
    command(9, 0, VALID);                 /* MAPC collection 0, CPU 0 */
    command(10, 8192ULL << 32, 0);       /* MAPTI event 0 -> LPI8192 */
    check("MAPTI uses four-byte ITT stride", MMIO32((uintptr_t)itt + 4), 0);
    command(10, (8193ULL << 32) | 1, 0);
    check("adjacent ITT entry populated", MMIO32((uintptr_t)itt + 4) != 0, 1);
    check("MAPTI preserves next ITT entry", MMIO32((uintptr_t)itt + 8),
          0x5a5a5a5a);
    command(10, (8194ULL << 32) | 1, 0x4000);
    check("invalid CollectionID leaves mapping intact",
          MMIO32((uintptr_t)itt + 4) & 0xffff, 8193);
    command(5, 0, 0);                   /* SYNC */
    WRITE_SYSREG(scr_el3, READ_SYSREG(scr_el3) | 3);
    WRITE_SYSREG(S3_6_C12_C12_7, 1);     /* ICC_IGRPEN1_EL3 NS */
    MMIO32(GICD) = 0x33;
    /* A CPU write has requester ID 0 in virt, using the real ITS path. */
    MMIO32(ITS + 0x10040) = 0;
    delivered("ITS translated LPI reaches IRQ handler", 8192, 5);
    MMIO32(ITS + 0x10040) = 1;
    delivered("adjacent ITS mapping reaches handler", 8193, 6);
    check("LPI EOI restores running priority", READ_SYSREG(S3_0_C12_C11_3),
          0xff);
}

int main(void)
{
    uintptr_t vectors;
    uint64_t old_vbar = READ_SYSREG(vbar_el3);
    unsigned n;

    check("test runs at EL3", READ_SYSREG(CurrentEL), 12);
    check("Distributor identifies GIC-720AE r2p1", MMIO32(GICD + 8),
          0x0702143b);
    check("Redistributor identifies GIC-720AE r2p1", MMIO32(GICR + 4),
          0x0702143b);
    check("ITS identifies GIC-720AE r2p1", MMIO32(ITS + 4), 0x0702143b);
    check("MSPI identifies GIC-720AE r2p1", MMIO32(GICM + 0xfcc),
          0x0702143b);
    check("ITS advertises four-byte ITT entries",
          (MMIO64(ITS + 8) >> 4) & 15, 3);
    check("ITS advertises 16-bit physical INTIDs",
          (MMIO64(ITS + 8) >> 8) & 31, 15);
    check("ITS advertises 16-bit DeviceIDs",
          (MMIO64(ITS + 8) >> 13) & 31, 15);
    check("ITS advertises 14-bit CollectionIDs",
          (MMIO64(ITS + 8) >> 32) & 15, 13);
    check("ITS virtual capability matches selected architecture",
          MMIO64(ITS + 8) & 2, (MMIO32(GICD + 0xc) & 0x80) ? 2 : 0);
    asm volatile("adr %0, gic_vectors" : "=r"(vectors));
    WRITE_SYSREG(vbar_el3, vectors);
    MMIO32(GICR + 0x24) = 0; /* GICR_PWRR powers the redistributor group. */
    MMIO32(GICR + 0x14) = 0;
    for (n = 0; n < 10000 && (MMIO32(GICR + 0x14) & 4); n++) {
        asm volatile("nop");
    }
    check("redistributor awake", MMIO32(GICR + 0x14) & 4, 0);
    MMIO32(SGI + 0x80) = 0;
    MMIO32(SGI + 0xd00) = 0;
    MMIO32(SGI + 0x100) = (1U << 3) | (1U << 30);
    MMIO32(GICD + 0x84) = 0;
    MMIO32(GICD + 0xd04) = 0;
    MMIO32(GICD + 0x104) = 1;
    MMIO64(GICD + 0x6100) = 0;
    MMIO32(GICD) = 0x31;
    WRITE_SYSREG(S3_6_C12_C12_5, 0xf); /* ICC_SRE_EL3 */
    WRITE_SYSREG(S3_0_C4_C6_0, 0xff); /* ICC_PMR_EL1 */
    WRITE_SYSREG(S3_0_C12_C12_6, 1); /* ICC_IGRPEN0_EL1 */
    WRITE_SYSREG(scr_el3, READ_SYSREG(scr_el3) | 4);
    asm volatile("msr daifclr, #3" : : : "memory");
    WRITE_SYSREG(S3_0_C12_C11_7, (3ULL << 24) | 1); /* SGI0R */
    delivered("SGI reaches FIQ handler", 3, 1);
    check("SGI EOI clears active", MMIO32(SGI + 0x300) & 8, 0);
    WRITE_SYSREG(cntp_tval_el0, 10);
    WRITE_SYSREG(cntp_ctl_el0, 1);
    delivered("timer PPI reaches FIQ handler", 30, 2);
    check("timer PPI EOI clears active", MMIO32(SGI + 0x300) >> 30, 0);
    MMIO32(GICD + 0x204) = 1;
    delivered("SPI reaches FIQ handler", 32, 3);
    check("SPI EOI clears active", MMIO32(GICD + 0x304) & 1, 0);
    MMIO64(GICD + 0x6108) = 0;
    MMIO32(GICM + 0x50) = 33;
    check("masked MSPI is pending", MMIO32(GICD + 0x204) & 2, 2);
    check("masked MSPI does not enter handler", irq_count, 3);
    MMIO32(GICD + 0x104) = 2;
    delivered("unmasked MSPI reaches FIQ handler", 33, 4);
    check("MSPI clear and EOI remove pending", MMIO32(GICD + 0x204) & 2, 0);
    check("MSPI EOI clears active", MMIO32(GICD + 0x304) & 2, 0);
    test_lpi();
    test_fmu();
    asm volatile("msr daifset, #3" : : : "memory");
    WRITE_SYSREG(vbar_el3, old_vbar);
    ml_printf("GIC720AE: checks=%u failures=%u\n", checks, failures);
    return failures != 0;
}
