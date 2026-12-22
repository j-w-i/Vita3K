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

#include <kernel/thread/scheduler.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <utility>
#include <vector>

using State = SchedThread::State;
using Leave = Scheduler::Leave;
using Yield = Scheduler::Yield;

static constexpr SceInt32 core_mask(int core) {
    return 0x10000 << core;
}

class SchedulerTest : public testing::Test {
protected:
    void SetUp() override {
        scheduler.start(false);
        // Only the watchdog's own test wants it
        scheduler.set_paused(true);
    }

    void TearDown() override {
        Scheduler::bind(nullptr);
        for (SchedThread &thread : threads) {
            if (thread.state != State::off)
                scheduler.leave(thread, Leave::end);
        }
        scheduler.stop();
    }

    SchedThread &make(int priority, SceInt32 mask = 0) {
        return threads.emplace_back(static_cast<SceUID>(threads.size() + 1), nullptr, priority, mask);
    }

    // Makes a thread that runs on core, as far as its host thread knows too
    SchedThread &make_running(int priority, int core, SceInt32 mask = 0) {
        SchedThread &thread = make(priority, core_mask(core));
        scheduler.make_ready(thread);
        EXPECT_EQ(thread.core, core);
        Scheduler::wait_for_core(thread);
        scheduler.set_affinity_mask(thread, mask);
        return thread;
    }

    // The thread stops until a wake
    void wait(SchedThread &thread) {
        SchedThread *const caller = bound;
        call_from(&thread);
        scheduler.leave(thread, Leave::wait);
        call_from(caller);
    }

    // The calls until the next one come from thread's core
    void call_from(SchedThread *thread) {
        bound = thread;
        Scheduler::bind(thread);
    }

    Scheduler scheduler;
    std::deque<SchedThread> threads;
    SchedThread *bound = nullptr;
};

TEST_F(SchedulerTest, a_better_thread_takes_the_core_and_an_equal_one_waits) {
    SchedThread &low = make_running(0x60, 0, core_mask(0));
    SchedThread &equal = make(0x60, core_mask(0));
    scheduler.make_ready(equal);
    EXPECT_FALSE(low.yield_asked);
    SchedThread &high = make(0x50, core_mask(0));
    scheduler.make_ready(high);
    EXPECT_TRUE(low.yield_asked);
    EXPECT_EQ(scheduler.yield(low), Yield::interrupted);
    EXPECT_EQ(high.state, State::running);
    // The preempted thread goes ahead of its equal
    wait(high);
    EXPECT_EQ(low.state, State::running);
    EXPECT_NE(equal.state, State::running);
}

TEST_F(SchedulerTest, a_wake_by_the_running_thread_switches_in_its_call) {
    SchedThread &low = make_running(0x60, 0, core_mask(0));
    call_from(&low);
    SchedThread &high = make(0x50, core_mask(0));
    scheduler.make_ready(high);
    EXPECT_EQ(high.state, State::ready);
    EXPECT_EQ(scheduler.yield(low), Yield::switched_in_call);
    EXPECT_EQ(low.thread_preempts, 1u);
    EXPECT_EQ(low.interrupt_preempts, 0u);
}

TEST_F(SchedulerTest, a_thread_from_another_core_is_standby_until_a_switch) {
    SchedThread &running = make_running(0x50, 0, core_mask(0));
    SchedThread &other = make_running(0x50, 1, core_mask(1));
    call_from(&other);
    SchedThread &standby = make(0x58, core_mask(0));
    scheduler.make_ready(standby);
    EXPECT_EQ(standby.state, State::standby);
    // Lowered below a STANDBY thread, the running one keeps its core
    scheduler.set_priority(running, 0x60);
    EXPECT_EQ(scheduler.yield(running), Yield::kept_core);
    wait(running);
    EXPECT_EQ(standby.state, State::running);
}

TEST_F(SchedulerTest, the_shared_queue_spreads_over_the_cores) {
    std::vector<SchedThread *> shared;
    for (int i = 0; i < 4; ++i)
        scheduler.make_ready(*shared.emplace_back(&make(0xA0)));
    EXPECT_EQ(shared[0]->state, State::running);
    EXPECT_EQ(shared[1]->state, State::running);
    EXPECT_EQ(shared[2]->state, State::running);
    EXPECT_EQ(shared[3]->state, State::ready);
    EXPECT_EQ(scheduler.snapshot(*shared[3]).current_cpu, Scheduler::SHARED_QUEUE_CPU);
    wait(*shared[1]);
    EXPECT_EQ(shared[3]->core, 1);
}

TEST_F(SchedulerTest, starts_walk_down_the_busy_cores) {
    for (int core = 0; core < 3; ++core)
        make_running(0x48, core, core_mask(core));
    std::vector<int> cores;
    for (int i = 0; i < 6; ++i) {
        SchedThread &thread = make(0x48);
        scheduler.make_ready(thread);
        cores.push_back(thread.core);
    }
    for (size_t i = 1; i < cores.size(); ++i)
        EXPECT_EQ(cores[i], (cores[i - 1] + 2) % 3);
}

TEST_F(SchedulerTest, a_new_mask_moves_the_running_thread) {
    SchedThread &thread = make_running(0x60, 0);
    scheduler.set_affinity_mask(thread, core_mask(2));
    EXPECT_TRUE(thread.yield_asked);
    EXPECT_EQ(scheduler.yield(thread), Yield::interrupted);
    EXPECT_EQ(thread.state, State::running);
    EXPECT_EQ(thread.core, 2);
}

TEST_F(SchedulerTest, a_thread_without_its_core_queues_at_the_next_yield) {
    SchedThread &blocked = make_running(0x50, 0, core_mask(0));
    SchedThread &next = make(0x60, core_mask(0));
    scheduler.make_ready(next);
    scheduler.release_core(blocked);
    EXPECT_EQ(blocked.state, State::away);
    EXPECT_EQ(next.state, State::running);
    Scheduler::wait_for_core(next);
    EXPECT_TRUE(blocked.yield_asked);
    EXPECT_EQ(scheduler.yield(blocked), Yield::interrupted);
    EXPECT_TRUE(next.yield_asked);
    EXPECT_EQ(scheduler.yield(next), Yield::interrupted);
    EXPECT_EQ(blocked.state, State::running);
}

TEST_F(SchedulerTest, the_watchdog_takes_the_core_from_a_blocked_call_only) {
    SchedThread &blocked = make_running(0x50, 0, core_mask(0));
    SchedThread &computing = make_running(0x50, 1, core_mask(1));
    computing.enter_guest();
    SchedThread &first = make(0x60, core_mask(0));
    SchedThread &second = make(0x60, core_mask(1));
    scheduler.make_ready(first);
    scheduler.make_ready(second);
    scheduler.set_paused(false);
    for (int i = 0; i < 20; ++i)
        scheduler.watch();
    EXPECT_EQ(blocked.state, State::away);
    EXPECT_EQ(first.state, State::running);
    EXPECT_EQ(computing.state, State::running);
    EXPECT_NE(second.state, State::running);
}

TEST_F(SchedulerTest, own_cores_run_every_thread_at_once) {
    scheduler.start(true);
    for (int i = 0; i < 8; ++i) {
        SchedThread &thread = make(0x60, core_mask(0));
        scheduler.make_ready(thread);
        EXPECT_EQ(thread.state, State::running);
        Scheduler::wait_for_core(thread);
        EXPECT_FALSE(thread.yield_asked);
    }
}

TEST_F(SchedulerTest, open_runs_the_threads_that_wait) {
    make_running(0x50, 0, core_mask(0));
    SchedThread &ready = make(0x60, core_mask(0));
    SchedThread &shared = make(0xA0, core_mask(0));
    scheduler.make_ready(ready);
    scheduler.make_ready(shared);
    scheduler.open();
    EXPECT_EQ(ready.state, State::running);
    EXPECT_EQ(shared.state, State::running);
}

TEST_F(SchedulerTest, a_kernel_worker_takes_no_core) {
    SchedThread &running = make_running(0x60, 0, core_mask(0));
    SchedThread &worker = make(0x40, core_mask(0));
    worker.runs_beside = true;
    scheduler.make_ready(worker);
    EXPECT_EQ(worker.state, State::running);
    EXPECT_FALSE(running.yield_asked);
    wait(worker);
    EXPECT_EQ(worker.state, State::off);
    EXPECT_EQ(scheduler.cores_snapshot()[0].thread, running.id);
}

// Host threads that wait, wake each other, change priorities and masks and give up their cores all at
// once. A lost wake would leave one asleep forever, and so the test never ends.
TEST_F(SchedulerTest, no_wake_is_lost) {
    static constexpr int THREADS = 8;
    static constexpr int ROUNDS = 20000;
    struct Worker {
        std::unique_ptr<SchedThread> sched;
        // As a ThreadState's lock does, guards whether the thread waits
        std::mutex mutex;
        bool waiting = false;
    };
    std::array<Worker, THREADS> workers;
    for (int i = 0; i < THREADS; ++i)
        workers[i].sched = std::make_unique<SchedThread>(i + 1, nullptr, i % 2 ? 0x60 + i : 0xA0 + i, 0);

    std::array<std::atomic<int>, Scheduler::USER_CORES> owners{};
    std::atomic<int> two_on_a_core = 0;
    std::atomic<int> running = THREADS;
    const auto wake = [&](Worker &worker) {
        const std::lock_guard<std::mutex> lock(worker.mutex);
        if (std::exchange(worker.waiting, false))
            scheduler.make_ready(*worker.sched);
    };
    std::vector<std::thread> hosts;
    for (int i = 0; i < THREADS; ++i) {
        scheduler.make_ready(*workers[i].sched);
        hosts.emplace_back([&, i] {
            Worker &self = workers[i];
            SchedThread &sched = *self.sched;
            std::minstd_rand random(i + 1);
            Scheduler::bind(&sched);
            for (int round = 0; round < ROUNDS; ++round) {
                Scheduler::wait_for_core(sched);
                while (sched.yield_asked && scheduler.yield(sched) != Yield::kept_core)
                    Scheduler::wait_for_core(sched);
                // What guest code does while it owns the core
                std::atomic<int> &owner = owners[sched.core];
                if (owner.exchange(i + 1) != 0)
                    ++two_on_a_core;
                owner = 0;
                Worker &other = workers[random() % THREADS];
                switch (random() % 6) {
                case 0:
                    scheduler.set_priority(*other.sched, 0x40 + static_cast<int>(random() % 0x80));
                    break;
                case 1:
                    scheduler.set_affinity_mask(*other.sched, static_cast<SceInt32>(random() % 8) << 16);
                    break;
                case 2:
                    scheduler.release_core(sched);
                    static_cast<void>(scheduler.yield(sched));
                    break;
                case 3: {
                    const std::lock_guard<std::mutex> lock(self.mutex);
                    self.waiting = true;
                    scheduler.leave(sched, Leave::wait);
                    break;
                }
                default:
                    wake(other);
                }
            }
            Scheduler::wait_for_core(sched);
            scheduler.leave(sched, Leave::end);
            Scheduler::bind(nullptr);
            --running;
        });
    }
    // Every wait gets a wake sooner or later
    while (running > 0) {
        for (Worker &worker : workers)
            wake(worker);
        std::this_thread::yield();
    }
    for (std::thread &host : hosts)
        host.join();
    EXPECT_EQ(two_on_a_core, 0);
}
