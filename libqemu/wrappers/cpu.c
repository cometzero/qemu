/*
 * libqemu
 *
 * Copyright (c) 2019 Luc Michel <luc.michel@greensocs.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "hw/core/cpu.h"
#include "qemu/timer.h"
#include "qemu/coroutine.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "tcg/tcg.h"
#include "tcg/startup.h"
#include "qemu/aio.h"
#include "qapi/error.h"
#include "system/runstate.h"
#include "exec/cpu-interrupt.h"
#include "exec/tb-flush.h"
#include "accel/tcg/cpu-loop.h"

#include "cpu.h"
#include "system/cpus.h"
#include "memory.h"

static __thread bool is_registered;
static __thread bool cpu_in_io;
static bool system_reset_pending;

void libqemu_cpu_loop(Object *obj)
{
    CPUState *cpu = CPU(obj);

    g_assert(cpu);
    g_assert(cpu->coroutine);

    if (libqemu_cpu_loop_is_busy(obj)) {
        return;
    }

    qemu_coroutine_enter(cpu->coroutine);

    /*
     * Round-robin TCG shares one coroutine across all vCPUs. The CPU
     * which yielded for I/O can differ from the one entering the loop.
     */
    while (current_cpu && current_cpu->coroutine_yield_info.reason == YIELD_IO) {
        cpu_in_io = true;
        libqemu_cpu_do_io();
        cpu_in_io = false;
        qemu_coroutine_enter(cpu->coroutine);
    }
}

bool libqemu_cpu_loop_is_busy(Object *obj)
{
    CPUState *cpu = CPU(obj);

    g_assert(cpu);

    return cpu_in_io || qemu_in_coroutine_cpu();
}

bool libqemu_cpu_can_run(Object *obj)
{
    CPUState *cpu = CPU(obj);

    g_assert(cpu);

    if (cpu->stop || !QSIMPLEQ_EMPTY(&cpu->work_list)) {
        return true;
    }

    if (cpu->stopped) {
        return false;
    }

    if (!cpu->halted || cpu_has_work(cpu)) {
        return true;
    }

    return false;
}

uint64_t libqemu_cpu_get_run_state(Object *obj)
{
    CPUState *cpu = CPU(obj);
    uint64_t state = 0;

    g_assert(cpu);

    if (cpu->stop) {
        state |= LIBQEMU_CPU_STOP_REQUESTED;
    }
    if (cpu->stopped) {
        state |= LIBQEMU_CPU_STOPPED;
    }
    if (cpu->soft_stopped) {
        state |= LIBQEMU_CPU_SOFT_STOPPED;
    }
    if (cpu->halted) {
        state |= LIBQEMU_CPU_HALTED;
    }
    if (!cpu_work_list_empty(cpu)) {
        state |= LIBQEMU_CPU_WORK_QUEUED;
    }
    if (cpu_has_work(cpu)) {
        state |= LIBQEMU_CPU_HAS_WORK;
    }
    if (cpu->exit_request) {
        state |= LIBQEMU_CPU_EXIT_REQUESTED;
    }

    return state;
}

void libqemu_cpu_register_thread(Object *obj)
{
    CPUState *cpu = CPU(obj);

    g_assert(cpu);

    if (!is_registered) {
        rcu_register_thread();
        tcg_register_thread();
        is_registered = true;
    }

    qemu_thread_get_self(cpu->thread);
    cpu->thread_id = qemu_get_thread_id();
}

void libqemu_cpu_reset(Object *obj, bool reset)
{
    CPUState *cpu = CPU(obj);
    if (reset) {
        cpu_pause(cpu);
        cpu_reset(cpu);
        return;
    }

    /*
     * A peer may replace shared firmware during a system reset. Queue one
     * flush on the first vCPU released, never on ordinary CPU idle wakes.
     * The export runs on the I/O thread, outside the vCPU work context.
     */
    if (qatomic_xchg(&system_reset_pending, false)) {
        queue_tb_flush(cpu);
    }

    if (cpu_in_exclusive_context(cpu) || qemu_cpu_is_self(cpu)) {
        /*
         * A target-vCPU callback or async_safe_run_on_cpu() exclusive work
         * item returns directly to the CPU event loop.  Kicking the CPU via
         * cpu_resume() from either context sets a new exit_request after the
         * work-item wake-up was consumed, so the first post-reset cpu_exec()
         * exits without running a guest instruction.  Clear that stale
         * loop-exit request and resume the state in place.  Wake an idle
         * target without sending a vCPU kick, which would recreate the exit
         * request.  Architectural interrupt state is held separately and
         * will be reconsidered by cpu_exec().
         */
        qatomic_set(&cpu->exit_request, false);
        cpu->stop = false;
        cpu->stopped = false;
        qemu_cond_broadcast(cpu->halt_cond);
    } else {
        cpu_resume(cpu);
    }
}

void libqemu_system_reset(void)
{
    qatomic_set(&system_reset_pending, true);
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

static void libqemu_cpu_unhalted_async_job(struct CPUState *cpu_,
    run_on_cpu_data cpu_data)
{
    (void) cpu_data;

    CPUState *cpu = CPU(cpu_);
    cpu->halted = 0;
    cpu_resume(cpu);
}
/*
 *  Sets halted=0 for 'unhalt' to handle processors started halted.
 *  In all other cases, use the stop/resume mechanism, rather than 'halted'
 */
void libqemu_cpu_halt(Object *obj, bool halted)
{
    CPUState *cpu = CPU(obj);

    if (halted) {
        cpu->stop = true;
        qemu_cpu_kick(cpu);
    } else {
        /*
         * avoid race conditions on the 'halted' by ensuring the CPU
         * is unhalted in async work
         */
        async_run_on_cpu(cpu, libqemu_cpu_unhalted_async_job, RUN_ON_CPU_NULL);
    }
}

Object * libqemu_current_cpu_get(void)
{
    return OBJECT(current_cpu);
}

void libqemu_current_cpu_set(Object *cpu)
{
    current_cpu = CPU(cpu);
}

struct handler_arg {
    LibQemuAsyncCpuJobFn handler;
    void *arg;
};

static void do_async_cpu_job(CPUState *cpu, run_on_cpu_data data)
{
    struct handler_arg *ha = (struct handler_arg *)data.host_ptr;

    ha->handler(ha->arg);

    g_free(ha);
}

void libqemu_async_run_on_cpu(Object *obj,
                                   LibQemuAsyncCpuJobFn handler, void *arg)
{
    CPUState *cpu = CPU(obj);

    struct handler_arg *ha = g_new0(struct handler_arg, 1);
    ha->handler = handler;
    ha->arg = arg;

    async_run_on_cpu(cpu, do_async_cpu_job, RUN_ON_CPU_HOST_PTR(ha));
}

void libqemu_async_safe_run_on_cpu(Object *obj,
                                   LibQemuAsyncCpuJobFn handler, void *arg)
{
    CPUState *cpu = CPU(obj);

    struct handler_arg *ha = g_new0(struct handler_arg, 1);
    ha->handler = handler;
    ha->arg = arg;

    async_safe_run_on_cpu(cpu, do_async_cpu_job, RUN_ON_CPU_HOST_PTR(ha));
}

void libqemu_cpu_set_soft_stopped(Object *obj, bool stopped)
{
    CPUState *cpu = CPU(obj);

    cpu->soft_stopped = stopped;
}

bool libqemu_cpu_get_soft_stopped(Object *obj)
{
    CPUState *cpu = CPU(obj);

    return cpu->soft_stopped;
}

void libqemu_cpu_set_unplug(Object *obj, bool unplug)
{
    CPUState *cpu = CPU(obj);

    cpu->unplug = unplug;
}

int libqemu_cpu_get_index(const Object *obj)
{
    return CPU(obj)->cpu_index;
}

uintptr_t libqemu_cpu_get_pc(Object *obj)
{
    CPUState *cpu = CPU(obj);
    CPUClass *cc = CPU_GET_CLASS(cpu);

    if (!cc->get_pc) {
        return 0;
    }

    return cc->get_pc(cpu);
}

uintptr_t libqemu_cpu_get_mem_io_pc(Object *obj)
{
    CPUState *cpu = CPU(obj);

    return cpu->mem_io_pc;
}

void libqemu_vm_stop_paused(void)
{
    vm_stop(RUN_STATE_PAUSED);
}

bool libqemu_vm_is_running(void)
{
    return runstate_is_running();
}

void libqemu_cpu_set_vcpu_dirty(Object *obj, bool dirty)
{
    CPU(obj)->vcpu_dirty = dirty;
}
