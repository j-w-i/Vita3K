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

#include <ngs/scheduler.h>
#include <ngs/system.h>

#include <kernel/state.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <ranges>
#include <unordered_map>
#include <util/vector_utils.h>
#include <utility>

namespace ngs {

struct VoiceScheduler::FinishedCalls {
    struct Call {
        const Rack *rack;
        Ptr<void> callback;
        SceNgsCallbackInfo info;
    };

    SceUID thread_id;
    std::deque<Call> waiting;
    // The rack of the callback that runs now
    const Rack *current = nullptr;
    // Set by a callback that releases the system. Only the thread of the update reads and sets it.
    bool scheduler_gone = false;
};

VoiceScheduler::~VoiceScheduler() {
    for (FinishedCalls *calls : finished_calls)
        calls->scheduler_gone = true;
}

// Calls func with each voice the active patches of source go to, until it returns true. Returns
// whether it did. A voice with several patches to another one gives it as many times.
template <typename Func>
static bool any_destination(const MemState &mem, const Voice *source, Func func) {
    for (const auto &patches : source->patches) {
        for (const auto &patch_ptr : patches) {
            const Patch *patch = patch_ptr.get(mem);
            if (!patch || !patch->is_active())
                continue;
            Voice *dest = patch->dest.get(mem);
            if (dest && func(dest))
                return true;
        }
    }
    return false;
}

static bool feeds(const MemState &mem, const Voice *source, const Voice *dest) {
    return any_destination(mem, source, [&](const Voice *voice) { return voice == dest; });
}

// Whether audio of source gets to dest, directly or through other voices, queued or not
static bool reaches(const MemState &mem, Voice *source, const Voice *dest) {
    std::vector<Voice *> found{ source };
    for (size_t i = 0; i < found.size(); i++) {
        if (found[i] == dest)
            return true;
        any_destination(mem, found[i], [&](Voice *voice) {
            if (!std::ranges::contains(found, voice))
                found.push_back(voice);
            return false;
        });
    }
    return false;
}

bool VoiceScheduler::deque_voice(Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);

    return vector_utils::erase_first(queue, voice);
}

void VoiceScheduler::deque_insert(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    int32_t position = static_cast<int32_t>(queue.size());
    any_destination(mem, voice, [&](Voice *dest) {
        const int32_t dest_position = get_position(dest);
        if (dest_position != -1)
            position = std::min(position, dest_position);
        return false;
    });
    queue.insert(queue.begin() + position, voice);

    // A source queued while this voice wasn't may come after it
    const auto later = std::ranges::subrange(queue.begin() + position + 1, queue.end());
    if (std::ranges::any_of(later, [&](const Voice *source) { return feeds(mem, source, voice); }))
        sort_queue(mem);
}

bool VoiceScheduler::play(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_AVAILABLE || voice->rack->is_releasing)
        return false;

    {
        const std::lock_guard<std::mutex> voice_guard(*voice->voice_mutex);
        voice->playback_id++;
        voice->transition(mem, VOICE_STATE_ACTIVE);
    }

    // Should Enqueue
    if (!voice->is_paused)
        deque_insert(mem, voice);

    return true;
}

bool VoiceScheduler::pause(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    const std::lock_guard<std::mutex> voice_guard(*voice->voice_mutex);
    if (!voice->is_paused) {
        voice->is_paused = true;

        // Remove from the list, a keyed off voice stays so that the next update ends it
        if (voice->state == VOICE_STATE_ACTIVE)
            deque_voice(voice);
        return true;
    }

    return false;
}

bool VoiceScheduler::resume(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    const std::lock_guard<std::mutex> voice_guard(*voice->voice_mutex);
    if (!voice->is_paused) {
        return false;
    }

    voice->is_paused = false;

    if (voice->state == VOICE_STATE_ACTIVE)
        deque_insert(mem, voice);

    return true;
}

void VoiceScheduler::end_playback(const MemState &mem, Voice *voice) {
    voice->playback_id++;
    voice->is_keyed_off = false;
    voice->transition(mem, VOICE_STATE_AVAILABLE);
    deque_voice(voice);

    voice->is_paused = false;
}

bool VoiceScheduler::stop(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_ACTIVE && voice->state != VOICE_STATE_FINALIZING)
        return false;

    const std::lock_guard<std::mutex> voice_guard(*voice->voice_mutex);
    end_playback(mem, voice);

    return true;
}

bool VoiceScheduler::off(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_ACTIVE)
        return false;

    {
        const std::lock_guard<std::mutex> voice_guard(*voice->voice_mutex);
        voice->is_keyed_off = true;
        voice->transition(mem, VOICE_STATE_FINALIZING);
    }
    if (voice->is_paused)
        deque_insert(mem, voice);

    return true;
}

bool VoiceScheduler::begin_release(const MemState &mem, Rack *rack) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (rack->is_releasing)
        return false;

    rack->is_releasing = true;
    for (const auto &voice : rack->voices)
        stop(mem, voice.get(mem));
    return true;
}

void VoiceScheduler::release_at_update_end(Rack *rack, Ptr<void> callback) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    rack_releases.push_back({ rack, callback });
}

bool VoiceScheduler::has_finished_calls(const Rack *rack, const SceUID except_thread) const {
    return std::ranges::any_of(finished_calls, [&](const FinishedCalls *calls) {
        if (calls->thread_id == except_thread)
            return false;
        return !rack || calls->current == rack || std::ranges::contains(calls->waiting, rack, &FinishedCalls::Call::rack);
    });
}

bool VoiceScheduler::can_release(const Rack *rack, const SceUID thread_id) const {
    return !is_updating() && !has_finished_calls(rack, thread_id);
}

void VoiceScheduler::wait_for_release(std::unique_lock<std::recursive_mutex> &lock, const Rack *rack, const SceUID thread_id) {
    // Another update may begin before this thread gets the mutex back from the one that ended
    updates_ended.wait(lock, [&] { return can_release(rack, thread_id); });
}

void VoiceScheduler::drop_finished_calls(const Rack *rack) {
    for (FinishedCalls *calls : finished_calls) {
        std::erase_if(calls->waiting, [&](const FinishedCalls::Call &call) { return call.rack == rack; });
        // A new rack may take the memory of this one before the callback returns
        if (calls->current == rack)
            calls->current = nullptr;
    }
}

void VoiceScheduler::update(KernelState &kern, const MemState &mem, const SceUID thread_id) {
    std::unique_lock<std::recursive_mutex> scheduler_lock(mutex);
    updates_running++;

    FinishedCalls finished{ .thread_id = thread_id };

    // make a copy of the queue, this way we have no issue if it is modified in a callback
    std::vector<ngs::Voice *> queue_copy = queue;

    // Do a first routine to clear inputs from previous update session
    for (ngs::Voice *voice : queue_copy) {
        voice->inputs.reset_inputs();
    }

    for (ngs::Voice *voice : queue_copy) {
        // Modify the state, in peace....
        std::unique_lock<std::mutex> voice_lock(*voice->voice_mutex);

        // A callback may have let the voice be stopped or paused since the copy was made
        const bool keyed_off = voice->state == VOICE_STATE_FINALIZING;
        if (!keyed_off && (voice->state != VOICE_STATE_ACTIVE || voice->is_paused))
            continue;

        memset(voice->products, 0, sizeof(voice->products));

        const uint32_t playback_id = voice->playback_id;
        bool ended = keyed_off;
        uint32_t finished_module = 0;

        for (size_t i = 0; !keyed_off && i < voice->rack->modules.size(); i++) {
            if (voice->rack->modules[i]) {
                if (voice->rack->modules[i]->process(kern, mem, thread_id, voice->datas[i], scheduler_lock, voice_lock)) {
                    ended = true;
                    finished_module = voice->rack->modules[i]->module_id();
                }
                if (voice->playback_id != playback_id)
                    break;
            }
        }
        // The voice was stopped in a callback of its own. If it plays again, that begins with the next update.
        if (voice->playback_id != playback_id)
            continue;

        for (size_t i = 0; i < voice->rack->vdef->output_count; i++) {
            if (voice->products[i].data)
                deliver_data(mem, queue_copy, voice, static_cast<uint8_t>(i), voice->products[i]);
        }

        voice->frame_count++;

        if (ended) {
            voice->is_keyed_off = true;
            voice->transition(mem, VOICE_STATE_FINALIZING);
            // The voice is already free for its finished callback, which may play it again
            end_playback(mem, voice);
            if (voice->finished_callback)
                finished.waiting.push_back({ voice->rack, voice->finished_callback, voice->callback_info(mem, voice->finished_callback_user_data, finished_module) });
        }
    }

    updates_running--;
    if (!finished.waiting.empty()) {
        // The racks these callbacks aren't for can already go
        if (!is_updating())
            updates_ended.notify_all();

        finished_calls.push_back(&finished);
        while (!finished.waiting.empty()) {
            const FinishedCalls::Call call = finished.waiting.front();
            finished.waiting.pop_front();
            finished.current = call.rack;
            scheduler_lock.unlock();
            invoke_callback(kern, mem, thread_id, call.callback, call.info);
            if (finished.scheduler_gone)
                return;
            scheduler_lock.lock();
            finished.current = nullptr;
            updates_ended.notify_all();
        }
        vector_utils::erase_first(finished_calls, &finished);
    }

    // The release callbacks to call, with what they are given. Their racks are gone then.
    std::vector<std::pair<Ptr<void>, SceNgsCallbackInfo>> released;
    // An update this one ran inside of, or next to, may still use the racks
    if (!is_updating()) {
        std::erase_if(rack_releases, [&](const RackRelease &release) {
            // The thread that calls these does the release after them
            if (has_finished_calls(release.rack, SCE_UID_INVALID_UID))
                return false;
            released.emplace_back(release.callback, SceNgsCallbackInfo{ .rack_handle = Ptr<void>(release.rack, mem), .userdata = release.rack->user_data });
            release_rack(mem, release.rack->system, release.rack);
            return true;
        });
        updates_ended.notify_all();
    }
    scheduler_lock.unlock();

    // The system may be released from here on
    for (const auto &[callback, info] : released)
        invoke_callback(kern, mem, thread_id, callback, info);
}

int32_t VoiceScheduler::get_position(Voice *v) {
    // we assume the scheduler lock is being held when calling this function
    return vector_utils::find_index(queue, v);
}

void VoiceScheduler::sort_queue(const MemState &mem) {
    // we assume the scheduler lock is being held when calling this function
    // How many patches of voices left in the queue go to each voice
    std::unordered_map<const Voice *, uint32_t> pending_inputs;
    for (const Voice *voice : queue) {
        any_destination(mem, voice, [&](const Voice *dest) {
            pending_inputs[dest]++;
            return false;
        });
    }

    std::vector<Voice *> sorted;
    sorted.reserve(queue.size());
    while (!queue.empty()) {
        auto next = std::ranges::find_if(queue, [&](const Voice *voice) { return pending_inputs[voice] == 0; });
        // patch() refuses cycles, so there is always one. If not, still end.
        if (next == queue.end())
            next = queue.begin();

        Voice *voice = *next;
        queue.erase(next);
        sorted.push_back(voice);
        any_destination(mem, voice, [&](const Voice *dest) {
            pending_inputs[dest]--;
            return false;
        });
    }
    queue = std::move(sorted);
}

std::expected<Ptr<Patch>, PatchError> VoiceScheduler::patch(const MemState &mem, SceNgsPatchSetupInfo *info) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    Voice *source = info->source.get(mem);
    Voice *dest = info->dest.get(mem);

    if (source->rack->system != dest->rack->system)
        return std::unexpected(PatchError::SystemMismatch);
    if (reaches(mem, dest, source))
        return std::unexpected(PatchError::Dependency);

    const Ptr<Patch> patch = source->patch(mem, info->source_output_index, info->source_output_subindex, info->dest_input_index, info->source, info->dest);
    if (!patch)
        return std::unexpected(PatchError::NotAvailable);

    const int32_t source_pos = get_position(source);
    const int32_t dest_pos = get_position(dest);
    if (source_pos != -1 && dest_pos != -1 && source_pos > dest_pos)
        sort_queue(mem);

    return patch;
}

void VoiceScheduler::disconnect(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    for (const Rack *rack : voice->rack->system->racks) {
        for (const auto &source_ptr : rack->voices) {
            Voice *source = source_ptr.get(mem);
            const std::lock_guard<std::mutex> source_guard(*source->voice_mutex);
            for (const auto &patches : source->patches) {
                for (const auto &patch_ptr : patches) {
                    Patch *patch = patch_ptr.get(mem);
                    if (patch && patch->is_active() && (source == voice || patch->dest.get(mem) == voice))
                        patch->disconnect();
                }
            }
        }
    }
}
} // namespace ngs
