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

void AsyncQueue::submit_close(const SceUID uid, const SceUID fd, int priority, Work work, Finish finish) {
    const std::lock_guard lock(mutex);
    if (const auto descriptor = descriptors.find(fd); descriptor != descriptors.end()) {
        for (int worse = priority + 1; worse <= IO_PRIORITY_MAX; worse++) {
            if (descriptor->second[worse] != 0)
                priority = worse;
        }
    }
    add(std::make_shared<Request>(Request{ uid, fd, priority, State::queued, std::move(work), std::move(finish) }));
}

void AsyncQueue::add(const RequestPtr &request) {
    if (stopping)
        return;
    requests.emplace(request->uid, request);
    if (request->fd != 0)
        descriptors[request->fd][request->priority]++;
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
    descriptor->second[request.priority]--;
    if (std::ranges::any_of(descriptor->second, [](const int count) { return count != 0; }))
        return;
    descriptors.erase(descriptor);
    descriptor_left.notify_all();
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
        for (Level &level : levels) {
            for (const RequestPtr &request : level.queue) {
                leave_descriptor(*request);
                requests.erase(request->uid);
            }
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
