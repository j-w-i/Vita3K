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

#include <codec/state.h>

#include <algorithm>
#include <cmath>
#include <limits>

using ngs::BussType;

// ATRAC9 at 48 kHz with one frame of 256 samples and 96 bytes per superframe
constexpr uint32_t AT9_FRAME_SIZE = 96;
constexpr uint32_t AT9_FRAME_SAMPLES = 256;
constexpr int GRAINS_PER_AT9_FRAME = AT9_FRAME_SAMPLES / GRANULARITY;

static SceInt32 at9_config(const bool stereo) {
    const std::array<uint8_t, 4> config = { 0xFE, static_cast<uint8_t>(0x70 | (stereo ? 4 : 0)), (AT9_FRAME_SIZE - 1) >> 3, ((AT9_FRAME_SIZE - 1) & 7) << 5 };
    SceInt32 value;
    std::memcpy(&value, config.data(), sizeof(value));
    return value;
}

// The starts of made up frames that decode, and zeroes follow them
constexpr std::array<uint8_t, 14> SILENT_STEREO_FRAME = { 0x0C, 0x15, 0x30, 0x31, 0x0B, 0xC1, 0xF3, 0x83, 0x7D, 0xA9, 0xF4, 0x80, 0xCB, 0x2E };
constexpr std::array<uint8_t, 14> LOUD_MONO_FRAME = { 0x1D, 0xCA, 0xB9, 0x29, 0xBA, 0x80, 0x69, 0x74, 0x6C, 0xB0, 0xAD, 0x01, 0xC1, 0x9A };

static std::vector<uint8_t> at9_frames(const int count, const std::array<uint8_t, 14> &start = SILENT_STEREO_FRAME) {
    std::vector<uint8_t> frames(count * AT9_FRAME_SIZE, 0);
    for (int i = 0; i < count; i++)
        std::ranges::copy(start, frames.begin() + i * AT9_FRAME_SIZE);
    return frames;
}

// A frame that doesn't decode
static void spoil_frame(std::vector<uint8_t> &data, const int frame) {
    std::fill_n(data.begin() + frame * AT9_FRAME_SIZE, AT9_FRAME_SIZE, 0xFF);
}

struct ModuleTest : NgsTest {
    ngs::Voice *master = nullptr;
    // The reasons a module gave its callback, with the second one
    std::vector<std::pair<uint32_t, int32_t>> events;

    void SetUp() override {
        NgsTest::SetUp();
        master = make_voice(BussType::BUSS_MASTER);
        play(master);
    }

    ngs::Voice *make_at9(const std::vector<uint8_t> &data, const int loop_count = 0, const int next = -1) {
        ngs::Voice *voice = make_voice(BussType::BUSS_SIMPLE_ATRAC9);
        set_buffer<SceNgsAT9Params>(voice, 0, data, loop_count, next);
        SceNgsAT9Params *at9 = params<SceNgsAT9Params>(voice);
        at9->playback_frequency = SAMPLE_RATE;
        at9->playback_scalar = 1.0f;
        at9->channels = 2;
        at9->config_data = at9_config(true);
        return voice;
    }

    void start(ngs::Voice *voice, const std::array<float, 4> &gains = STEREO_GAINS) {
        voice->datas[0].callback = make_callback([this](const SceNgsCallbackInfo &info) {
            events.emplace_back(info.callback_reason, static_cast<int32_t>(info.callback_reason_2));
        });
        connect(voice, master, gains);
        EXPECT_TRUE(play(voice));
    }

    size_t count_events(const uint32_t reason) {
        return std::ranges::count(events, reason, &std::pair<uint32_t, int32_t>::first);
    }
};

TEST_F(ModuleTest, mono_source_at_full_gain) {
    start(make_player(std::vector<int16_t>(8 * GRANULARITY, 16000), 1, -1, 1), MONO_GAINS);
    update();
    EXPECT_NEAR(output(master)[0], 16000, 1);
    EXPECT_NEAR(output(master)[1], 16000, 1);
}

TEST_F(ModuleTest, resampler_keeps_the_level) {
    for (const auto [frequency, scalar] : { std::pair{ 24000.0f, 1.0f }, std::pair{ 48000.0f, 1.5f }, std::pair{ 44100.0f, 0.5f } }) {
        ngs::Voice *voice = make_player(std::vector<int16_t>(64 * GRANULARITY, 8000), 1, -1, 1);
        params<SceNgsPlayerParams>(voice)->playback_frequency = frequency;
        params<SceNgsPlayerParams>(voice)->playback_scalar = scalar;
        start(voice, MONO_GAINS);
        update(8);
        for (const int16_t sample : output(master))
            EXPECT_NEAR(sample, 8000, 40);
        EXPECT_TRUE(kill(voice));
    }
}

TEST(PlaybackRate, limits) {
    EXPECT_EQ(ngs::get_playback_rate(48000.0f, 0.5f), 24000);
    EXPECT_EQ(ngs::get_playback_rate(48000.0f, 0.0f), 0);
    EXPECT_EQ(ngs::get_playback_rate(-48000.0f, 1.0f), 0);
    EXPECT_EQ(ngs::get_playback_rate(std::numeric_limits<float>::quiet_NaN(), 1.0f), 0);
    EXPECT_EQ(ngs::get_playback_rate(std::numeric_limits<float>::infinity(), 1.0f), 1920000);
}

TEST_F(ModuleTest, player_waits_at_rate_zero) {
    ngs::Voice *voice = make_player(std::vector<int16_t>(8 * GRANULARITY, 8000), 2, -1);
    params<SceNgsPlayerParams>(voice)->playback_scalar = 0.0f;
    start(voice);
    update(3);
    EXPECT_EQ(output(master)[0], 0);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_ACTIVE);
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(voice->datas[0].get_state<SceNgsPlayerStates>()->total_bytes_consumed, 0);

    params<SceNgsPlayerParams>(voice)->playback_scalar = 1.0f;
    update();
    EXPECT_EQ(output(master)[0], 8000);
}

TEST_F(ModuleTest, player_loop_count_over_127) {
    // The buffer is one grain long, so it plays 201 times in as many updates
    ngs::Voice *voice = make_player(std::vector<int16_t>(2 * GRANULARITY, 1), 2, 200);
    start(voice);
    update(201);
    EXPECT_EQ(count_events(SCE_NGS_PLAYER_LOOPED_BUFFER), 200u);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_ACTIVE);
    update();
    EXPECT_EQ(count_events(SCE_NGS_PLAYER_END_OF_DATA), 1u);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
}

TEST_F(ModuleTest, player_ends_a_loop_without_audio) {
    // One byte is less than a sample
    ngs::Voice *voice = make_player({ 0 }, 2, -1);
    params<SceNgsPlayerParams>(voice)->buffer_params[0].bytes_count = 1;
    start(voice);
    update();
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
}

TEST_F(ModuleTest, player_bad_next_buffer) {
    ngs::Voice *voice = make_player(std::vector<int16_t>(2 * GRANULARITY, 1), 2, 0);
    params<SceNgsPlayerParams>(voice)->buffer_params[0].next_buffer_index = 100;
    start(voice);
    update(2);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
}

TEST_F(ModuleTest, at9_mono_at_full_gain) {
    const std::vector<uint8_t> data = at9_frames(1, LOUD_MONO_FRAME);
    Atrac9DecoderState decoder(at9_config(false));
    ASSERT_TRUE(decoder.send(data.data(), AT9_FRAME_SIZE));
    std::vector<int16_t> expected(AT9_FRAME_SAMPLES);
    decoder.receive(reinterpret_cast<uint8_t *>(expected.data()), nullptr);
    EXPECT_GT(*std::ranges::max_element(expected), 5000);

    ngs::Voice *voice = make_at9(data);
    params<SceNgsAT9Params>(voice)->config_data = at9_config(false);
    params<SceNgsAT9Params>(voice)->channels = 1;
    start(voice);
    for (int grain = 0; grain < GRAINS_PER_AT9_FRAME; grain++) {
        update();
        const std::vector<int16_t> samples = output(master);
        for (int i = 0; i < GRANULARITY; i++) {
            EXPECT_NEAR(samples[i * 2], expected[grain * GRANULARITY + i], 1);
            EXPECT_NEAR(samples[i * 2 + 1], expected[grain * GRANULARITY + i], 1);
        }
    }
}

TEST_F(ModuleTest, at9_loop_count_over_127) {
    ngs::Voice *voice = make_at9(at9_frames(1), 200);
    start(voice);
    update(201 * GRAINS_PER_AT9_FRAME);
    EXPECT_EQ(count_events(SCE_NGS_AT9_DECODE_ERROR), 0u);
    EXPECT_EQ(count_events(SCE_NGS_AT9_LOOPED_BUFFER), 200u);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_ACTIVE);
    update();
    EXPECT_EQ(count_events(SCE_NGS_AT9_END_OF_DATA), 1u);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
}

TEST_F(ModuleTest, at9_goes_on_after_a_decode_error) {
    std::vector<uint8_t> data = at9_frames(3);
    spoil_frame(data, 1);
    ngs::Voice *voice = make_at9(data);
    start(voice);
    update(3 * GRAINS_PER_AT9_FRAME);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_ACTIVE);
    EXPECT_EQ(voice->datas[0].get_state<SceNgsAT9States>()->current_byte_position_in_buffer, 3 * static_cast<int32_t>(AT9_FRAME_SIZE));
    update();
    const std::vector<std::pair<uint32_t, int32_t>> expected = { { SCE_NGS_AT9_DECODE_ERROR, AT9_FRAME_SIZE }, { SCE_NGS_AT9_END_OF_DATA, 0 } };
    EXPECT_EQ(events, expected);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
}

TEST_F(ModuleTest, at9_decode_error_across_two_buffers) {
    // The bad frame has a third of its bytes in the first buffer
    constexpr uint32_t split = AT9_FRAME_SIZE / 3;
    std::vector<uint8_t> data = at9_frames(2);
    spoil_frame(data, 0);
    ngs::Voice *voice = make_at9(std::vector<uint8_t>(data.begin(), data.begin() + split), 0, 1);
    set_buffer<SceNgsAT9Params>(voice, 1, std::vector<uint8_t>(data.begin() + split, data.end()));
    start(voice);
    update(GRAINS_PER_AT9_FRAME);
    EXPECT_EQ(count_events(SCE_NGS_AT9_DECODE_ERROR), 1u);
    EXPECT_EQ(voice->datas[0].get_state<SceNgsAT9States>()->current_byte_position_in_buffer, static_cast<int32_t>(AT9_FRAME_SIZE - split));
    update(GRAINS_PER_AT9_FRAME + 1);
    EXPECT_EQ(count_events(SCE_NGS_AT9_DECODE_ERROR), 1u);
    EXPECT_EQ(count_events(SCE_NGS_AT9_END_OF_DATA), 1u);
}

TEST_F(ModuleTest, at9_bad_config_ends_the_voice) {
    ngs::Voice *voice = make_at9(at9_frames(1), -1);
    params<SceNgsAT9Params>(voice)->config_data = 0;
    start(voice);
    update();
    EXPECT_EQ(count_events(SCE_NGS_AT9_HEADER_ERROR), 1u);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
}

TEST_F(ModuleTest, at9_empty_buffer) {
    // An empty buffer that loops for ever ends the voice, or leads to the next one
    ngs::Voice *voice = make_at9(at9_frames(1), -1);
    params<SceNgsAT9Params>(voice)->buffer_params[0].bytes_count = 0;
    start(voice);
    update();
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);

    set_buffer<SceNgsAT9Params>(voice, 2, at9_frames(4));
    params<SceNgsAT9Params>(voice)->buffer_params[0].next_buffer_index = 2;
    EXPECT_TRUE(play(voice));
    update();
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_ACTIVE);
    EXPECT_EQ(voice->datas[0].get_state<SceNgsAT9States>()->current_buffer, 2);
}

TEST_F(ModuleTest, at9_waits_at_rate_zero) {
    ngs::Voice *voice = make_at9(at9_frames(4), -1);
    params<SceNgsAT9Params>(voice)->playback_scalar = 0.0f;
    start(voice);
    update(2);
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_ACTIVE);
    EXPECT_EQ(voice->datas[0].get_state<SceNgsAT9States>()->total_bytes_consumed, 0);
}

TEST_F(ModuleTest, at9_ends_a_loop_without_audio) {
    ngs::Voice *voice = make_at9(at9_frames(1), -1);
    params<SceNgsAT9Params>(voice)->buffer_params[0].samples_discard_start_off = AT9_FRAME_SAMPLES;
    start(voice);
    update();
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
}

// The bytes of a RIFF file with one chunk before its data
static std::vector<uint8_t> riff_file(const uint32_t chunk_size, const std::vector<uint8_t> &audio) {
    std::vector<uint8_t> file;
    const auto add = [&](const char *id, const uint32_t value) {
        file.insert(file.end(), id, id + 4);
        const auto *bytes = reinterpret_cast<const uint8_t *>(&value);
        file.insert(file.end(), bytes, bytes + sizeof(value));
    };
    add("RIFF", 0);
    file.insert(file.end(), { 'W', 'A', 'V', 'E' });
    add("fmt ", chunk_size);
    file.resize(file.size() + 20);
    add("data", static_cast<uint32_t>(audio.size()));
    file.insert(file.end(), audio.begin(), audio.end());
    return file;
}

TEST_F(ModuleTest, at9_riff_header) {
    ngs::Voice *voice = make_at9(riff_file(20, at9_frames(1)));
    start(voice);
    update(GRAINS_PER_AT9_FRAME);
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_ACTIVE);
    update();
    EXPECT_EQ(count_events(SCE_NGS_AT9_END_OF_DATA), 1u);
}

TEST_F(ModuleTest, at9_riff_header_without_data) {
    for (const uint32_t chunk_size : { 0u, 1000u, 0xFFFFFFF8u }) {
        events.clear();
        ngs::Voice *voice = make_at9(riff_file(chunk_size, at9_frames(1)));
        start(voice);
        update();
        EXPECT_GE(count_events(SCE_NGS_AT9_HEADER_ERROR), 1u);
        EXPECT_EQ(voice->state, ngs::VOICE_STATE_AVAILABLE);
    }
}
