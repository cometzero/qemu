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
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "hw/core/cpu.h"
#include "system/runstate.h"
#include "system/system.h"
#include "tcg/tcg.h"

#include "callbacks.h"
#include "memory.h"
#include "system/memory.h"
#include "ctors.h"
#include "fill.h"
#include "libqemu.h"
#include "wrappers/libqemu.h"
#include "wrappers/iommu_translate_cb.h"

/* The QEMU main function */
int main(int argc, const char *const argv[], char **envp);

typedef struct LibQemuContext LibQemuContext;

#define LIBQEMU_CPU_PC_ENTRY_WATCH_MAX 16

struct LibQemuContext {
    LibQemuExports exports;
    QemuThread iothread;
    GMainContext *iothread_context;
    int argc;
    char **argv;
    bool shutdown_requested;

    struct {
        LibQemuCpuEndOfLoopFn cb;
        void *opaque;
    } cpu_end_of_loop_cb;

    struct {
        LibQemuCpuExecEntryFn cb;
        void *opaque;
    } cpu_exec_entry_cb;

    struct {
        LibQemuCpuPcEntryFn cb;
        void *opaque;
    } cpu_pc_entry_cb;

    struct {
        uint64_t pcs[LIBQEMU_CPU_PC_ENTRY_WATCH_MAX];
        unsigned int count;
    } cpu_pc_entry_watches;

    struct {
        LibQemuCpuKickFn cb;
        void *opaque;
    } cpu_kick_cb;

    struct {
        LibQemuVmStateFn cb;
        void *opaque;
        VMChangeStateEntry *entry;
    } vm_state_cb;

    struct {
        LibQemuIOMMUTranslateFn cb;
        void *opaque;
    } iommu_translate_cb;

    struct {
        LibQemuIOMMUAttrsToIndexFn cb;
        void *opaque;
    } iommu_attrs_to_index_cb;

    struct {
        LibQemuIOMMUNumIndexesFn cb;
        void *opaque;
    } iommu_num_indexes_cb;
};

/* Since QEMU has a implicit state, there is no use in returning an explicit
 * one to the user. Calling the init function multiple times is not allowed
 * anyway. So we keep a global context here.
 */
static LibQemuContext context;

/*
 * This function must be called by libqemu io threads when they
 * need a glib main context. It ensures that the default global
 * main context is acquired by one and only one instance.
 * The default main context must not be dangling because some
 * qemu features (VNC) will use it to handle network communicaitons
 */
static GMainContext *get_context_conditional(void)
{
    if (g_main_context_acquire(g_main_context_default()) == TRUE) {
        return g_main_context_default();
    }

    return g_main_context_new();
}

/* This is the entry function for the thread which call QEMU constructors and
 * main function. The main function calls the main loop so this thread becomes
 * the iothread.
 */
static void *iothread_entry(void *arg)
{
    LibQemuContext *context = (LibQemuContext *)arg;

    context->iothread_context = get_context_conditional();
    g_main_context_push_thread_default(context->iothread_context);

    libqemu_call_ctors();

    qemu_init(context->argc, context->argv);
    int status = qemu_main_loop();
    qemu_cleanup(status);
    if (bql_locked()) {
        bql_unlock();
    }

    g_main_context_pop_thread_default(context->iothread_context);

    /*
     * The global defaults main context was acquired at
     * get_context_conditional()
     */
    if (context->iothread_context == g_main_context_default()) {
        g_main_context_release(context->iothread_context);
    }

    if (!qatomic_read(&context->shutdown_requested)) {
        exit(status);
    }
    return NULL;
}


/* v5.1.0:
 * Wait for the main function to ends initialization and call the main loop.
 * This is tricky to do without being intrusive. The trick used here could
 * change from version to version.
 * We wait for the qmp_dispatcher_bh global variable in monitor.c to be
 * initialized. Once it is, we know for sure the BQL has been created and is
 * currently hold by the iothread, or else the iothread has finished
 * initialization.
 *
 * v5.2.0:
 * Replace qmp_dispatcher_bh with qmp_dispatcher_co since qmp_dispatcher_bh no
 * longer exists in v5.2.0
 */

/* monitor.c */
extern Coroutine *qmp_dispatcher_co;

static void wait_for_iothread_startup(void)
{
    while (qatomic_read(&qmp_dispatcher_co) == NULL) {
        cpu_relax();
    }

    /* From here, we can lock the iothread mutex */
    bql_lock();

    /* Once acquired, we know for sure initialization is done */
    bql_unlock();
}

static void start_iothread(int argc, char **argv)
{
    context.argc = argc;
    context.argv = argv;

    qemu_thread_create(&context.iothread, "qemu-iothread", iothread_entry,
                       &context, QEMU_THREAD_JOINABLE);
    wait_for_iothread_startup();
}

LibQemuExports *LIBQEMU_INIT_SYM(int argc, char **argv)
{
    libqemu_exports_fill(&context.exports);
    start_iothread(argc, argv);

    return &context.exports;
}

bool libqemu_shutdown_requested(void)
{
    return qatomic_read(&context.shutdown_requested);
}

void libqemu_shutdown(void)
{
    CPUState *cpu;
    GPtrArray *threads;
    guint i;

    if (qatomic_xchg(&context.shutdown_requested, true)) {
        return;
    }

    threads = g_ptr_array_new();
    bql_lock();
    CPU_FOREACH(cpu) {
        bool known_thread = false;

        if (!coroutine_tcg && cpu->created) {
            for (i = 0; i < threads->len; ++i) {
                if (g_ptr_array_index(threads, i) == cpu->thread) {
                    known_thread = true;
                    break;
                }
            }
            if (!known_thread) {
                g_ptr_array_add(threads, cpu->thread);
            }
        }

        cpu->stop = true;
        cpu->unplug = true;
        cpu_exit(cpu);
        qemu_cpu_kick(cpu);
    }
    bql_unlock();

    for (i = 0; i < threads->len; ++i) {
        qemu_thread_join(g_ptr_array_index(threads, i));
    }
    g_ptr_array_free(threads, true);

    context.cpu_end_of_loop_cb.cb = NULL;
    context.cpu_exec_entry_cb.cb = NULL;
    context.cpu_pc_entry_cb.cb = NULL;
    context.cpu_kick_cb.cb = NULL;
    context.vm_state_cb.cb = NULL;
    context.iommu_translate_cb.cb = NULL;

    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_QMP_QUIT);
    qemu_thread_join(&context.iothread);
}

void libqemu_set_cpu_end_of_loop_cb(LibQemuCpuEndOfLoopFn cb, void *opaque)
{
    context.cpu_end_of_loop_cb.cb = cb;
    context.cpu_end_of_loop_cb.opaque = opaque;
}

void libqemu_set_cpu_exec_entry_cb(LibQemuCpuExecEntryFn cb, void *opaque)
{
    context.cpu_exec_entry_cb.cb = cb;
    context.cpu_exec_entry_cb.opaque = opaque;
}

void libqemu_cpu_exec_entry_cb(CPUState *cpu)
{
    if (!libqemu_shutdown_requested() && context.cpu_exec_entry_cb.cb) {
        context.cpu_exec_entry_cb.cb((QemuObject *)cpu,
                                    context.cpu_exec_entry_cb.opaque);
    }
}

void libqemu_set_cpu_pc_entry_cb(LibQemuCpuPcEntryFn cb, void *opaque)
{
    context.cpu_pc_entry_cb.cb = cb;
    context.cpu_pc_entry_cb.opaque = opaque;
}

static void libqemu_vm_state_changed(void *opaque, bool running,
                                     RunState state)
{
    LibQemuContext *context = opaque;

    if (context->vm_state_cb.cb == NULL) {
        return;
    }
    if (running || state == RUN_STATE_DEBUG || state == RUN_STATE_PAUSED) {
        context->vm_state_cb.cb(running, context->vm_state_cb.opaque);
    }
}

void libqemu_set_vm_state_cb(LibQemuVmStateFn cb, void *opaque)
{
    context.vm_state_cb.cb = cb;
    context.vm_state_cb.opaque = opaque;

    if (cb != NULL && context.vm_state_cb.entry == NULL) {
        context.vm_state_cb.entry =
            qemu_add_vm_change_state_handler(libqemu_vm_state_changed,
                                             &context);
    } else if (cb == NULL && context.vm_state_cb.entry != NULL) {
        qemu_del_vm_change_state_handler(context.vm_state_cb.entry);
        context.vm_state_cb.entry = NULL;
    }
}

void libqemu_add_cpu_pc_entry_watch(uint64_t pc)
{
    unsigned int i;

    if (pc == 0) {
        return;
    }

    for (i = 0; i < context.cpu_pc_entry_watches.count; ++i) {
        if (context.cpu_pc_entry_watches.pcs[i] == pc) {
            return;
        }
    }

    if (context.cpu_pc_entry_watches.count >= LIBQEMU_CPU_PC_ENTRY_WATCH_MAX) {
        return;
    }

    context.cpu_pc_entry_watches.pcs[context.cpu_pc_entry_watches.count++] = pc;
}

void libqemu_clear_cpu_pc_entry_watches(void)
{
    context.cpu_pc_entry_watches.count = 0;
}

bool libqemu_cpu_pc_entry_cb_enabled(void)
{
    return context.cpu_pc_entry_cb.cb != NULL;
}

bool libqemu_cpu_pc_entry_watches_enabled(void)
{
    return context.cpu_pc_entry_watches.count != 0;
}

bool libqemu_cpu_pc_entry_cb(CPUState *cpu, uint64_t pc)
{
    LibQemuCpuPcEntryFn cb = context.cpu_pc_entry_cb.cb;
    void *opaque = context.cpu_pc_entry_cb.opaque;

    if (cb) {
        return cb((QemuObject *)cpu, pc, opaque);
    }
    return false;
}

bool libqemu_cpu_pc_entry_watch_same_page(uint64_t pc, uint64_t page_mask)
{
    unsigned int i;

    if (context.cpu_pc_entry_watches.count == 0) {
        return false;
    }

    for (i = 0; i < context.cpu_pc_entry_watches.count; ++i) {
        if (((pc ^ context.cpu_pc_entry_watches.pcs[i]) & page_mask) == 0) {
            return true;
        }
    }
    return false;
}

void libqemu_cpu_end_of_loop_cb(CPUState *cpu)
{
    if (libqemu_shutdown_requested()) {
        return;
    }
    LibQemuCpuEndOfLoopFn cb = context.cpu_end_of_loop_cb.cb;
    void *opaque = context.cpu_end_of_loop_cb.opaque;

    if (cb) {
        cb((QemuObject *)cpu, opaque);
    }
}

void libqemu_set_cpu_kick_cb(LibQemuCpuKickFn cb, void *opaque)
{
    context.cpu_kick_cb.cb = cb;
    context.cpu_kick_cb.opaque = opaque;
}

void libqemu_cpu_kick_cb(CPUState *cpu)
{
    if (libqemu_shutdown_requested()) {
        return;
    }
    LibQemuCpuKickFn cb = context.cpu_kick_cb.cb;
    void *opaque = context.cpu_kick_cb.opaque;

    if (cb) {
        cb((QemuObject *)cpu, opaque);
    }
}

void libqemu_set_iommu_translate_cb(LibQemuIOMMUTranslateFn cb, void *opaque)
{
    context.iommu_translate_cb.cb = cb;
    context.iommu_translate_cb.opaque = opaque;
}

void libqemu_set_iommu_attrs_to_index_cb(LibQemuIOMMUAttrsToIndexFn cb, void *opaque)
{
    context.iommu_attrs_to_index_cb.cb = cb;
    context.iommu_attrs_to_index_cb.opaque = opaque;
}

void libqemu_set_iommu_num_indexes_cb(LibQemuIOMMUNumIndexesFn cb, void *opaque)
{
    context.iommu_num_indexes_cb.cb = cb;
    context.iommu_num_indexes_cb.opaque = opaque;
}
/* Not in header file due to IOMMUAccessFlags enum */

IOMMUTLBEntry libqemu_iommu_translate_cb(IOMMUMemoryRegion *mr, hwaddr addr,
                                         IOMMUAccessFlags flag, int iommu_idx)
{
    LibQemuIOMMUTranslateFn cb = context.iommu_translate_cb.cb;
    void *opaque = context.iommu_translate_cb.opaque;

    if (likely(cb)) {
        return cb(mr, opaque, addr, flag, iommu_idx);
    }
    g_assert_not_reached();
}

int libqemu_iommu_attrs_to_index_cb(IOMMUMemoryRegion *mr, MemTxAttrs attrs)
{
    LibQemuIOMMUAttrsToIndexFn cb = context.iommu_attrs_to_index_cb.cb;
    void *opaque = context.iommu_attrs_to_index_cb.opaque;

    return cb ? cb(mr, opaque, attrs) : 0;
}

int libqemu_iommu_num_indexes_cb(IOMMUMemoryRegion *mr)
{
    LibQemuIOMMUNumIndexesFn cb = context.iommu_num_indexes_cb.cb;
    void *opaque = context.iommu_num_indexes_cb.opaque;

    return cb ? cb(mr, opaque) : 1;
}

void libqemu_enable_opengl(void)
{
    display_opengl = true;
}

void libqemu_set_autostart(int a)
{
    autostart = a;
}
