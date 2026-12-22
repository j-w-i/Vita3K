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

#include <cpu/state.h>
#include <kernel/state.h>
#include <mem/functions.h>
#include <mem/ptr.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <memory>
#include <thread>

// Message pipe calls that don't wait, made by a thread that never runs
struct MsgPipeRequestsTest : testing::Test {
    MemState mem;
    std::unique_ptr<KernelState> kernel;
    ThreadStateRef caller;
    // A list of one piece of 4 bytes, and its buffer
    Ptr<MsgPipeVector> list;
    Ptr<char> buffer;

    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        kernel = std::make_unique<KernelState>();
        kernel->timers.start();
        caller = ThreadStateRef::make(1, *kernel, mem, nullptr, "caller", Ptr<const void>(), SCE_KERNEL_DEFAULT_PRIORITY_USER, 0, 0, 0);
        const Address block = alloc(mem, GUEST_PAGE_SIZE, "block");
        ASSERT_TRUE(block);
        list = Ptr<MsgPipeVector>(block);
        buffer = Ptr<char>(block + 0x100);
        *list.get(mem) = { buffer.cast<void>(), 4 };
    }

    SceInt32 submit(MsgPipeRequests::Kind kind, const MsgPipeRef &pipe, Ptr<SceUInt32> timeout = {}) {
        return kernel->msg_pipe_requests.submit(*caller, kind, pipe, SCE_KERNEL_MSG_PIPE_MODE_FULL | SCE_KERNEL_MSG_PIPE_MODE_DONT_WAIT, list, 1, timeout);
    }

    // Leaves a receive waiting on the empty pipe with a timeout word that has pages of its own
    Ptr<SceUInt32> wait_with_timeout(const MsgPipeRef &pipe, SceUInt32 timeout) {
        const Ptr<SceUInt32> word(alloc(mem, GUEST_PAGE_SIZE, "timeout"));
        *word.get(mem) = timeout;
        EXPECT_EQ(submit(MsgPipeRequests::Kind::receive, pipe, word), 0);
        EXPECT_TRUE(wait_until([&] { return info(pipe).numReceiveWaitThreads == 1; }));
        return word;
    }

    // Whether the event of the pipe has bit, which a receive sets as it ends
    static bool received(const MsgPipeRef &pipe, SceUInt32 bit = SCE_KERNEL_EVENT_OUT) {
        SceUInt32 pattern = 0;
        SceUInt64 user_data = 0;
        return pipe->poll(bit, &pattern, &user_data) == SCE_KERNEL_OK;
    }

    static SceKernelMppInfo info(const MsgPipeRef &pipe) {
        SceKernelMppInfo info{};
        pipe->info(info);
        return info;
    }

    // Waits for at most 10 s
    static bool wait_until(auto condition) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!condition()) {
            if (std::chrono::steady_clock::now() > end)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }
};

TEST_F(MsgPipeRequestsTest, SendsAndReceives) {
    const MsgPipeRef pipe = MsgPipeRef::make(0, "pipe", GUEST_PAGE_SIZE, 0);
    std::memcpy(buffer.get(mem), "abcd", 4);
    EXPECT_EQ(submit(MsgPipeRequests::Kind::send, pipe), 0);
    EXPECT_TRUE(wait_until([&] { return info(pipe).freeSize == GUEST_PAGE_SIZE - 4; }));
    std::memset(buffer.get(mem), 0, 4);
    EXPECT_EQ(submit(MsgPipeRequests::Kind::receive, pipe), 0);
    EXPECT_TRUE(wait_until([&] { return info(pipe).freeSize == GUEST_PAGE_SIZE; }));
    kernel->msg_pipe_requests.stop();
    EXPECT_EQ(std::memcmp(buffer.get(mem), "abcd", 4), 0);
}

TEST_F(MsgPipeRequestsTest, StopEndsTheWaits) {
    for (int round = 0; round < 3; round++) {
        const MsgPipeRef pipe = MsgPipeRef::make(0, "pipe", GUEST_PAGE_SIZE, 0);
        for (int i = 0; i < 20; i++)
            EXPECT_EQ(submit(MsgPipeRequests::Kind::receive, pipe), 0);
        EXPECT_TRUE(wait_until([&] { return info(pipe).numReceiveWaitThreads == 8; }));
        kernel->msg_pipe_requests.stop();
        EXPECT_EQ(info(pipe).numReceiveWaitThreads, 0);
    }
    // Also right after the requests, when some workers didn't start yet
    for (int round = 0; round < 50; round++) {
        const MsgPipeRef pipe = MsgPipeRef::make(0, "pipe", GUEST_PAGE_SIZE, 0);
        for (int i = 0; i < 20; i++)
            EXPECT_EQ(submit(MsgPipeRequests::Kind::receive, pipe), 0);
        kernel->msg_pipe_requests.stop();
        EXPECT_EQ(info(pipe).numReceiveWaitThreads, 0);
    }
}

TEST_F(MsgPipeRequestsTest, Limit) {
    const MsgPipeRef pipe = MsgPipeRef::make(0, "pipe", GUEST_PAGE_SIZE, 0);
    const auto limit = static_cast<SceInt32>(SCE_KERNEL_ERROR_MSG_PIPE_REQUEST_LIMIT);
    for (int i = 0; i < 255; i++)
        EXPECT_EQ(submit(MsgPipeRequests::Kind::receive, pipe), 0);
    // Tries past the limit take the room of one request for good, however many there are
    for (int i = 0; i < 10; i++)
        EXPECT_EQ(submit(MsgPipeRequests::Kind::receive, pipe), limit);
    // A deleted pipe ends its requests
    pipe->on_delete(0);
    const MsgPipeRef other = MsgPipeRef::make(0, "other", GUEST_PAGE_SIZE, 0);
    // Requests run in order, so once a send ran the ones on the deleted pipe did too
    EXPECT_TRUE(wait_until([&] { return submit(MsgPipeRequests::Kind::send, other) == 0; }));
    EXPECT_TRUE(wait_until([&] { return info(other).freeSize != GUEST_PAGE_SIZE; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(other->try_receive(*caller, SCE_KERNEL_MSG_PIPE_MODE_FULL, MsgPipePieces(list, 1), Ptr<SceSize>()), 0);
    int accepted = 0;
    while (submit(MsgPipeRequests::Kind::receive, other) == 0)
        accepted++;
    EXPECT_EQ(accepted, 254);
}

TEST_F(MsgPipeRequestsTest, TimeLeftIsWrittenBeforeTheEvent) {
    const MsgPipeRef pipe = MsgPipeRef::make(0, "pipe", GUEST_PAGE_SIZE, 0);
    constexpr SceUInt32 timeout = 60'000'000;
    const Ptr<SceUInt32> word = wait_with_timeout(pipe, timeout);
    EXPECT_EQ(*word.get(mem), timeout);
    EXPECT_EQ(pipe->try_send(*caller, SCE_KERNEL_MSG_PIPE_MODE_FULL, MsgPipePieces(list, 1), Ptr<SceSize>()), 0);
    // The send that ends the wait writes it, also before the worker runs
    EXPECT_LT(*word.get(mem), timeout);
    EXPECT_GT(*word.get(mem), 0u);
    EXPECT_TRUE(wait_until([&] { return received(pipe); }));

    const MsgPipeRef other = MsgPipeRef::make(0, "other", GUEST_PAGE_SIZE, 0);
    const Ptr<SceUInt32> expired = wait_with_timeout(other, 1'000'000);
    EXPECT_TRUE(wait_until([&] { return received(other, SCE_KERNEL_EVENT_ERROR); }));
    EXPECT_EQ(*expired.get(mem), 0u);
}

// The caller doesn't wait, so its timeout word may be freed before the request ends
TEST_F(MsgPipeRequestsTest, TimeoutWordFreedBeforeTheStop) {
    const MsgPipeRef pipe = MsgPipeRef::make(0, "pipe", GUEST_PAGE_SIZE, 0);
    deallocate(mem, wait_with_timeout(pipe, 60'000'000).address());
    kernel->msg_pipe_requests.stop();
    EXPECT_EQ(info(pipe).numReceiveWaitThreads, 0);
}

TEST_F(MsgPipeRequestsTest, TimeoutWordFreedBeforeTheTimeout) {
    const MsgPipeRef pipe = MsgPipeRef::make(0, "pipe", GUEST_PAGE_SIZE, 0);
    deallocate(mem, wait_with_timeout(pipe, 1'000'000).address());
    EXPECT_TRUE(wait_until([&] { return received(pipe, SCE_KERNEL_EVENT_ERROR); }));
    EXPECT_EQ(info(pipe).numReceiveWaitThreads, 0);
}

TEST_F(MsgPipeRequestsTest, TimeoutWordFreedBeforeTheSend) {
    const MsgPipeRef pipe = MsgPipeRef::make(0, "pipe", GUEST_PAGE_SIZE, 0);
    deallocate(mem, wait_with_timeout(pipe, 60'000'000).address());
    EXPECT_EQ(pipe->try_send(*caller, SCE_KERNEL_MSG_PIPE_MODE_FULL, MsgPipePieces(list, 1), Ptr<SceSize>()), 0);
    EXPECT_TRUE(wait_until([&] { return received(pipe); }));
    EXPECT_EQ(info(pipe).numReceiveWaitThreads, 0);
}
