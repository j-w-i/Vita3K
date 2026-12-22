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

#include <cpu/state.h>
#include <util/log.h>
#include <util/time.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <utility>

// How often the watchdog looks at the cores
static constexpr std::chrono::milliseconds WATCHDOG_TICK{ 10 };
// How many ticks a thread may sit in one kernel call while another one waits for its core. Long enough
// that a thread the host didn't run for a while rarely counts as blocked.
static constexpr int WATCHDOG_TICKS = 10;

// The bits of an affinity mask start here, one for each core
static constexpr int AFFINITY_SHIFT = 16;

// The thread this host thread runs, null for one of the emulator's own threads
static thread_local SchedThread *calling_thread = nullptr;

Scheduler::~Scheduler() {
    stop();
}

void Scheduler::start(bool own_cores) {
    stop();
    {
        const std::lock_guard<std::mutex> lock(mutex);
        this->own_cores = own_cores;
        const uint64_t now = util::steady_time_us();
        for (Core &core : cores) {
            assert(!core.current && core.ready.empty() && core.standby.empty());
            core.idle = true;
            core.idle_since = now;
            core.idle_time = 0;
            core.idle_ends = 0;
            core.switches = 0;
            core.asked_priority = NO_PRIORITY;
            core.standby_asked = false;
            core.watched = nullptr;
        }
        last_start_core = 0;
    }
    paused = false;
    if (!own_cores)
        watchdog = std::thread(&Scheduler::run_watchdog, this);
}

void Scheduler::stop() {
    {
        const std::lock_guard<std::mutex> lock(watchdog_mutex);
        watchdog_stopping = true;
    }
    watchdog_cond.notify_one();
    if (watchdog.joinable())
        watchdog.join();
    watchdog_stopping = false;
}

void Scheduler::open() {
    const std::lock_guard<std::mutex> lock(mutex);
    own_cores = true;
    const auto grant_all = [this](Queue &queue) {
        while (!queue.empty()) {
            SchedThread &thread = queue.front();
            queue.remove(thread);
            place(thread, -1, false);
        }
    };
    for (Core &core : cores) {
        grant_all(core.ready);
        grant_all(core.standby);
    }
    grant_all(shared);
}

void Scheduler::bind(SchedThread *thread) {
    calling_thread = thread;
}

int Scheduler::calling_cpu() {
    // Only the thread itself changes its core once it runs
    return calling_thread ? calling_thread->core : 0;
}

void Scheduler::wait_for_core(SchedThread &thread) {
    while (true) {
        uint32_t go = thread.go.load(std::memory_order_acquire);
        if (go == SchedThread::taken || (go == SchedThread::granted && thread.go.compare_exchange_strong(go, SchedThread::taken)))
            return;
        // Returns at once if a core came meanwhile
        thread.go.wait(SchedThread::none);
    }
}

Scheduler::Yield Scheduler::yield(SchedThread &thread) {
    const std::lock_guard<std::mutex> lock(mutex);
    thread.yield_asked.store(false, std::memory_order_relaxed);
    // The end of the kernel call it gave up its core in
    if (thread.state == SchedThread::State::away) {
        place(thread, thread.last_core, false);
        return Yield::interrupted;
    }
    assert(thread.state == SchedThread::State::running);
    Core &core = cores[thread.core];
    if (always_runs(thread) || core.current != &thread)
        return Yield::kept_core;
    if (!thread.must_move && !is_beaten(thread.core, thread.priority)) {
        core.asked_priority = NO_PRIORITY;
        core.standby_asked = false;
        release_claims(thread.core);
        return Yield::kept_core;
    }
    const bool interrupted = thread.interrupted;
    preempt(thread);
    return interrupted ? Yield::interrupted : Yield::switched_in_call;
}

void Scheduler::leave(SchedThread &thread, Leave why) {
    const std::lock_guard<std::mutex> lock(mutex);
    if (why == Leave::wait)
        ++thread.releases;
    else if (why == Leave::interrupt)
        ++thread.interrupt_preempts;
    if (thread.state == SchedThread::State::running) {
        const int core = thread.core;
        vacate(thread);
        if (!thread.runs_beside)
            dispatch(core);
    } else {
        unqueue(thread);
    }
    thread.state = SchedThread::State::off;
}

void Scheduler::release_core(SchedThread &thread) {
    const std::lock_guard<std::mutex> lock(mutex);
    if (!always_runs(thread) && thread.state == SchedThread::State::running)
        send_away(thread);
}

void Scheduler::make_ready(SchedThread &thread, bool by_event) {
    const std::lock_guard<std::mutex> lock(mutex);
    assert(thread.state == SchedThread::State::off);
    place(thread, origin_core(thread), false, by_event);
}

void Scheduler::drop_own_request() {
    const std::lock_guard<std::mutex> lock(mutex);
    SchedThread *const thread = calling_thread;
    if (!thread || own_cores || thread->state != SchedThread::State::running)
        return;
    // Nothing to drop, or another reason to yield too
    if (!thread->yield_asked.load(std::memory_order_relaxed) || thread->must_move || thread->interrupted)
        return;
    thread->yield_asked.store(false, std::memory_order_relaxed);
    cores[thread->core].asked_priority = NO_PRIORITY;
    for (SchedThread &ready : shared) {
        if (ready.claimed_by == thread->core)
            ready.claimed_by = -1;
    }
}

bool Scheduler::take_off(SchedThread &thread) {
    const std::lock_guard<std::mutex> lock(mutex);
    switch (thread.state) {
    case SchedThread::State::ready:
    case SchedThread::State::standby:
        unqueue(thread);
        break;
    case SchedThread::State::running: {
        if (!revoke(thread))
            return false;
        const int core = thread.core;
        vacate(thread);
        dispatch(core);
        break;
    }
    default:
        return false;
    }
    thread.state = SchedThread::State::off;
    return true;
}

void Scheduler::set_priority(SchedThread &thread, int priority) {
    const std::lock_guard<std::mutex> lock(mutex);
    const int old_priority = std::exchange(thread.priority, priority);
    const bool one_core = priority < FIRST_SHARED_PRIORITY;
    switch (thread.state) {
    case SchedThread::State::running:
        // Its standby list doesn't count, so a lowered thread only loses the core to a READY one
        if (!own_cores && priority > old_priority && cores[thread.core].current == &thread) {
            cores[thread.core].standby_asked = false;
            if (is_beaten(thread.core, priority))
                ask_to_yield(thread, &thread != calling_thread);
        }
        break;
    case SchedThread::State::standby:
        if (!one_core) {
            unqueue(thread);
            place(thread, origin_core(thread), false);
        } else if (priority < cores[thread.core].current->priority) {
            ask(thread.core, thread);
        }
        break;
    case SchedThread::State::ready: {
        const bool was_shared = thread.core < 0;
        const int core = was_shared ? origin_core(thread) : thread.core;
        unqueue(thread);
        if (!one_core) {
            place(thread, core, false);
        } else if (!cores[core].current) {
            grant(thread, core);
        } else {
            thread.core = core;
            thread.state = SchedThread::State::ready;
            insert(cores[core].ready, thread, false);
            if (priority < cores[core].current->priority)
                ask(core, thread);
        }
        break;
    }
    default:
        break;
    }
}

void Scheduler::set_affinity_mask(SchedThread &thread, SceInt32 mask) {
    const std::lock_guard<std::mutex> lock(mutex);
    thread.affinity_mask = mask;
    const int origin = origin_core(thread);
    switch (thread.state) {
    case SchedThread::State::running:
        if (own_cores || cores[thread.core].current != &thread)
            break;
        thread.must_move = !allows(thread, thread.core);
        if (thread.must_move)
            ask_to_yield(thread, true);
        break;
    case SchedThread::State::ready:
        if (thread.core < 0) {
            thread.claimed_by = -1;
            if (origin < 0 || !allows(thread, origin)) {
                shared.remove(thread);
                insert(shared, thread, false);
            }
            offer_shared(thread);
            break;
        }
        [[fallthrough]];
    case SchedThread::State::standby:
        if (!allows(thread, thread.core)) {
            unqueue(thread);
            place(thread, origin, false);
        }
        break;
    default:
        break;
    }
}

Scheduler::ThreadSnapshot Scheduler::snapshot(const SchedThread &thread) const {
    const std::lock_guard<std::mutex> lock(mutex);
    const bool placed = thread.state == SchedThread::State::running || thread.state == SchedThread::State::ready || thread.state == SchedThread::State::standby;
    return {
        .state = thread.state,
        .current_cpu = !placed ? -1 : thread.core < 0 ? SHARED_QUEUE_CPU
                                                      : thread.core,
        .last_cpu = thread.last_core,
        .run_time = thread.run_time,
        .interrupt_preempts = thread.interrupt_preempts,
        .thread_preempts = thread.thread_preempts,
        .releases = thread.releases,
        .core_changes = thread.core_changes,
    };
}

std::array<Scheduler::CoreSnapshot, Scheduler::CORES> Scheduler::cores_snapshot() const {
    const std::lock_guard<std::mutex> lock(mutex);
    std::array<CoreSnapshot, CORES> snapshots{};
    for (int i = 0; i < USER_CORES; ++i) {
        const Core &core = cores[i];
        // With a core for each thread, only the caller's is known
        const SchedThread *const current = own_cores ? (calling_thread && calling_thread->core == i ? calling_thread : nullptr) : core.current;
        if (current) {
            snapshots[i].thread = current->id;
            snapshots[i].priority = current->priority;
        }
        snapshots[i].idle_time = core.idle_time;
        snapshots[i].idle_ends = core.idle_ends;
        snapshots[i].switches = core.switches;
    }
    return snapshots;
}

bool Scheduler::allows(const SchedThread &thread, int core) {
    const int mask = (thread.affinity_mask >> AFFINITY_SHIFT) & ((1 << USER_CORES) - 1);
    return mask == 0 || (mask >> core & 1);
}

void Scheduler::insert(Queue &queue, SchedThread &thread, bool ahead) {
    auto pos = queue.begin();
    while (pos != queue.end() && (pos->priority < thread.priority || (!ahead && pos->priority == thread.priority)))
        ++pos;
    queue.insert(pos, thread);
}

int Scheduler::calling_core() {
    return calling_thread ? calling_thread->core : -1;
}

int Scheduler::origin_core(const SchedThread &thread) const {
    const int core = calling_core();
    return core >= 0 ? core : std::max(thread.last_core, 0);
}

SchedThread *Scheduler::best_ready(int core) {
    SchedThread *const own = cores[core].ready.empty() ? nullptr : &cores[core].ready.front();
    // Every thread in the shared queue is below the ones that wait for one core, but for a thread that
    // changed its priority and is about to move
    for (SchedThread &thread : shared) {
        if (allows(thread, core) && (thread.claimed_by < 0 || thread.claimed_by == core))
            return own && own->priority <= thread.priority ? own : &thread;
    }
    return own;
}

bool Scheduler::is_beaten(int core, int priority) {
    const SchedThread *const ready = best_ready(core);
    if (ready && ready->priority < priority)
        return true;
    return cores[core].standby_asked && std::ranges::any_of(cores[core].standby, [&](const SchedThread &thread) { return thread.priority < priority; });
}

int Scheduler::choose_core(const SchedThread &thread, bool &free) const {
    const int caller = calling_core();
    int best = -1;
    int best_priority = 0;
    for (int i = 0; i < USER_CORES; ++i) {
        if (!allows(thread, i))
            continue;
        const Core &core = cores[i];
        int priority = NO_PRIORITY;
        if (core.current) {
            priority = core.current->priority;
            // A core asked to switch counts with the thread it will run, but the threads of the queues
            // of one core don't see that on the caller's own core
            if (i != caller || thread.priority >= FIRST_SHARED_PRIORITY)
                priority = std::min(priority, core.asked_priority);
        }
        if (priority > best_priority || (priority == best_priority && i == thread.last_core)) {
            best = i;
            best_priority = priority;
        }
    }
    assert(best >= 0);
    free = best_priority > thread.priority;
    return best;
}

int Scheduler::next_start_core(const SchedThread &thread) const {
    int core = last_start_core;
    do {
        core = (core + USER_CORES - 1) % USER_CORES;
    } while (!allows(thread, core));
    return core;
}

void Scheduler::place(SchedThread &thread, int origin, bool ahead, bool by_event) {
    if (always_runs(thread)) {
        int core = 0;
        while (!allows(thread, core))
            ++core;
        grant(thread, core);
        return;
    }
    thread.state = SchedThread::State::ready;
    if (thread.priority >= FIRST_SHARED_PRIORITY) {
        thread.core = -1;
        insert(shared, thread, ahead);
        offer_shared(thread, by_event);
        return;
    }
    bool free;
    int target = choose_core(thread, free);
    // A preempted thread stays on its core even if a priority change brought it there outside its mask
    if (!free && thread.last_core >= 0 && (ahead || allows(thread, thread.last_core)))
        target = thread.last_core;
    if (thread.last_core < 0) {
        if (!free)
            target = next_start_core(thread);
        last_start_core = target;
    }
    Core &core = cores[target];
    if (!core.current) {
        grant(thread, target);
        return;
    }
    thread.core = target;
    if (target == origin) {
        insert(core.ready, thread, ahead);
    } else {
        thread.state = SchedThread::State::standby;
        core.standby.push_back(thread);
    }
    if (free)
        ask(target, thread, by_event);
}

void Scheduler::offer_shared(SchedThread &thread, bool by_event) {
    bool free;
    const int core = choose_core(thread, free);
    if (!free)
        return;
    if (cores[core].current) {
        ask(core, thread, by_event);
        return;
    }
    unqueue(thread);
    grant(thread, core);
}

void Scheduler::ask(int core_id, SchedThread &thread, bool by_event) {
    Core &core = cores[core_id];
    core.asked_priority = std::min(core.asked_priority, thread.priority);
    if (thread.state == SchedThread::State::standby)
        core.standby_asked = true;
    if (thread.core < 0)
        thread.claimed_by = core_id;
    ask_to_yield(*core.current, by_event || core.current != calling_thread);
}

void Scheduler::release_claims(int core) {
    const auto claimed = [&] { return std::ranges::find(shared, core, &SchedThread::claimed_by); };
    for (auto thread = claimed(); thread != shared.end(); thread = claimed()) {
        thread->claimed_by = -1;
        offer_shared(*thread);
    }
}

bool Scheduler::revoke(SchedThread &thread) {
    uint32_t granted = SchedThread::granted;
    return thread.go.compare_exchange_strong(granted, SchedThread::none);
}

void Scheduler::ask_to_yield(SchedThread &thread, bool interrupt) {
    // An interrupt that asked before still counts
    thread.interrupted = interrupt || (thread.yield_asked.load(std::memory_order_relaxed) && thread.interrupted);
    // Its host thread hasn't run since it got the core, so it can lose it right here
    if (revoke(thread)) {
        preempt(thread);
        return;
    }
    // Before the stop, so a stopped thread sees it. The stop stays pending for a thread that is about
    // to enter guest code.
    thread.yield_asked.store(true);
    if (&thread != calling_thread && thread.cpu)
        thread.cpu->request_stop();
}

void Scheduler::grant(SchedThread &thread, int core_id) {
    thread.state = SchedThread::State::running;
    thread.must_move = false;
    thread.core = core_id;
    thread.yield_asked.store(false, std::memory_order_relaxed);
    thread.running_since = util::steady_time_us();
    if (thread.last_core != core_id)
        ++thread.core_changes;
    thread.last_core = core_id;
    if (!always_runs(thread)) {
        Core &core = cores[core_id];
        assert(!core.current);
        core.current = &thread;
        core.asked_priority = NO_PRIORITY;
        core.standby_asked = false;
        core.watched = nullptr;
        ++core.switches;
        if (std::exchange(core.idle, false)) {
            core.idle_time += thread.running_since - core.idle_since;
            ++core.idle_ends;
        }
    }
    thread.go.store(SchedThread::granted, std::memory_order_release);
    thread.go.notify_one();
}

void Scheduler::vacate(SchedThread &thread) {
    thread.go.store(SchedThread::none, std::memory_order_relaxed);
    thread.run_time += util::steady_time_us() - thread.running_since;
    Core &core = cores[thread.core];
    if (core.current == &thread)
        core.current = nullptr;
}

void Scheduler::dispatch(int core_id) {
    Core &core = cores[core_id];
    if (own_cores || core.current)
        return;
    while (!core.standby.empty()) {
        SchedThread &thread = core.standby.front();
        core.standby.remove(thread);
        thread.state = SchedThread::State::ready;
        insert(core.ready, thread, false);
    }
    if (SchedThread *const next = best_ready(core_id)) {
        unqueue(*next);
        grant(*next, core_id);
        release_claims(core_id);
        return;
    }
    core.asked_priority = NO_PRIORITY;
    core.standby_asked = false;
    core.watched = nullptr;
    core.idle = true;
    core.idle_since = util::steady_time_us();
}

void Scheduler::send_away(SchedThread &thread) {
    const int core = thread.core;
    vacate(thread);
    thread.state = SchedThread::State::away;
    thread.yield_asked.store(true);
    // Guest code whose memory access waits for the renderer goes on after it otherwise. Another thread
    // may be about to enter its guest code, which the watchdog can't see, so it always gets the stop.
    if (thread.cpu && (&thread != calling_thread || thread.guest_switches.load(std::memory_order_relaxed) % 2 != 0))
        thread.cpu->request_stop();
    dispatch(core);
}

void Scheduler::preempt(SchedThread &thread) {
    const int core = thread.core;
    if (thread.interrupted)
        ++thread.interrupt_preempts;
    else
        ++thread.thread_preempts;
    const bool moves = thread.must_move;
    vacate(thread);
    // The next thread first, so the one that leaves sees what the core runs now
    dispatch(core);
    place(thread, core, !moves);
}

void Scheduler::unqueue(SchedThread &thread) {
    thread.claimed_by = -1;
    if (thread.state == SchedThread::State::ready)
        (thread.core < 0 ? shared : cores[thread.core].ready).remove(thread);
    else if (thread.state == SchedThread::State::standby)
        cores[thread.core].standby.remove(thread);
}

void Scheduler::watch() {
    const std::lock_guard<std::mutex> lock(mutex);
    if (own_cores || paused)
        return;
    for (int i = 0; i < USER_CORES; ++i) {
        Core &core = cores[i];
        SchedThread *const thread = core.current;
        // The core that a thread was left to didn't switch to it for so long that this one can
        if (!thread) {
            const auto claimed = std::ranges::find_if(shared, [&](const SchedThread &waiting) { return allows(waiting, i); });
            if (claimed != shared.end()) {
                unqueue(*claimed);
                grant(*claimed, i);
            }
            continue;
        }
        const uint32_t switches = thread->guest_switches.load(std::memory_order_relaxed);
        // Guest code may run as long as it wants, unless it is to yield. Then it is in a memory access
        // that waits for the renderer.
        const bool blocked = switches % 2 == 0 || thread->yield_asked.load(std::memory_order_relaxed);
        const bool wanted = !core.standby.empty() || best_ready(i);
        if (thread->go.load(std::memory_order_relaxed) != SchedThread::taken || !wanted || !blocked) {
            core.watched = nullptr;
        } else if (core.watched != thread || core.watched_switches != switches) {
            core.watched = thread;
            core.watched_switches = switches;
            core.watched_ticks = 0;
        } else if (++core.watched_ticks >= WATCHDOG_TICKS) {
            LOG_DEBUG("Thread {} blocks core {} in a kernel call, so others run there until it ends", thread->id, i);
            send_away(*thread);
        }
    }
}

void Scheduler::run_watchdog() {
    std::unique_lock<std::mutex> lock(watchdog_mutex);
    while (!watchdog_cond.wait_for(lock, WATCHDOG_TICK, [this] { return watchdog_stopping; }))
        watch();
}
