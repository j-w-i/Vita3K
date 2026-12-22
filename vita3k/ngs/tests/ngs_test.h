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

#include <cpu/state.h>
#include <kernel/memory.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <ngs/modules/atrac9.h>
#include <ngs/modules/player.h>
#include <ngs/state.h>
#include <ngs/system.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <vector>

constexpr int GRANULARITY = 64;
constexpr int SAMPLE_RATE = 48000;

// The gain matrix that keeps each channel, and the mono one that gives both channels the first
constexpr std::array<float, 4> STEREO_GAINS = { 1.0f, 0.0f, 0.0f, 1.0f };
constexpr std::array<float, 4> MONO_GAINS = { 1.0f, 1.0f, 0.0f, 0.0f };

// An NGS system in guest memory, updated by a guest thread whose callbacks run as host functions
class NgsTest : public testing::Test {
public:
    using Callback = std::function<void(const SceNgsCallbackInfo &)>;

    MemState mem;
    KernelState kernel;
    ngs::State ngs;
    ngs::System *system = nullptr;

    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        kernel.obj_store.create<SysmemState>();
        const auto call_import = [this](CPUState &cpu, uint32_t nid, SceUID) {
            callbacks.at(nid)(*Ptr<SceNgsCallbackInfo>(cpu.get_reg(0)).get(mem));
            return CallResult{};
        };
        ASSERT_TRUE(kernel.init(mem, call_import, true, true));
        ASSERT_TRUE(ngs::init(ngs, mem));
        system = make_system();

        const HostEntry entry = [this](ThreadState &thread) {
            task(thread.id);
            return 0u;
        };
        auto created = kernel.create_thread(mem, "ngs", entry, SCE_KERNEL_DEFAULT_PRIORITY, 0, KiB(64), 0, ObjectOwner::system);
        ASSERT_TRUE(created.has_value());
        update_thread = *created;
    }

    void TearDown() override {
        ngs::deinit(ngs, mem);
        update_thread = nullptr;
        kernel.process_exit();
    }

    template <typename T>
    Ptr<T> guest_alloc(const uint32_t size = sizeof(T)) {
        const Ptr<T> block(alloc(mem, size, "ngs test"));
        std::memset(block.get(mem), 0, size);
        return block;
    }

    ngs::System *make_system() {
        SceNgsSystemInitParams params{ .max_racks = 8, .max_voices = 32, .granularity = GRANULARITY, .sample_rate = SAMPLE_RATE };
        const uint32_t size = ngs::System::get_required_memspace_size(&params);
        const Ptr<void> memory = guest_alloc<void *>(size).cast<void>();
        EXPECT_TRUE(ngs::init_system(ngs, mem, &params, memory, size));
        return memory.cast<ngs::System>().get(mem);
    }

    // A rack of voice_count voices, of which it returns the first
    ngs::Voice *make_voice(const ngs::BussType type, const int channels = 2, const int patches = 2, ngs::System *owner = nullptr, const Ptr<void> user_data = {}, const int voice_count = 1) {
        SceNgsRackDescription description{
            .definition = ngs::get_voice_definition(ngs, mem, type),
            .voice_count = voice_count,
            .channels_per_voice = channels,
            .max_patches_per_input = 8,
            .patches_per_output = patches,
        };
        description.user_data = user_data;
        SceNgsBufferInfo memory{ .size = ngs::Rack::get_required_memspace_size(mem, &description) };
        memory.data = guest_alloc<void *>(memory.size).cast<void>();
        EXPECT_TRUE(ngs::init_rack(ngs, mem, owner ? owner : system, &memory, &description));
        return memory.data.cast<ngs::Rack>().get(mem)->voices[0].get(mem);
    }

    std::expected<Ptr<ngs::Patch>, ngs::PatchError> try_connect(ngs::Voice *source, ngs::Voice *dest) {
        SceNgsPatchSetupInfo info{
            .source = Ptr<ngs::Voice>(source, mem),
            .source_output_index = 0,
            .source_output_subindex = -1,
            .dest = Ptr<ngs::Voice>(dest, mem),
            .dest_input_index = 0,
        };
        return source->rack->system->voice_scheduler.patch(mem, &info);
    }

    ngs::Patch *connect(ngs::Voice *source, ngs::Voice *dest, const std::array<float, 4> &gains = STEREO_GAINS) {
        const auto patch = try_connect(source, dest);
        EXPECT_TRUE(patch.has_value());
        std::memcpy(patch->get(mem)->volume_matrix, gains.data(), sizeof(gains));
        return patch->get(mem);
    }

    template <typename T>
    T *params(ngs::Voice *voice) {
        return voice->datas[0].info.data.cast<T>().get(mem);
    }

    // Gives buffer index of a player or an ATRAC9 voice this data
    template <typename Params, typename T>
    void set_buffer(ngs::Voice *voice, const int index, const std::vector<T> &data, const int loop_count = 0, const int next = -1) {
        const uint32_t size = static_cast<uint32_t>(data.size() * sizeof(T));
        const Ptr<void> memory = guest_alloc<void *>(size).cast<void>();
        std::memcpy(memory.get(mem), data.data(), size);
        auto &buffer = params<Params>(voice)->buffer_params[index];
        // The pointer is const for the emulator, only the guest sets it
        std::memcpy(const_cast<Ptr<void> *>(&buffer.buffer), &memory, sizeof(memory));
        buffer.bytes_count = static_cast<SceInt32>(size);
        buffer.loop_count = static_cast<SceInt16>(loop_count);
        buffer.next_buffer_index = static_cast<SceInt16>(next);
    }

    // A player voice of PCM samples at the system's rate
    ngs::Voice *make_player(const std::vector<int16_t> &samples, const int channels = 2, const int loop_count = -1, const int rack_channels = 2) {
        ngs::Voice *voice = make_voice(ngs::BussType::BUSS_SIMPLE, rack_channels);
        set_buffer<SceNgsPlayerParams>(voice, 0, samples, loop_count);
        SceNgsPlayerParams *player = params<SceNgsPlayerParams>(voice);
        player->playback_frequency = SAMPLE_RATE;
        player->playback_scalar = 1.0f;
        player->channels = static_cast<SceInt8>(channels);
        return voice;
    }

    bool play(ngs::Voice *voice) { return voice->rack->system->voice_scheduler.play(mem, voice); }
    bool kill(ngs::Voice *voice) { return voice->rack->system->voice_scheduler.stop(mem, voice); }

    // Runs func on the guest thread and waits for it
    void run_on_guest_thread(std::function<void(SceUID)> func) {
        task = std::move(func);
        ASSERT_TRUE(update_thread->start_and_wait(0, Ptr<void>()).has_value());
    }

    void update(const int count = 1) {
        run_on_guest_thread([&](const SceUID thread_id) {
            for (int i = 0; i < count; i++)
                system->voice_scheduler.update(kernel, mem, thread_id);
        });
    }

    // The interleaved samples a master voice gave in the last update
    std::vector<int16_t> output(ngs::Voice *master) {
        std::vector<int16_t> samples(GRANULARITY * 2);
        std::memcpy(samples.data(), master->datas[1].guest_state_data.data(), samples.size() * sizeof(int16_t));
        return samples;
    }

    // A guest function that calls func
    Ptr<void> make_callback(Callback func) {
        const uint32_t nid = static_cast<uint32_t>(callbacks.size()) + 1;
        callbacks[nid] = std::move(func);
        const Ptr<uint32_t> stub = guest_alloc<uint32_t>(3 * sizeof(uint32_t));
        stub.get(mem)[0] = arm::ARM_SVC;
        stub.get(mem)[1] = arm::ARM_MOV_PC_LR;
        stub.get(mem)[2] = nid;
        return stub.cast<void>();
    }

private:
    std::map<uint32_t, Callback> callbacks;
    std::function<void(SceUID)> task;
    ThreadStateRef update_thread;
};
