/*
 * NPU v0.1 functional device
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NPU_NPU_V01_H
#define HW_NPU_NPU_V01_H

#include "hw/core/sysbus.h"
#include "qemu/bitops.h"
#include "qemu/compiler.h"
#include "qemu/units.h"

#define TYPE_NPU_V01 "npu-v01"
OBJECT_DECLARE_SIMPLE_TYPE(NPUV01State, NPU_V01)

#define NPU_V01_MMIO_SIZE                  0x10000
#define NPU_V01_SPM_BYTES                  (2 * MiB)
#define NPU_V01_DEFAULT_STREAM_ID          0x100

#define NPU_V01_REG_DEVICE_ID              0x0000
#define NPU_V01_REG_CAP0                   0x0004
#define NPU_V01_REG_CAP1                   0x0008
#define NPU_V01_REG_CONTROL                0x0010
#define NPU_V01_REG_STATUS                 0x0014
#define NPU_V01_REG_KERNEL_IOVA_LO         0x0020
#define NPU_V01_REG_KERNEL_IOVA_HI         0x0024
#define NPU_V01_REG_KERNEL_BYTES           0x0028
#define NPU_V01_REG_CONTEXT_IOVA_LO        0x0030
#define NPU_V01_REG_CONTEXT_IOVA_HI        0x0034
#define NPU_V01_REG_HART_MASK              0x0038
#define NPU_V01_REG_DOORBELL               0x0040
#define NPU_V01_REG_IRQ_STATUS             0x0050
#define NPU_V01_REG_IRQ_MASK               0x0054
#define NPU_V01_REG_FAULT_CODE             0x0060
#define NPU_V01_REG_FAULT_IOVA_LO          0x0068
#define NPU_V01_REG_FAULT_IOVA_HI          0x006c
#define NPU_V01_REG_PERF_CYCLES_LO         0x0100
#define NPU_V01_REG_PERF_CYCLES_HI         0x0104
#define NPU_V01_REG_PERF_DMA_BYTES_LO      0x0108
#define NPU_V01_REG_PERF_DMA_BYTES_HI      0x010c
#define NPU_V01_REG_PERF_IME_OPS_LO        0x0110
#define NPU_V01_REG_PERF_IME_OPS_HI        0x0114
#define NPU_V01_REG_PERF_STALLS_LO         0x0118
#define NPU_V01_REG_PERF_STALLS_HI         0x011c

#define NPU_V01_DEVICE_ID_VALUE            0x00010001

#define NPU_V01_CAP0_HART_COUNT_MASK       0xff
#define NPU_V01_CAP0_HART_COUNT            2
#define NPU_V01_CAP0_RVV256                BIT(8)
#define NPU_V01_CAP0_IME                   BIT(9)
#define NPU_V01_CAP0_VALUE                 (NPU_V01_CAP0_HART_COUNT | \
                                             NPU_V01_CAP0_RVV256 | \
                                             NPU_V01_CAP0_IME)

#define NPU_V01_CAP1_SPM_MIB_MASK          0xff
#define NPU_V01_CAP1_SPM_MIB               2
#define NPU_V01_CAP1_DMA_CHANNELS_SHIFT    8
#define NPU_V01_CAP1_DMA_CHANNELS          3
#define NPU_V01_CAP1_BARRIERS_SHIFT        16
#define NPU_V01_CAP1_BARRIERS              8
#define NPU_V01_CAP1_VALUE                 \
    (NPU_V01_CAP1_SPM_MIB | \
     (NPU_V01_CAP1_DMA_CHANNELS << NPU_V01_CAP1_DMA_CHANNELS_SHIFT) | \
     (NPU_V01_CAP1_BARRIERS << NPU_V01_CAP1_BARRIERS_SHIFT))

#define NPU_V01_CONTROL_ENABLE             BIT(0)
#define NPU_V01_CONTROL_RESET              BIT(1)
#define NPU_V01_CONTROL_ABORT              BIT(2)

#define NPU_V01_STATUS_IDLE                BIT(0)
#define NPU_V01_STATUS_BUSY                BIT(1)
#define NPU_V01_STATUS_DONE                BIT(2)
#define NPU_V01_STATUS_FAULT               BIT(3)

#define NPU_V01_IRQ_DONE                   BIT(0)
#define NPU_V01_IRQ_FAULT                  BIT(1)
#define NPU_V01_IRQ_ALL                    (NPU_V01_IRQ_DONE | \
                                             NPU_V01_IRQ_FAULT)

typedef enum NPUV01Fault {
    NPU_V01_FAULT_NONE = 0,
    NPU_V01_FAULT_DISABLED = 1,
    NPU_V01_FAULT_BUSY = 2,
    NPU_V01_FAULT_BAD_PACKAGE = 3,
    NPU_V01_FAULT_BAD_CONTEXT = 4,
    NPU_V01_FAULT_BAD_OPCODE = 5,
    NPU_V01_FAULT_SPM_RANGE = 6,
    NPU_V01_FAULT_DMA_TRANSLATION = 7,
    NPU_V01_FAULT_DMA_PERMISSION = 8,
    NPU_V01_FAULT_ABORTED = 9,
    NPU_V01_FAULT_RESOURCE_LIMIT = 10,
} NPUV01Fault;

#define NPU_V01_PACKAGE_MAGIC              0x474b504e
#define NPU_V01_PACKAGE_ABI_MAJOR          1
#define NPU_V01_PACKAGE_ABI_MINOR          0
#define NPU_V01_CONTEXT_ABI_MAJOR          2
#define NPU_V01_CONTEXT_ABI_MINOR          0
#define NPU_V01_MAX_PACKAGE_BYTES          MiB
#define NPU_V01_MAX_VARIANTS               64
#define NPU_V01_MAX_BINDINGS               256
#define NPU_V01_MAX_MMA_MACS               (16 * MiB)

#define NPU_V01_VARIANT_FUNC_OPS           1
#define NPU_V01_VARIANT_RV32_ELF           2
#define NPU_V01_VARIANT_RTL_METADATA       3

#define NPU_V01_BINDING_READ               BIT(0)
#define NPU_V01_BINDING_WRITE              BIT(1)
#define NPU_V01_BINDING_FLAGS              (NPU_V01_BINDING_READ | \
                                             NPU_V01_BINDING_WRITE)

#define NPU_V01_FUNC_FEATURE_DMA           BIT(0)
#define NPU_V01_FUNC_FEATURE_IME_I8        BIT(1)
#define NPU_V01_FUNC_FEATURES              (NPU_V01_FUNC_FEATURE_DMA | \
                                             NPU_V01_FUNC_FEATURE_IME_I8)

/*
 * The functional representation uses fixed-size, little-endian operations.
 * DMA_LOAD:  dst=SPM offset, src0=binding, src1=binding offset, arg0=bytes.
 * DMA_STORE: dst=binding, src0=SPM offset, src1=binding offset, arg0=bytes.
 * IME_MMA_I8: dst/src0/src1 are SPM offsets; arg0/arg1/arg2 are M/N/K.
 * The MMA result is a row-major M x N array of little-endian int32 values.
 */
typedef enum NPUV01FuncOpcode {
    NPU_V01_FUNC_END = 0,
    NPU_V01_FUNC_DMA_LOAD = 1,
    NPU_V01_FUNC_DMA_STORE = 2,
    NPU_V01_FUNC_IME_MMA_I8 = 3,
    NPU_V01_FUNC_SPM_COPY = 4,
    NPU_V01_FUNC_RVV_EWISE = 5,
    NPU_V01_FUNC_RVV_REDUCE = 6,
    NPU_V01_FUNC_BARRIER = 7,
} NPUV01FuncOpcode;

typedef struct QEMU_PACKED NPUV01PackageHeader {
    uint32_t magic;
    uint16_t abi_major;
    uint16_t abi_minor;
    uint32_t flags;
    uint32_t variant_count;
    uint32_t variant_table_offset;
    uint32_t metadata_offset;
    uint32_t total_bytes;
} NPUV01PackageHeader;

typedef struct QEMU_PACKED NPUV01PackageVariant {
    uint32_t kind;
    uint32_t required_features;
    uint32_t offset;
    uint32_t bytes;
    uint32_t entry;
    uint32_t reserved[3];
} NPUV01PackageVariant;

typedef struct QEMU_PACKED NPUV01BindingDesc {
    uint32_t iova_lo;
    uint32_t iova_hi;
    uint32_t bytes;
    uint32_t flags;
} NPUV01BindingDesc;

typedef struct QEMU_PACKED NPUV01LaunchContext {
    uint16_t abi_major;
    uint16_t abi_minor;
    uint16_t binding_count;
    uint16_t scalar_count;
    uint32_t bindings_iova_lo;
    uint32_t bindings_iova_hi;
    uint32_t scalars_iova_lo;
    uint32_t scalars_iova_hi;
    uint32_t workgroup_x;
    uint32_t workgroup_y;
    uint32_t workgroup_z;
    uint32_t flags;
} NPUV01LaunchContext;

typedef struct QEMU_PACKED NPUV01FuncOp {
    uint16_t opcode;
    uint16_t flags;
    uint32_t dst;
    uint32_t src0;
    uint32_t src1;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t arg3;
} NPUV01FuncOp;

#define NPU_V01_PACKAGE_HEADER_SIZE        28
#define NPU_V01_PACKAGE_VARIANT_SIZE       32
#define NPU_V01_BINDING_DESC_SIZE          16
#define NPU_V01_LAUNCH_CONTEXT_SIZE        40
#define NPU_V01_FUNC_OP_SIZE               32

#endif /* HW_NPU_NPU_V01_H */
