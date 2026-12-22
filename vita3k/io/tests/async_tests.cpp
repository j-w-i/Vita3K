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

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>

// A request that runs until it is let go
class HeldRequest {
    std::promise<void> started;
    std::promise<void> let_go;
    std::promise<SceInt64> ended;

public:
    void submit(AsyncQueue &queue, const SceUID uid, const SceUID fd, const int priority) {
        queue.submit(
            uid, fd, priority, [this] {
                started.set_value();
                let_go.get_future().wait();
                return SceInt64{ 7 }; },
            [this](const SceInt64 result) { ended.set_value(result); });
        started.get_future().wait();
    }
    void end() { let_go.set_value(); }
    SceInt64 result() { return ended.get_future().get(); }
};

static bool taken() {
    return true;
}

TEST(AsyncQueue, RunsAPriorityInOrder) {
    AsyncQueue queue;
    std::vector<int> order;
    std::promise<void> done;
    for (int i = 1; i <= 50; i++) {
        queue.submit(
            i, 0, 2, [&order, i] { order.push_back(i); return SceInt64{ i }; },
            [&done](const SceInt64 result) { if (result == 50) done.set_value(); });
    }
    done.get_future().wait();
    ASSERT_EQ(order.size(), 50u);
    for (int i = 0; i < 50; i++)
        EXPECT_EQ(order[i], i + 1);
}

TEST(AsyncQueue, OtherPriorityDoesNotWait) {
    AsyncQueue queue;
    HeldRequest slow, fast;
    slow.submit(queue, 1, 0, 2);
    fast.submit(queue, 2, 0, 1);
    fast.end();
    EXPECT_EQ(fast.result(), 7);
    slow.end();
    EXPECT_EQ(slow.result(), 7);
}

TEST(AsyncQueue, CancelTakesOnlyQueuedRequests) {
    AsyncQueue queue;
    HeldRequest held;
    held.submit(queue, 1, 0, 2);
    std::atomic<bool> ran = false;
    queue.submit(
        2, 0, 2, [&ran] { ran = true; return SceInt64{ 0 }; }, [](SceInt64) {});
    EXPECT_EQ(queue.cancel(1), AsyncQueue::Cancel::running);
    EXPECT_EQ(queue.cancel(2), AsyncQueue::Cancel::cancelled);
    EXPECT_EQ(queue.cancel(2), AsyncQueue::Cancel::unknown);
    EXPECT_EQ(queue.release(1, taken), AsyncQueue::Release::busy);
    held.end();
    held.result();
    EXPECT_EQ(queue.cancel(1), AsyncQueue::Cancel::finished);
    EXPECT_EQ(queue.release(1, [] { return false; }), AsyncQueue::Release::busy);
    EXPECT_EQ(queue.release(1, taken), AsyncQueue::Release::released);
    EXPECT_EQ(queue.release(1, taken), AsyncQueue::Release::unknown);
    EXPECT_FALSE(ran);
}

TEST(AsyncQueue, CloseRunsBehindWorsePriorities) {
    AsyncQueue queue;
    HeldRequest held;
    held.submit(queue, 1, 5, 3);
    std::atomic<bool> read = false;
    std::promise<bool> closed;
    queue.submit(
        2, 5, 3, [&read] { read = true; return SceInt64{ 0 }; }, [](SceInt64) {});
    queue.submit_close(
        3, 5, 0, [&] { closed.set_value(read); return SceInt64{ 0 }; }, [](SceInt64) {});
    held.end();
    EXPECT_TRUE(closed.get_future().get());
    queue.wait_for_descriptor(5);
    EXPECT_EQ(queue.cancel(3), AsyncQueue::Cancel::finished);
}

TEST(AsyncQueue, CloseRunsBehindBetterPriorities) {
    AsyncQueue queue;
    HeldRequest read, write;
    read.submit(queue, 1, 5, 1);
    write.submit(queue, 2, 5, 2);
    std::atomic<int> closes = 0;
    std::promise<int> first, second;
    const auto close = [&](const SceUID uid, std::promise<int> &closed) {
        queue.submit_close(
            uid, 5, 3, [&] { closed.set_value(++closes); return SceInt64{ 0 }; }, [](SceInt64) {});
    };
    close(3, first);
    close(4, second);
    // The worker of the close is free and must leave it
    HeldRequest other;
    other.submit(queue, 5, 0, 3);
    write.end();
    write.result();
    other.end();
    other.result();
    EXPECT_EQ(closes, 0);
    read.end();
    EXPECT_EQ(first.get_future().get(), 1);
    EXPECT_EQ(second.get_future().get(), 2);
    queue.wait_for_descriptor(5);
}

TEST(AsyncQueue, CancelTakesAWaitingClose) {
    AsyncQueue queue;
    HeldRequest read;
    read.submit(queue, 1, 5, 1);
    std::atomic<bool> ran = false;
    std::promise<void> closed;
    queue.submit_close(
        2, 5, 3, [&] { ran = true; return SceInt64{ 0 }; }, [](SceInt64) {});
    queue.submit_close(
        3, 5, 2, [&] { closed.set_value(); return SceInt64{ 0 }; }, [](SceInt64) {});
    EXPECT_EQ(queue.release(2, taken), AsyncQueue::Release::busy);
    EXPECT_EQ(queue.cancel(2), AsyncQueue::Cancel::cancelled);
    read.end();
    closed.get_future().wait();
    queue.wait_for_descriptor(5);
    EXPECT_FALSE(ran);
}

TEST(AsyncQueue, CancelLetsAWaitingCloseRun) {
    AsyncQueue queue;
    HeldRequest other;
    other.submit(queue, 1, 0, 1);
    std::promise<void> closed;
    queue.submit(
        2, 5, 1, [] { return SceInt64{ 0 }; }, [](SceInt64) {});
    queue.submit_close(
        3, 5, 3, [&] { closed.set_value(); return SceInt64{ 0 }; }, [](SceInt64) {});
    EXPECT_EQ(queue.cancel(2), AsyncQueue::Cancel::cancelled);
    closed.get_future().wait();
    other.end();
    other.result();
}

TEST(AsyncQueue, StopDropsAWaitingClose) {
    AsyncQueue queue;
    HeldRequest read;
    read.submit(queue, 1, 5, 1);
    std::atomic<bool> ran = false;
    queue.submit_close(
        2, 5, 3, [&] { ran = true; return SceInt64{ 0 }; }, [](SceInt64) {});
    std::thread stopper([&queue] { queue.stop(); });
    while (queue.release(2, taken) != AsyncQueue::Release::unknown)
        std::this_thread::yield();
    read.end();
    stopper.join();
    queue.wait_for_descriptor(5);
    EXPECT_FALSE(ran);
}

TEST(AsyncQueue, AnExceptionIsAnIoError) {
    AsyncQueue queue;
    std::promise<SceInt64> ended;
    queue.submit(
        1, 0, 2, []() -> SceInt64 { throw std::runtime_error("test"); }, [&ended](const SceInt64 result) { ended.set_value(result); });
    EXPECT_EQ(static_cast<int>(ended.get_future().get()), SCE_ERROR_ERRNO_EIO);
}

TEST(AsyncQueue, StopDropsQueuedRequestsAndStartsAgain) {
    AsyncQueue queue;
    HeldRequest held;
    held.submit(queue, 1, 5, 2);
    std::atomic<bool> ran = false;
    queue.submit(
        2, 5, 2, [&ran] { ran = true; return SceInt64{ 0 }; }, [](SceInt64) {});
    std::thread stopper([&queue] { queue.stop(); });
    // The queued request goes while the other one still runs
    while (queue.release(2, taken) != AsyncQueue::Release::unknown)
        std::this_thread::yield();
    held.end();
    stopper.join();
    EXPECT_FALSE(ran);
    queue.wait_for_descriptor(5);
    EXPECT_EQ(queue.cancel(1), AsyncQueue::Cancel::unknown);

    HeldRequest again;
    again.submit(queue, 3, 0, 2);
    again.end();
    EXPECT_EQ(again.result(), 7);
}
