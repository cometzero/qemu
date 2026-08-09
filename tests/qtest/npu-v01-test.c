/*
 * QTest for the NPU v0.1 functional device
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "hw/arm/smmuv3-common.h"
#include "hw/npu/npu-v01.h"
#include "libqos/qos-smmuv3.h"

#define NPU_TEST_MMIO_BASE          UINT64_C(0x0b000000)
#define NPU_TEST_PAGE_MASK          (~UINT64_C(0xfff))
#define NPU_TEST_PAGE_BYTES         0x1000
#define NPU_TEST_STRTAB_LOG2SIZE    9
#define NPU_TEST_STRTAB_BASE        UINT64_C(0x0e180000)

#define NPU_TEST_PACKAGE_OFF        0x000
#define NPU_TEST_VARIANT_OFF        0x040
#define NPU_TEST_OPS_OFF            0x080
#define NPU_TEST_CONTEXT_OFF        0x180
#define NPU_TEST_BINDINGS_OFF       0x1c0
#define NPU_TEST_A_OFF              0x300
#define NPU_TEST_B_OFF              0x340
#define NPU_TEST_OUTPUT_OFF         0x400

#define NPU_TEST_MATRIX_DIM         8
#define NPU_TEST_MATRIX_BYTES       (NPU_TEST_MATRIX_DIM * \
                                     NPU_TEST_MATRIX_DIM)
#define NPU_TEST_OUTPUT_BYTES       (NPU_TEST_MATRIX_BYTES * sizeof(uint32_t))
#define NPU_TEST_OP_COUNT           5
#define NPU_TEST_PACKAGE_BYTES      (NPU_TEST_OPS_OFF + \
                                     NPU_TEST_OP_COUNT * \
                                     NPU_V01_FUNC_OP_SIZE)

#define NPU_TEST_MIN_OP_COUNT       1
#define NPU_TEST_MIN_PACKAGE_BYTES  (NPU_TEST_OPS_OFF + \
                                     NPU_TEST_MIN_OP_COUNT * \
                                     NPU_V01_FUNC_OP_SIZE)
#define NPU_TEST_LONG_OP_COUNT      4096
#define NPU_TEST_LONG_PACKAGE_BYTES (NPU_TEST_OPS_OFF + \
                                     NPU_TEST_LONG_OP_COUNT * \
                                     NPU_V01_FUNC_OP_SIZE)
#define NPU_TEST_LONG_CONTEXT_OFF   0x21000
#define NPU_TEST_LONG_BINDINGS_OFF  0x21040
#define NPU_TEST_LONG_MAPPED_BYTES  0x22000
#define NPU_TEST_OUTPUT_SENTINEL    UINT32_C(0xa5a5a5a5)

static uint64_t npu_test_iova(unsigned int offset)
{
    return (QSMMU_IOVA & NPU_TEST_PAGE_MASK) + offset;
}

static uint64_t npu_test_gpa(unsigned int offset)
{
    return qsmmu_space_offset(QSMMU_SPACE_NONSECURE) +
           QSMMU_L3_PTE_VAL + offset;
}

static uint64_t npu_reg(unsigned int offset)
{
    return NPU_TEST_MMIO_BASE + offset;
}

static uint64_t npu_test_l3_pte_addr(uint64_t iova)
{
    uint64_t space_offset = qsmmu_space_offset(QSMMU_SPACE_NONSECURE);
    uint64_t index = (iova >> 12) & 0x1ff;

    return space_offset + (QSMMU_L2_PTE_VAL & QSMMU_PTE_MASK) + index * 8;
}

static void npu_test_map_page(QTestState *qts, uint64_t iova, uint64_t gpa)
{
    g_assert_cmphex(iova & ~NPU_TEST_PAGE_MASK, ==, 0);
    g_assert_cmphex(gpa & ~NPU_TEST_PAGE_MASK, ==, 0);
    qtest_writeq(qts, npu_test_l3_pte_addr(iova),
                 gpa | QSMMU_LEAF_PTE_RW_MASK);
}

static QTestState *npu_test_start(void)
{
    if (!qtest_has_machine("virt")) {
        g_test_skip("virt machine not available");
        return NULL;
    }
    if (!qtest_has_device("arm-gicv3")) {
        g_test_skip("gicv3 not available");
        return NULL;
    }
    if (!qtest_has_device(TYPE_NPU_V01)) {
        g_test_skip("npu-v01 not available");
        return NULL;
    }

    return qtest_init("-machine "
                      "virt,acpi=off,gic-version=3,iommu=smmuv3,npu-v01=on "
                      "-smp 1 -m 512 -cpu max -net none -display none");
}

static void npu_test_setup_smmu(QTestState *qts)
{
    uint8_t ste[sizeof(STE)];
    uint64_t space_offset = qsmmu_space_offset(QSMMU_SPACE_NONSECURE);
    uint64_t old_ste;
    uint64_t new_ste;
    uint32_t result;

    result = qsmmu_build_translation(qts, QSMMU_TM_S1_ONLY,
                                     QSMMU_SPACE_NONSECURE,
                                     NPU_V01_DEFAULT_STREAM_ID);
    g_assert_cmphex(result, ==, 0);
    old_ste = space_offset + QSMMU_STR_TAB_BASE +
              NPU_V01_DEFAULT_STREAM_ID * sizeof(STE);
    new_ste = space_offset + NPU_TEST_STRTAB_BASE +
              NPU_V01_DEFAULT_STREAM_ID * sizeof(STE);
    qtest_memread(qts, old_ste, ste, sizeof(ste));
    qtest_memwrite(qts, new_ste, ste, sizeof(ste));
    qsmmu_program_regs(qts, VIRT_SMMU_BASE, QSMMU_SPACE_NONSECURE);

    /*
     * qos-smmuv3's default LOG2SIZE of 5 covers PCI devfn SIDs.  The NPU's
     * platform SID is 0x100, so make the linear stream table cover it before
     * issuing DMA.
     */
    qtest_writel(qts, VIRT_SMMU_BASE + A_CR0, 0);
    qtest_writeq(qts, VIRT_SMMU_BASE + A_STRTAB_BASE,
                 space_offset + NPU_TEST_STRTAB_BASE);
    qtest_writel(qts, VIRT_SMMU_BASE + A_STRTAB_BASE_CFG,
                 NPU_TEST_STRTAB_LOG2SIZE);
    qtest_writel(qts, VIRT_SMMU_BASE + A_CR0, 0xd);
}

static void npu_test_write_iova(QTestState *qts, unsigned int lo_reg,
                                unsigned int hi_reg, uint64_t iova)
{
    qtest_writel(qts, npu_reg(lo_reg), iova);
    qtest_writel(qts, npu_reg(hi_reg), iova >> 32);
}

static void npu_test_launch(QTestState *qts, uint64_t package_iova,
                            uint32_t package_bytes, uint64_t context_iova)
{
    npu_test_write_iova(qts, NPU_V01_REG_KERNEL_IOVA_LO,
                        NPU_V01_REG_KERNEL_IOVA_HI, package_iova);
    qtest_writel(qts, npu_reg(NPU_V01_REG_KERNEL_BYTES), package_bytes);
    npu_test_write_iova(qts, NPU_V01_REG_CONTEXT_IOVA_LO,
                        NPU_V01_REG_CONTEXT_IOVA_HI, context_iova);
    qtest_writel(qts, npu_reg(NPU_V01_REG_HART_MASK), 1);
    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_MASK), NPU_V01_IRQ_ALL);
    qtest_writel(qts, npu_reg(NPU_V01_REG_CONTROL),
                 NPU_V01_CONTROL_ENABLE);
    qtest_writel(qts, npu_reg(NPU_V01_REG_DOORBELL), 1);
}

static uint32_t npu_test_wait_terminal(QTestState *qts)
{
    uint32_t status = 0;

    for (unsigned int i = 0; i < 1000; i++) {
        status = qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS));
        if (status & (NPU_V01_STATUS_DONE | NPU_V01_STATUS_FAULT)) {
            return status;
        }
        qtest_clock_step(qts, 1);
    }

    g_error("NPU did not reach a terminal state (status=0x%x)", status);
}

static NPUV01FuncOp npu_test_op(uint16_t opcode, uint32_t dst,
                                uint32_t src0, uint32_t src1,
                                uint32_t arg0, uint32_t arg1,
                                uint32_t arg2)
{
    NPUV01FuncOp op = {
        .opcode = cpu_to_le16(opcode),
        .dst = cpu_to_le32(dst),
        .src0 = cpu_to_le32(src0),
        .src1 = cpu_to_le32(src1),
        .arg0 = cpu_to_le32(arg0),
        .arg1 = cpu_to_le32(arg1),
        .arg2 = cpu_to_le32(arg2),
    };

    return op;
}

static NPUV01BindingDesc npu_test_binding(uint64_t iova, uint32_t bytes)
{
    NPUV01BindingDesc binding = {
        .iova_lo = cpu_to_le32(iova),
        .iova_hi = cpu_to_le32(iova >> 32),
        .bytes = cpu_to_le32(bytes),
        .flags = cpu_to_le32(NPU_V01_BINDING_FLAGS),
    };

    return binding;
}

static NPUV01BindingDesc npu_test_binding_flags(uint64_t iova, uint32_t bytes,
                                                uint32_t flags)
{
    NPUV01BindingDesc binding = npu_test_binding(iova, bytes);

    binding.flags = cpu_to_le32(flags);
    return binding;
}

static uint32_t npu_test_write_image(QTestState *qts,
                                     const NPUV01FuncOp *ops,
                                     unsigned int op_count,
                                     const NPUV01BindingDesc *bindings,
                                     unsigned int binding_count,
                                     unsigned int context_offset,
                                     unsigned int bindings_offset)
{
    uint32_t package_bytes = NPU_TEST_OPS_OFF +
                             op_count * NPU_V01_FUNC_OP_SIZE;
    g_autofree uint8_t *package = g_malloc0(package_bytes);
    NPUV01PackageHeader header = {
        .magic = cpu_to_le32(NPU_V01_PACKAGE_MAGIC),
        .abi_major = cpu_to_le16(NPU_V01_PACKAGE_ABI_MAJOR),
        .abi_minor = cpu_to_le16(NPU_V01_PACKAGE_ABI_MINOR),
        .variant_count = cpu_to_le32(1),
        .variant_table_offset = cpu_to_le32(NPU_TEST_VARIANT_OFF),
        .total_bytes = cpu_to_le32(package_bytes),
    };
    NPUV01PackageVariant variant = {
        .kind = cpu_to_le32(NPU_V01_VARIANT_FUNC_OPS),
        .required_features = cpu_to_le32(NPU_V01_FUNC_FEATURES),
        .offset = cpu_to_le32(NPU_TEST_OPS_OFF),
        .bytes = cpu_to_le32(op_count * NPU_V01_FUNC_OP_SIZE),
    };
    NPUV01LaunchContext context = {
        .abi_major = cpu_to_le16(NPU_V01_CONTEXT_ABI_MAJOR),
        .abi_minor = cpu_to_le16(NPU_V01_CONTEXT_ABI_MINOR),
        .binding_count = cpu_to_le16(binding_count),
        .bindings_iova_lo = cpu_to_le32(npu_test_iova(bindings_offset)),
        .bindings_iova_hi = cpu_to_le32(npu_test_iova(bindings_offset) >> 32),
        .workgroup_x = cpu_to_le32(1),
        .workgroup_y = cpu_to_le32(1),
        .workgroup_z = cpu_to_le32(1),
    };

    g_assert_cmpuint(op_count, >, 0);
    g_assert_cmpuint(binding_count, <=, NPU_V01_MAX_BINDINGS);
    g_assert_cmpuint(package_bytes, <=, NPU_V01_MAX_PACKAGE_BYTES);

    memcpy(package, &header, sizeof(header));
    memcpy(package + NPU_TEST_VARIANT_OFF, &variant, sizeof(variant));
    memcpy(package + NPU_TEST_OPS_OFF, ops,
           op_count * sizeof(*ops));
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_PACKAGE_OFF), package,
                   package_bytes);
    qtest_memwrite(qts, npu_test_gpa(context_offset), &context,
                   sizeof(context));
    if (binding_count) {
        qtest_memwrite(qts, npu_test_gpa(bindings_offset), bindings,
                       binding_count * sizeof(*bindings));
    }

    return package_bytes;
}

static void npu_test_write_minimal_image(QTestState *qts)
{
    NPUV01FuncOp op = npu_test_op(NPU_V01_FUNC_END, 0, 0, 0, 0, 0, 0);

    qtest_memset(qts, npu_test_gpa(0), 0, NPU_TEST_PAGE_BYTES);
    g_assert_cmpuint(npu_test_write_image(qts, &op, 1, NULL, 0,
                                         NPU_TEST_CONTEXT_OFF,
                                         NPU_TEST_BINDINGS_OFF), ==,
                     NPU_TEST_MIN_PACKAGE_BYTES);
}

static uint32_t npu_test_assert_fault(QTestState *qts,
                                      NPUV01Fault expected_fault,
                                      uint64_t expected_iova)
{
    uint32_t status = npu_test_wait_terminal(qts);

    g_assert_cmphex(status & NPU_V01_STATUS_BUSY, ==, 0);
    g_assert_cmphex(status & NPU_V01_STATUS_FAULT, ==,
                    NPU_V01_STATUS_FAULT);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_FAULT_CODE)), ==,
                    expected_fault);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_FAULT_IOVA_LO)), ==,
                    (uint32_t)expected_iova);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_FAULT_IOVA_HI)), ==,
                    (uint32_t)(expected_iova >> 32));
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)) &
                    NPU_V01_IRQ_FAULT, ==, NPU_V01_IRQ_FAULT);
    return status;
}

static uint32_t npu_test_wait_not_busy(QTestState *qts)
{
    uint32_t status = 0;

    for (unsigned int i = 0; i < 1000; i++) {
        status = qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS));
        if (!(status & NPU_V01_STATUS_BUSY)) {
            return status;
        }
        qtest_clock_step(qts, 1);
    }

    g_error("NPU remained busy (status=0x%x)", status);
}

static void npu_test_write_empty_context(QTestState *qts)
{
    NPUV01LaunchContext context = {
        .abi_major = cpu_to_le16(NPU_V01_CONTEXT_ABI_MAJOR),
    };

    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_CONTEXT_OFF), &context,
                   sizeof(context));
}

static void npu_test_write_functional_image(QTestState *qts, int8_t *matrix_b)
{
    uint8_t package[NPU_TEST_PACKAGE_BYTES] = { 0 };
    uint8_t matrix_a[NPU_TEST_MATRIX_BYTES] = { 0 };
    NPUV01PackageHeader header = {
        .magic = cpu_to_le32(NPU_V01_PACKAGE_MAGIC),
        .abi_major = cpu_to_le16(NPU_V01_PACKAGE_ABI_MAJOR),
        .abi_minor = cpu_to_le16(NPU_V01_PACKAGE_ABI_MINOR),
        .variant_count = cpu_to_le32(1),
        .variant_table_offset = cpu_to_le32(NPU_TEST_VARIANT_OFF),
        .total_bytes = cpu_to_le32(NPU_TEST_PACKAGE_BYTES),
    };
    NPUV01PackageVariant variant = {
        .kind = cpu_to_le32(NPU_V01_VARIANT_FUNC_OPS),
        .required_features = cpu_to_le32(NPU_V01_FUNC_FEATURES),
        .offset = cpu_to_le32(NPU_TEST_OPS_OFF),
        .bytes = cpu_to_le32(NPU_TEST_OP_COUNT * NPU_V01_FUNC_OP_SIZE),
    };
    NPUV01FuncOp ops[NPU_TEST_OP_COUNT] = {
        npu_test_op(NPU_V01_FUNC_DMA_LOAD, 0x000, 0, 0,
                    NPU_TEST_MATRIX_BYTES, 0, 0),
        npu_test_op(NPU_V01_FUNC_DMA_LOAD, 0x100, 1, 0,
                    NPU_TEST_MATRIX_BYTES, 0, 0),
        npu_test_op(NPU_V01_FUNC_IME_MMA_I8, 0x200, 0x000, 0x100,
                    NPU_TEST_MATRIX_DIM, NPU_TEST_MATRIX_DIM,
                    NPU_TEST_MATRIX_DIM),
        npu_test_op(NPU_V01_FUNC_DMA_STORE, 2, 0x200, 0,
                    NPU_TEST_OUTPUT_BYTES, 0, 0),
        npu_test_op(NPU_V01_FUNC_END, 0, 0, 0, 0, 0, 0),
    };
    NPUV01BindingDesc bindings[3] = { 0 };
    NPUV01LaunchContext context = {
        .abi_major = cpu_to_le16(NPU_V01_CONTEXT_ABI_MAJOR),
        .abi_minor = cpu_to_le16(NPU_V01_CONTEXT_ABI_MINOR),
        .binding_count = cpu_to_le16(ARRAY_SIZE(bindings)),
        .bindings_iova_lo = cpu_to_le32(npu_test_iova(
                                            NPU_TEST_BINDINGS_OFF)),
        .bindings_iova_hi = cpu_to_le32(npu_test_iova(
                                            NPU_TEST_BINDINGS_OFF) >> 32),
        .workgroup_x = cpu_to_le32(1),
        .workgroup_y = cpu_to_le32(1),
        .workgroup_z = cpu_to_le32(1),
    };
    const unsigned int binding_offsets[] = {
        NPU_TEST_A_OFF,
        NPU_TEST_B_OFF,
        NPU_TEST_OUTPUT_OFF,
    };
    const uint32_t binding_bytes[] = {
        NPU_TEST_MATRIX_BYTES,
        NPU_TEST_MATRIX_BYTES,
        NPU_TEST_OUTPUT_BYTES,
    };

    memcpy(package, &header, sizeof(header));
    memcpy(package + NPU_TEST_VARIANT_OFF, &variant, sizeof(variant));
    memcpy(package + NPU_TEST_OPS_OFF, ops, sizeof(ops));

    for (unsigned int i = 0; i < ARRAY_SIZE(bindings); i++) {
        uint64_t iova = npu_test_iova(binding_offsets[i]);

        bindings[i].iova_lo = cpu_to_le32(iova);
        bindings[i].iova_hi = cpu_to_le32(iova >> 32);
        bindings[i].bytes = cpu_to_le32(binding_bytes[i]);
        bindings[i].flags = cpu_to_le32(
            i == ARRAY_SIZE(bindings) - 1 ? NPU_V01_BINDING_WRITE :
                                            NPU_V01_BINDING_READ);
    }

    for (unsigned int row = 0; row < NPU_TEST_MATRIX_DIM; row++) {
        matrix_a[row * NPU_TEST_MATRIX_DIM + row] = 1;
        for (unsigned int col = 0; col < NPU_TEST_MATRIX_DIM; col++) {
            matrix_b[row * NPU_TEST_MATRIX_DIM + col] =
                (int)(row * NPU_TEST_MATRIX_DIM + col) - 32;
        }
    }

    qtest_memset(qts, npu_test_gpa(0), 0, NPU_TEST_PAGE_BYTES);
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_PACKAGE_OFF), package,
                   sizeof(package));
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_CONTEXT_OFF), &context,
                   sizeof(context));
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_BINDINGS_OFF), bindings,
                   sizeof(bindings));
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_A_OFF), matrix_a,
                   sizeof(matrix_a));
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_B_OFF), matrix_b,
                   NPU_TEST_MATRIX_BYTES);
    qtest_memset(qts, npu_test_gpa(NPU_TEST_OUTPUT_OFF), 0xa5,
                 NPU_TEST_OUTPUT_BYTES);
}

static uint32_t npu_test_write_long_image(QTestState *qts)
{
    g_autofree NPUV01FuncOp *ops = g_new(NPUV01FuncOp,
                                         NPU_TEST_LONG_OP_COUNT);
    uint32_t package_bytes;

    for (unsigned int offset = NPU_TEST_PAGE_BYTES;
         offset < NPU_TEST_LONG_MAPPED_BYTES;
         offset += NPU_TEST_PAGE_BYTES) {
        npu_test_map_page(qts, npu_test_iova(offset), npu_test_gpa(offset));
    }
    qtest_memset(qts, npu_test_gpa(0), 0, NPU_TEST_LONG_MAPPED_BYTES);

    for (unsigned int i = 0; i < NPU_TEST_LONG_OP_COUNT - 1; i++) {
        ops[i] = npu_test_op(NPU_V01_FUNC_IME_MMA_I8,
                             0x100, 0x104, 0x108, 1, 1, 1);
    }
    ops[NPU_TEST_LONG_OP_COUNT - 1] =
        npu_test_op(NPU_V01_FUNC_END, 0, 0, 0, 0, 0, 0);

    package_bytes = npu_test_write_image(qts, ops, NPU_TEST_LONG_OP_COUNT,
                                         NULL, 0,
                                         NPU_TEST_LONG_CONTEXT_OFF,
                                         NPU_TEST_LONG_BINDINGS_OFF);
    g_assert_cmpuint(package_bytes, ==, NPU_TEST_LONG_PACKAGE_BYTES);
    return package_bytes;
}

static void test_npu_register_reset(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_DEVICE_ID)), ==,
                    NPU_V01_DEVICE_ID_VALUE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_CAP0)), ==,
                    NPU_V01_CAP0_VALUE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_CAP1)), ==,
                    NPU_V01_CAP1_VALUE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS)), ==,
                    NPU_V01_STATUS_IDLE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_FAULT_CODE)), ==,
                    NPU_V01_FAULT_NONE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_HART_MASK)), ==,
                    0x3);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_CYCLES_LO)), ==, 0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_DMA_BYTES_LO)), ==,
                    0);

    qtest_writel(qts, npu_reg(NPU_V01_REG_DEVICE_ID), 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_DEVICE_ID)), ==,
                    NPU_V01_DEVICE_ID_VALUE);
    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_STATUS), NPU_V01_IRQ_ALL);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==, 0);
    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_MASK), UINT32_MAX);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_MASK)), ==,
                    NPU_V01_IRQ_ALL);
    qtest_writel(qts, npu_reg(NPU_V01_REG_CONTROL),
                 NPU_V01_CONTROL_ENABLE | BIT(31));
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_CONTROL)), ==,
                    NPU_V01_CONTROL_ENABLE);

    npu_test_write_iova(qts, NPU_V01_REG_KERNEL_IOVA_LO,
                        NPU_V01_REG_KERNEL_IOVA_HI, UINT64_C(0x123456789));
    npu_test_write_iova(qts, NPU_V01_REG_CONTEXT_IOVA_LO,
                        NPU_V01_REG_CONTEXT_IOVA_HI,
                        UINT64_C(0x987654321));
    qtest_writel(qts, npu_reg(NPU_V01_REG_KERNEL_BYTES), 0x400);
    qtest_writel(qts, npu_reg(NPU_V01_REG_HART_MASK), 1);
    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_MASK), NPU_V01_IRQ_ALL);
    qtest_writel(qts, npu_reg(NPU_V01_REG_CONTROL),
                 NPU_V01_CONTROL_ENABLE);

    qtest_writel(qts, npu_reg(NPU_V01_REG_CONTROL),
                 NPU_V01_CONTROL_RESET);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_CONTROL)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS)), ==,
                    NPU_V01_STATUS_IDLE);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_KERNEL_IOVA_LO)), ==, 0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_KERNEL_IOVA_HI)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_KERNEL_BYTES)), ==,
                    0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_CONTEXT_IOVA_LO)), ==, 0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_CONTEXT_IOVA_HI)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_HART_MASK)), ==,
                    0x3);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_MASK)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_FAULT_CODE)), ==,
                    NPU_V01_FAULT_NONE);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_CYCLES_LO)), ==, 0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_DMA_BYTES_LO)), ==,
                    0);

    qtest_quit(qts);
}

static void test_npu_functional_mma(void)
{
    QTestState *qts = npu_test_start();
    int8_t matrix_b[NPU_TEST_MATRIX_BYTES];
    uint32_t output[NPU_TEST_MATRIX_BYTES];
    uint32_t status;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_functional_image(qts, matrix_b);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_TEST_PACKAGE_BYTES,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));

    status = npu_test_wait_terminal(qts);
    g_assert_cmphex(status & (NPU_V01_STATUS_BUSY | NPU_V01_STATUS_FAULT),
                    ==, 0);
    g_assert_cmphex(status & (NPU_V01_STATUS_IDLE | NPU_V01_STATUS_DONE), ==,
                    NPU_V01_STATUS_IDLE | NPU_V01_STATUS_DONE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==,
                    NPU_V01_IRQ_DONE);

    qtest_memread(qts, npu_test_gpa(NPU_TEST_OUTPUT_OFF), output,
                  sizeof(output));
    for (unsigned int i = 0; i < ARRAY_SIZE(output); i++) {
        g_assert_cmpint((int32_t)le32_to_cpu(output[i]), ==, matrix_b[i]);
    }

    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_DMA_BYTES_LO)), ==,
                    NPU_TEST_MATRIX_BYTES * 2 + NPU_TEST_OUTPUT_BYTES);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_DMA_BYTES_HI)), ==,
                    0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_IME_OPS_LO)), ==,
                    NPU_TEST_MATRIX_DIM * NPU_TEST_MATRIX_DIM *
                    NPU_TEST_MATRIX_DIM);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_IME_OPS_HI)), ==, 0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_CYCLES_LO)), ==, 28);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_STALLS_LO)), ==, 0);

    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_STATUS), NPU_V01_IRQ_DONE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS)) &
                    NPU_V01_STATUS_DONE, ==, NPU_V01_STATUS_DONE);

    qtest_quit(qts);
}

static void test_npu_bad_package(void)
{
    QTestState *qts = npu_test_start();
    NPUV01PackageHeader header = {
        .magic = cpu_to_le32(0xbad0c0de),
        .abi_major = cpu_to_le16(NPU_V01_PACKAGE_ABI_MAJOR),
        .total_bytes = cpu_to_le32(NPU_V01_PACKAGE_HEADER_SIZE),
    };

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_empty_context(qts);
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_PACKAGE_OFF), &header,
                   sizeof(header));
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF), sizeof(header),
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));

    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_PACKAGE,
                          npu_test_iova(NPU_TEST_PACKAGE_OFF));
    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_STATUS), NPU_V01_IRQ_FAULT);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==, 0);

    qtest_quit(qts);
}

static void test_npu_disabled_doorbell(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_MASK), NPU_V01_IRQ_ALL);
    qtest_writel(qts, npu_reg(NPU_V01_REG_DOORBELL), 1);
    npu_test_assert_fault(qts, NPU_V01_FAULT_DISABLED, 0);

    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_STATUS), NPU_V01_IRQ_DONE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==,
                    NPU_V01_IRQ_FAULT);
    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_STATUS), NPU_V01_IRQ_FAULT);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS)) &
                    NPU_V01_STATUS_FAULT, ==, NPU_V01_STATUS_FAULT);

    qtest_quit(qts);
}

static void test_npu_truncated_package(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_minimal_image(qts);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_V01_PACKAGE_HEADER_SIZE - 1,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_PACKAGE,
                          npu_test_iova(NPU_TEST_PACKAGE_OFF));

    qtest_quit(qts);
}

static void test_npu_variant_range_overflow(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_minimal_image(qts);
    qtest_writel(qts,
                 npu_test_gpa(NPU_TEST_PACKAGE_OFF +
                              offsetof(NPUV01PackageHeader,
                                       variant_table_offset)),
                 UINT32_MAX);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_TEST_MIN_PACKAGE_BYTES,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_PACKAGE,
                          npu_test_iova(NPU_TEST_PACKAGE_OFF));

    qtest_quit(qts);
}

static void test_npu_unknown_package_abi(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_minimal_image(qts);
    qtest_writew(qts,
                 npu_test_gpa(NPU_TEST_PACKAGE_OFF +
                              offsetof(NPUV01PackageHeader, abi_major)),
                 NPU_V01_PACKAGE_ABI_MAJOR + 1);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_TEST_MIN_PACKAGE_BYTES,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_PACKAGE,
                          npu_test_iova(NPU_TEST_PACKAGE_OFF));

    qtest_quit(qts);
}

static void test_npu_unknown_context_abi(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_minimal_image(qts);
    qtest_writew(qts,
                 npu_test_gpa(NPU_TEST_CONTEXT_OFF +
                              offsetof(NPUV01LaunchContext, abi_major)),
                 NPU_V01_CONTEXT_ABI_MAJOR + 1);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_TEST_MIN_PACKAGE_BYTES,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_CONTEXT,
                          npu_test_iova(NPU_TEST_CONTEXT_OFF));

    qtest_quit(qts);
}

static void test_npu_old_context_abi(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_minimal_image(qts);
    qtest_writew(qts,
                 npu_test_gpa(NPU_TEST_CONTEXT_OFF +
                              offsetof(NPUV01LaunchContext, abi_major)),
                 1);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_TEST_MIN_PACKAGE_BYTES,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_CONTEXT,
                          npu_test_iova(NPU_TEST_CONTEXT_OFF));

    qtest_quit(qts);
}

static void test_npu_unknown_package_minor(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_minimal_image(qts);
    qtest_writew(qts,
                 npu_test_gpa(NPU_TEST_PACKAGE_OFF +
                              offsetof(NPUV01PackageHeader, abi_minor)),
                 NPU_V01_PACKAGE_ABI_MINOR + 1);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_TEST_MIN_PACKAGE_BYTES,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_PACKAGE,
                          npu_test_iova(NPU_TEST_PACKAGE_OFF));

    qtest_quit(qts);
}

static void test_npu_unknown_context_minor(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_minimal_image(qts);
    qtest_writew(qts,
                 npu_test_gpa(NPU_TEST_CONTEXT_OFF +
                              offsetof(NPUV01LaunchContext, abi_minor)),
                 NPU_V01_CONTEXT_ABI_MINOR + 1);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_TEST_MIN_PACKAGE_BYTES,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_CONTEXT,
                          npu_test_iova(NPU_TEST_CONTEXT_OFF));

    qtest_quit(qts);
}

static void test_npu_unsupported_variant(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_minimal_image(qts);
    qtest_writel(qts,
                 npu_test_gpa(NPU_TEST_VARIANT_OFF +
                              offsetof(NPUV01PackageVariant, kind)),
                 NPU_V01_VARIANT_RV32_ELF);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_TEST_MIN_PACKAGE_BYTES,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_PACKAGE,
                          npu_test_iova(NPU_TEST_PACKAGE_OFF));

    qtest_quit(qts);
}

static void test_npu_unsupported_opcode(void)
{
    QTestState *qts = npu_test_start();

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_minimal_image(qts);
    qtest_writew(qts,
                 npu_test_gpa(NPU_TEST_OPS_OFF +
                              offsetof(NPUV01FuncOp, opcode)),
                 UINT16_MAX);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    NPU_TEST_MIN_PACKAGE_BYTES,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_OPCODE, 0);

    qtest_quit(qts);
}

static void npu_test_binding_fault(uint16_t opcode, uint32_t flags,
                                   uint32_t binding_bytes,
                                   uint32_t operation_bytes,
                                   NPUV01Fault expected_fault)
{
    QTestState *qts = npu_test_start();
    uint64_t binding_iova = npu_test_iova(NPU_TEST_A_OFF);
    NPUV01FuncOp ops[] = {
        npu_test_op(opcode, 0, 0, 0, operation_bytes, 0, 0),
        npu_test_op(NPU_V01_FUNC_END, 0, 0, 0, 0, 0, 0),
    };
    NPUV01BindingDesc binding = npu_test_binding_flags(
        binding_iova, binding_bytes, flags);
    uint32_t package_bytes;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    qtest_memset(qts, npu_test_gpa(0), 0, NPU_TEST_PAGE_BYTES);
    package_bytes = npu_test_write_image(qts, ops, ARRAY_SIZE(ops),
                                         &binding, 1,
                                         NPU_TEST_CONTEXT_OFF,
                                         NPU_TEST_BINDINGS_OFF);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF), package_bytes,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, expected_fault,
                          expected_fault == NPU_V01_FAULT_BAD_CONTEXT ?
                          binding_iova : 0);

    qtest_quit(qts);
}

static void test_npu_binding_zero_flags(void)
{
    npu_test_binding_fault(NPU_V01_FUNC_DMA_LOAD, 0, 4, 4,
                           NPU_V01_FAULT_BAD_CONTEXT);
}

static void test_npu_binding_unknown_flags(void)
{
    npu_test_binding_fault(NPU_V01_FUNC_DMA_LOAD,
                           NPU_V01_BINDING_READ | BIT(31), 4, 4,
                           NPU_V01_FAULT_BAD_CONTEXT);
}

static void test_npu_binding_load_write_only(void)
{
    npu_test_binding_fault(NPU_V01_FUNC_DMA_LOAD, NPU_V01_BINDING_WRITE,
                           4, 4, NPU_V01_FAULT_BAD_OPCODE);
}

static void test_npu_binding_store_read_only(void)
{
    npu_test_binding_fault(NPU_V01_FUNC_DMA_STORE, NPU_V01_BINDING_READ,
                           4, 4, NPU_V01_FAULT_BAD_OPCODE);
}

static void test_npu_binding_view_overrun(void)
{
    npu_test_binding_fault(NPU_V01_FUNC_DMA_LOAD, NPU_V01_BINDING_READ,
                           4, 5, NPU_V01_FAULT_BAD_OPCODE);
}

static void test_npu_binding_views(void)
{
    QTestState *qts = npu_test_start();
    uint32_t input = cpu_to_le32(UINT32_C(0x44332211));
    uint32_t output[3] = {
        cpu_to_le32(NPU_TEST_OUTPUT_SENTINEL),
        cpu_to_le32(NPU_TEST_OUTPUT_SENTINEL),
        cpu_to_le32(NPU_TEST_OUTPUT_SENTINEL),
    };
    NPUV01FuncOp ops[] = {
        npu_test_op(NPU_V01_FUNC_DMA_LOAD, 0, 0, 0,
                    sizeof(input), 0, 0),
        npu_test_op(NPU_V01_FUNC_DMA_STORE, 1, 0, 0,
                    sizeof(input), 0, 0),
        npu_test_op(NPU_V01_FUNC_END, 0, 0, 0, 0, 0, 0),
    };
    NPUV01BindingDesc bindings[] = {
        npu_test_binding_flags(npu_test_iova(NPU_TEST_A_OFF) + 4,
                               sizeof(input), NPU_V01_BINDING_READ),
        npu_test_binding_flags(npu_test_iova(NPU_TEST_OUTPUT_OFF) + 4,
                               sizeof(input), NPU_V01_BINDING_WRITE),
    };
    uint32_t package_bytes;
    uint32_t status;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    qtest_memset(qts, npu_test_gpa(0), 0, NPU_TEST_PAGE_BYTES);
    package_bytes = npu_test_write_image(qts, ops, ARRAY_SIZE(ops),
                                         bindings, ARRAY_SIZE(bindings),
                                         NPU_TEST_CONTEXT_OFF,
                                         NPU_TEST_BINDINGS_OFF);
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_A_OFF) + 4, &input,
                   sizeof(input));
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_OUTPUT_OFF), output,
                   sizeof(output));
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF), package_bytes,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));

    status = npu_test_wait_terminal(qts);
    g_assert_cmphex(status & NPU_V01_STATUS_FAULT, ==, 0);
    qtest_memread(qts, npu_test_gpa(NPU_TEST_OUTPUT_OFF), output,
                  sizeof(output));
    g_assert_cmphex(le32_to_cpu(output[0]), ==, NPU_TEST_OUTPUT_SENTINEL);
    g_assert_cmphex(le32_to_cpu(output[1]), ==, le32_to_cpu(input));
    g_assert_cmphex(le32_to_cpu(output[2]), ==, NPU_TEST_OUTPUT_SENTINEL);

    qtest_quit(qts);
}

static void test_npu_binding_iova_wrap(void)
{
    QTestState *qts = npu_test_start();
    NPUV01FuncOp ops[] = {
        npu_test_op(NPU_V01_FUNC_DMA_LOAD, 0, 0, 0, 16, 0, 0),
        npu_test_op(NPU_V01_FUNC_END, 0, 0, 0, 0, 0, 0),
    };
    NPUV01BindingDesc binding = npu_test_binding(UINT64_MAX - 7, 16);
    uint32_t package_bytes;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    qtest_memset(qts, npu_test_gpa(0), 0, NPU_TEST_PAGE_BYTES);
    package_bytes = npu_test_write_image(qts, ops, ARRAY_SIZE(ops),
                                         &binding, 1,
                                         NPU_TEST_CONTEXT_OFF,
                                         NPU_TEST_BINDINGS_OFF);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF), package_bytes,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_BAD_CONTEXT,
                          UINT64_MAX - 7);

    qtest_quit(qts);
}

static void test_npu_middle_page_unmapped(void)
{
    QTestState *qts = npu_test_start();
    uint64_t buffer_iova = npu_test_iova(0x800);
    const uint32_t buffer_bytes = 0x2800;
    uint32_t output = cpu_to_le32(NPU_TEST_OUTPUT_SENTINEL);
    NPUV01FuncOp ops[] = {
        npu_test_op(NPU_V01_FUNC_DMA_LOAD, 0, 0, 0,
                    buffer_bytes, 0, 0),
        npu_test_op(NPU_V01_FUNC_DMA_STORE, 1, 0, 0,
                    sizeof(output), 0, 0),
        npu_test_op(NPU_V01_FUNC_END, 0, 0, 0, 0, 0, 0),
    };
    NPUV01BindingDesc bindings[] = {
        npu_test_binding(buffer_iova, buffer_bytes),
        npu_test_binding(npu_test_iova(NPU_TEST_OUTPUT_OFF),
                         sizeof(output)),
    };
    uint32_t package_bytes;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_map_page(qts, npu_test_iova(2 * NPU_TEST_PAGE_BYTES),
                      npu_test_gpa(2 * NPU_TEST_PAGE_BYTES));
    qtest_memset(qts, npu_test_gpa(0), 0, NPU_TEST_PAGE_BYTES);
    qtest_memset(qts, npu_test_gpa(2 * NPU_TEST_PAGE_BYTES), 0x5a,
                 NPU_TEST_PAGE_BYTES);
    package_bytes = npu_test_write_image(qts, ops, ARRAY_SIZE(ops),
                                         bindings, ARRAY_SIZE(bindings),
                                         NPU_TEST_CONTEXT_OFF,
                                         NPU_TEST_BINDINGS_OFF);
    qtest_memwrite(qts, npu_test_gpa(NPU_TEST_OUTPUT_OFF), &output,
                   sizeof(output));
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF), package_bytes,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_DMA_TRANSLATION,
                          npu_test_iova(NPU_TEST_PAGE_BYTES));
    qtest_memread(qts, npu_test_gpa(NPU_TEST_OUTPUT_OFF), &output,
                  sizeof(output));
    g_assert_cmphex(le32_to_cpu(output), ==, NPU_TEST_OUTPUT_SENTINEL);

    qtest_quit(qts);
}

static void test_npu_write_permission_fault(void)
{
    QTestState *qts = npu_test_start();
    uint64_t output_iova = npu_test_iova(NPU_TEST_OUTPUT_OFF);
    uint64_t eventq = qsmmu_space_offset(QSMMU_SPACE_NONSECURE) +
                      QSMMU_EVENTQ_BASE_ADDR;
    uint32_t event[8];
    NPUV01FuncOp ops[] = {
        npu_test_op(NPU_V01_FUNC_DMA_STORE, 0, 0, 0,
                    sizeof(uint32_t), 0, 0),
        npu_test_op(NPU_V01_FUNC_END, 0, 0, 0, 0, 0, 0),
    };
    NPUV01BindingDesc binding = npu_test_binding(output_iova,
                                                 sizeof(uint32_t));
    uint32_t package_bytes;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    qtest_memset(qts, npu_test_gpa(0), 0, NPU_TEST_PAGE_BYTES);
    qtest_memset(qts, eventq, 0, sizeof(event));
    package_bytes = npu_test_write_image(qts, ops, ARRAY_SIZE(ops),
                                         &binding, 1,
                                         NPU_TEST_CONTEXT_OFF,
                                         NPU_TEST_BINDINGS_OFF);

    /* Package/context reads remain permitted, but DMA_STORE must fault. */
    qtest_writeq(qts, npu_test_l3_pte_addr(npu_test_iova(0)),
                 (npu_test_gpa(0) & NPU_TEST_PAGE_MASK) |
                 QSMMU_LEAF_PTE_RO_MASK);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF), package_bytes,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));
    npu_test_assert_fault(qts, NPU_V01_FAULT_DMA_PERMISSION, output_iova);

    g_assert_cmphex(qtest_readl(qts, VIRT_SMMU_BASE + A_EVENTQ_PROD), ==, 1);
    qtest_memread(qts, eventq, event, sizeof(event));
    g_assert_cmphex(le32_to_cpu(event[0]) & 0xff, ==, 0x13);
    g_assert_cmphex(le32_to_cpu(event[1]), ==,
                    NPU_V01_DEFAULT_STREAM_ID);

    qtest_quit(qts);
}

static void test_npu_unmapped_iova(void)
{
    QTestState *qts = npu_test_start();
    uint64_t unmapped_iova = npu_test_iova(0) + NPU_TEST_PAGE_BYTES;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    npu_test_write_empty_context(qts);
    npu_test_launch(qts, unmapped_iova, NPU_V01_PACKAGE_HEADER_SIZE,
                    npu_test_iova(NPU_TEST_CONTEXT_OFF));

    npu_test_assert_fault(qts, NPU_V01_FAULT_DMA_TRANSLATION,
                          unmapped_iova);
    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_STATUS), NPU_V01_IRQ_FAULT);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==, 0);

    qtest_quit(qts);
}

static void test_npu_busy_doorbell(void)
{
    QTestState *qts = npu_test_start();
    uint32_t package_bytes;
    uint32_t status;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    package_bytes = npu_test_write_long_image(qts);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF),
                    package_bytes,
                    npu_test_iova(NPU_TEST_LONG_CONTEXT_OFF));

    status = qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS));
    g_assert_cmphex(status & NPU_V01_STATUS_BUSY, ==,
                    NPU_V01_STATUS_BUSY);
    qtest_writel(qts, npu_reg(NPU_V01_REG_DOORBELL), 1);
    status = qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS));
    g_assert_cmphex(status & (NPU_V01_STATUS_BUSY | NPU_V01_STATUS_FAULT),
                    ==, NPU_V01_STATUS_BUSY | NPU_V01_STATUS_FAULT);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_FAULT_CODE)), ==,
                    NPU_V01_FAULT_BUSY);

    status = npu_test_wait_not_busy(qts);
    g_assert_cmphex(status & (NPU_V01_STATUS_DONE | NPU_V01_STATUS_FAULT), ==,
                    NPU_V01_STATUS_DONE | NPU_V01_STATUS_FAULT);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_FAULT_CODE)), ==,
                    NPU_V01_FAULT_BUSY);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==,
                    NPU_V01_IRQ_DONE | NPU_V01_IRQ_FAULT);

    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_STATUS), NPU_V01_IRQ_DONE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==,
                    NPU_V01_IRQ_FAULT);
    qtest_writel(qts, npu_reg(NPU_V01_REG_IRQ_STATUS), NPU_V01_IRQ_FAULT);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==, 0);
    qtest_quit(qts);
}

static void test_npu_abort_busy(void)
{
    QTestState *qts = npu_test_start();
    uint32_t package_bytes;
    uint32_t status;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    package_bytes = npu_test_write_long_image(qts);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF), package_bytes,
                    npu_test_iova(NPU_TEST_LONG_CONTEXT_OFF));

    status = qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS));
    g_assert_cmphex(status & NPU_V01_STATUS_BUSY, ==,
                    NPU_V01_STATUS_BUSY);
    qtest_writel(qts, npu_reg(NPU_V01_REG_CONTROL),
                 NPU_V01_CONTROL_ABORT);

    status = npu_test_assert_fault(qts, NPU_V01_FAULT_ABORTED, 0);
    g_assert_cmphex(status & NPU_V01_STATUS_DONE, ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_CONTROL)), ==, 0);

    qtest_quit(qts);
}

static void test_npu_reset_busy(void)
{
    QTestState *qts = npu_test_start();
    uint32_t package_bytes;
    uint32_t status;

    if (!qts) {
        return;
    }

    npu_test_setup_smmu(qts);
    package_bytes = npu_test_write_long_image(qts);
    npu_test_launch(qts, npu_test_iova(NPU_TEST_PACKAGE_OFF), package_bytes,
                    npu_test_iova(NPU_TEST_LONG_CONTEXT_OFF));

    status = qtest_readl(qts, npu_reg(NPU_V01_REG_STATUS));
    g_assert_cmphex(status & NPU_V01_STATUS_BUSY, ==,
                    NPU_V01_STATUS_BUSY);
    qtest_writel(qts, npu_reg(NPU_V01_REG_CONTROL),
                 NPU_V01_CONTROL_RESET);

    status = npu_test_wait_not_busy(qts);
    g_assert_cmphex(status, ==, NPU_V01_STATUS_IDLE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_CONTROL)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_FAULT_CODE)), ==,
                    NPU_V01_FAULT_NONE);
    g_assert_cmphex(qtest_readl(qts, npu_reg(NPU_V01_REG_IRQ_STATUS)), ==, 0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_CYCLES_LO)), ==, 0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_DMA_BYTES_LO)), ==,
                    0);
    g_assert_cmphex(qtest_readl(qts,
                               npu_reg(NPU_V01_REG_PERF_IME_OPS_LO)), ==, 0);

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/npu-v01/registers/reset", test_npu_register_reset);
    qtest_add_func("/npu-v01/functional/int8-mma", test_npu_functional_mma);
    qtest_add_func("/npu-v01/fault/bad-package", test_npu_bad_package);
    qtest_add_func("/npu-v01/fault/disabled-doorbell",
                   test_npu_disabled_doorbell);
    qtest_add_func("/npu-v01/fault/truncated-package",
                   test_npu_truncated_package);
    qtest_add_func("/npu-v01/fault/variant-range-overflow",
                   test_npu_variant_range_overflow);
    qtest_add_func("/npu-v01/fault/unknown-package-abi",
                   test_npu_unknown_package_abi);
    qtest_add_func("/npu-v01/fault/unknown-package-minor",
                   test_npu_unknown_package_minor);
    qtest_add_func("/npu-v01/fault/unknown-context-abi",
                   test_npu_unknown_context_abi);
    qtest_add_func("/npu-v01/fault/old-context-abi",
                   test_npu_old_context_abi);
    qtest_add_func("/npu-v01/fault/unknown-context-minor",
                   test_npu_unknown_context_minor);
    qtest_add_func("/npu-v01/fault/unsupported-variant",
                   test_npu_unsupported_variant);
    qtest_add_func("/npu-v01/fault/unsupported-opcode",
                   test_npu_unsupported_opcode);
    qtest_add_func("/npu-v01/fault/binding-zero-flags",
                   test_npu_binding_zero_flags);
    qtest_add_func("/npu-v01/fault/binding-unknown-flags",
                   test_npu_binding_unknown_flags);
    qtest_add_func("/npu-v01/fault/binding-load-write-only",
                   test_npu_binding_load_write_only);
    qtest_add_func("/npu-v01/fault/binding-store-read-only",
                   test_npu_binding_store_read_only);
    qtest_add_func("/npu-v01/fault/binding-view-overrun",
                   test_npu_binding_view_overrun);
    qtest_add_func("/npu-v01/fault/binding-iova-wrap",
                   test_npu_binding_iova_wrap);
    qtest_add_func("/npu-v01/fault/middle-page-unmapped",
                   test_npu_middle_page_unmapped);
    qtest_add_func("/npu-v01/fault/write-permission",
                   test_npu_write_permission_fault);
    qtest_add_func("/npu-v01/fault/unmapped-iova", test_npu_unmapped_iova);
    qtest_add_func("/npu-v01/functional/binding-views",
                   test_npu_binding_views);
    qtest_add_func("/npu-v01/doorbell/busy-rejected",
                   test_npu_busy_doorbell);
    qtest_add_func("/npu-v01/control/abort-busy", test_npu_abort_busy);
    qtest_add_func("/npu-v01/control/reset-busy", test_npu_reset_busy);
    return g_test_run();
}
