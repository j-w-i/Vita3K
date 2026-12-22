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
// another thread that makes one. An update calls the finished and the rack release callbacks at its
// end, when it no longer uses a voice. The callbacks of the modules run in the middle of it, since
// they give the buffers the same grain goes on with. No voice is destroyed until the update ends, but
// any voice may have been stopped, played again or changed when the locks are taken back. What a
// module goes on with then depends on what ModuleData::invoke_callback returns.
struct VoiceScheduler {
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

    // How many updates are going on. One can start while another runs a callback.
    uint32_t updates_running = 0;
    // Notified when the last one ends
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
    // Leaves a rack whose release has begun to the next update that ends, which then calls callback
    void release_at_update_end(Rack *rack, Ptr<void> callback);
    // Whether an update uses the voices, with the mutex held
    bool is_updating() const { return updates_running != 0; }
    // Waits until no update uses the voices, with the mutex held through lock
    void wait_for_updates(std::unique_lock<std::recursive_mutex> &lock);
};
} // namespace ngs
