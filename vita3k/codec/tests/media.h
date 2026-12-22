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

#include <util/fs.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <gtest/gtest.h>

#include <random>

// A directory of its own for a test, removed at its end
class MediaDirectory {
public:
    const fs::path path = fs::temp_directory_path() / ("vita3k-codec-tests-" + std::to_string(std::random_device{}()));

    MediaDirectory() { fs::create_directories(path); }
    ~MediaDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    std::string file(const char *name) const { return fs_utils::path_to_utf8(path / name); }
};

// What a test movie holds. Each picture has one luma value, and each audio sample is its position.
struct Movie {
    int width = 64;
    int height = 48;
    int fps = 25;
    int frames = 0;
    int max_b_frames = 0;
    int first_luma = 40;
    int sample_rate = 8000;
    int channels = 1;
    int samples = 0;

    static constexpr int AUDIO_PACKET = 400;
    static constexpr int LUMA_STEP = 3;

    int luma(int frame) const { return first_luma + LUMA_STEP * frame; }
};

inline void make_movie(const std::string &path, const Movie &movie) {
    AVFormatContext *format = nullptr;
    ASSERT_GE(avformat_alloc_output_context2(&format, nullptr, "avi", path.c_str()), 0);

    AVCodecContext *video = nullptr;
    AVStream *video_stream = nullptr;
    if (movie.frames) {
        const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
        ASSERT_TRUE(codec);
        video = avcodec_alloc_context3(codec);
        video->width = movie.width;
        video->height = movie.height;
        video->pix_fmt = AV_PIX_FMT_YUV420P;
        video->time_base = { 1, movie.fps };
        video->framerate = { movie.fps, 1 };
        video->gop_size = 10;
        video->max_b_frames = movie.max_b_frames;
        video->flags |= AV_CODEC_FLAG_QSCALE;
        video->global_quality = FF_QP2LAMBDA;
        ASSERT_GE(avcodec_open2(video, codec, nullptr), 0);
        video_stream = avformat_new_stream(format, nullptr);
        avcodec_parameters_from_context(video_stream->codecpar, video);
        video_stream->time_base = video->time_base;
        video_stream->avg_frame_rate = video->framerate;
    }
    AVStream *audio_stream = nullptr;
    if (movie.samples) {
        audio_stream = avformat_new_stream(format, nullptr);
        AVCodecParameters *parameters = audio_stream->codecpar;
        parameters->codec_type = AVMEDIA_TYPE_AUDIO;
        parameters->codec_id = AV_CODEC_ID_PCM_S16LE;
        parameters->format = AV_SAMPLE_FMT_S16;
        parameters->sample_rate = movie.sample_rate;
        parameters->bits_per_coded_sample = 16;
        parameters->block_align = 2 * movie.channels;
        parameters->bit_rate = 16ll * movie.channels * movie.sample_rate;
        av_channel_layout_default(&parameters->ch_layout, movie.channels);
        audio_stream->time_base = { 1, movie.sample_rate };
    }

    ASSERT_GE(avio_open(&format->pb, path.c_str(), AVIO_FLAG_WRITE), 0);
    ASSERT_GE(avformat_write_header(format, nullptr), 0);

    AVPacket *packet = av_packet_alloc();
    const auto write_video = [&]() {
        while (avcodec_receive_packet(video, packet) == 0) {
            packet->stream_index = video_stream->index;
            av_packet_rescale_ts(packet, video->time_base, video_stream->time_base);
            EXPECT_GE(av_interleaved_write_frame(format, packet), 0);
        }
    };
    for (int i = 0; i < movie.frames; i++) {
        AVFrame *frame = av_frame_alloc();
        frame->format = video->pix_fmt;
        frame->width = movie.width;
        frame->height = movie.height;
        frame->pts = i;
        frame->quality = video->global_quality;
        ASSERT_GE(av_frame_get_buffer(frame, 0), 0);
        std::memset(frame->data[0], movie.luma(i), frame->linesize[0] * movie.height);
        std::memset(frame->data[1], 100, frame->linesize[1] * movie.height / 2);
        std::memset(frame->data[2], 150, frame->linesize[2] * movie.height / 2);
        ASSERT_GE(avcodec_send_frame(video, frame), 0);
        av_frame_free(&frame);
        write_video();
    }
    if (video) {
        avcodec_send_frame(video, nullptr);
        write_video();
    }
    for (int i = 0; i < movie.samples; i += Movie::AUDIO_PACKET) {
        const int count = std::min(Movie::AUDIO_PACKET, movie.samples - i);
        ASSERT_GE(av_new_packet(packet, count * 2 * movie.channels), 0);
        auto *samples = reinterpret_cast<int16_t *>(packet->data);
        for (int j = 0; j < count * movie.channels; j++)
            samples[j] = static_cast<int16_t>(i * movie.channels + j);
        packet->stream_index = audio_stream->index;
        packet->pts = packet->dts = i;
        packet->duration = count;
        packet->flags |= AV_PKT_FLAG_KEY;
        av_packet_rescale_ts(packet, { 1, movie.sample_rate }, audio_stream->time_base);
        EXPECT_GE(av_interleaved_write_frame(format, packet), 0);
    }
    av_packet_free(&packet);
    EXPECT_GE(av_write_trailer(format), 0);
    avcodec_free_context(&video);
    avio_closep(&format->pb);
    avformat_free_context(format);
}
