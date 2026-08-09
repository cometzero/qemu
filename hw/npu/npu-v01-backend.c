/*
 * NPU v0.1 functional execution backend
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

#include "hw/npu/npu-v01.h"
#include "npu-v01-backend.h"
#include "qemu/bswap.h"

#define NPU_V01_BACKEND_OPS_PER_BH 64
#define NPU_V01_BACKEND_MACS_PER_BH (64 * KiB)

typedef struct NPUV01BackendMMA {
    bool active;
    uint32_t dst;
    uint32_t src0;
    uint32_t src1;
    uint32_t m;
    uint32_t n;
    uint32_t k;
    uint64_t output_index;
    uint32_t inner;
    int64_t accumulator;
    uint64_t macs;
    uint64_t progress;
} NPUV01BackendMMA;

struct NPUV01Backend {
    const uint8_t *ops;
    uint32_t ops_bytes;
    uint32_t op_offset;
    uint32_t ops_completed;
    uint64_t dma_bytes;
    uint64_t mma_macs;
    uint8_t *spm;
    bool waiting_dma;
    NPUV01BackendMMA mma;
};

static bool npu_v01_backend_range_valid(uint64_t offset, uint64_t bytes,
                                        uint64_t limit)
{
    return offset <= limit && bytes <= limit - offset;
}

static bool npu_v01_backend_mul_u64(uint64_t a, uint64_t b,
                                    uint64_t *result)
{
    if (a && b > UINT64_MAX / a) {
        return false;
    }
    *result = a * b;
    return true;
}

static bool npu_v01_backend_add_u64(uint64_t a, uint64_t b,
                                    uint64_t *result)
{
    if (b > UINT64_MAX - a) {
        return false;
    }
    *result = a + b;
    return true;
}

static bool npu_v01_backend_ranges_overlap(uint64_t first,
                                           uint64_t first_bytes,
                                           uint64_t second,
                                           uint64_t second_bytes)
{
    return first_bytes && second_bytes &&
           first < second + second_bytes && second < first + first_bytes;
}

static NPUV01BackendResult
npu_v01_backend_fault(NPUV01BackendFault fault)
{
    return (NPUV01BackendResult) {
        .status = NPU_V01_BACKEND_FAULT,
        .fault = fault,
    };
}

static void npu_v01_backend_advance(NPUV01Backend *backend)
{
    backend->op_offset += NPU_V01_FUNC_OP_SIZE;
    backend->ops_completed++;
}

static NPUV01BackendFault npu_v01_backend_validate_mma(
    uint32_t dst, uint32_t src0, uint32_t src1, uint32_t m, uint32_t n,
    uint32_t k, uint64_t *macs_out)
{
    uint64_t a_bytes;
    uint64_t b_bytes;
    uint64_t output_elements;
    uint64_t output_bytes;
    uint64_t macs;

    if (!m || !n || !k || k > INT32_MAX / (128 * 128) ||
        !npu_v01_backend_mul_u64(m, k, &a_bytes) ||
        !npu_v01_backend_mul_u64(k, n, &b_bytes) ||
        !npu_v01_backend_mul_u64(m, n, &output_elements) ||
        !npu_v01_backend_mul_u64(output_elements, sizeof(uint32_t),
                                 &output_bytes) ||
        !npu_v01_backend_mul_u64(output_elements, k, &macs)) {
        return NPU_V01_BACKEND_FAULT_BAD_OPCODE;
    }
    if (!npu_v01_backend_range_valid(src0, a_bytes, NPU_V01_SPM_BYTES) ||
        !npu_v01_backend_range_valid(src1, b_bytes, NPU_V01_SPM_BYTES) ||
        !npu_v01_backend_range_valid(dst, output_bytes,
                                     NPU_V01_SPM_BYTES)) {
        return NPU_V01_BACKEND_FAULT_SPM_RANGE;
    }
    if (npu_v01_backend_ranges_overlap(dst, output_bytes, src0, a_bytes) ||
        npu_v01_backend_ranges_overlap(dst, output_bytes, src1, b_bytes)) {
        return NPU_V01_BACKEND_FAULT_BAD_OPCODE;
    }

    *macs_out = macs;
    return NPU_V01_BACKEND_FAULT_NONE;
}

static NPUV01BackendFault
npu_v01_backend_start_mma(NPUV01Backend *backend, uint32_t dst,
                          uint32_t src0, uint32_t src1, uint32_t m,
                          uint32_t n, uint32_t k)
{
    NPUV01BackendMMA *mma = &backend->mma;
    NPUV01BackendFault fault;
    uint64_t macs;

    fault = npu_v01_backend_validate_mma(dst, src0, src1, m, n, k, &macs);
    if (fault != NPU_V01_BACKEND_FAULT_NONE) {
        return fault;
    }
    if (macs > NPU_V01_BACKEND_MAX_JOB_MMA_MACS - backend->mma_macs) {
        return NPU_V01_BACKEND_FAULT_RESOURCE_LIMIT;
    }

    *mma = (NPUV01BackendMMA) {
        .active = true,
        .dst = dst,
        .src0 = src0,
        .src1 = src1,
        .m = m,
        .n = n,
        .k = k,
        .macs = macs,
    };
    backend->mma_macs += macs;
    return NPU_V01_BACKEND_FAULT_NONE;
}

static NPUV01BackendFault npu_v01_backend_validate_dma(
    const NPUV01BackendBinding *bindings, uint16_t binding_count,
    uint32_t spm_offset, uint32_t binding_index, uint32_t binding_offset,
    uint32_t bytes, bool write, uint64_t *pages_out)
{
    uint64_t iova;
    uint32_t required_flag = write ? NPU_V01_BINDING_WRITE :
                                     NPU_V01_BINDING_READ;

    if (!npu_v01_backend_range_valid(spm_offset, bytes,
                                     NPU_V01_SPM_BYTES)) {
        return NPU_V01_BACKEND_FAULT_SPM_RANGE;
    }
    if (binding_index >= binding_count ||
        !(bindings[binding_index].flags & required_flag) ||
        !npu_v01_backend_range_valid(binding_offset, bytes,
                                     bindings[binding_index].bytes) ||
        !npu_v01_backend_add_u64(bindings[binding_index].iova,
                                 binding_offset, &iova) ||
        (bytes && iova > UINT64_MAX - (bytes - 1))) {
        return NPU_V01_BACKEND_FAULT_BAD_OPCODE;
    }

    *pages_out = bytes ?
        DIV_ROUND_UP((iova & (4 * KiB - 1)) + bytes, 4 * KiB) : 0;
    return NPU_V01_BACKEND_FAULT_NONE;
}

static NPUV01BackendFault npu_v01_backend_preflight(
    const uint8_t *ops, uint32_t ops_bytes,
    const NPUV01BackendBinding *bindings, uint16_t binding_count)
{
    uint64_t dma_bytes = 0;
    uint64_t dma_pages = 0;
    uint64_t mma_macs = 0;
    uint32_t op_count = 0;

    for (uint32_t offset = 0; offset < ops_bytes;
         offset += NPU_V01_FUNC_OP_SIZE) {
        const uint8_t *op = ops + offset;
        uint16_t opcode = lduw_le_p(op);
        uint16_t flags = lduw_le_p(op + 2);
        uint32_t dst = ldl_le_p(op + 4);
        uint32_t src0 = ldl_le_p(op + 8);
        uint32_t src1 = ldl_le_p(op + 12);
        uint32_t arg0 = ldl_le_p(op + 16);
        uint32_t arg1 = ldl_le_p(op + 20);
        uint32_t arg2 = ldl_le_p(op + 24);
        uint32_t arg3 = ldl_le_p(op + 28);
        NPUV01BackendFault fault;
        uint64_t amount;

        if (++op_count > NPU_V01_BACKEND_MAX_JOB_OPS) {
            return NPU_V01_BACKEND_FAULT_RESOURCE_LIMIT;
        }
        if (flags || arg3) {
            return NPU_V01_BACKEND_FAULT_BAD_OPCODE;
        }

        switch (opcode) {
        case NPU_V01_FUNC_END:
            return (dst || src0 || src1 || arg0 || arg1 || arg2) ?
                NPU_V01_BACKEND_FAULT_BAD_OPCODE :
                NPU_V01_BACKEND_FAULT_NONE;
        case NPU_V01_FUNC_DMA_LOAD:
            if (arg1 || arg2) {
                return NPU_V01_BACKEND_FAULT_BAD_OPCODE;
            }
            fault = npu_v01_backend_validate_dma(
                bindings, binding_count, dst, src0, src1, arg0, false,
                &amount);
            break;
        case NPU_V01_FUNC_DMA_STORE:
            if (arg1 || arg2) {
                return NPU_V01_BACKEND_FAULT_BAD_OPCODE;
            }
            fault = npu_v01_backend_validate_dma(
                bindings, binding_count, src0, dst, src1, arg0, true,
                &amount);
            break;
        case NPU_V01_FUNC_IME_MMA_I8:
            fault = npu_v01_backend_validate_mma(dst, src0, src1, arg0,
                                                 arg1, arg2, &amount);
            if (fault != NPU_V01_BACKEND_FAULT_NONE) {
                return fault;
            }
            if (amount > NPU_V01_BACKEND_MAX_JOB_MMA_MACS - mma_macs) {
                return NPU_V01_BACKEND_FAULT_RESOURCE_LIMIT;
            }
            mma_macs += amount;
            continue;
        case NPU_V01_FUNC_SPM_COPY:
        case NPU_V01_FUNC_RVV_EWISE:
        case NPU_V01_FUNC_RVV_REDUCE:
        case NPU_V01_FUNC_BARRIER:
        default:
            return NPU_V01_BACKEND_FAULT_BAD_OPCODE;
        }

        if (fault != NPU_V01_BACKEND_FAULT_NONE) {
            return fault;
        }
        if (arg0 > NPU_V01_BACKEND_MAX_JOB_DMA_BYTES - dma_bytes ||
            amount > NPU_V01_BACKEND_MAX_JOB_DMA_PAGES - dma_pages) {
            return NPU_V01_BACKEND_FAULT_RESOURCE_LIMIT;
        }
        dma_bytes += arg0;
        dma_pages += amount;
    }

    return NPU_V01_BACKEND_FAULT_BAD_PACKAGE;
}

static bool npu_v01_backend_step_mma(NPUV01Backend *backend,
                                     NPUV01BackendResult *result)
{
    NPUV01BackendMMA *mma = &backend->mma;
    uint64_t old_progress = mma->progress;
    uint64_t step_macs = MIN(mma->macs - mma->progress,
                             (uint64_t)NPU_V01_BACKEND_MACS_PER_BH);

    for (uint64_t i = 0; i < step_macs; i++) {
        uint64_t row = mma->output_index / mma->n;
        uint64_t column = mma->output_index % mma->n;
        int8_t a = backend->spm[mma->src0 + row * mma->k + mma->inner];
        int8_t b = backend->spm[mma->src1 +
                                (uint64_t)mma->inner * mma->n + column];

        mma->accumulator += (int32_t)a * b;
        mma->inner++;
        mma->progress++;
        if (mma->inner == mma->k) {
            stl_le_p(backend->spm + mma->dst +
                     mma->output_index * sizeof(uint32_t),
                     (uint32_t)mma->accumulator);
            mma->output_index++;
            mma->inner = 0;
            mma->accumulator = 0;
        }
    }

    result->ime_ops += step_macs;
    result->cycles += DIV_ROUND_UP(mma->progress, 128) -
                      DIV_ROUND_UP(old_progress, 128);
    if (mma->progress != mma->macs) {
        return false;
    }

    mma->active = false;
    npu_v01_backend_advance(backend);
    return true;
}

static NPUV01BackendResult
npu_v01_backend_dma(NPUV01Backend *backend, bool write, uint32_t spm_offset,
                    uint32_t binding_index, uint32_t binding_offset,
                    uint32_t bytes)
{
    if (!npu_v01_backend_range_valid(spm_offset, bytes,
                                     NPU_V01_SPM_BYTES)) {
        return npu_v01_backend_fault(NPU_V01_BACKEND_FAULT_SPM_RANGE);
    }
    if (bytes > NPU_V01_BACKEND_MAX_JOB_DMA_BYTES - backend->dma_bytes) {
        return npu_v01_backend_fault(
            NPU_V01_BACKEND_FAULT_RESOURCE_LIMIT);
    }

    backend->dma_bytes += bytes;
    backend->waiting_dma = true;
    return (NPUV01BackendResult) {
        .status = NPU_V01_BACKEND_DMA,
        .dma = {
            .write = write,
            .spm_offset = spm_offset,
            .binding_index = binding_index,
            .binding_offset = binding_offset,
            .bytes = bytes,
        },
    };
}

NPUV01Backend *npu_v01_backend_new(void)
{
    return g_new0(NPUV01Backend, 1);
}

void npu_v01_backend_free(NPUV01Backend *backend)
{
    g_free(backend);
}

void npu_v01_backend_reset(NPUV01Backend *backend)
{
    memset(backend, 0, sizeof(*backend));
}

NPUV01BackendFault npu_v01_backend_start(
    NPUV01Backend *backend, const uint8_t *ops, uint32_t ops_bytes,
    uint8_t *spm, const NPUV01BackendBinding *bindings,
    uint16_t binding_count)
{
    NPUV01BackendFault fault;

    npu_v01_backend_reset(backend);
    fault = npu_v01_backend_preflight(ops, ops_bytes, bindings,
                                      binding_count);
    if (fault != NPU_V01_BACKEND_FAULT_NONE) {
        return fault;
    }
    backend->ops = ops;
    backend->ops_bytes = ops_bytes;
    backend->spm = spm;
    return NPU_V01_BACKEND_FAULT_NONE;
}

NPUV01BackendResult npu_v01_backend_step(NPUV01Backend *backend)
{
    NPUV01BackendResult result = {
        .status = NPU_V01_BACKEND_YIELD,
    };
    unsigned int budget = NPU_V01_BACKEND_OPS_PER_BH;

    if (backend->waiting_dma) {
        return npu_v01_backend_fault(NPU_V01_BACKEND_FAULT_BAD_OPCODE);
    }

    while (budget--) {
        const uint8_t *op;
        uint16_t opcode;
        uint16_t flags;
        uint32_t dst;
        uint32_t src0;
        uint32_t src1;
        uint32_t arg0;
        uint32_t arg1;
        uint32_t arg2;
        uint32_t arg3;
        NPUV01BackendFault fault;

        if (backend->mma.active) {
            if (!npu_v01_backend_step_mma(backend, &result)) {
                return result;
            }
            continue;
        }
        if (backend->ops_completed >= NPU_V01_BACKEND_MAX_JOB_OPS) {
            return npu_v01_backend_fault(
                NPU_V01_BACKEND_FAULT_RESOURCE_LIMIT);
        }
        if (backend->op_offset >= backend->ops_bytes) {
            return npu_v01_backend_fault(
                NPU_V01_BACKEND_FAULT_BAD_PACKAGE);
        }

        op = backend->ops + backend->op_offset;
        opcode = lduw_le_p(op);
        flags = lduw_le_p(op + 2);
        dst = ldl_le_p(op + 4);
        src0 = ldl_le_p(op + 8);
        src1 = ldl_le_p(op + 12);
        arg0 = ldl_le_p(op + 16);
        arg1 = ldl_le_p(op + 20);
        arg2 = ldl_le_p(op + 24);
        arg3 = ldl_le_p(op + 28);

        if (flags || arg3) {
            return npu_v01_backend_fault(
                NPU_V01_BACKEND_FAULT_BAD_OPCODE);
        }

        switch (opcode) {
        case NPU_V01_FUNC_END:
            if (dst || src0 || src1 || arg0 || arg1 || arg2) {
                return npu_v01_backend_fault(
                    NPU_V01_BACKEND_FAULT_BAD_OPCODE);
            }
            result.status = NPU_V01_BACKEND_DONE;
            return result;
        case NPU_V01_FUNC_DMA_LOAD: {
            NPUV01BackendResult dma_result;

            if (arg1 || arg2) {
                return npu_v01_backend_fault(
                    NPU_V01_BACKEND_FAULT_BAD_OPCODE);
            }
            dma_result = npu_v01_backend_dma(backend, false, dst, src0,
                                             src1, arg0);
            dma_result.cycles += result.cycles;
            dma_result.ime_ops += result.ime_ops;
            return dma_result;
        }
        case NPU_V01_FUNC_DMA_STORE: {
            NPUV01BackendResult dma_result;

            if (arg1 || arg2) {
                return npu_v01_backend_fault(
                    NPU_V01_BACKEND_FAULT_BAD_OPCODE);
            }
            dma_result = npu_v01_backend_dma(backend, true, src0, dst,
                                             src1, arg0);
            dma_result.cycles += result.cycles;
            dma_result.ime_ops += result.ime_ops;
            return dma_result;
        }
        case NPU_V01_FUNC_IME_MMA_I8:
            fault = npu_v01_backend_start_mma(backend, dst, src0, src1,
                                              arg0, arg1, arg2);
            if (fault != NPU_V01_BACKEND_FAULT_NONE) {
                return npu_v01_backend_fault(fault);
            }
            if (!npu_v01_backend_step_mma(backend, &result)) {
                return result;
            }
            break;
        case NPU_V01_FUNC_SPM_COPY:
        case NPU_V01_FUNC_RVV_EWISE:
        case NPU_V01_FUNC_RVV_REDUCE:
        case NPU_V01_FUNC_BARRIER:
        default:
            return npu_v01_backend_fault(
                NPU_V01_BACKEND_FAULT_BAD_OPCODE);
        }
    }

    return result;
}

void npu_v01_backend_dma_complete(NPUV01Backend *backend)
{
    assert(backend->waiting_dma);
    backend->waiting_dma = false;
    npu_v01_backend_advance(backend);
}
