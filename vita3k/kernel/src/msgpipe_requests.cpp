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
#include <kernel/msgpipe_requests.h>

#include <cpu/state.h>
#include <kernel/state.h>
#include <mem/functions.h>
#include <util/thread.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <utility>

namespace {
// The CPU of a worker, which never runs guest code. Its waits still save and restore registers.
class IdleCpu final : public CPUState {
public:
    IdleCpu(MemState &mem, SceUID thread_id)
        : CPUState(mem, thread_id, 0) {}

    GuestExit run(RunMode) override { return { .kind = GuestExit::Kind::stopped }; }
    void request_stop() override {}
    void invalidate_jit_cache(Address, size_t) override {}
    void clear_exclusive() override {}

    uint32_t get_reg(uint8_t) override { return 0; }
    void set_reg(uint8_t, uint32_t) override {}
    uint32_t get_cpsr() override { return 0; }
    void set_cpsr(uint32_t) override {}
    uint32_t get_tpidruro() override { return 0; }
    void set_tpidruro(uint32_t) override {}
    uint32_t get_tpidrurw() override { return 0; }
    void set_tpidrurw(uint32_t) override {}
    float get_float_reg(uint8_t) override { return 0; }
    void set_float_reg(uint8_t, float) override {}
    uint32_t get_fpscr() override { return 0; }
    void set_fpscr(uint32_t) override {}
    CPUContext get_context() override { return {}; }
    void set_context(const CPUContext &) override {}

    void set_log_code(bool) override {}
    void set_log_mem(bool) override {}
    bool get_log_mem() override { return false; }
};
} // namespace

MsgPipeRequests::MsgPipeRequests(KernelState &kernel)
    : kernel(kernel)
    , queued(SemaphoreRef::make(0, "MsgPipeRequests", 0, std::numeric_limits<SceInt32>::max())) {}

MsgPipeRequests::~MsgPipeRequests() {
    stop();
}

SceInt32 MsgPipeRequests::submit(ThreadState &caller, Kind kind, MsgPipeRef pipe, SceUInt32 wait_mode, Ptr<const MsgPipeVector> list, SceUInt32 count, Ptr<SceUInt32> timeout) {
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (pending + lost >= MAX_PENDING) {
            // Only the first refusal in a row takes room, since what more of them do wasn't measured and
            // an app may try again until there is room
            if (!std::exchange(last_refused, true))
                ++lost;
            return SCE_KERNEL_ERROR_MSG_PIPE_REQUEST_LIMIT;
        }
        last_refused = false;
        ++pending;
    }
    // The caller may reuse its list at once
    SceInt32 error = SCE_KERNEL_OK;
    std::vector<MsgPipeVector> pieces;
    if (count > MAX_PIECES) {
        error = SCE_KERNEL_ERROR_NO_MEMORY;
    } else {
        pieces.resize(count);
        if (!copy_from_guest(caller.mem, pieces.data(), list.address(), count * sizeof(MsgPipeVector)))
            error = SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    }
    const int priority = caller.get_priority();
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (error) {
            --pending;
            return error;
        }
        queue.push_back({ std::move(pipe), kind, wait_mode & ~SCE_KERNEL_MSG_PIPE_MODE_DONT_WAIT, std::move(pieces), timeout, priority });
        // A new worker only while every one there is may be busy
        if (workers.size() < std::min<std::size_t>(pending, MAX_WORKERS))
            add_worker(caller.mem);
    }
    static_cast<void>(queued->signal(1));
    return SCE_KERNEL_OK;
}

void MsgPipeRequests::add_worker(MemState &mem) {
    // It has no UID in the object table and no memory of the app, so the app can't see it
    const SceUID id = kernel.get_next_uid();
    const HostEntry entry = [this](ThreadState &worker) {
        run(worker);
        return 0;
    };
    auto thread = ThreadStateRef::make(id, kernel, mem, std::make_unique<IdleCpu>(mem, id), "MsgPipeRequests", entry, SCE_KERNEL_HIGHEST_PRIORITY_USER, SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT, 0, 0);
    std::thread host([thread] {
        util::set_current_thread_name(thread->name);
        thread->run_kernel_worker();
    });
    workers.push_back({ std::move(thread), std::move(host) });
}

void MsgPipeRequests::run(ThreadState &worker) {
    // The wait only fails once stop() ends the worker
    while (queued->wait(worker, 1, nullptr, false) == SCE_KERNEL_OK) {
        Request request{};
        {
            const std::lock_guard<std::mutex> lock(mutex);
            request = std::move(queue.front());
            queue.pop_front();
        }
        if (request.pipe) {
            // It queues in the pipe like its caller would have at the call
            worker.change_base_priority(request.priority);
            const MsgPipePieces pieces(request.pieces);
            // The result goes to the pipe's event
            if (request.kind == Kind::send)
                static_cast<void>(request.pipe->send(worker, request.wait_mode, pieces, Ptr<SceSize>(), request.timeout, false));
            else
                static_cast<void>(request.pipe->receive(worker, request.wait_mode, pieces, Ptr<SceSize>(), request.timeout, false));
            request.pipe = nullptr;
            // The next request starts promptly, whatever the last one's caller was
            worker.change_base_priority(SCE_KERNEL_HIGHEST_PRIORITY_USER);
        }
        const std::lock_guard<std::mutex> lock(mutex);
        --pending;
    }
}

void MsgPipeRequests::stop() {
    std::vector<Worker> ending;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        ending.swap(workers);
    }
    for (Worker &worker : ending)
        worker.thread->remove();
    for (Worker &worker : ending)
        worker.host.join();
    // A worker that was stopped may have left counts for requests it didn't take
    const std::lock_guard<std::mutex> lock(mutex);
    queue.clear();
    pending = 0;
    lost = 0;
    last_refused = false;
    queued = SemaphoreRef::make(0, "MsgPipeRequests", 0, std::numeric_limits<SceInt32>::max());
}
