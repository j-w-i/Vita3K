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

#include "ngs_test.h"

#include <atomic>
#include <chrono>
#include <thread>

using ngs::BussType;

static std::vector<int16_t> sound(const int grains, const int16_t level = 1000) {
    return std::vector<int16_t>(grains * GRANULARITY * 2, level);
}

struct CallbackTest : NgsTest {
    ngs::Voice *master = nullptr;
    Ptr<void> user_data;

    void SetUp() override {
        NgsTest::SetUp();
        master = make_voice(BussType::BUSS_MASTER);
        play(master);
        user_data = guest_alloc<void *>().cast<void>();
    }

    // A playing voice of the sound that master hears
    ngs::Voice *play_sound(const std::vector<int16_t> &samples, const int loop_count = 0) {
        ngs::Voice *voice = make_player(samples, 2, loop_count);
        connect(voice, master);
        EXPECT_TRUE(play(voice));
        return voice;
    }

    void set_module_callback(ngs::Voice *voice, Callback func) {
        voice->datas[0].callback = make_callback(std::move(func));
        voice->datas[0].user_data = user_data;
    }

    void set_finished_callback(ngs::Voice *voice, Callback func) {
        voice->finished_callback = make_callback(std::move(func));
        voice->finished_callback_user_data = user_data;
    }

    // Whether another thread can make an NGS call that takes these locks
    bool locks_are_free(ngs::Voice *voice) {
        bool free = false;
        std::thread([&] {
            const std::unique_lock scheduler_lock(system->voice_scheduler.mutex, std::try_to_lock);
            const std::unique_lock voice_lock(*voice->voice_mutex, std::try_to_lock);
            free = scheduler_lock.owns_lock() && voice_lock.owns_lock();
        }).join();
        return free;
    }
};

TEST_F(CallbackTest, finished_callback_plays_again) {
    ngs::Voice *voice = play_sound(sound(1));
    int calls = 0;
    set_finished_callback(voice, [&](const SceNgsCallbackInfo &info) {
        calls++;
        EXPECT_EQ(info.voice_handle.get(mem), static_cast<void *>(voice));
        EXPECT_EQ(info.rack_handle.get(mem), static_cast<void *>(voice->rack));
        EXPECT_EQ(info.userdata, user_data);
        EXPECT_EQ(info.module_id, 0x5CE6u);
        EXPECT_TRUE(locks_are_free(voice));
        EXPECT_FALSE(system->voice_scheduler.is_updating());
        EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
        EXPECT_TRUE(play(voice));
    });
    update();
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(output(master)[0], 1000);
    update();
    EXPECT_EQ(calls, 1);
    update();
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(output(master)[0], 1000);
}

TEST_F(CallbackTest, played_again_at_the_end_of_data) {
    ngs::Voice *voice = play_sound(sound(1));
    int module_calls = 0, finished_calls = 0;
    set_module_callback(voice, [&](const SceNgsCallbackInfo &info) {
        module_calls++;
        EXPECT_EQ(info.callback_reason, static_cast<uint32_t>(SCE_NGS_PLAYER_END_OF_DATA));
        EXPECT_TRUE(locks_are_free(voice));
        EXPECT_TRUE(kill(voice));
        EXPECT_TRUE(play(voice));
    });
    set_finished_callback(voice, [&](const SceNgsCallbackInfo &) { finished_calls++; });
    update(2);
    EXPECT_EQ(module_calls, 1);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_ACTIVE);
    update();
    EXPECT_EQ(output(master)[0], 1000);
    EXPECT_EQ(finished_calls, 0);
}

TEST_F(CallbackTest, killed_in_its_loop_callback) {
    ngs::Voice *voice = play_sound(std::vector<int16_t>(8 * 2, 1000), -1);
    int calls = 0;
    set_module_callback(voice, [&](const SceNgsCallbackInfo &info) {
        calls++;
        EXPECT_EQ(info.callback_reason, static_cast<uint32_t>(SCE_NGS_PLAYER_LOOPED_BUFFER));
        kill(voice);
    });
    update();
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
    EXPECT_EQ(output(master)[0], 0);
}

TEST_F(CallbackTest, keyed_off_in_its_loop_callback) {
    ngs::Voice *voice = play_sound(std::vector<int16_t>(8 * 2, 1000), -1);
    int calls = 0, finished_calls = 0;
    set_module_callback(voice, [&](const SceNgsCallbackInfo &) {
        calls++;
        EXPECT_TRUE(system->voice_scheduler.off(mem, voice));
    });
    set_finished_callback(voice, [&](const SceNgsCallbackInfo &) { finished_calls++; });
    update();
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_FINALIZING);
    EXPECT_FALSE(play(voice));
    // The samples before the callback are still heard
    EXPECT_EQ(output(master)[0], 1000);
    EXPECT_EQ(output(master)[8 * 2], 0);
    update(2);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(finished_calls, 1);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
}

TEST_F(CallbackTest, killed_and_paused_by_the_callback_of_another_voice) {
    // The voices are queued before master, so the last one is processed first of the three after it
    ngs::Voice *killed = make_player(sound(4));
    ngs::Voice *paused = make_player(sound(4));
    ngs::Voice *killer = play_sound(std::vector<int16_t>(8 * 2, 1), -1);
    connect(killed, master);
    connect(paused, master);
    EXPECT_TRUE(play(killed));
    EXPECT_TRUE(play(paused));
    const auto &queue = system->voice_scheduler.queue;
    ASSERT_EQ(queue, (std::vector<ngs::Voice *>{ killer, killed, paused, master }));

    set_module_callback(killer, [&](const SceNgsCallbackInfo &) {
        kill(killed);
        system->voice_scheduler.pause(mem, paused);
    });
    update();
    EXPECT_EQ(output(master)[0], 1);
    EXPECT_EQ(killed->frame_count, 0u);
    EXPECT_EQ(paused->frame_count, 0u);
}

TEST_F(CallbackTest, rack_release_with_a_callback) {
    ngs::Voice *bus = make_voice(BussType::BUSS_MIXER, 2, 2, nullptr, user_data);
    ngs::Voice *source = make_player(sound(8));
    ngs::Patch *patch = connect(source, bus);
    connect(bus, master);
    EXPECT_TRUE(play(bus));
    EXPECT_TRUE(play(source));

    ngs::VoiceScheduler &scheduler = system->voice_scheduler;
    ngs::Rack *rack = bus->rack;
    int calls = 0;
    const Ptr<void> callback = make_callback([&](const SceNgsCallbackInfo &info) {
        calls++;
        EXPECT_EQ(info.rack_handle.get(mem), static_cast<void *>(rack));
        EXPECT_FALSE(info.voice_handle);
        EXPECT_EQ(info.userdata, user_data);
        EXPECT_TRUE(locks_are_free(master));
        EXPECT_FALSE(scheduler.is_updating());
        // The rack is gone, and another one can go at once
        EXPECT_FALSE(std::ranges::contains(system->racks, rack));
    });
    EXPECT_TRUE(scheduler.begin_release(mem, rack));
    scheduler.release_at_update_end(rack, callback);
    // The voices stop at once and stay so
    EXPECT_EQ(bus->state, ngs::VOICE_STATE_AVAILABLE);
    EXPECT_FALSE(play(bus));
    EXPECT_FALSE(scheduler.begin_release(mem, rack));
    EXPECT_EQ(calls, 0);
    update();
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(output(master)[0], 0);
    EXPECT_FALSE(patch->is_active());
    update();
    EXPECT_EQ(calls, 1);
}

TEST_F(CallbackTest, a_release_waits_for_the_update) {
    ngs::Voice *voice = play_sound(std::vector<int16_t>(8 * 2, 1000), -1);
    ngs::Rack *rack = voice->rack;
    std::atomic<bool> waiting = false, released = false;
    std::thread releaser;
    set_module_callback(voice, [&](const SceNgsCallbackInfo &) {
        if (releaser.joinable())
            return;
        releaser = std::thread([&] {
            std::unique_lock lock(system->voice_scheduler.mutex);
            EXPECT_TRUE(system->voice_scheduler.begin_release(mem, rack));
            waiting = true;
            system->voice_scheduler.wait_for_updates(lock);
            EXPECT_FALSE(system->voice_scheduler.is_updating());
            ngs::release_rack(mem, system, rack);
            released = true;
        });
        while (!waiting)
            std::this_thread::yield();
        // A wake up while an update runs ends no wait
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        EXPECT_FALSE(released);
    });
    update(3);
    releaser.join();
    EXPECT_TRUE(released);
    update();
    EXPECT_EQ(output(master)[0], 0);
}

// An update that a callback makes doesn't end the one the callback is for
TEST_F(CallbackTest, update_inside_a_callback) {
    ngs::Voice *voice = play_sound(std::vector<int16_t>(8 * 2, 1000), -1);
    bool nested = false;
    set_module_callback(voice, [&](const SceNgsCallbackInfo &) {
        if (std::exchange(nested, true))
            return;
        EXPECT_TRUE(kill(voice));
        system->voice_scheduler.update(kernel, mem, kernel.threads.begin()->first);
        EXPECT_TRUE(system->voice_scheduler.is_updating());
    });
    update();
    EXPECT_TRUE(nested);
    EXPECT_FALSE(system->voice_scheduler.is_updating());
}

TEST_F(NgsTest, rack_release_frees_the_slots_of_other_racks) {
    ngs::Voice *source = make_voice(BussType::BUSS_MIXER, 2, 1);
    ngs::Voice *bus = make_voice(BussType::BUSS_MIXER);
    ngs::Voice *master = make_voice(BussType::BUSS_MASTER);
    const Ptr<ngs::Patch> patch(connect(source, bus), mem);
    EXPECT_FALSE(try_connect(source, master).has_value());
    {
        const std::lock_guard guard(system->voice_scheduler.mutex);
        ngs::release_rack(mem, system, bus->rack);
    }
    EXPECT_FALSE(patch.get(mem)->is_active());
    EXPECT_FALSE(patch.get(mem)->dest);
    EXPECT_TRUE(try_connect(source, master).has_value());
}

TEST_F(NgsTest, disconnect_removes_inputs_and_outputs) {
    ngs::Voice *source = make_voice(BussType::BUSS_MIXER);
    ngs::Voice *bus = make_voice(BussType::BUSS_MIXER);
    ngs::Voice *master = make_voice(BussType::BUSS_MASTER);
    const ngs::Patch *input = connect(source, bus);
    const ngs::Patch *output = connect(bus, master);
    const ngs::Patch *other = connect(source, master);
    system->voice_scheduler.disconnect(mem, bus);
    EXPECT_FALSE(input->is_active());
    EXPECT_FALSE(output->is_active());
    EXPECT_TRUE(other->is_active());
}

TEST_F(NgsTest, remove_patch) {
    ngs::Voice *source = make_voice(BussType::BUSS_MIXER, 2, 1);
    ngs::Voice *bus = make_voice(BussType::BUSS_MIXER);
    const Ptr<ngs::Patch> patch(connect(source, bus), mem);
    EXPECT_FALSE(ngs::remove_patch(ngs, mem, Ptr<ngs::Patch>(patch.address() + 4)));
    EXPECT_TRUE(ngs::remove_patch(ngs, mem, patch));
    EXPECT_TRUE(try_connect(source, bus).has_value());
}

TEST_F(NgsTest, unlock_without_a_lock) {
    for (const BussType type : { BussType::BUSS_SIMPLE, BussType::BUSS_SIMPLE_ATRAC9 }) {
        ngs::ModuleData &data = make_voice(type)->datas[0];
        EXPECT_FALSE(data.unlock_params(mem));
        EXPECT_NE(data.lock_params(mem), nullptr);
        EXPECT_EQ(data.lock_params(mem), nullptr);
        EXPECT_TRUE(data.unlock_params(mem));
        EXPECT_FALSE(data.unlock_params(mem));
    }
}
