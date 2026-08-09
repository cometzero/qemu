/*
 * NPU v0.1 functional device
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

#include "hw/arm/arm-security.h"
#include "hw/arm/smmu-stream.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/npu/npu-v01.h"
#include "migration/vmstate.h"
#include "npu-v01-backend.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "system/dma.h"
#include "trace.h"

#define NPU_V01_DMA_PAGE_BYTES (4 * KiB)
#define NPU_V01_HART_MASK ((1U << NPU_V01_CAP0_HART_COUNT) - 1)

typedef enum NPUV01JobPhase {
    NPU_V01_JOB_NONE,
    NPU_V01_JOB_FETCH_PACKAGE,
    NPU_V01_JOB_FETCH_CONTEXT,
    NPU_V01_JOB_FETCH_BINDINGS,
    NPU_V01_JOB_EXECUTE,
    NPU_V01_JOB_EXEC_DMA,
} NPUV01JobPhase;

typedef struct NPUV01Transfer {
    bool active;
    bool write;
    bool account_perf;
    uint64_t iova;
    uint64_t bytes;
    uint64_t done;
    uint8_t *buf;
} NPUV01Transfer;

struct NPUV01State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq[2];
    SMMUState *smmu;
    SMMUStream *stream;
    AddressSpace *dma_as;
    uint32_t stream_id;
    QEMUBH *launch_bh;
    QEMUTimer *continue_timer;
    NPUV01Backend *backend;
    uint8_t *spm;

    uint32_t control;
    uint32_t status;
    uint64_t kernel_iova;
    uint32_t kernel_bytes;
    uint64_t context_iova;
    uint32_t hart_mask;
    uint32_t irq_status;
    uint32_t irq_mask;
    uint32_t fault_code;
    uint64_t fault_iova;
    uint64_t perf_cycles;
    uint64_t perf_dma_bytes;
    uint64_t perf_ime_ops;
    uint64_t perf_stalls;

    uint64_t launch_kernel_iova;
    uint32_t launch_kernel_bytes;
    uint64_t launch_context_iova;
    uint64_t generation;
    uint64_t launch_generation;

    NPUV01JobPhase job_phase;
    NPUV01Transfer transfer;
    uint8_t *job_package;
    const uint8_t *job_ops;
    uint32_t job_ops_bytes;
    uint8_t job_context[NPU_V01_LAUNCH_CONTEXT_SIZE];
    uint8_t *job_raw_bindings;
    NPUV01BackendBinding *job_bindings;
    uint16_t job_binding_count;
    uint64_t job_bindings_iova;
};

QEMU_BUILD_BUG_ON(sizeof(NPUV01PackageHeader) !=
                  NPU_V01_PACKAGE_HEADER_SIZE);
QEMU_BUILD_BUG_ON(sizeof(NPUV01PackageVariant) !=
                  NPU_V01_PACKAGE_VARIANT_SIZE);
QEMU_BUILD_BUG_ON(sizeof(NPUV01BindingDesc) !=
                  NPU_V01_BINDING_DESC_SIZE);
QEMU_BUILD_BUG_ON(sizeof(NPUV01LaunchContext) !=
                  NPU_V01_LAUNCH_CONTEXT_SIZE);
QEMU_BUILD_BUG_ON(sizeof(NPUV01FuncOp) != NPU_V01_FUNC_OP_SIZE);

static void npu_v01_clear_job(NPUV01State *s);

static MemTxAttrs npu_v01_dma_attrs(void)
{
    return (MemTxAttrs) {
        .secure = false,
        .space = ARMSS_NonSecure,
        .memory = true,
    };
}

static bool npu_v01_range_valid(uint64_t offset, uint64_t bytes,
                                uint64_t limit)
{
    return offset <= limit && bytes <= limit - offset;
}

static bool npu_v01_add_u64(uint64_t a, uint64_t b, uint64_t *result)
{
    if (b > UINT64_MAX - a) {
        return false;
    }
    *result = a + b;
    return true;
}

static uint64_t npu_v01_ldq_pair(const uint8_t *p)
{
    return ldq_le_p(p);
}

static void npu_v01_update_irqs(NPUV01State *s)
{
    qemu_set_irq(s->irq[0], !!(s->irq_status & s->irq_mask &
                               NPU_V01_IRQ_DONE));
    qemu_set_irq(s->irq[1], !!(s->irq_status & s->irq_mask &
                               NPU_V01_IRQ_FAULT));
}

static void npu_v01_fail(NPUV01State *s, NPUV01Fault code, uint64_t iova)
{
    npu_v01_clear_job(s);
    s->status = NPU_V01_STATUS_IDLE | NPU_V01_STATUS_FAULT;
    s->fault_code = code;
    s->fault_iova = iova;
    s->irq_status |= NPU_V01_IRQ_FAULT;
    s->perf_stalls++;
    npu_v01_update_irqs(s);
    trace_npu_v01_fault(code, iova, s->status);
}

static void npu_v01_dma_fail(NPUV01State *s, uint64_t attempted_iova)
{
    uint64_t fault_iova = attempted_iova;
    SMMUStreamFault fault = arm_smmu_stream_last_fault(s->stream,
                                                       &fault_iova);

    npu_v01_fail(s,
                 fault == SMMU_STREAM_FAULT_PERMISSION ?
                 NPU_V01_FAULT_DMA_PERMISSION :
                 NPU_V01_FAULT_DMA_TRANSLATION,
                 fault == SMMU_STREAM_FAULT_NONE ? attempted_iova :
                 fault_iova);
}

static bool npu_v01_dma_rw(NPUV01State *s, uint64_t iova, void *buf,
                           uint64_t bytes, bool write)
{
    uint64_t start_iova = iova;
    uint64_t total_bytes = bytes;
    uint8_t *p = buf;
    uint8_t bounce[NPU_V01_DMA_PAGE_BYTES];

    if (bytes && iova > UINT64_MAX - (bytes - 1)) {
        if (write) {
            trace_npu_v01_dma_write(start_iova, total_bytes, false);
        } else {
            trace_npu_v01_dma_read(start_iova, total_bytes, false);
        }
        npu_v01_fail(s, NPU_V01_FAULT_DMA_TRANSLATION, iova);
        return false;
    }

    while (bytes) {
        uint64_t page_left = NPU_V01_DMA_PAGE_BYTES -
                             (iova & (NPU_V01_DMA_PAGE_BYTES - 1));
        uint64_t chunk = MIN(bytes, page_left);
        MemTxResult result;

        if (write) {
            result = dma_memory_write(s->dma_as, iova, p, chunk,
                                      npu_v01_dma_attrs());
        } else {
            result = dma_memory_read(s->dma_as, iova, bounce, chunk,
                                     npu_v01_dma_attrs());
            if (result == MEMTX_OK) {
                memcpy(p, bounce, chunk);
            }
        }
        if (result != MEMTX_OK) {
            if (write) {
                trace_npu_v01_dma_write(start_iova, total_bytes, false);
            } else {
                trace_npu_v01_dma_read(start_iova, total_bytes, false);
            }
            npu_v01_dma_fail(s, iova);
            return false;
        }

        bytes -= chunk;
        p += chunk;
        if (bytes) {
            iova += chunk;
        }
    }

    if (write) {
        trace_npu_v01_dma_write(start_iova, total_bytes, true);
    } else {
        trace_npu_v01_dma_read(start_iova, total_bytes, true);
    }
    return true;
}

static void npu_v01_transfer_start(NPUV01State *s, uint64_t iova,
                                   uint8_t *buf, uint64_t bytes, bool write,
                                   bool account_perf)
{
    s->transfer = (NPUV01Transfer) {
        .active = bytes != 0,
        .write = write,
        .account_perf = account_perf,
        .iova = iova,
        .bytes = bytes,
        .buf = buf,
    };
}

static bool npu_v01_transfer_progress(NPUV01State *s)
{
    NPUV01Transfer *transfer = &s->transfer;
    uint64_t current_iova;
    uint64_t remaining = transfer->bytes - transfer->done;
    uint64_t bytes = MIN(remaining,
                         (uint64_t)NPU_V01_BACKEND_DMA_BH_BYTES);

    if (!npu_v01_add_u64(transfer->iova, transfer->done, &current_iova)) {
        npu_v01_fail(s, NPU_V01_FAULT_DMA_TRANSLATION, transfer->iova);
        return false;
    }
    if (!npu_v01_dma_rw(s, current_iova,
                        transfer->buf + transfer->done, bytes,
                        transfer->write)) {
        return false;
    }
    transfer->done += bytes;
    if (transfer->account_perf) {
        s->perf_dma_bytes += bytes;
        s->perf_cycles += DIV_ROUND_UP(bytes, 16);
    }
    if (transfer->done == transfer->bytes) {
        transfer->active = false;
    }
    return true;
}

static void npu_v01_clear_job(NPUV01State *s)
{
    if (s->backend) {
        npu_v01_backend_reset(s->backend);
    }
    g_clear_pointer(&s->job_package, g_free);
    g_clear_pointer(&s->job_raw_bindings, g_free);
    g_clear_pointer(&s->job_bindings, g_free);
    s->job_ops = NULL;
    s->job_ops_bytes = 0;
    s->job_binding_count = 0;
    s->job_bindings_iova = 0;
    s->job_phase = NPU_V01_JOB_NONE;
    s->transfer = (NPUV01Transfer) { 0 };
}

static bool npu_v01_parse_package(NPUV01State *s)
{
    const uint8_t *package = s->job_package;
    const uint8_t *selected_ops = NULL;
    uint32_t selected_bytes = 0;
    uint32_t variant_count = ldl_le_p(package + 12);
    uint32_t variant_table_offset = ldl_le_p(package + 16);
    uint32_t metadata_offset = ldl_le_p(package + 20);
    uint32_t total_bytes = ldl_le_p(package + 24);
    uint64_t table_bytes =
        (uint64_t)variant_count * NPU_V01_PACKAGE_VARIANT_SIZE;

    if (ldl_le_p(package) != NPU_V01_PACKAGE_MAGIC ||
        lduw_le_p(package + 4) != NPU_V01_PACKAGE_ABI_MAJOR ||
        lduw_le_p(package + 6) > NPU_V01_PACKAGE_ABI_MINOR ||
        ldl_le_p(package + 8) || !variant_count ||
        variant_count > NPU_V01_MAX_VARIANTS ||
        total_bytes < NPU_V01_PACKAGE_HEADER_SIZE ||
        total_bytes > s->launch_kernel_bytes ||
        !npu_v01_range_valid(variant_table_offset, table_bytes,
                             total_bytes) ||
        (metadata_offset && metadata_offset > total_bytes)) {
        npu_v01_fail(s, NPU_V01_FAULT_BAD_PACKAGE,
                     s->launch_kernel_iova);
        return false;
    }

    for (uint32_t i = 0; i < variant_count; i++) {
        const uint8_t *variant = package + variant_table_offset +
                                 i * NPU_V01_PACKAGE_VARIANT_SIZE;
        uint32_t kind = ldl_le_p(variant);
        uint32_t required_features = ldl_le_p(variant + 4);
        uint32_t offset = ldl_le_p(variant + 8);
        uint32_t bytes = ldl_le_p(variant + 12);
        uint32_t entry = ldl_le_p(variant + 16);

        if (!npu_v01_range_valid(offset, bytes, total_bytes) ||
            entry > bytes || ldl_le_p(variant + 20) ||
            ldl_le_p(variant + 24) || ldl_le_p(variant + 28)) {
            npu_v01_fail(s, NPU_V01_FAULT_BAD_PACKAGE,
                         s->launch_kernel_iova);
            return false;
        }
        if (kind != NPU_V01_VARIANT_FUNC_OPS ||
            (required_features & ~NPU_V01_FUNC_FEATURES)) {
            continue;
        }
        if (bytes - entry < NPU_V01_FUNC_OP_SIZE ||
            (bytes - entry) % NPU_V01_FUNC_OP_SIZE) {
            npu_v01_fail(s, NPU_V01_FAULT_BAD_PACKAGE,
                         s->launch_kernel_iova);
            return false;
        }

        selected_ops = package + offset + entry;
        selected_bytes = bytes - entry;
        break;
    }

    if (!selected_ops) {
        npu_v01_fail(s, NPU_V01_FAULT_BAD_PACKAGE,
                     s->launch_kernel_iova);
        return false;
    }

    s->job_ops = selected_ops;
    s->job_ops_bytes = selected_bytes;
    trace_npu_v01_package(s->launch_kernel_iova, total_bytes,
                          variant_count, selected_bytes);
    s->job_phase = NPU_V01_JOB_FETCH_CONTEXT;
    npu_v01_transfer_start(s, s->launch_context_iova, s->job_context,
                           sizeof(s->job_context), false, false);
    return true;
}

static bool npu_v01_parse_context(NPUV01State *s)
{
    const uint8_t *context = s->job_context;
    uint16_t abi_major = lduw_le_p(context);
    uint16_t abi_minor = lduw_le_p(context + 2);
    uint16_t binding_count = lduw_le_p(context + 4);
    uint16_t scalar_count = lduw_le_p(context + 6);
    uint32_t context_flags = ldl_le_p(context + 36);
    uint64_t table_bytes;

    if (abi_major != NPU_V01_CONTEXT_ABI_MAJOR ||
        abi_minor > NPU_V01_CONTEXT_ABI_MINOR ||
        binding_count > NPU_V01_MAX_BINDINGS || scalar_count ||
        context_flags) {
        npu_v01_fail(s, NPU_V01_FAULT_BAD_CONTEXT,
                     s->launch_context_iova);
        return false;
    }

    s->job_binding_count = binding_count;
    s->job_bindings_iova = npu_v01_ldq_pair(context + 8);
    if (!binding_count) {
        s->job_phase = NPU_V01_JOB_EXECUTE;
        return true;
    }

    table_bytes = (uint64_t)binding_count * NPU_V01_BINDING_DESC_SIZE;
    s->job_raw_bindings = g_malloc(table_bytes);
    s->job_phase = NPU_V01_JOB_FETCH_BINDINGS;
    npu_v01_transfer_start(s, s->job_bindings_iova,
                           s->job_raw_bindings, table_bytes, false, false);
    return true;
}

static bool npu_v01_parse_bindings(NPUV01State *s)
{
    s->job_bindings = g_new0(NPUV01BackendBinding,
                             s->job_binding_count);
    for (uint16_t i = 0; i < s->job_binding_count; i++) {
        const uint8_t *desc = s->job_raw_bindings +
                              i * NPU_V01_BINDING_DESC_SIZE;

        s->job_bindings[i].iova = npu_v01_ldq_pair(desc);
        s->job_bindings[i].bytes = ldl_le_p(desc + 8);
        s->job_bindings[i].flags = ldl_le_p(desc + 12);
        if (!s->job_bindings[i].flags ||
            (s->job_bindings[i].flags & ~NPU_V01_BINDING_FLAGS)) {
            npu_v01_fail(s, NPU_V01_FAULT_BAD_CONTEXT,
                         s->job_bindings[i].iova);
            return false;
        }
        if (s->job_bindings[i].bytes &&
            s->job_bindings[i].iova >
            UINT64_MAX - (s->job_bindings[i].bytes - 1)) {
            npu_v01_fail(s, NPU_V01_FAULT_BAD_CONTEXT,
                         s->job_bindings[i].iova);
            return false;
        }
    }

    g_clear_pointer(&s->job_raw_bindings, g_free);
    s->job_phase = NPU_V01_JOB_EXECUTE;
    return true;
}

static NPUV01Fault
npu_v01_backend_fault_code(NPUV01BackendFault fault)
{
    switch (fault) {
    case NPU_V01_BACKEND_FAULT_BAD_PACKAGE:
        return NPU_V01_FAULT_BAD_PACKAGE;
    case NPU_V01_BACKEND_FAULT_BAD_OPCODE:
        return NPU_V01_FAULT_BAD_OPCODE;
    case NPU_V01_BACKEND_FAULT_SPM_RANGE:
        return NPU_V01_FAULT_SPM_RANGE;
    case NPU_V01_BACKEND_FAULT_RESOURCE_LIMIT:
        return NPU_V01_FAULT_RESOURCE_LIMIT;
    case NPU_V01_BACKEND_FAULT_NONE:
    default:
        g_assert_not_reached();
    }
}

static bool npu_v01_prepare_backend(NPUV01State *s)
{
    NPUV01BackendFault fault = npu_v01_backend_start(
        s->backend, s->job_ops, s->job_ops_bytes, s->spm,
        s->job_bindings, s->job_binding_count);

    if (fault != NPU_V01_BACKEND_FAULT_NONE) {
        npu_v01_fail(s, npu_v01_backend_fault_code(fault), 0);
        return false;
    }
    return true;
}

static bool npu_v01_start_exec_dma(NPUV01State *s,
                                   const NPUV01BackendDMARequest *request)
{
    uint64_t iova;

    if (request->binding_index >= s->job_binding_count ||
        !npu_v01_range_valid(request->binding_offset, request->bytes,
             s->job_bindings[request->binding_index].bytes)) {
        npu_v01_fail(s, NPU_V01_FAULT_BAD_CONTEXT, 0);
        return false;
    }
    if (!npu_v01_add_u64(s->job_bindings[request->binding_index].iova,
                         request->binding_offset, &iova) ||
        (request->bytes &&
         iova > UINT64_MAX - (request->bytes - 1))) {
        npu_v01_fail(s, NPU_V01_FAULT_DMA_TRANSLATION,
                     s->job_bindings[request->binding_index].iova);
        return false;
    }

    s->job_phase = NPU_V01_JOB_EXEC_DMA;
    npu_v01_transfer_start(s, iova, s->spm + request->spm_offset,
                           request->bytes, request->write, true);
    return true;
}

static void npu_v01_schedule_next(NPUV01State *s)
{
    if ((s->status & NPU_V01_STATUS_BUSY) &&
        s->launch_generation == s->generation) {
        timer_mod(s->continue_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1);
    }
}

static void npu_v01_continue_timer(void *opaque)
{
    NPUV01State *s = opaque;

    if ((s->status & NPU_V01_STATUS_BUSY) &&
        s->launch_generation == s->generation) {
        qemu_bh_schedule(s->launch_bh);
    }
}

static void npu_v01_complete(NPUV01State *s)
{
    bool had_rejected_launch = s->status & NPU_V01_STATUS_FAULT;

    trace_npu_v01_complete(s->perf_cycles, s->perf_dma_bytes,
                           s->perf_ime_ops);
    npu_v01_clear_job(s);
    s->status = NPU_V01_STATUS_IDLE | NPU_V01_STATUS_DONE |
                (had_rejected_launch ? NPU_V01_STATUS_FAULT : 0);
    s->irq_status |= NPU_V01_IRQ_DONE;
    npu_v01_update_irqs(s);
}

static void npu_v01_launch_bh(void *opaque)
{
    NPUV01State *s = opaque;
    NPUV01BackendResult result;

    if (!(s->status & NPU_V01_STATUS_BUSY) ||
        s->launch_generation != s->generation) {
        return;
    }

    if (s->transfer.active) {
        if (!npu_v01_transfer_progress(s)) {
            return;
        }
        npu_v01_schedule_next(s);
        return;
    }

    switch (s->job_phase) {
    case NPU_V01_JOB_FETCH_PACKAGE:
        if (!npu_v01_parse_package(s)) {
            return;
        }
        break;
    case NPU_V01_JOB_FETCH_CONTEXT:
        if (!npu_v01_parse_context(s)) {
            return;
        }
        if (!s->job_binding_count && !npu_v01_prepare_backend(s)) {
            return;
        }
        break;
    case NPU_V01_JOB_FETCH_BINDINGS:
        if (!npu_v01_parse_bindings(s) || !npu_v01_prepare_backend(s)) {
            return;
        }
        break;
    case NPU_V01_JOB_EXEC_DMA:
        npu_v01_backend_dma_complete(s->backend);
        s->job_phase = NPU_V01_JOB_EXECUTE;
        break;
    case NPU_V01_JOB_EXECUTE:
        result = npu_v01_backend_step(s->backend);
        s->perf_cycles += result.cycles;
        s->perf_ime_ops += result.ime_ops;
        switch (result.status) {
        case NPU_V01_BACKEND_YIELD:
            break;
        case NPU_V01_BACKEND_DMA:
            if (!npu_v01_start_exec_dma(s, &result.dma)) {
                return;
            }
            break;
        case NPU_V01_BACKEND_DONE:
            npu_v01_complete(s);
            return;
        case NPU_V01_BACKEND_FAULT:
            npu_v01_fail(s, npu_v01_backend_fault_code(result.fault), 0);
            return;
        default:
            g_assert_not_reached();
        }
        break;
    case NPU_V01_JOB_NONE:
    default:
        npu_v01_fail(s, NPU_V01_FAULT_BAD_PACKAGE,
                     s->launch_kernel_iova);
        return;
    }

    npu_v01_schedule_next(s);
}

static void npu_v01_start(NPUV01State *s)
{
    if (!(s->control & NPU_V01_CONTROL_ENABLE)) {
        npu_v01_fail(s, NPU_V01_FAULT_DISABLED, 0);
        return;
    }
    if (s->status & NPU_V01_STATUS_BUSY) {
        s->status |= NPU_V01_STATUS_FAULT;
        s->fault_code = NPU_V01_FAULT_BUSY;
        s->fault_iova = 0;
        s->irq_status |= NPU_V01_IRQ_FAULT;
        s->perf_stalls++;
        npu_v01_update_irqs(s);
        trace_npu_v01_fault(s->fault_code, 0, s->status);
        return;
    }
    if (!s->hart_mask || (s->hart_mask & ~NPU_V01_HART_MASK)) {
        npu_v01_fail(s, NPU_V01_FAULT_BAD_CONTEXT, s->context_iova);
        return;
    }
    if (s->kernel_bytes < NPU_V01_PACKAGE_HEADER_SIZE ||
        s->kernel_bytes > NPU_V01_MAX_PACKAGE_BYTES) {
        npu_v01_fail(s, NPU_V01_FAULT_BAD_PACKAGE, s->kernel_iova);
        return;
    }

    npu_v01_clear_job(s);
    s->launch_kernel_iova = s->kernel_iova;
    s->launch_kernel_bytes = s->kernel_bytes;
    s->launch_context_iova = s->context_iova;
    s->launch_generation = ++s->generation;
    s->status = NPU_V01_STATUS_BUSY;
    s->fault_code = NPU_V01_FAULT_NONE;
    s->fault_iova = 0;
    s->job_package = g_malloc(s->launch_kernel_bytes);
    s->job_phase = NPU_V01_JOB_FETCH_PACKAGE;
    npu_v01_transfer_start(s, s->launch_kernel_iova, s->job_package,
                           s->launch_kernel_bytes, false, false);
    trace_npu_v01_launch(s->launch_kernel_iova,
                         s->launch_kernel_bytes,
                         s->launch_context_iova, s->hart_mask);
    qemu_bh_schedule(s->launch_bh);
}

static void npu_v01_reset_state(NPUV01State *s)
{
    if (s->continue_timer) {
        timer_del(s->continue_timer);
    }
    if (s->launch_bh) {
        qemu_bh_cancel(s->launch_bh);
    }
    s->generation++;
    npu_v01_clear_job(s);
    s->control = 0;
    s->status = NPU_V01_STATUS_IDLE;
    s->kernel_iova = 0;
    s->kernel_bytes = 0;
    s->context_iova = 0;
    s->hart_mask = NPU_V01_HART_MASK;
    s->irq_status = 0;
    s->irq_mask = 0;
    s->fault_code = NPU_V01_FAULT_NONE;
    s->fault_iova = 0;
    s->perf_cycles = 0;
    s->perf_dma_bytes = 0;
    s->perf_ime_ops = 0;
    s->perf_stalls = 0;
    if (s->spm) {
        memset(s->spm, 0, NPU_V01_SPM_BYTES);
    }
    npu_v01_update_irqs(s);
}

static void npu_v01_abort(NPUV01State *s)
{
    if (!(s->status & NPU_V01_STATUS_BUSY)) {
        return;
    }
    timer_del(s->continue_timer);
    qemu_bh_cancel(s->launch_bh);
    s->generation++;
    npu_v01_fail(s, NPU_V01_FAULT_ABORTED, 0);
}

static uint64_t npu_v01_mmio_read(void *opaque, hwaddr offset, unsigned size)
{
    NPUV01State *s = opaque;
    uint64_t value;

    switch (offset) {
    case NPU_V01_REG_DEVICE_ID:
        value = NPU_V01_DEVICE_ID_VALUE;
        break;
    case NPU_V01_REG_CAP0:
        value = NPU_V01_CAP0_VALUE;
        break;
    case NPU_V01_REG_CAP1:
        value = NPU_V01_CAP1_VALUE;
        break;
    case NPU_V01_REG_CONTROL:
        value = s->control;
        break;
    case NPU_V01_REG_STATUS:
        value = s->status;
        break;
    case NPU_V01_REG_KERNEL_IOVA_LO:
        value = s->kernel_iova;
        break;
    case NPU_V01_REG_KERNEL_IOVA_HI:
        value = s->kernel_iova >> 32;
        break;
    case NPU_V01_REG_KERNEL_BYTES:
        value = s->kernel_bytes;
        break;
    case NPU_V01_REG_CONTEXT_IOVA_LO:
        value = s->context_iova;
        break;
    case NPU_V01_REG_CONTEXT_IOVA_HI:
        value = s->context_iova >> 32;
        break;
    case NPU_V01_REG_HART_MASK:
        value = s->hart_mask;
        break;
    case NPU_V01_REG_IRQ_STATUS:
        value = s->irq_status;
        break;
    case NPU_V01_REG_IRQ_MASK:
        value = s->irq_mask;
        break;
    case NPU_V01_REG_FAULT_CODE:
        value = s->fault_code;
        break;
    case NPU_V01_REG_FAULT_IOVA_LO:
        value = s->fault_iova;
        break;
    case NPU_V01_REG_FAULT_IOVA_HI:
        value = s->fault_iova >> 32;
        break;
    case NPU_V01_REG_PERF_CYCLES_LO:
        value = s->perf_cycles;
        break;
    case NPU_V01_REG_PERF_CYCLES_HI:
        value = s->perf_cycles >> 32;
        break;
    case NPU_V01_REG_PERF_DMA_BYTES_LO:
        value = s->perf_dma_bytes;
        break;
    case NPU_V01_REG_PERF_DMA_BYTES_HI:
        value = s->perf_dma_bytes >> 32;
        break;
    case NPU_V01_REG_PERF_IME_OPS_LO:
        value = s->perf_ime_ops;
        break;
    case NPU_V01_REG_PERF_IME_OPS_HI:
        value = s->perf_ime_ops >> 32;
        break;
    case NPU_V01_REG_PERF_STALLS_LO:
        value = s->perf_stalls;
        break;
    case NPU_V01_REG_PERF_STALLS_HI:
        value = s->perf_stalls >> 32;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: read from unknown register 0x%" HWADDR_PRIx
                      "\n", TYPE_NPU_V01, offset);
        value = 0;
        break;
    }

    trace_npu_v01_mmio_read(offset, value, size);
    return value;
}

static void npu_v01_mmio_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    NPUV01State *s = opaque;
    uint32_t val = value;

    trace_npu_v01_mmio_write(offset, value, size);
    switch (offset) {
    case NPU_V01_REG_CONTROL:
        if (val & NPU_V01_CONTROL_RESET) {
            npu_v01_reset_state(s);
        } else if (val & NPU_V01_CONTROL_ABORT) {
            npu_v01_abort(s);
        }
        s->control = val & NPU_V01_CONTROL_ENABLE;
        break;
    case NPU_V01_REG_KERNEL_IOVA_LO:
        s->kernel_iova = (s->kernel_iova & ~UINT64_C(0xffffffff)) | val;
        break;
    case NPU_V01_REG_KERNEL_IOVA_HI:
        s->kernel_iova = (s->kernel_iova & UINT32_MAX) |
                         (uint64_t)val << 32;
        break;
    case NPU_V01_REG_KERNEL_BYTES:
        s->kernel_bytes = val;
        break;
    case NPU_V01_REG_CONTEXT_IOVA_LO:
        s->context_iova = (s->context_iova & ~UINT64_C(0xffffffff)) | val;
        break;
    case NPU_V01_REG_CONTEXT_IOVA_HI:
        s->context_iova = (s->context_iova & UINT32_MAX) |
                          (uint64_t)val << 32;
        break;
    case NPU_V01_REG_HART_MASK:
        s->hart_mask = val;
        break;
    case NPU_V01_REG_DOORBELL:
        if (val & 1) {
            npu_v01_start(s);
        }
        break;
    case NPU_V01_REG_IRQ_STATUS:
        s->irq_status &= ~(val & NPU_V01_IRQ_ALL);
        npu_v01_update_irqs(s);
        break;
    case NPU_V01_REG_IRQ_MASK:
        s->irq_mask = val & NPU_V01_IRQ_ALL;
        npu_v01_update_irqs(s);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: write to read-only or unknown register 0x%"
                      HWADDR_PRIx "\n", TYPE_NPU_V01, offset);
        break;
    }
}

static const MemoryRegionOps npu_v01_mmio_ops = {
    .read = npu_v01_mmio_read,
    .write = npu_v01_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
        .unaligned = false,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
        .unaligned = false,
    },
};

static void npu_v01_reset(DeviceState *dev)
{
    npu_v01_reset_state(NPU_V01(dev));
}

static void npu_v01_realize(DeviceState *dev, Error **errp)
{
    NPUV01State *s = NPU_V01(dev);

    if (!s->smmu) {
        error_setg(errp, "%s requires an ARM SMMU link", TYPE_NPU_V01);
        return;
    }

    s->stream = arm_smmu_register_stream(s->smmu, OBJECT(s), s->stream_id,
                                         TYPE_NPU_V01, errp);
    if (!s->stream) {
        return;
    }
    s->dma_as = arm_smmu_stream_address_space(s->stream);
    if (!s->dma_as) {
        error_setg(errp, "%s failed to obtain the SMMU address space",
                   TYPE_NPU_V01);
        arm_smmu_unregister_stream(s->stream);
        s->stream = NULL;
        return;
    }

    s->spm = g_malloc0(NPU_V01_SPM_BYTES);
    s->backend = npu_v01_backend_new();
    s->launch_bh = qemu_bh_new_guarded(npu_v01_launch_bh, s,
                                       &dev->mem_reentrancy_guard);
    s->continue_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                     npu_v01_continue_timer, s);
}

static void npu_v01_unrealize(DeviceState *dev)
{
    NPUV01State *s = NPU_V01(dev);

    if (s->continue_timer) {
        timer_del(s->continue_timer);
        timer_free(s->continue_timer);
        s->continue_timer = NULL;
    }
    if (s->launch_bh) {
        qemu_bh_delete(s->launch_bh);
        s->launch_bh = NULL;
    }
    npu_v01_clear_job(s);
    npu_v01_backend_free(s->backend);
    s->backend = NULL;
    g_clear_pointer(&s->spm, g_free);
    if (s->stream) {
        arm_smmu_unregister_stream(s->stream);
        s->stream = NULL;
        s->dma_as = NULL;
    }
}

static const Property npu_v01_properties[] = {
    DEFINE_PROP_LINK("smmu", NPUV01State, smmu, TYPE_ARM_SMMU, SMMUState *),
    DEFINE_PROP_UINT32("stream-id", NPUV01State, stream_id,
                       NPU_V01_DEFAULT_STREAM_ID),
};

static const VMStateDescription vmstate_npu_v01 = {
    .name = TYPE_NPU_V01,
    .unmigratable = 1,
};

static void npu_v01_init(Object *obj)
{
    NPUV01State *s = NPU_V01(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &npu_v01_mmio_ops, s,
                          TYPE_NPU_V01 ".mmio", NPU_V01_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->mmio);
    sysbus_init_irq(sbd, &s->irq[0]);
    sysbus_init_irq(sbd, &s->irq[1]);
}

static void npu_v01_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "NPU v0.1 functional accelerator";
    dc->realize = npu_v01_realize;
    dc->unrealize = npu_v01_unrealize;
    dc->vmsd = &vmstate_npu_v01;
    dc->hotpluggable = false;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, npu_v01_reset);
    device_class_set_props(dc, npu_v01_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo npu_v01_info = {
    .name = TYPE_NPU_V01,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NPUV01State),
    .instance_init = npu_v01_init,
    .class_init = npu_v01_class_init,
};

static void npu_v01_register_types(void)
{
    type_register_static(&npu_v01_info);
}

type_init(npu_v01_register_types)
