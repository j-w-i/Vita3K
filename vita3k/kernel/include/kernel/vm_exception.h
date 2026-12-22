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

#pragma once

#include <kernel/waitable.h>
#include <util/ref.h>

#include <deque>

// The kinds of faults a VM thread stops for and sceKernelWaitException waits for, one bit each
constexpr SceUInt32 SCE_KERNEL_VM_EXCEPTION_DATA_ABORT = 0x1;
constexpr SceUInt32 SCE_KERNEL_VM_EXCEPTION_PREFETCH_ABORT = 0x100;
constexpr SceUInt32 SCE_KERNEL_VM_EXCEPTION_BREAKPOINT = 0x200;
constexpr SceUInt32 SCE_KERNEL_VM_EXCEPTION_MASK = SCE_KERNEL_VM_EXCEPTION_DATA_ABORT | SCE_KERNEL_VM_EXCEPTION_PREFETCH_ABORT | SCE_KERNEL_VM_EXCEPTION_BREAKPOINT;

struct SceKernelVmExceptionInfo {
    SceSize size;
    SceUID threadId;
    SceUInt32 type;
    // Not written
    SceUInt32 unk_0C;
    // The address of a data abort, else not written
    Address address;
    // Not written
    SceUInt32 unk_14;
};
static_assert(sizeof(SceKernelVmExceptionInfo) == 0x18);

// The faults of the VM threads that no sceKernelWaitException took yet. A VM thread that faults stops
// like for a ForVM suspend, so the thread that waits here can fix it up and resume it.
class VmExceptions final : public WithClass<VmExceptions, Waitable> {
    friend class Ref<VmExceptions>;

    VmExceptions();

public:
    struct Record {
        SceUID thread_id = 0;
        SceUInt32 type = 0;
        Address address = 0;
    };

    // Takes the oldest record of one of the types, which waits for one until the timeout. Only one
    // thread waits at a time.
    SceInt32 wait(ThreadState &thread, SceUInt32 types, Record &record, SceUInt32 *timeout, bool callbacks);
    // Gives the record to the waiter, or keeps it for a later wait
    void add(const Record &record);

private:
    // Takes the oldest record of one of the types, with the lock held
    bool try_take(SceUInt32 types, Record &record);

    // Guarded by the lock
    std::deque<Record> records;
    // A thread is in wait(), and where its record goes
    Record *taker = nullptr;
};

using VmExceptionsRef = Ref<VmExceptions>;
