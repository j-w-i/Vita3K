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

#include "media.h"

#include <codec/state.h>

#include <gtest/gtest.h>

// The position of the picture in its movie
static int frame_number(const Movie &movie, const PlayerVideoFrame &frame) {
    const int luma = frame.data.at(frame.data.size() / 3);
    return (luma - movie.first_luma + Movie::LUMA_STEP / 2) / Movie::LUMA_STEP;
}

// The time in microseconds, which goes on with each frame like for an app that plays them. It starts at a
// time that isn't special.
static uint64_t now = 7'000'000;

static std::vector<int> read_video(PlayerState &player, const Movie &movie, int count = INT_MAX) {
    std::vector<int> frames;
    PlayerVideoFrame frame;
    while (static_cast<int>(frames.size()) < count && player.receive_video(frame, now)) {
        frames.push_back(frame_number(movie, frame));
        now += 1'000'000 / movie.fps;
    }
    return frames;
}

static std::vector<int16_t> read_audio(PlayerState &player, size_t count = SIZE_MAX) {
    std::vector<int16_t> samples;
    PlayerAudioFrame frame;
    while (samples.size() < count && player.receive_audio(frame, now)) {
        samples.insert(samples.end(), frame.samples.begin(), frame.samples.end());
        now += 1'000'000ull * frame.sample_count / frame.sample_rate;
    }
    return samples;
}

template <typename T = int>
static std::vector<T> range(int begin, int end) {
    std::vector<T> values;
    for (int i = begin; i < end; i++)
        values.push_back(static_cast<T>(i));
    return values;
}

// One second of video and half a second of audio
static constexpr Movie MOVIE{ .frames = 25, .samples = 4000 };

class Player : public testing::Test {
protected:
    MediaDirectory directory;
    PlayerState player;

    std::string make(const char *name, const Movie &movie) const {
        const std::string path = directory.file(name);
        make_movie(path, movie);
        return path;
    }
    void play_file(const std::string &path) {
        ASSERT_TRUE(player.queue(path));
        player.start();
    }
    void play(const Movie &movie) {
        play_file(make("movie.avi", movie));
    }
};

TEST_F(Player, GivesFramesWithTheirTimeInMilliseconds) {
    play({ .frames = 25, .channels = 2, .samples = 8000 });
    EXPECT_EQ(player.get_size().width, 64u);
    EXPECT_EQ(player.get_size().height, 48u);
    EXPECT_EQ(player.get_framerate_microseconds(), 40000u);
    EXPECT_EQ(player.get_video_duration_ms(), 1000u);
    EXPECT_EQ(player.get_audio_duration_ms(), 1000u);

    PlayerVideoFrame video;
    for (int i = 0; i < 25; i++) {
        ASSERT_TRUE(player.receive_video(video, now));
        EXPECT_EQ(video.timestamp, 40u * i);
        EXPECT_EQ(video.size.width, 64u);
        EXPECT_EQ(video.size.height, 48u);
        EXPECT_EQ(video.data.size(), 64u * 48 * 3 / 2);
        EXPECT_NEAR(video.data.at(64 * 48), 100, 1);
        EXPECT_NEAR(video.data.at(64 * 48 + 1), 150, 1);
        EXPECT_EQ(player.get_time_ms(), video.timestamp);
    }
    PlayerAudioFrame audio;
    for (int i = 0; i < 20; i++) {
        ASSERT_TRUE(player.receive_audio(audio, now));
        EXPECT_EQ(audio.timestamp, 50u * i);
        EXPECT_EQ(audio.channels, 2u);
        EXPECT_EQ(audio.sample_rate, 8000u);
        EXPECT_EQ(audio.sample_count, 400u);
        EXPECT_EQ(audio.samples, range<int16_t>(800 * i, 800 * (i + 1)));
    }
    EXPECT_EQ(player.get_time_ms(), 960u);
}

TEST_F(Player, TellsTheTimeWithoutVideo) {
    play({ .samples = 4000 });
    EXPECT_FALSE(player.video_frame_due(1));
    read_audio(player, 1200);
    EXPECT_EQ(player.get_time_ms(), 100u);
    PlayerVideoFrame frame;
    EXPECT_FALSE(player.receive_video(frame, now));
    EXPECT_TRUE(player.is_playing());
    EXPECT_EQ(player.get_size().width, 0u);
    EXPECT_NE(player.get_framerate_microseconds(), 0u);
}

TEST_F(Player, PlaysTheVideoOnAfterTheAudio) {
    play(MOVIE);
    EXPECT_EQ(read_video(player, MOVIE, 2), range(0, 2));
    EXPECT_EQ(read_audio(player), range<int16_t>(0, 4000));
    EXPECT_TRUE(player.is_playing());
    EXPECT_EQ(read_video(player, MOVIE, 23), range(2, 25));
    EXPECT_TRUE(player.is_playing());
    EXPECT_TRUE(read_video(player, MOVIE).empty());
    EXPECT_FALSE(player.is_playing());
    // The time doesn't go back to the end of the audio
    EXPECT_EQ(player.get_time_ms(), 960u);
}

TEST_F(Player, EndsWithTheTimeOfAStreamThatIsNeverRead) {
    // The sound was over before the video
    play(MOVIE);
    player.get_audio_format();
    EXPECT_EQ(read_video(player, MOVIE), range(0, 25));
    EXPECT_FALSE(player.is_playing());

    // The video lasts half a second longer than the sound
    player.stop();
    play(MOVIE);
    EXPECT_EQ(read_audio(player), range<int16_t>(0, 4000));
    player.update(now + 499'000);
    EXPECT_TRUE(player.is_playing());
    // A pause doesn't count
    player.pause(now + 499'000);
    player.update(now + 5'000'000);
    EXPECT_TRUE(player.is_playing());
    player.resume(now + 5'000'000);
    player.update(now + 5'000'999);
    EXPECT_TRUE(player.is_playing());
    player.update(now + 5'001'000);
    EXPECT_FALSE(player.is_playing());

    // The time goes on from the one of a seek
    player.stop();
    play(MOVIE);
    ASSERT_TRUE(player.seek(700));
    EXPECT_TRUE(read_audio(player).empty());
    player.update(now + 299'000);
    EXPECT_TRUE(player.is_playing());
    player.update(now + 300'000);
    EXPECT_FALSE(player.is_playing());
}

TEST_F(Player, KeepsTheVideoThatIsReadAfterAShortSound) {
    const Movie movie{ .frames = 25, .samples = 400 };
    play(movie);
    // The next file waits as well
    ASSERT_TRUE(player.queue(make("next.avi", { .frames = 3 })));
    EXPECT_EQ(read_audio(player).size(), 400u);
    now += 300'000;
    PlayerAudioFrame audio;
    EXPECT_FALSE(player.receive_audio(audio, now));
    player.update(now);
    EXPECT_EQ(read_video(player, movie, 25), range(0, 25));
    // Once it is read, it plays to its end however late it is
    EXPECT_EQ(read_video(player, movie), range(0, 3));
    EXPECT_FALSE(player.is_playing());
}

TEST_F(Player, GivesTheFramesTheDecoderHoldsBack) {
    const Movie movie{ .frames = 23, .max_b_frames = 2 };
    play(movie);
    EXPECT_EQ(read_video(player, movie), range(0, 23));
}

TEST_F(Player, DescribesTheAudioWithoutTakingAFrame) {
    play(MOVIE);
    const PlayerAudioFrame format = player.get_audio_format();
    EXPECT_EQ(format.channels, 1u);
    EXPECT_EQ(format.sample_rate, 8000u);
    EXPECT_EQ(format.sample_count, 400u);
    player.get_audio_format();
    EXPECT_EQ(read_audio(player), range<int16_t>(0, 4000));
}

TEST_F(Player, LoopsWhenBothStreamsEnded) {
    player.looping = true;
    play(MOVIE);
    for (int round = 0; round < 3; round++) {
        EXPECT_EQ(read_video(player, MOVIE, 10), range(0, 10));
        EXPECT_EQ(read_audio(player, 4000), range<int16_t>(0, 4000));
        PlayerAudioFrame audio;
        EXPECT_FALSE(player.receive_audio(audio, now));
        EXPECT_EQ(read_video(player, MOVIE, 15), range(10, 25));
        EXPECT_TRUE(player.is_playing());
    }
    EXPECT_EQ(read_video(player, MOVIE, 1), range(0, 1));
    EXPECT_EQ(player.get_time_ms(), 0u);

    player.looping = false;
    EXPECT_EQ(read_audio(player), range<int16_t>(0, 4000));
    EXPECT_EQ(read_video(player, MOVIE), range(1, 25));
    EXPECT_FALSE(player.is_playing());
}

TEST_F(Player, LoopsAVideoThatIsPlayedMuted) {
    player.looping = true;
    play(MOVIE);
    std::vector<int> expected = range(0, 25);
    expected.insert(expected.end(), expected.begin(), expected.end());
    EXPECT_EQ(read_video(player, MOVIE, 50), expected);
}

TEST_F(Player, PlaysAQueuedFileBeforeItLoops) {
    const Movie next{ .frames = 3 };
    player.looping = true;
    play(MOVIE);
    ASSERT_TRUE(player.queue(make("next.avi", next)));
    EXPECT_EQ(read_video(player, MOVIE, 25), range(0, 25));
    EXPECT_EQ(read_video(player, next, 6), (std::vector<int>{ 0, 1, 2, 0, 1, 2 }));
}

TEST_F(Player, SeeksToTheFrameOfATime) {
    const Movie movie{ .frames = 50, .samples = 16000 };
    play(movie);
    PlayerVideoFrame video;
    PlayerAudioFrame audio;
    // Forward and back, to key frames and between them
    for (const int frame : { 33, 0, 40, 9, 10, 49, 1 }) {
        ASSERT_TRUE(player.seek(40 * frame));
        EXPECT_EQ(player.get_time_ms(), 40u * frame);
        ASSERT_TRUE(player.receive_video(video, now));
        EXPECT_EQ(video.timestamp, 40u * frame);
        EXPECT_EQ(frame_number(movie, video), frame);
        ASSERT_TRUE(player.receive_audio(audio, now));
        // The packet of 50 ms with that time
        const int packet = 40 * frame / 50;
        EXPECT_EQ(audio.timestamp, 50u * packet);
        EXPECT_EQ(audio.samples.at(0), 400 * packet);
    }
    EXPECT_EQ(read_video(player, movie), range(2, 50));

    // Also once a stream has ended
    ASSERT_TRUE(player.is_playing());
    ASSERT_TRUE(player.seek(1000));
    EXPECT_EQ(read_video(player, movie), range(25, 50));
}

TEST_F(Player, EndsAfterASeekPastTheEnd) {
    play(MOVIE);
    ASSERT_TRUE(player.seek(UINT64_MAX));
    EXPECT_TRUE(read_video(player, MOVIE).empty());
    EXPECT_FALSE(player.is_playing());
    EXPECT_FALSE(player.seek(0));

    player.stop();
    player.looping = true;
    play(MOVIE);
    ASSERT_TRUE(player.seek(100000));
    EXPECT_EQ(read_video(player, MOVIE, 2), range(0, 2));
}

TEST_F(Player, GivesTheSizeOfEachFrame) {
    const Movie large{ .width = 160, .height = 96, .frames = 2 };
    play({ .frames = 1 });
    ASSERT_TRUE(player.queue(make("large.avi", large)));
    PlayerVideoFrame frame;
    ASSERT_TRUE(player.receive_video(frame, now));
    EXPECT_EQ(frame.size.width, 64u);
    ASSERT_TRUE(player.receive_video(frame, now));
    EXPECT_EQ(frame.size.width, 160u);
    EXPECT_EQ(frame.size.height, 96u);
    EXPECT_EQ(frame.data.size(), 160u * 96 * 3 / 2);
}

TEST_F(Player, PlaysAFileWithoutAudioAfterOneWithAudio) {
    const Movie silent{ .frames = 2 };
    play({ .samples = 400 });
    ASSERT_TRUE(player.queue(make("silent.avi", silent)));
    EXPECT_EQ(read_audio(player).size(), 400u);
    EXPECT_TRUE(player.is_playing());
    EXPECT_EQ(read_video(player, silent), range(0, 2));
    EXPECT_FALSE(player.is_playing());
}

TEST_F(Player, RefusesFilesItCannotPlay) {
    EXPECT_FALSE(player.queue(directory.file("missing.mp4")));
    const std::string empty = directory.file("empty.mp4");
    std::ofstream(empty).close();
    EXPECT_FALSE(player.queue(empty));
    const std::string garbage = directory.file("garbage.mp4");
    std::ofstream(garbage) << std::string(100000, '?');
    EXPECT_FALSE(player.queue(garbage));
    EXPECT_FALSE(player.is_playing());

    // Nothing is open here
    PlayerVideoFrame video;
    PlayerAudioFrame audio;
    EXPECT_FALSE(player.video_frame_due(1));
    EXPECT_FALSE(player.receive_video(video, now));
    EXPECT_FALSE(player.receive_audio(audio, now));
    EXPECT_FALSE(player.seek(0));
    EXPECT_NE(player.get_framerate_microseconds(), 0u);
    EXPECT_EQ(player.get_audio_format().channels, 0u);
    player.start();
    player.stop();

    // A bad file in the queue is passed over
    const Movie last{ .frames = 2 };
    play({ .frames = 1 });
    ASSERT_TRUE(player.queue(garbage));
    ASSERT_TRUE(player.queue(make("last.avi", last)));
    EXPECT_EQ(read_video(player, last), (std::vector<int>{ 0, 0, 1 }));
    EXPECT_FALSE(player.is_playing());
}

TEST_F(Player, SurvivesADamagedFile) {
    const std::string path = make("damaged.avi", MOVIE);
    {
        // The second half of the streams, between the headers and the index
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        const auto size = static_cast<int>(fs::file_size(path));
        for (int offset = size / 2; offset < size * 3 / 4; offset += 97)
            file.seekp(offset).put('\x5A');
    }
    player.looping = true;
    play_file(path);
    // The damage costs some frames, not the rest of the movie
    EXPECT_EQ(read_video(player, MOVIE, 100).size(), 100u);
    EXPECT_FALSE(read_audio(player).empty());
}

TEST_F(Player, DeletesTemporaryFiles) {
    const std::string first = make("first.avi", MOVIE);
    const std::string second = make("second.avi", MOVIE);
    const std::string third = make("third.avi", MOVIE);
    const std::string kept = make("kept.avi", MOVIE);
    {
        PlayerState other;
        ASSERT_TRUE(other.queue(first, true));
        ASSERT_TRUE(other.queue(second, true));
        ASSERT_TRUE(other.queue(kept));
        ASSERT_TRUE(other.queue(third, true));
        read_video(other, MOVIE, 26);
        EXPECT_FALSE(fs::exists(first));
        EXPECT_TRUE(fs::exists(second));
        other.stop();
        EXPECT_FALSE(fs::exists(second));
        EXPECT_TRUE(fs::exists(third));
    }
    EXPECT_FALSE(fs::exists(third));
    EXPECT_TRUE(fs::exists(kept));

    const std::string bad = directory.file("bad.mp4");
    std::ofstream(bad) << "bad";
    EXPECT_FALSE(player.queue(bad, true));
    EXPECT_FALSE(fs::exists(bad));
}

TEST_F(Player, StartsTheFirstFileFirst) {
    const Movie next{ .frames = 3 };
    const std::string first = make("first.avi", MOVIE);
    ASSERT_TRUE(player.queue(first));
    ASSERT_TRUE(player.queue(make("next.avi", next)));
    player.start();
    EXPECT_EQ(player.get_video_duration_ms(), 1000u);
    player.start();
    EXPECT_EQ(player.get_video_duration_ms(), 120u);
}

TEST_F(Player, ShowsFramesAtTheFrameRate) {
    play(MOVIE);
    // The first frame shows at once however long the file was open
    now += 5'000'000;
    EXPECT_TRUE(player.video_frame_due(now));
    EXPECT_FALSE(player.video_frame_due(now + 39'999));
    EXPECT_TRUE(player.video_frame_due(now + 40'000));
    EXPECT_FALSE(player.video_frame_due(now + 40'000));

    // Two frames late
    now += 40'000;
    EXPECT_TRUE(player.video_frame_due(now + 90'000));
    EXPECT_TRUE(player.video_frame_due(now + 90'000));
    EXPECT_FALSE(player.video_frame_due(now + 90'000));
    now += 80'000;

    // A pause isn't made up for
    player.pause(now + 10'000);
    player.pause(now + 500'000);
    EXPECT_FALSE(player.video_frame_due(now + 1'000'000));
    player.resume(now + 1'010'000);
    player.resume(now + 1'020'000);
    EXPECT_FALSE(player.video_frame_due(now + 1'039'999));
    EXPECT_TRUE(player.video_frame_due(now + 1'040'000));

    ASSERT_TRUE(player.seek(0));
    EXPECT_TRUE(player.video_frame_due(now + 1'040'001));
    EXPECT_FALSE(player.video_frame_due(now + 1'040'002));
}

template <typename T, size_t N>
static std::vector<int16_t> convert_samples(AVSampleFormat format, const std::array<T, N> &left, const std::array<T, N> &right) {
    AVFrame *frame = av_frame_alloc();
    frame->format = format;
    frame->nb_samples = N;
    av_channel_layout_default(&frame->ch_layout, 2);
    EXPECT_GE(av_frame_get_buffer(frame, 0), 0);
    const bool planar = av_sample_fmt_is_planar(format);
    for (size_t i = 0; i < N; i++) {
        reinterpret_cast<T *>(frame->data[0])[planar ? i : 2 * i] = left[i];
        reinterpret_cast<T *>(frame->data[planar ? 1 : 0])[planar ? i : 2 * i + 1] = right[i];
    }
    const std::vector<int16_t> samples = convert_samples_to_s16(frame);
    av_frame_free(&frame);
    return samples;
}

TEST(ConvertSamples, ClipsLoudSamples) {
    const std::vector<int16_t> expected{ 0, 16383, 32767, -16383, 32767, -32768, 32767, -32768 };
    const std::array<float, 4> left{ 0.f, 1.f, 1.1f, 100.f };
    const std::array<float, 4> right{ 0.5f, -0.5f, -1.1f, -100.f };
    EXPECT_EQ(convert_samples(AV_SAMPLE_FMT_FLTP, left, right), expected);
    EXPECT_EQ(convert_samples(AV_SAMPLE_FMT_FLT, left, right), expected);
}

TEST(ConvertSamples, TakesIntegerFormats) {
    const std::vector<int16_t> expected{ 1, -2, 3, INT16_MIN };
    EXPECT_EQ(convert_samples(AV_SAMPLE_FMT_S16P, std::array<int16_t, 2>{ 1, 3 }, std::array<int16_t, 2>{ -2, INT16_MIN }), expected);
    EXPECT_EQ(convert_samples(AV_SAMPLE_FMT_S16, std::array<int16_t, 2>{ 1, 3 }, std::array<int16_t, 2>{ -2, INT16_MIN }), expected);
    EXPECT_EQ(convert_samples(AV_SAMPLE_FMT_S32P, std::array<int32_t, 2>{ 1 << 16, 3 << 16 }, std::array<int32_t, 2>{ -(2 << 16), INT32_MIN }), expected);
    EXPECT_EQ(convert_samples(AV_SAMPLE_FMT_U8, std::array<uint8_t, 2>{ 128, 255 }, std::array<uint8_t, 2>{ 0, 127 }), (std::vector<int16_t>{ 0, INT16_MIN, 127 * 256, -256 }));
}
