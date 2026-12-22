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

#include <kernel/types.h>
#include <util/intrusive_list.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

struct CPUState;

// The thread scheduler of a Vita, and how Vita3K runs it
// ======================================================
//
// What a PS Vita TV on firmware 3.65 does, as the kernel tests of VitaAutotests measured it. A
// lower number is a higher priority.
//
// Cores and queues
//  - A game's threads run on cores 0 to 2, and core 3 is the system's. An affinity mask of 0 means
//    all three.
//  - A thread at 0x40 to 0x7F waits for one core, in that core's own queues. A thread at 0x80 or
//    below waits READY in one queue that all cores share, and its info shows core 0x7FFF.
//  - A queue is in priority order, and in arrival order within a priority. There are no time
//    slices: a thread keeps its core until it blocks or something above it takes the core. An equal
//    never takes it.
//  - A thread made ready for a core by code on that same core goes to the core's ready queue and
//    is READY. From another core it goes to the core's standby list and is STANDBY. A timeout, the
//    end of a delay and a vblank are interrupts on the core the thread last ran on.
//  - A core takes its standby list into its ready queue only when it switches threads, each one
//    behind the READY threads of its priority. Until then a STANDBY thread counts only at the moment
//    it is queued or raised above the running thread. So a running thread that is lowered below a
//    STANDBY thread keeps the core, and one lowered below a READY thread loses it.
//
// Which core a thread that becomes ready goes to
//  - Of the cores in its mask, the one that runs the lowest priority, where an idle core is the
//    lowest. The core of the thread that woke it counts with that thread's own priority. Between
//    equals it takes the core it last ran on, and otherwise the lowest number.
//  - A thread that never ran has no core to wait for. When no core runs a lower priority than its own,
//    a start gives it the core below the one of the previous start, going around, whichever core
//    makes the start.
//  - If no core runs a lower priority than its own, a thread at 0x40 to 0x7F waits for the core it
//    last ran on, and it stays there when another core of its mask goes idle. A thread at 0x80 or
//    below runs on the first core of its mask that has nothing better.
//  - The threads that one call wakes don't see each other on the waker's own core, which switches
//    only at the end of the call, so at 0x40 to 0x7F they can pile up there. In the shared queue they
//    spread over the cores.
//
// Preemption
//  - A call that readies a better thread for its own core gives up the core before it returns. A
//    thread on another core is interrupted.
//  - A preempted thread goes ahead of the threads of its priority. It moves at once to another core of
//    its mask that runs a lower priority or none, by the rules above, and otherwise waits READY.
//  - The delete of a mutex, but not of a lightweight one, wakes the waiters of its condition variables
//    without a switch. They run once the core switches for another reason.
//  - A wait, a delay and the end of a thread give up the core. A call that doesn't have to wait
//    doesn't, whatever is ready, and neither does a change of the caller to the priority it has.
//
// Priority changes, whatever the new value
//  - A READY thread goes behind the threads of its new priority, also if that is the one it had. A
//    STANDBY thread keeps its place in the standby list.
//  - From the queues of one core to the shared queue, it goes to the end of its priority there.
//  - From the shared queue to those of one core, it goes to the ready queue of the core that the
//    change is made on, even if its mask leaves that core out, and runs there. It goes back into its
//    mask the next time it is made ready.
//
// Affinity changes
//  - A thread running on a core its new mask leaves out gives the core up at once. This counts as an
//    interrupt preemption, also when the thread made the change.
//  - A thread waiting for a core that is still in its mask stays there. Otherwise it is made ready
//    again for a core of the new mask.
//  - One in the shared queue keeps its place if the change is made on a core of the new mask, and
//    goes behind its equals otherwise.
//  - A waiting or dormant thread only notes the mask.
//
// Suspends
//  - A suspend takes a READY or STANDBY thread out of its queue, and the resume makes it ready anew. A
//    thread whose wait ends while it is suspended queues as if it weren't, and suspends inside its
//    call once it gets a core. One that has to take a mutex back after a condition variable wait
//    still takes a free one first.
//
// Counters
//  - Run clocks grow when the thread leaves its core, so a running thread reads its own unchanged.
//  - The thread preempt count grows when a call of the thread itself gives its core to another one,
//    the interrupt preempt count when an interrupt does. A set of a simple event counts as an
//    interrupt. The release count grows with each wait, and the CPU change count when the thread
//    runs on another core than before.
//
// How Vita3K does it
// ------------------
//  - Each guest thread keeps a host thread of its own, which runs guest code and kernel code only
//    while the thread owns a core. It sleeps in wait_for_core() otherwise, each on an atomic of its
//    own, so a switch wakes one host thread.
//  - A preemption asks the running thread to give up its core and stops its guest code. The thread
//    does so at its next safe point, the top of ThreadState::run_guest, so a kernel call always
//    finishes or blocks first. A thread whose host thread didn't start yet loses the core at once.
//    Until then the core keeps its claim on a thread of the shared queue that it was asked to
//    switch to, as a Vita's interrupt would have switched already.
//  - Kernel calls that block the host thread for something outside the kernel, like the renderer, an
//    audio device or a file, give up the core with ThreadState::HostWait or release_core(). After a
//    release_core() the thread finishes its call without a core, and queues again before its next
//    guest code.
//  - A watchdog does the same to a thread that sat in one kernel call, or didn't react to a yield
//    request, for 100 ms while another thread could use the core. So a call that blocks without
//    giving up the core only costs time, and a deadlock between a core and a host lock ends.
//  - With own_cores every thread always has a core, which is how Vita3K ran before it had a
//    scheduler. The end of an app switches to it too, so every thread can run to its end.
//
// Locks: the scheduler's mutex comes after a waitable object's lock and after a ThreadState's
// thread_mutex, and nothing comes after it. No method calls out with it held but for
// CPUState::request_stop(), which takes no lock.
//
// Why no wake is lost: whoever gives a thread a core stores granted in SchedThread::go before it
// notifies it, and wait_for_core() only sleeps while go is none, which std::atomic::wait checks
// again as it goes to sleep. The thread turns granted into taken, and whoever takes the core back
// before that turns it into none, each with a compare and swap, so one of them wins. The notify
// can't reach a thread that ended meanwhile, since the end of a thread needs the scheduler's mutex,
// which is held from the store to the notify. A yield request is stored in yield_asked before
// request_stop(). A thread that reads yield_asked too early for it enters guest code with the stop
// pending, which ends it at once, and reads it again.

// What the scheduler knows about a thread. Guarded by the scheduler's mutex, unless it says
// otherwise.
struct SchedThread {
    enum class State : uint8_t {
        // Dormant, in a wait or suspended
        off,
        // Owns a core
        running,
        // In a ready queue
        ready,
        // In the standby list of a core
        standby,
        // In a kernel call that blocks the host, which it finishes without a core
        away,
    };

    SchedThread(SceUID id, CPUState *cpu, int priority, SceInt32 affinity_mask)
        : id(id)
        , cpu(cpu)
        , priority(priority)
        , affinity_mask(affinity_mask) {}

    const SceUID id;
    // Null in the unit tests
    CPUState *const cpu;

    State state = State::off;
    // What the thread sleeps on until it owns a core. All but the thread's own change from granted to
    // taken are made with the mutex held.
    enum Go : uint32_t {
        // It owns no core
        none,
        // It owns a core, which its host thread doesn't know yet, so it can lose it at once
        granted,
        // Its host thread runs with the core
        taken,
    };
    std::atomic<uint32_t> go{ none };
    // The core it owns, or whose queue it is in, or -1 in the shared queue
    int core = -1;
    // The core it last ran on, -1 before its first run
    int last_core = -1;
    int priority;
    SceInt32 affinity_mask;
    // A worker of the kernel, which runs beside the app's threads and takes no core from them. Set
    // before its first wait.
    bool runs_beside = false;
    // The core that was asked to switch to it while it is in the shared queue, or -1. The other cores
    // leave it to that one.
    int claimed_by = -1;
    // The affinity mask no longer has the core it runs on
    bool must_move = false;
    // An interrupt asked it to yield, not its own call
    bool interrupted = false;
    // Set to make the thread yield. Written with the mutex held, and read without it.
    std::atomic<bool> yield_asked{ false };
    // Counts the entries to and the exits from guest code, so it is odd in guest code. Only the
    // thread writes it, and the watchdog reads it.
    std::atomic<uint32_t> guest_switches{ 0 };
    void enter_guest() { count_guest_switch(); }
    void leave_guest() { count_guest_switch(); }

    // When it got its core, and the time it ran before that, in microseconds
    uint64_t running_since = 0;
    uint64_t run_time = 0;
    uint32_t interrupt_preempts = 0;
    uint32_t thread_preempts = 0;
    uint32_t releases = 0;
    int core_changes = -1;

    IntrusiveLink<SchedThread> link;

private:
    // Not an atomic addition, since there is one writer
    void count_guest_switch() { guest_switches.store(guest_switches.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }
};

class Scheduler {
public:
    static constexpr int USER_CORES = 3;
    static constexpr int CORES = 4;
    // The current CPU of a thread in the shared queue
    static constexpr int SHARED_QUEUE_CPU = 0x7FFF;
    // The first priority whose threads wait in the shared queue
    static constexpr int FIRST_SHARED_PRIORITY = 0x80;

    // Why a thread gives up its core
    enum class Leave : uint8_t {
        wait,
        end,
        // A suspend that stopped its guest code
        interrupt,
        // A suspend that found it in a kernel call
        call_end,
    };

    // What yield() did
    enum class Yield : uint8_t {
        kept_core,
        // A thread that the caller woke or made better took the core, which a Vita switches to inside the
        // call
        switched_in_call,
        interrupted,
    };

    // What info calls read
    struct ThreadSnapshot {
        SchedThread::State state;
        // The current CPU: the core it runs on or waits for, SHARED_QUEUE_CPU, or -1
        int current_cpu;
        int last_cpu;
        uint64_t run_time;
        uint32_t interrupt_preempts;
        uint32_t thread_preempts;
        uint32_t releases;
        int core_changes;
    };
    struct CoreSnapshot {
        // The thread the core runs, 0 for none
        SceUID thread = 0;
        int priority = 0;
        uint64_t idle_time = 0;
        uint32_t idle_ends = 0;
        uint32_t switches = 0;
    };

    ~Scheduler();

    // Starts for a new process, with every core idle. With own_cores every thread has its own core.
    void start(bool own_cores);
    // Stops the watchdog, once every thread ended
    void stop();
    // Gives every thread a core from now on, for the end of the process
    void open();
    // Whether the watchdog leaves the threads alone, while the emulator pauses them
    void set_paused(bool new_paused) { paused = new_paused; }

    // Called by the thread itself
    // Makes thread the one this host thread runs, so the scheduler knows which core a call comes from
    static void bind(SchedThread *thread);
    // The core the calling host thread's thread runs on, 0 for one of the emulator's own threads
    static int calling_cpu();
    // Sleeps until the thread owns a core
    static void wait_for_core(SchedThread &thread);
    // Gives up the core if a better thread waits for it or the thread may not run there anymore, and
    // returns whether it did. The thread then goes on with wait_for_core().
    [[nodiscard]] Yield yield(SchedThread &thread);
    // Gives up the core, or the thread's place in a queue
    void leave(SchedThread &thread, Leave why);
    // Gives up the core until the thread's next yield()
    void release_core(SchedThread &thread);

    // Called by any thread
    // Gives a thread that is off a core or a place in a queue. by_event tells that a simple event
    // woke it.
    void make_ready(SchedThread &thread, bool by_event = false);
    // Forgets that the caller's own wakes asked it to yield. The threads stay ready until its core
    // switches.
    void drop_own_request();
    // Takes a thread whose host thread doesn't run yet out of its queue or off its core, or returns
    // false for one that runs or is off
    bool take_off(SchedThread &thread);
    void set_priority(SchedThread &thread, int priority);
    void set_affinity_mask(SchedThread &thread, SceInt32 mask);

    ThreadSnapshot snapshot(const SchedThread &thread) const;
    std::array<CoreSnapshot, CORES> cores_snapshot() const;

    // One tick of the watchdog, which the unit tests call themselves
    void watch();

private:
    using Queue = IntrusiveList<SchedThread, MemberLink<&SchedThread::link>>;
    // Below every priority, what an idle core runs
    static constexpr int NO_PRIORITY = 0x100;

    struct Core {
        // The thread that owns the core, null while it is idle
        SchedThread *current = nullptr;
        bool idle = true;
        // The best priority that asked for the core since it last switched, or NO_PRIORITY
        int asked_priority = NO_PRIORITY;
        // A STANDBY thread asked for the core, so its standby list counts at the next yield
        bool standby_asked = false;
        Queue ready;
        Queue standby;

        uint64_t idle_since = 0;
        uint64_t idle_time = 0;
        uint32_t idle_ends = 0;
        uint32_t switches = 0;

        // The watchdog's last look: the thread, its guest_switches and for how many ticks both stayed
        const SchedThread *watched = nullptr;
        uint32_t watched_switches = 0;
        int watched_ticks = 0;
    };

    // The private methods are called with the mutex held
    static bool allows(const SchedThread &thread, int core);
    static void insert(Queue &queue, SchedThread &thread, bool ahead);
    // The core of the calling thread, or -1 for a host thread
    static int calling_core();
    // The core a change to thread is made on: the caller's, or the one thread last ran on for a host
    // thread, whose wake stands for an interrupt there
    int origin_core(const SchedThread &thread) const;
    // The best thread waiting for core in the ready queues, or null
    SchedThread *best_ready(int core);
    // Whether a thread waiting for core beats priority
    bool is_beaten(int core, int priority);
    // The core of thread's mask it should run on. Sets free to whether it runs nothing better there.
    int choose_core(const SchedThread &thread, bool &free) const;
    // The core a thread that never ran waits for when every core runs something better or equal
    int next_start_core(const SchedThread &thread) const;
    // Queues thread, or gives it an idle core. ahead puts it in front of its priority.
    void place(SchedThread &thread, int origin, bool ahead, bool by_event = false);
    // Gives a thread in the shared queue a core that has nothing better, if there is one
    void offer_shared(SchedThread &thread, bool by_event = false);
    // Makes core switch to thread, which waits for it
    void ask(int core, SchedThread &thread, bool by_event = false);
    // Leaves the threads that core was asked to switch to, but didn't, to the other cores too
    void release_claims(int core);
    // Takes the core back from a thread whose host thread doesn't run with it yet, or returns false
    static bool revoke(SchedThread &thread);
    // Tells the thread that owns a core to yield
    void ask_to_yield(SchedThread &thread, bool interrupt);
    void grant(SchedThread &thread, int core);
    // Whether thread has a core to itself, or takes none from the others
    bool always_runs(const SchedThread &thread) const { return own_cores || thread.runs_beside; }
    // Takes the thread off its core and leaves the core with no thread
    void vacate(SchedThread &thread);
    // Gives core to the best thread waiting for it
    void dispatch(int core);
    // Takes the core from the thread in a kernel call, which queues again before its next guest code
    void send_away(SchedThread &thread);
    // Takes the core from the thread that owns it and queues the thread
    void preempt(SchedThread &thread);
    void unqueue(SchedThread &thread);

    void run_watchdog();

    mutable std::mutex mutex;
    bool own_cores = false;
    std::array<Core, USER_CORES> cores;
    Queue shared;
    // The core the last thread that never ran was placed on
    int last_start_core = 0;

    std::atomic<bool> paused{ false };
    std::thread watchdog;
    std::mutex watchdog_mutex;
    std::condition_variable watchdog_cond;
    bool watchdog_stopping = false;
};
