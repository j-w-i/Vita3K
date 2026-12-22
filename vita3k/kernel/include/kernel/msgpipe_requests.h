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

#include <kernel/sync_primitives.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <mem/ptr.h>

#include <deque>
#include <mutex>
#include <thread>
#include <vector>

struct KernelState;
struct MemState;

// The message pipe calls with DONT_WAIT, which return at once and end in the background
// =====================================================================================
//
// As VitaAutotests measured it on a PS Vita TV on firmware 3.65.
//
//  - The call copies the list of its pieces and queues a request. One of 8 workers that the process
//    has takes the requests in order, each makes the ordinary send or receive that waits, and the
//    pipe's event tells how it ended. A worker counts as a waiting thread of the pipe, so a ninth
//    request doesn't show there until one of the workers is free.
//  - The timeout word, the buffers and the sizes of the pieces are only looked at by the worker, so a
//    bad one gives an error event, and the timeout counts from there. The size word isn't used.
//  - The request waits in the pipe at the priority its caller had at the call.
//  - A request holds the object and not the UID. It ends with no event if the last UID went before a
//    worker took it, or if the object isn't a message pipe.
//  - A process may have 255 requests that didn't end. A call past that fails, but it counts as a
//    request that never ends, so there is room for one less from then on.
class MsgPipeRequests {
public:
    explicit MsgPipeRequests(KernelState &kernel);
    ~MsgPipeRequests();
    MsgPipeRequests(const MsgPipeRequests &) = delete;
    MsgPipeRequests &operator=(const MsgPipeRequests &) = delete;

    enum class Kind : uint8_t {
        send,
        receive,
    };

    // Queues a call of caller with these arguments, on no pipe for an object of another class, or
    // returns the error for the one that can't be queued
    SceInt32 submit(ThreadState &caller, Kind kind, MsgPipeRef pipe, SceUInt32 wait_mode, Ptr<const MsgPipeVector> list, SceUInt32 count, Ptr<SceUInt32> timeout);

    // Drops every request and ends the workers, once no guest thread runs anymore. Requests are taken
    // again after it.
    void stop();

private:
    static constexpr std::size_t MAX_WORKERS = 8;
    static constexpr SceUInt32 MAX_PENDING = 255;
    // A list of 2 MiB fits in the kernel's memory and one of 4 MiB doesn't
    static constexpr SceUInt32 MAX_PIECES = MiB(2) / sizeof(MsgPipeVector);

    struct Request {
        MsgPipeRef pipe;
        Kind kind;
        SceUInt32 wait_mode;
        std::vector<MsgPipeVector> pieces;
        Ptr<SceUInt32> timeout;
        int priority;
    };
    struct Worker {
        ThreadStateRef thread;
        std::thread host;
    };

    void add_worker(MemState &mem);
    // What a worker does until it is stopped
    void run(ThreadState &worker);

    KernelState &kernel;

    // No other lock is taken with it held
    std::mutex mutex;
    std::deque<Request> queue;
    // The requests that didn't end
    SceUInt32 pending = 0;
    // The room that refused calls took for good
    SceUInt32 lost = 0;
    // The last call was refused for the limit
    bool last_refused = false;
    std::vector<Worker> workers;
    // Counts the requests in the queue. The workers wait on it like any thread of the kernel waits.
    SemaphoreRef queued;
};
