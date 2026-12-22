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

#include <kernel/memory.h>
#include <kernel/state.h>
#include <mem/functions.h>
#include <mem/ptr.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

// A thread that gave up its core in a kernel call that blocks the host, when the emulator pauses
// before the call ends. Its next guest code comes after the pause.
struct ThreadPauseTest : testing::TestWithParam<bool> {
    MemState mem;
    std::unique_ptr<KernelState> kernel;
    Address function = 0;
    std::atomic<bool> in_call = false;
    std::atomic<bool> call_ends = false;
    std::atomic<bool> guest_ran = false;

    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        kernel = std::make_unique<KernelState>();
        kernel->obj_store.create<SysmemState>();
        ASSERT_TRUE(kernel->init(mem, [](CPUState &, uint32_t, SceUID) { return CallResult{}; }, true, GetParam()));
        function = alloc(mem, GUEST_PAGE_SIZE, "function");
        ASSERT_TRUE(function);
        // bx lr
        *Ptr<uint32_t>(function).get(mem) = 0xE12FFF1E;
    }

    // Starts the thread and pauses once it is in its call, which ends in the pause
    void pause_in_call() {
        const HostEntry entry = [this](ThreadState &thread) {
            ThreadState::release_core();
            in_call = true;
            while (!call_ends)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (thread.call_guest(function, {}))
                guest_ran = true;
            return 0;
        };
        const auto thread = kernel->create_thread(mem, "thread", entry, SCE_KERNEL_DEFAULT_PRIORITY_USER, 0, GUEST_PAGE_SIZE, 0, ObjectOwner::app);
        ASSERT_TRUE(thread);
        ASSERT_EQ((*thread)->start(0, Ptr<void>()), 0);
        ASSERT_TRUE(wait_until([&] { return in_call.load(); }));
        kernel->set_threads_paused(true);
        call_ends = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        EXPECT_FALSE(guest_ran);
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

TEST_P(ThreadPauseTest, goes_on_after_the_pause) {
    pause_in_call();
    kernel->set_threads_paused(false);
    EXPECT_TRUE(wait_until([&] { return guest_ran.load(); }));
    kernel->deinit(mem);
}

TEST_P(ThreadPauseTest, ends_with_the_app_in_the_pause) {
    pause_in_call();
    // Waits until every thread ended
    kernel->deinit(mem);
    EXPECT_FALSE(guest_ran);
}

INSTANTIATE_TEST_SUITE_P(BothModes, ThreadPauseTest, testing::Bool(), [](const auto &info) { return info.param ? "core_per_thread" : "shared_cores"; });
