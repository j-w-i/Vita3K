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

#include "bit_writer.h"

#include <codec/state.h>

extern "C" {
#include <libavcodec/avcodec.h>
}

#include <gtest/gtest.h>

#include <algorithm>

// A 128 kbps MPEG 1 layer 3 frame at 44100 Hz. Each channel has its own low tones.
static std::vector<uint8_t> make_mp3_frame(int channels) {
    constexpr int GRANULES = 2;
    constexpr int PAIRS = 8;
    BitWriter bits;
    bits.put(0xFFFB90, 24);
    bits.put(channels == 1 ? 0xC0 : 0x00, 8);

    bits.put(0, 9); // main_data_begin
    bits.put(0, channels == 1 ? 5 : 3);
    bits.put(0, 4 * channels); // scfsi
    for (int granule = 0; granule < GRANULES; granule++) {
        for (int channel = 0; channel < channels; channel++) {
            bits.put(PAIRS * 5, 12); // part2_3_length
            bits.put(PAIRS, 9); // big_values
            bits.put(190 - 8 * channel, 8); // global_gain
            bits.put(0, 4); // scalefac_compress
            bits.put(0, 1); // window_switching_flag
            for (int region = 0; region < 3; region++)
                bits.put(1, 5); // table_select
            bits.put(7, 4);
            bits.put(7, 3);
            bits.put(0, 3); // preflag, scalefac_scale, count1table_select
        }
    }
    for (int granule = 0; granule < GRANULES; granule++) {
        for (int channel = 0; channel < channels; channel++) {
            for (int pair = 0; pair < PAIRS; pair++) {
                bits.put(0, 3); // The pair (1, 1) in table 1
                bits.put((pair + granule + channel) % 4, 2); // Signs
            }
        }
    }
    bits.data.resize(144 * 128000 / 44100);
    return bits.data;
}

static std::vector<int16_t> decode_with_ffmpeg(const std::vector<uint8_t> &data, int channels, int frames) {
    AVCodecContext *context = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_MP3));
    EXPECT_EQ(avcodec_open2(context, nullptr, nullptr), 0);
    AVFrame *frame = av_frame_alloc();
    std::vector<int16_t> samples;
    for (int i = 0; i < frames; i++) {
        AVPacket *packet = av_packet_alloc();
        EXPECT_EQ(av_new_packet(packet, static_cast<int>(data.size())), 0);
        std::copy(data.begin(), data.end(), packet->data);
        EXPECT_EQ(avcodec_send_packet(context, packet), 0);
        EXPECT_EQ(avcodec_receive_frame(context, frame), 0);
        EXPECT_EQ(frame->format, AV_SAMPLE_FMT_S16P);
        samples.clear();
        for (int sample = 0; sample < frame->nb_samples; sample++) {
            for (int channel = 0; channel < channels; channel++)
                samples.push_back(reinterpret_cast<int16_t *>(frame->data[channel])[sample]);
        }
        av_packet_free(&packet);
    }
    av_frame_free(&frame);
    avcodec_free_context(&context);
    return samples;
}

static void check_interleaving(int channels) {
    constexpr int FRAMES = 3;
    constexpr int16_t UNTOUCHED = 0x5A5A;
    const std::vector<uint8_t> data = make_mp3_frame(channels);
    const std::vector<int16_t> expected = decode_with_ffmpeg(data, channels, FRAMES);
    ASSERT_EQ(expected.size(), 1152u * channels);
    ASSERT_GT(*std::max_element(expected.begin(), expected.end()), 100);

    Mp3DecoderState decoder(channels);
    std::vector<int16_t> samples(expected.size() * 2, UNTOUCHED);
    DecoderSize size{};
    for (int i = 0; i < FRAMES; i++) {
        ASSERT_TRUE(decoder.send(data.data(), static_cast<uint32_t>(data.size())));
        ASSERT_TRUE(decoder.receive(reinterpret_cast<uint8_t *>(samples.data()), &size));
    }
    EXPECT_EQ(size.samples, 1152u);
    EXPECT_EQ(decoder.get(DecoderQuery::CHANNELS), static_cast<uint32_t>(channels));
    EXPECT_TRUE(std::equal(expected.begin(), expected.end(), samples.begin()));
    // Nothing past the frame
    EXPECT_TRUE(std::all_of(samples.begin() + expected.size(), samples.end(), [](int16_t sample) { return sample == UNTOUCHED; }));
}

TEST(Mp3, WritesMonoSamplesNextToEachOther) {
    check_interleaving(1);
}

TEST(Mp3, InterleavesStereoSamples) {
    check_interleaving(2);
}
