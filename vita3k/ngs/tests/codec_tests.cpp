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

#include <codec/state.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

static std::vector<float> decode(PCMDecoderState &decoder, const std::vector<uint8_t> &data) {
    EXPECT_TRUE(decoder.send(data.data(), static_cast<uint32_t>(data.size())));
    DecoderSize size;
    decoder.receive(nullptr, &size);
    std::vector<float> samples(size.samples * 2);
    decoder.receive(reinterpret_cast<uint8_t *>(samples.data()), nullptr);
    return samples;
}

static std::vector<uint8_t> bytes_of(const std::vector<int16_t> &samples) {
    std::vector<uint8_t> bytes(samples.size() * sizeof(int16_t));
    std::memcpy(bytes.data(), samples.data(), bytes.size());
    return bytes;
}

TEST(PCMDecoder, mono_keeps_its_level) {
    PCMDecoderState decoder(48000);
    decoder.source_channels = 1;
    EXPECT_EQ(decode(decoder, bytes_of({ 16384, -32768, 8192 })), (std::vector<float>{ 0.5f, 0.5f, -1.0f, -1.0f, 0.25f, 0.25f }));
}

TEST(PCMDecoder, stereo_keeps_its_channels) {
    PCMDecoderState decoder(48000);
    decoder.source_channels = 2;
    EXPECT_EQ(decode(decoder, bytes_of({ 16384, -16384, 8192, 0 })), (std::vector<float>{ 0.5f, -0.5f, 0.25f, 0.0f }));
}

TEST(PCMDecoder, failed_send_leaves_no_audio) {
    PCMDecoderState decoder(48000);
    decode(decoder, bytes_of({ 1, 2, 3, 4 }));
    decoder.he_adpcm = true;
    const std::vector<uint8_t> partial_frame(7);
    EXPECT_FALSE(decoder.send(partial_frame.data(), static_cast<uint32_t>(partial_frame.size())));
    DecoderSize size;
    decoder.receive(nullptr, &size);
    EXPECT_EQ(size.samples, 0u);
}

// Each channel has its own 16 byte frames of 28 samples, and the samples of the two alternate
TEST(PCMDecoder, adpcm_channels_interleave) {
    constexpr int samples_per_frame = 28;
    // With no prediction and no shift, a nibble n is the sample n * 4096
    std::vector<uint8_t> frames(2 * 2 * 16, 0);
    std::fill_n(frames.begin() + 2, 14, 0x11);
    std::fill_n(frames.begin() + 16 + 2, 14, 0xEE);
    std::fill_n(frames.begin() + 32 + 2, 14, 0x22);
    std::fill_n(frames.begin() + 48 + 2, 14, 0xFF);

    PCMDecoderState decoder(48000);
    decoder.source_channels = 2;
    decoder.he_adpcm = true;
    const std::vector<float> samples = decode(decoder, frames);
    ASSERT_EQ(samples.size(), 2u * 2 * samples_per_frame);
    for (int i = 0; i < samples_per_frame; i++) {
        EXPECT_EQ(samples[i * 2], 0.125f);
        EXPECT_EQ(samples[i * 2 + 1], -0.25f);
        EXPECT_EQ(samples[(samples_per_frame + i) * 2], 0.25f);
        EXPECT_EQ(samples[(samples_per_frame + i) * 2 + 1], -0.125f);
    }
}

TEST(Interleave, planes) {
    const std::array<int16_t, 3> left = { 1, 2, 3 };
    const std::array<int16_t, 3> right = { -1, -2, -3 };
    const uint8_t *const planes[] = { reinterpret_cast<const uint8_t *>(left.data()), reinterpret_cast<const uint8_t *>(right.data()) };

    std::array<int16_t, 6> stereo{};
    interleave_planes(planes, 2, 3, sizeof(int16_t), reinterpret_cast<uint8_t *>(stereo.data()));
    EXPECT_EQ(stereo, (std::array<int16_t, 6>{ 1, -1, 2, -2, 3, -3 }));

    std::array<int16_t, 6> mono{};
    interleave_planes(planes, 1, 3, sizeof(int16_t), reinterpret_cast<uint8_t *>(mono.data()));
    EXPECT_EQ(mono, (std::array<int16_t, 6>{ 1, 2, 3, 0, 0, 0 }));
}
