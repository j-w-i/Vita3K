// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <kernel/vm_exception.h>

#include <cpu/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>

#include <util/log.h>

#include <algorithm>
#include <mutex>

VmExceptions::VmExceptions()
    : WithClass(SCE_KERNEL_ATTR_TH_FIFO, "") {}

bool VmExceptions::try_take(SceUInt32 types, Record &record) {
    const auto it = std::ranges::find_if(records, [&](const Record &queued) { return queued.type & types; });
    if (it == records.end())
        return false;
    record = *it;
    records.erase(it);
    return true;
}

SceInt32 VmExceptions::wait(ThreadState &thread, SceUInt32 types, Record &record, SceUInt32 *timeout, bool callbacks) {
    const Deadline deadline = deadline_from(timeout);
    std::unique_lock<std::mutex> guard(mutex);
    if (taker)
        return SCE_KERNEL_ERROR_VM_EXCEPTION_WAITED;
    taker = &record;
    SceInt32 result;
    do {
        result = run_wait_callbacks(guard, thread, callbacks);
        if (result != SCE_KERNEL_OK || try_take(types, record))
            break;
        // The wait type is a guess. With 0 the thread would show as one that doesn't wait.
        result = Waitable::wait(guard, thread, wait_type(SCE_KERNEL_WAITTYPE_WAITTHSUSPEND, callbacks), { .pattern = types }, deadline, timeout);
    } while (result == SCE_KERNEL_ERROR_NOTIFY_CALLBACK);
    taker = nullptr;
    return result;
}

void VmExceptions::add(const Record &record) {
    const std::lock_guard<std::mutex> guard(mutex);
    ThreadState *const waiter = first_waiter();
    if (!waiter || !(waiter->wait_request().pattern & record.type)) {
        records.push_back(record);
        return;
    }
    *taker = record;
    wake_waiter(*waiter);
}

void ThreadState::guest_fault(const GuestExit &exit) {
    SceUInt32 type = 0;
    if (exit.kind == GuestExit::Kind::breakpoint)
        type = SCE_KERNEL_VM_EXCEPTION_BREAKPOINT;
    else if (exit.fault == GuestFault::data_abort)
        type = SCE_KERNEL_VM_EXCEPTION_DATA_ABORT;
    else if (exit.fault == GuestFault::prefetch_abort)
        type = SCE_KERNEL_VM_EXCEPTION_PREFETCH_ABORT;
    // An undefined instruction ends the app in a VM thread too
    if (!(thread_attr & SCE_KERNEL_THREAD_ATTR_VM) || type == 0) {
        LOG_CRITICAL("Thread {} ({}) faulted at 0x{:x}, ending the app", name, id, cpu->get_pc());
        kernel.request_process_exit(0);
        return;
    }
    {
        // It stays at the instruction, which runs again after a resume
        const std::lock_guard<std::mutex> lock(thread_mutex);
        ++vm_suspend_count;
    }
    kernel.vm_exceptions->add({ .thread_id = id, .type = type, .address = exit.value });
}
