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

#include <util/types.h>

#include <mem/ptr.h>

#include <condition_variable>
#include <expected>
#include <mutex>
#include <vector>

struct MemState;
struct KernelState;

struct SceNgsPatchSetupInfo;

namespace ngs {
struct Voice;
struct Patch;
struct Rack;
struct System;

enum class PatchError {
    NotAvailable, // The source has no such output or no free slot
    Dependency, // The destination already feeds the source
    SystemMismatch, // The voices are in different systems
};

// The scheduler of a system, which orders its voices and updates them.
//
// Lock order: State::mutex, then the scheduler's mutex, then a voice's voice_mutex.
// - State::mutex guards the list of systems.
// - The scheduler's mutex guards the queue, the racks of the system and the connections of the patches.
//   A thread that holds a voice_mutex only takes the one of another voice if it holds the scheduler's
//   mutex too, as an update does to mix a voice into the voices it feeds.
// - A voice_mutex guards the parameters, callbacks, module data and inputs of a voice. Its state only
//   changes with the scheduler's mutex and its voice_mutex held, so either is enough to read it.
// The kernel's locks may be taken below them, and no kernel lock is held when one of them is taken.
//
// Guest code never runs with one of them held, since a callback may make any NGS call, and may wait for
// another thread that makes one. The callbacks of the modules run in the middle of an update, since
// they give the buffers the same grain goes on with. No voice is destroyed until the update ends, but
// any voice may have been stopped, played again or changed when the locks are taken back. What a
// module goes on with then depends on what ModuleData::invoke_callback returns.
//
// An update calls the finished callbacks after it, when it no longer uses a voice, then releases the
// racks left to it and calls their callbacks. A finished callback is given its voice and rack, so they
// stay until it returns: a release waits for the finished callbacks of the rack, or of all racks for a
// system. Only the thread that calls them doesn't wait for itself. When a callback releases a rack or
// the system, the ones still to be called for it are dropped. The scheduler may be gone after that, so
// update() looks at FinishedCalls::scheduler_gone before it takes the mutex back.
struct VoiceScheduler {
    VoiceScheduler() = default;
    ~VoiceScheduler();

    std::vector<Voice *> queue;

    std::recursive_mutex mutex;

protected:
    // Queues the voice before the queued voices it feeds and after the ones that feed it
    void deque_insert(const MemState &mem, Voice *voice);

    // Sorts the queue so that each voice comes before the ones it feeds. Voices with no route between
    // them mostly keep their order.
    void sort_queue(const MemState &mem);

    std::int32_t get_position(Voice *v);

    // Stops a voice with its voice_mutex held
    void end_playback(const MemState &mem, Voice *voice);

    // A rack whose release waits for the end of the update, and the callback for it
    struct RackRelease {
        Rack *rack;
        Ptr<void> callback;
    };
    std::vector<RackRelease> rack_releases;

    // The finished callbacks a thread is calling after its update. Each is on the stack of its update().
    struct FinishedCalls;
    std::vector<FinishedCalls *> finished_calls;

    // Whether a thread has finished callbacks of the rack to call or in progress, or of any rack for null.
    // The ones of except_thread don't count.
    bool has_finished_calls(const Rack *rack, SceUID except_thread) const;

    // How many updates are going on. One can start while another runs a callback.
    uint32_t updates_running = 0;
    // Notified when the last one ends, and after each finished callback
    std::condition_variable_any updates_ended;

public:
    bool deque_voice(Voice *voice);

    bool play(const MemState &mem, Voice *voice);
    bool pause(const MemState &mem, Voice *voice);
    bool resume(const MemState &mem, Voice *voice);
    bool stop(const MemState &mem, Voice *voice);
    bool off(const MemState &mem, Voice *voice);

    void update(KernelState &kern, const MemState &mem, const SceUID thread_id);

    // Connects two voices, or gives the reason they can't be. A route that closes a cycle is refused,
    // since an update can't process each voice after all of its sources then.
    std::expected<Ptr<Patch>, PatchError> patch(const MemState &mem, SceNgsPatchSetupInfo *info);
    // Removes every patch from and to the voice
    void disconnect(const MemState &mem, Voice *voice);

    // Stops the voices of the rack for its release, after which they can't be played. Returns false if
    // its release has already begun.
    bool begin_release(const MemState &mem, Rack *rack);
    // Leaves a rack whose release has begun to the next update that ends with no finished callback of the
    // rack left, which then calls callback
    void release_at_update_end(Rack *rack, Ptr<void> callback);
    // Whether an update uses the voices, with the mutex held
    bool is_updating() const { return updates_running != 0; }
    // Whether thread_id can release the rack now, or the whole system for null, with the mutex held
    bool can_release(const Rack *rack, SceUID thread_id) const;
    // Waits until thread_id can do so, with the mutex held through lock
    void wait_for_release(std::unique_lock<std::recursive_mutex> &lock, const Rack *rack, SceUID thread_id);
    // Forgets the finished callbacks still to be called for a rack that is released, with the mutex held
    void drop_finished_calls(const Rack *rack);
};
} // namespace ngs
