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

#include <io/types.h>

#include <array>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// The queue of the async io requests. Each priority has its own host thread, started by its first
// request, so a request never waits for one of a worse priority, and the requests of one priority
// run in the order they were submitted.
class AsyncQueue {
public:
    // Does the io call and gives its result
    using Work = std::function<SceInt64()>;
    // Hands the result to the request's event. It runs with the queue locked, so no other call sees
    // a request that ended with no result set, and it must not call the queue.
    using Finish = std::function<void(SceInt64 result)>;

    enum class Cancel {
        unknown,
        cancelled,
        running,
        finished,
    };

    enum class Release {
        unknown,
        busy,
        released,
    };

    AsyncQueue() = default;
    AsyncQueue(const AsyncQueue &) = delete;
    AsyncQueue &operator=(const AsyncQueue &) = delete;
    ~AsyncQueue();

    // Queues the request uid on descriptor fd, 0 for a request on no descriptor
    void submit(SceUID uid, SceUID fd, int priority, Work work, Finish finish);
    // Queues the close of a descriptor. It runs once the requests submitted before it on the
    // descriptor ended, whatever their priority.
    void submit_close(SceUID uid, SceUID fd, int priority, Work work, Finish finish);
    // Takes a request that didn't start out of the queue
    Cancel cancel(SceUID uid);
    // Forgets a request that ended if result_taken, which runs with the queue locked, gives true
    Release release(SceUID uid, const std::function<bool()> &result_taken);
    // Waits until the requests submitted on fd ended. A request's work must not call it.
    void wait_for_descriptor(SceUID fd);
    // Drops the requests that didn't start, waits for the ones that run and ends the workers. The
    // queue takes requests again after it.
    void stop();

private:
    enum class State {
        // A close that waits for the requests before it on its descriptor
        held,
        queued,
        running,
        finished,
    };

    struct Request {
        SceUID uid;
        SceUID fd;
        int priority;
        State state;
        Work work;
        Finish finish;
    };
    using RequestPtr = std::shared_ptr<Request>;

    struct Level {
        std::deque<RequestPtr> queue;
        std::condition_variable submitted;
        std::thread worker;
    };

    void run(int priority);
    // These need the mutex held
    void add(const RequestPtr &request);
    // Hands a request to the worker of its priority
    void enqueue(const RequestPtr &request);
    // Takes a request that ended off its descriptor, and queues a close that waited for it
    void leave_descriptor(const Request &request);

    std::mutex mutex;
    std::array<Level, IO_PRIORITY_MAX + 1> levels;
    std::map<SceUID, RequestPtr> requests;
    // The requests that didn't end of each descriptor, in the order they were submitted
    std::map<SceUID, std::vector<RequestPtr>> descriptors;
    std::condition_variable descriptor_left;
    bool stopping = false;
};
