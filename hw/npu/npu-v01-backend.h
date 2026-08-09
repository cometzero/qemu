/*
 * NPU v0.1 functional execution backend
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NPU_NPU_V01_BACKEND_H
#define HW_NPU_NPU_V01_BACKEND_H

#define NPU_V01_BACKEND_MAX_JOB_OPS       4096
#define NPU_V01_BACKEND_MAX_JOB_DMA_BYTES (64 * MiB)
#define NPU_V01_BACKEND_MAX_JOB_DMA_PAGES 32768
#define NPU_V01_BACKEND_MAX_JOB_MMA_MACS  (16 * MiB)
#define NPU_V01_BACKEND_DMA_BH_BYTES      (64 * KiB)

typedef struct NPUV01Backend NPUV01Backend;

typedef enum NPUV01BackendStatus {
    NPU_V01_BACKEND_YIELD,
    NPU_V01_BACKEND_DMA,
    NPU_V01_BACKEND_DONE,
    NPU_V01_BACKEND_FAULT,
} NPUV01BackendStatus;

typedef enum NPUV01BackendFault {
    NPU_V01_BACKEND_FAULT_NONE,
    NPU_V01_BACKEND_FAULT_BAD_PACKAGE,
    NPU_V01_BACKEND_FAULT_BAD_OPCODE,
    NPU_V01_BACKEND_FAULT_SPM_RANGE,
    NPU_V01_BACKEND_FAULT_RESOURCE_LIMIT,
} NPUV01BackendFault;

typedef struct NPUV01BackendBinding {
    uint64_t iova;
    uint32_t bytes;
    uint32_t flags;
} NPUV01BackendBinding;

typedef struct NPUV01BackendDMARequest {
    bool write;
    uint32_t spm_offset;
    uint32_t binding_index;
    uint32_t binding_offset;
    uint32_t bytes;
} NPUV01BackendDMARequest;

typedef struct NPUV01BackendResult {
    NPUV01BackendStatus status;
    NPUV01BackendFault fault;
    NPUV01BackendDMARequest dma;
    uint64_t cycles;
    uint64_t ime_ops;
} NPUV01BackendResult;

NPUV01Backend *npu_v01_backend_new(void);
void npu_v01_backend_free(NPUV01Backend *backend);
void npu_v01_backend_reset(NPUV01Backend *backend);
NPUV01BackendFault npu_v01_backend_start(
    NPUV01Backend *backend, const uint8_t *ops, uint32_t ops_bytes,
    uint8_t *spm, const NPUV01BackendBinding *bindings,
    uint16_t binding_count);
NPUV01BackendResult npu_v01_backend_step(NPUV01Backend *backend);
void npu_v01_backend_dma_complete(NPUV01Backend *backend);

#endif /* HW_NPU_NPU_V01_BACKEND_H */
