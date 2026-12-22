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

#include <util/fs.h>
#include <util/log.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

#include <algorithm>

static uint64_t to_milliseconds(int64_t time, AVRational time_base) {
    if (time == AV_NOPTS_VALUE || time < 0)
        return 0;
    return av_rescale_q(time, time_base, AVRational{ 1, 1000 });
}

static int16_t float_to_s16(double sample) {
    return static_cast<int16_t>(std::clamp(sample * INT16_MAX, static_cast<double>(INT16_MIN), static_cast<double>(INT16_MAX)));
}

std::vector<int16_t> convert_samples_to_s16(const AVFrame *frame) {
    const auto format = static_cast<AVSampleFormat>(frame->format);
    const bool planar = av_sample_fmt_is_planar(format);
    const int channels = frame->ch_layout.nb_channels;
    std::vector<int16_t> samples(static_cast<size_t>(frame->nb_samples) * channels);

    const auto convert = [&]<typename T>(T, auto to_s16) {
        for (int channel = 0; channel < channels; channel++) {
            const auto *source = reinterpret_cast<const T *>(frame->extended_data[planar ? channel : 0]) + (planar ? 0 : channel);
            const int step = planar ? 1 : channels;
            for (int i = 0; i < frame->nb_samples; i++)
                samples[static_cast<size_t>(i) * channels + channel] = to_s16(source[static_cast<size_t>(i) * step]);
        }
    };

    switch (av_get_packed_sample_fmt(format)) {
    case AV_SAMPLE_FMT_U8:
        convert(uint8_t{}, [](uint8_t sample) { return static_cast<int16_t>((sample - 128) * 256); });
        break;
    case AV_SAMPLE_FMT_S16:
        convert(int16_t{}, [](int16_t sample) { return sample; });
        break;
    case AV_SAMPLE_FMT_S32:
        convert(int32_t{}, [](int32_t sample) { return static_cast<int16_t>(sample >> 16); });
        break;
    case AV_SAMPLE_FMT_FLT:
        convert(float{}, float_to_s16);
        break;
    case AV_SAMPLE_FMT_DBL:
        convert(double{}, float_to_s16);
        break;
    default:
        LOG_WARN_ONCE("Unknown audio format {}.", frame->format);
        break;
    }
    return samples;
}

// The app takes NV12 pictures, which copy_yuv_data_from_frame() only makes of YUV420P ones
static std::vector<uint8_t> convert_picture_to_nv12(AVFrame *frame) {
    AVFrame *converted = nullptr;
    if (frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_YUVJ420P) {
        converted = av_frame_alloc();
        converted->format = AV_PIX_FMT_YUV420P;
        converted->width = frame->width;
        converted->height = frame->height;
        SwsContext *scaler = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
            frame->width, frame->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
        const bool done = scaler && av_frame_get_buffer(converted, 0) >= 0
            && sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, converted->data, converted->linesize) == frame->height;
        sws_freeContext(scaler);
        if (!done) {
            LOG_WARN_ONCE("Cannot convert video format {}.", frame->format);
            av_frame_free(&converted);
            return {};
        }
        frame = converted;
    }

    const auto width = static_cast<uint32_t>(frame->width);
    const auto height = static_cast<uint32_t>(frame->height);
    std::vector<uint8_t> data(H264DecoderState::buffer_size({ { width, height } }));
    copy_yuv_data_from_frame(frame, data.data(), width, height, false);
    av_frame_free(&converted);
    return data;
}

static void remove_file(const std::string &path) {
    std::error_code error;
    fs::remove(fs_utils::utf8_to_path(path), error);
    if (error)
        LOG_WARN("Cannot delete {}: {}", path, error.message());
}

uint64_t PlayerState::get_framerate_microseconds() const {
    AVRational rate{};
    if (format && video.context) {
        const AVStream *stream = format->streams[video.index];
        rate = stream->avg_frame_rate;
        if (rate.num <= 0 || rate.den <= 0)
            rate = stream->r_frame_rate;
    }
    // Not every file tells its frame rate
    if (rate.num <= 0 || rate.den <= 0)
        rate = { 30, 1 };
    return 1000000ull * rate.den / rate.num;
}

uint64_t PlayerState::get_duration_ms(const Stream &stream) const {
    if (!format || !stream.context)
        return 0;
    const AVStream *av_stream = format->streams[stream.index];
    if (av_stream->duration != AV_NOPTS_VALUE)
        return to_milliseconds(av_stream->duration, av_stream->time_base);
    return to_milliseconds(format->duration, AVRational{ 1, AV_TIME_BASE });
}

uint64_t PlayerState::get_start_time_ms(const Stream &stream) const {
    if (!format || !stream.context)
        return 0;
    const AVStream *av_stream = format->streams[stream.index];
    return to_milliseconds(av_stream->start_time, av_stream->time_base);
}

DecoderSize PlayerState::get_size() const {
    if (video.context)
        return { { static_cast<uint32_t>(video.context->width), static_cast<uint32_t>(video.context->height) } };

    return {};
}

uint64_t PlayerState::get_time_ms() const {
    if (!audio.used)
        return video.timestamp;
    if (!video.used)
        return audio.timestamp;
    // An app reads its audio ahead of time to queue it, so the video tells the time better
    return video.ended ? std::max(video.timestamp, audio.timestamp) : video.timestamp;
}

void PlayerState::close_stream(Stream &stream) {
    while (!stream.packets.empty()) {
        av_packet_free(&stream.packets.front());
        stream.packets.pop();
    }
    av_frame_free(&stream.pending);
    avcodec_free_context(&stream.context);
    stream = {};
}

void PlayerState::close() {
    close_stream(audio);
    close_stream(video);
    avformat_close_input(&format);
    if (file.temporary)
        remove_file(file.path);

    file = {};
    playing = false;
    started = false;
    demuxer_ended = false;
    decoded_frame = false;
    last_frame_time = 0;
    play_time = 0;
    play_position = 0;
}

void PlayerState::open_stream(Stream &stream, int type) {
    const int index = av_find_best_stream(format, static_cast<AVMediaType>(type), -1, -1, nullptr, 0);
    if (index < 0)
        return;

    AVStream *av_stream = format->streams[index];
    // The cover picture of a song is no video
    if (av_stream->disposition & AV_DISPOSITION_ATTACHED_PIC)
        return;

    int error = AVERROR_DECODER_NOT_FOUND;
    if (const AVCodec *codec = avcodec_find_decoder(av_stream->codecpar->codec_id)) {
        stream.context = avcodec_alloc_context3(codec);
        stream.context->pkt_timebase = av_stream->time_base;
        error = avcodec_parameters_to_context(stream.context, av_stream->codecpar);
        if (error >= 0)
            error = avcodec_open2(stream.context, codec, nullptr);
    }
    if (error < 0) {
        LOG_ERROR("Cannot decode the {} of '{}': {}.", av_get_media_type_string(static_cast<AVMediaType>(type)), file.path, codec_error_name(error));
        avcodec_free_context(&stream.context);
        return;
    }
    stream.index = index;
}

bool PlayerState::open(File new_file) {
    close();
    file = std::move(new_file);

    // Frees the context when it fails
    int error = avformat_open_input(&format, file.path.c_str(), nullptr, nullptr);
    if (error >= 0)
        error = avformat_find_stream_info(format, nullptr);
    if (error < 0) {
        LOG_ERROR("Cannot open video '{}': {}.", file.path, codec_error_name(error));
        close();
        return false;
    }

    open_stream(video, AVMEDIA_TYPE_VIDEO);
    open_stream(audio, AVMEDIA_TYPE_AUDIO);
    if (!video.context && !audio.context) {
        LOG_ERROR("'{}' has nothing to play.", file.path);
        close();
        return false;
    }

    play_position = to_milliseconds(format->start_time, AVRational{ 1, AV_TIME_BASE });
    playing = true;
    return true;
}

bool PlayerState::queue(const std::string &path, bool temporary) {
    if (!fs::exists(fs_utils::utf8_to_path(path))) {
        LOG_INFO("Cannot find video: {}", path);
        return false;
    }

    LOG_INFO("Queued video: '{}'.", path);
    if (!playing)
        return open({ path, temporary });

    files_queue.push({ path, temporary });
    return true;
}

bool PlayerState::play_next() {
    while (!files_queue.empty()) {
        File next = std::move(files_queue.front());
        files_queue.pop();
        if (open(std::move(next))) {
            started = true;
            return true;
        }
    }
    return false;
}

void PlayerState::start() {
    if ((!playing || started) && !files_queue.empty())
        play_next();
    started = true;
    last_frame_time = 0;
}

void PlayerState::stop() {
    close();
    paused = false;
}

void PlayerState::pause(uint64_t now) {
    if (paused)
        return;
    paused = true;
    paused_at = now;
}

void PlayerState::resume(uint64_t now) {
    if (!paused)
        return;
    paused = false;
    // The video didn't fall behind while it was paused
    if (last_frame_time != 0)
        last_frame_time += now - paused_at;
    if (play_time != 0)
        play_time += now - paused_at;
}

bool PlayerState::video_frame_due(uint64_t now) {
    if (!playing || paused || !video.context)
        return false;

    if (last_frame_time == 0) {
        last_frame_time = now;
        return true;
    }

    const uint64_t frame_time = get_framerate_microseconds();
    if (now < last_frame_time + frame_time)
        return false;
    // Not set to now, so a video that fell behind catches up
    last_frame_time += frame_time;
    return true;
}

void PlayerState::flush_stream(Stream &stream, uint64_t time_ms) {
    if (!stream.context)
        return;
    while (!stream.packets.empty()) {
        av_packet_free(&stream.packets.front());
        stream.packets.pop();
    }
    av_frame_free(&stream.pending);
    avcodec_flush_buffers(stream.context);
    stream.timestamp = time_ms;
    stream.next_timestamp = time_ms;
    stream.skip_until = time_ms;
    stream.ended = false;
}

bool PlayerState::seek(uint64_t time_ms) {
    if (!playing)
        return false;

    // A time past the end is the end
    const uint64_t end = std::max(get_start_time_ms(video) + get_duration_ms(video), get_start_time_ms(audio) + get_duration_ms(audio));
    time_ms = std::min(time_ms, end != 0 ? end : INT64_MAX / (AV_TIME_BASE / 1000));
    int64_t target = static_cast<int64_t>(time_ms) * (AV_TIME_BASE / 1000);
    if (format->start_time != AV_NOPTS_VALUE)
        target = std::max(target, format->start_time);

    // This goes to the key frame before the time, and decode_frame() drops the frames from there to it
    int error = av_seek_frame(format, -1, target, AVSEEK_FLAG_BACKWARD);
    // A format without an index can still go back to its start
    if (error < 0 && time_ms == 0)
        error = av_seek_frame(format, -1, 0, AVSEEK_FLAG_BYTE);
    if (error < 0) {
        LOG_ERROR("Cannot seek to {} ms in '{}': {}.", time_ms, file.path, codec_error_name(error));
        return false;
    }

    flush_stream(audio, time_ms);
    flush_stream(video, time_ms);
    demuxer_ended = false;
    last_frame_time = 0;
    play_time = 0;
    play_position = time_ms;
    if (format->start_time != AV_NOPTS_VALUE)
        play_position = std::max(play_position, to_milliseconds(format->start_time, AVRational{ 1, AV_TIME_BASE }));
    return true;
}

bool PlayerState::restart() {
    // A file without a single frame would loop forever
    if (!decoded_frame || !seek(0))
        return false;
    decoded_frame = false;
    return true;
}

// The time the last frame of a stream ends, once all of the file is read. The packets tell it better than
// the headers of a damaged file.
uint64_t PlayerState::get_unread_end_ms(const Stream &stream) const {
    if (stream.packets.empty())
        return stream.next_timestamp;
    const AVPacket *last = stream.packets.back();
    return to_milliseconds(std::max(last->pts, last->dts) + last->duration, stream.context->pkt_timebase);
}

// A file is over when its last stream ends. Of a stream the app never read it isn't known whether it is
// yet to be read, like a video whose short sound ended first, or never will be, like the sound of a movie
// that is played muted. So that one counts as played along, and ends when its time is over.
bool PlayerState::is_over(uint64_t now) const {
    if (!audio.ended && !video.ended)
        return false;
    if (paused)
        now = paused_at;
    const uint64_t position = play_position + (play_time != 0 && now > play_time ? (now - play_time) / 1000 : 0);
    for (const Stream *stream : { &audio, &video }) {
        if (stream->context && !stream->ended && (stream->used || position < get_unread_end_ms(*stream)))
            return false;
    }
    return true;
}

// Plays the next file, or this one again if it loops
void PlayerState::go_on() {
    if (!files_queue.empty() ? !play_next() : !looping || !restart())
        playing = false;
}

void PlayerState::update(uint64_t now) {
    if (playing && is_over(now))
        go_on();
}

// Reads on until there is a packet of the stream, or no packet is left
void PlayerState::read_packet(Stream &stream) {
    while (stream.packets.empty() && !demuxer_ended) {
        AVPacket *packet = av_packet_alloc();
        const int error = av_read_frame(format, packet);
        if (error < 0) {
            LOG_WARN_IF(error != AVERROR_EOF, "Error reading '{}': {}.", file.path, codec_error_name(error));
            demuxer_ended = true;
            av_packet_free(&packet);
        } else if (audio.context && packet->stream_index == audio.index) {
            audio.packets.push(packet);
        } else if (video.context && packet->stream_index == video.index) {
            video.packets.push(packet);
        } else {
            // Of a stream that isn't played, like subtitles
            av_packet_free(&packet);
        }
    }
}

// Gives the next frame of the stream, with its time in milliseconds as its pts
bool PlayerState::decode_frame(Stream &stream, AVFrame *frame) {
    while (!stream.ended) {
        int error = avcodec_receive_frame(stream.context, frame);
        if (error == 0) {
            decoded_frame = true;
            const uint64_t time = frame->best_effort_timestamp == AV_NOPTS_VALUE
                ? stream.next_timestamp
                : to_milliseconds(frame->best_effort_timestamp, stream.context->pkt_timebase);
            uint64_t duration = get_framerate_microseconds() / 1000;
            if (&stream == &audio)
                duration = frame->sample_rate > 0 ? 1000ull * frame->nb_samples / frame->sample_rate : 0;
            stream.next_timestamp = time + duration;
            if (stream.skip_until != 0 && stream.next_timestamp <= stream.skip_until)
                continue;
            stream.skip_until = 0;
            frame->pts = static_cast<int64_t>(time);
            return true;
        }
        if (error == AVERROR_EOF) {
            stream.ended = true;
        } else if (error != AVERROR(EAGAIN)) {
            LOG_WARN("Error decoding '{}': {}.", file.path, codec_error_name(error));
        } else {
            read_packet(stream);
            // Without a packet this has the decoder give out the frames it held back
            AVPacket *packet = nullptr;
            if (!stream.packets.empty()) {
                packet = stream.packets.front();
                stream.packets.pop();
            }
            error = avcodec_send_packet(stream.context, packet);
            // A damaged packet costs its frame, not the rest of the video
            LOG_WARN_IF(error < 0, "Error decoding '{}': {}.", file.path, codec_error_name(error));
            av_packet_free(&packet);
        }
    }
    return false;
}

bool PlayerState::next_frame(Stream &stream, AVFrame *frame, uint64_t now) {
    while (playing && stream.context) {
        stream.used = true;
        if (play_time == 0)
            play_time = now;
        if (stream.pending) {
            av_frame_move_ref(frame, stream.pending);
            av_frame_free(&stream.pending);
        }
        if (frame->buf[0] || decode_frame(stream, frame)) {
            stream.timestamp = static_cast<uint64_t>(frame->pts);
            return true;
        }

        if (!is_over(now))
            return false;
        go_on();
    }
    return false;
}

bool PlayerState::receive_audio(PlayerAudioFrame &output, uint64_t now) {
    AVFrame *frame = av_frame_alloc();
    const bool received = next_frame(audio, frame, now);
    if (received) {
        output.samples = convert_samples_to_s16(frame);
        output.channels = frame->ch_layout.nb_channels;
        output.sample_rate = frame->sample_rate;
        output.sample_count = frame->nb_samples;
        output.timestamp = audio.timestamp;
    }
    av_frame_free(&frame);
    return received;
}

bool PlayerState::receive_video(PlayerVideoFrame &output, uint64_t now) {
    AVFrame *frame = av_frame_alloc();
    bool received = next_frame(video, frame, now);
    if (received) {
        output.data = convert_picture_to_nv12(frame);
        output.size = { { static_cast<uint32_t>(frame->width), static_cast<uint32_t>(frame->height) } };
        output.timestamp = video.timestamp;
        received = !output.data.empty();
    }
    av_frame_free(&frame);
    return received;
}

PlayerAudioFrame PlayerState::get_audio_format() {
    PlayerAudioFrame info;
    if (!audio.context)
        return info;

    // The headers of a file don't always tell what the decoder will give
    if (!audio.pending) {
        AVFrame *frame = av_frame_alloc();
        if (decode_frame(audio, frame))
            audio.pending = frame;
        else
            av_frame_free(&frame);
    }
    info.channels = audio.context->ch_layout.nb_channels;
    info.sample_rate = audio.context->sample_rate;
    info.sample_count = audio.pending ? audio.pending->nb_samples : audio.context->frame_size;
    info.timestamp = audio.timestamp;
    return info;
}

PlayerState::~PlayerState() {
    close();
    for (; !files_queue.empty(); files_queue.pop()) {
        if (files_queue.front().temporary)
            remove_file(files_queue.front().path);
    }
}
