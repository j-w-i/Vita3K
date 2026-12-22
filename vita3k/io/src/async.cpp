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

#include <io/async.h>

#include <io/io.h>
#include <util/log.h>
#include <util/thread.h>

#include <algorithm>
#include <exception>
#include <string>
#include <utility>

AsyncQueue::~AsyncQueue() {
    stop();
}

void AsyncQueue::submit(const SceUID uid, const SceUID fd, const int priority, Work work, Finish finish) {
    const std::lock_guard lock(mutex);
    add(std::make_shared<Request>(Request{ uid, fd, priority, State::queued, std::move(work), std::move(finish) }));
}

void AsyncQueue::submit_close(const SceUID uid, const SceUID fd, const int priority, Work work, Finish finish) {
    const std::lock_guard lock(mutex);
    const auto descriptor = descriptors.find(fd);
    // Behind requests of its own priority the queue keeps the order
    const bool wait = descriptor != descriptors.end()
        && std::ranges::any_of(descriptor->second, [&](const RequestPtr &request) { return request->state == State::held || request->priority != priority; });
    add(std::make_shared<Request>(Request{ uid, fd, priority, wait ? State::held : State::queued, std::move(work), std::move(finish) }));
}

void AsyncQueue::add(const RequestPtr &request) {
    if (stopping)
        return;
    requests.emplace(request->uid, request);
    if (request->fd != 0)
        descriptors[request->fd].push_back(request);
    if (request->state == State::queued)
        enqueue(request);
}

void AsyncQueue::enqueue(const RequestPtr &request) {
    Level &level = levels[request->priority];
    level.queue.push_back(request);
    if (!level.worker.joinable())
        level.worker = std::thread(&AsyncQueue::run, this, request->priority);
    level.submitted.notify_one();
}

void AsyncQueue::run(const int priority) {
    util::set_current_thread_name("AsyncIo" + std::to_string(priority));
    Level &level = levels[priority];
    std::unique_lock lock(mutex);
    while (true) {
        level.submitted.wait(lock, [&] { return stopping || !level.queue.empty(); });
        if (stopping)
            return;
        const RequestPtr request = std::move(level.queue.front());
        level.queue.pop_front();
        request->state = State::running;
        lock.unlock();
        SceInt64 result;
        try {
            result = request->work();
        } catch (const std::exception &error) {
            // Nothing above would catch it
            LOG_ERROR("Async io request {} failed: {}", log_hex(request->uid), error.what());
            result = SCE_ERROR_ERRNO_EIO;
        }
        lock.lock();
        request->state = State::finished;
        leave_descriptor(*request);
        request->finish(result);
        // Nothing runs them again, and they keep the event
        request->work = nullptr;
        request->finish = nullptr;
    }
}

void AsyncQueue::leave_descriptor(const Request &request) {
    const auto descriptor = descriptors.find(request.fd);
    if (descriptor == descriptors.end())
        return;
    std::vector<RequestPtr> &pending = descriptor->second;
    std::erase_if(pending, [&](const RequestPtr &other) { return other.get() == &request; });
    if (pending.empty()) {
        descriptors.erase(descriptor);
        descriptor_left.notify_all();
        return;
    }
    const RequestPtr &first = pending.front();
    if (first->state == State::held && !stopping) {
        first->state = State::queued;
        enqueue(first);
    }
}

AsyncQueue::Cancel AsyncQueue::cancel(const SceUID uid) {
    const std::lock_guard lock(mutex);
    const auto entry = requests.find(uid);
    if (entry == requests.end())
        return Cancel::unknown;
    const RequestPtr request = entry->second;
    if (request->state == State::running)
        return Cancel::running;
    if (request->state == State::finished)
        return Cancel::finished;
    std::erase(levels[request->priority].queue, request);
    requests.erase(entry);
    leave_descriptor(*request);
    return Cancel::cancelled;
}

AsyncQueue::Release AsyncQueue::release(const SceUID uid, const std::function<bool()> &result_taken) {
    const std::lock_guard lock(mutex);
    const auto entry = requests.find(uid);
    if (entry == requests.end())
        return Release::unknown;
    if (entry->second->state != State::finished || !result_taken())
        return Release::busy;
    requests.erase(entry);
    return Release::released;
}

void AsyncQueue::wait_for_descriptor(const SceUID fd) {
    std::unique_lock lock(mutex);
    descriptor_left.wait(lock, [&] { return !descriptors.contains(fd); });
}

void AsyncQueue::stop() {
    {
        const std::lock_guard lock(mutex);
        stopping = true;
        std::erase_if(requests, [&](const auto &entry) {
            const RequestPtr &request = entry.second;
            if (request->state != State::held && request->state != State::queued)
                return false;
            leave_descriptor(*request);
            return true;
        });
        for (Level &level : levels) {
            level.queue.clear();
            level.submitted.notify_all();
        }
    }
    for (Level &level : levels) {
        if (level.worker.joinable())
            level.worker.join();
    }
    const std::lock_guard lock(mutex);
    requests.clear();
    stopping = false;
}
