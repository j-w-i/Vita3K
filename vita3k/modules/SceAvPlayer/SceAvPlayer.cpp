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

#include <module/module.h>

#include <codec/state.h>
#include <io/filesystem.h>
#include <io/functions.h>
#include <kernel/state.h>
#include <renderer/functions.h>

#include <util/lock_and_find.h>
#include <util/log.h>

#include <algorithm>
#include <chrono>

/*
typedef Ptr<void> (*SceAvPlayerAllocator)(uint32_t arguments, uint32_t alignment, uint32_t size);
typedef void (*SceAvPlayerDeallocator)(uint32_t arguments, Ptr<void> memory);

typedef int32_t (*SceAvPlayerOpenFile)(uint32_t arguments, Ptr<const char> filename);
typedef int32_t (*SceAvPlayerCloseFile)(uint32_t arguments);
typedef int32_t (*SceAvPlayerReadFile)(uint32_t arguments, Ptr<uint8_t> buffer, uint64_t offset, uint32_t size);
typedef uint64_t (*SceAvPlayerGetFileSize)(uint32_t arguments);

typedef void (*SceAvPlayerEventCallback)(uint32_t arguments, int32_t event_id, int32_t source_id, Ptr<void> event_data);
*/

struct PlayerInfoState;
typedef std::shared_ptr<PlayerInfoState> PlayerPtr;
typedef std::map<SceUID, PlayerPtr> PlayerStates;

// Guest memory of a closed player
struct RetiredBuffers {
    uint64_t closed_at;
    std::vector<Ptr<uint8_t>> buffers;
};

struct AvPlayerState {
    // Never locked together with the mutex of a player
    std::mutex mutex;
    PlayerStates players;
    std::vector<RetiredBuffers> retired;
};

struct SceAvPlayerMemoryAllocator {
    uint32_t user_data = 0;

    // All of these should be cast to SceAvPlayerAllocator or SceAvPlayerDeallocator types.
    Ptr<void> general_allocator;
    Ptr<void> general_deallocator;
    Ptr<void> texture_allocator;
    Ptr<void> texture_deallocator;
};

struct SceAvPlayerFileManager {
    uint32_t user_data = 0;

    // Cast to SceAvPlayerOpenFile, SceAvPlayerCloseFile, SceAvPlayerReadFile and SceAvPlayerGetFileSize.
    Ptr<void> open_file;
    Ptr<void> close_file;
    Ptr<void> read_file;
    Ptr<void> file_size;
};

struct SceAvPlayerEventManager {
    uint32_t user_data = 0;

    // Cast to SceAvPlayerEventCallback.
    Ptr<void> event_callback;
};

// A guest buffer for each of the last frames of a stream
struct FrameRing {
    // Framebuffer count is defined in info. I'm being safe now and forcing it to 4 (even though its usually 2).
    constexpr static uint32_t BUFFER_COUNT = 4;

    uint32_t index = 0;
    uint32_t buffer_size = 0;
    std::array<Ptr<uint8_t>, BUFFER_COUNT> buffers;
};

struct PlayerInfoState {
    // Apps read the audio on one thread and the video on another, and close a player that is in use.
    // This guards all but the callbacks below, which don't change after the player is made. It must not
    // be held while guest code runs.
    std::mutex mutex;
    // Closed by a thread while another had just looked the player up
    bool closed = false;

    PlayerState player;

    FrameRing video_ring;
    FrameRing audio_ring;
    // Outgrown buffers, which the app may still show or play
    std::vector<Ptr<uint8_t>> old_buffers;

    SceAvPlayerMemoryAllocator memory_allocator;
    SceAvPlayerFileManager file_manager;
    SceAvPlayerEventManager event_manager;
};

enum class DebugLevel {
    NONE,
    INFO,
    WARNINGS,
    ALL,
};

struct SceAvPlayerInfo {
    SceAvPlayerMemoryAllocator memory_allocator;
    SceAvPlayerFileManager file_manager;
    SceAvPlayerEventManager event_manager;
    DebugLevel debug_level;
    uint32_t base_priority;
    int32_t frame_buffer_count;
    int32_t auto_start;
    uint32_t unknown0;
};

struct SceAvPlayerAudio {
    uint16_t channels;
    uint16_t unknown;
    uint32_t sample_rate;
    uint32_t size;
    char language[4];
};

struct SceAvPlayerVideo {
    uint32_t width;
    uint32_t height;
    float aspect_ratio;
    char language[4];
};

struct SceAvPlayerTextPosition {
    uint16_t top;
    uint16_t left;
    uint16_t bottom;
    uint16_t right;
};

struct SceAvPlayerTimedText {
    char language[4];
    uint16_t text_size;
    uint16_t font_size;
    SceAvPlayerTextPosition position;
};

union SceAvPlayerStreamDetails {
    SceAvPlayerAudio audio;
    SceAvPlayerVideo video;
    SceAvPlayerTimedText text;
};

struct SceAvPlayerFrameInfo {
    Ptr<uint8_t> data;
    uint32_t unknown;
    uint64_t timestamp;
    SceAvPlayerStreamDetails stream_details;
};

enum class MediaType {
    VIDEO,
    AUDIO,
};

struct SceAvPlayerStreamInfo {
    MediaType stream_type;
    uint32_t unknown;
    SceAvPlayerStreamDetails stream_details;
    uint64_t duration;
    uint64_t start_time;
};
static_assert(sizeof(SceAvPlayerStreamInfo) == 0x28);

enum SceAvPlayerErrorCode : uint32_t {
    SCE_AVPLAYER_ERROR_ILLEGAL_ADDR = 0x806a0001,
    SCE_AVPLAYER_ERROR_INVALID_ARGUMENT = 0x806a0002,
    SCE_AVPLAYER_ERROR_NOT_ENOUGH_MEMORY = 0x806a0003,
    SCE_AVPLAYER_ERROR_INVALID_EVENT = 0x806a0004,
    SCE_AVPLAYER_WAR_FILE_NONINTERLEAVED = 0x806a00a0,
    SCE_AVPLAYER_WAR_LOOPING_BACK = 0x806a00a1,
    SCE_AVPLAYER_WAR_JUMP_COMPLETE = 0x806a00a3
};

enum SceAvPlayerState {
    SCE_AVPLAYER_STATE_UNKNOWN = 0,
    SCE_AVPLAYER_STATE_STOP = 1,
    SCE_AVPLAYER_STATE_READY = 2,
    SCE_AVPLAYER_STATE_PLAY = 3,
    SCE_AVPLAYER_STATE_PAUSE = 4,
    SCE_AVPLAYER_STATE_BUFFERING = 5,
    SCE_AVPLAYER_TIMED_TEXT_DELIVERY = 16,
    SCE_AVPLAYER_WARNING_ID = 32,
    SCE_AVPLAYER_ENCRYPTION = 48
};

static inline uint64_t current_time() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// The movies copied to the cache folder. A copy is as large as the movie, so the ones a killed Vita3K left
// are deleted at the start of the next.
static TemporaryFiles &movie_copies(const EmuEnvState &emuenv) {
    static TemporaryFiles files(emuenv.cache_path, "temp_vita_media");
    return files;
}

LIBRARY_INIT(SceAvPlayer) {
    emuenv.kernel.obj_store.create<AvPlayerState>();
    movie_copies(emuenv);
    // The one name older versions used for every copy
    std::error_code error;
    fs::remove(emuenv.cache_path / "temp_vita_media.mp4", error);
}

static PlayerPtr find_player(EmuEnvState &emuenv, SceUID player_handle) {
    const auto state = emuenv.kernel.obj_store.get<AvPlayerState>();
    return lock_and_find(player_handle, state->players, state->mutex);
}

// Copies a frame to the next buffer of the ring. Gives null if there is no memory for it.
static Ptr<uint8_t> store_frame(PlayerInfoState &player_info, FrameRing &ring, MemState &mem, const void *data, uint32_t size, const char *name) {
    if (ring.buffer_size < size) {
        std::array<Ptr<uint8_t>, FrameRing::BUFFER_COUNT> buffers;
        for (uint32_t a = 0; a < FrameRing::BUFFER_COUNT; a++) {
            buffers[a] = Ptr<uint8_t>(alloc(mem, size, fmt::format("AvPlayer {} Media Ring {}", name, a)));
            if (!buffers[a]) {
                LOG_ERROR("No memory for {} frames of {} bytes", name, size);
                for (uint32_t b = 0; b < a; b++)
                    deallocate(mem, buffers[b].address());
                return {};
            }
        }
        for (const auto &buffer : ring.buffers) {
            if (buffer)
                player_info.old_buffers.push_back(buffer);
        }
        ring.buffers = buffers;
        ring.buffer_size = size;
    }

    ring.index = (ring.index + 1) % FrameRing::BUFFER_COUNT;
    const Ptr<uint8_t> buffer = ring.buffers[ring.index];
    std::memcpy(buffer.get(mem), data, size);
    return buffer;
}

// Frees the buffers of the players closed a while ago. The app may still play the last sound or draw the
// last frame of a player it just closed: it would then read memory that is gone, where a console has
// the app's own memory. So the buffers stay for some time, and until the renderer did all it was sent.
static void free_retired_buffers(EmuEnvState &emuenv, SceUID thread_id) {
    constexpr uint64_t GRACE_PERIOD = 2'000'000;

    const auto state = emuenv.kernel.obj_store.get<AvPlayerState>();
    std::vector<Ptr<uint8_t>> unused;
    {
        const std::lock_guard<std::mutex> lock(state->mutex);
        const uint64_t now = current_time();
        std::erase_if(state->retired, [&](const RetiredBuffers &retired) {
            if (now < retired.closed_at + GRACE_PERIOD)
                return false;
            unused.insert(unused.end(), retired.buffers.begin(), retired.buffers.end());
            return true;
        });
    }
    if (unused.empty())
        return;

    {
        const ThreadState::HostWait waiting(*emuenv.kernel.get_thread(thread_id));
        renderer::finish(*emuenv.renderer, nullptr);
    }
    for (const auto &buffer : unused)
        deallocate(emuenv.mem, buffer.address());
}

static void run_event_callback(EmuEnvState &emuenv, ThreadState &thread, const PlayerPtr &player_info, uint32_t event_id, uint32_t source_id, Ptr<void> event_data) {
    if (player_info->event_manager.event_callback) {
        thread.call_guest(player_info->event_manager.event_callback.address(), { player_info->event_manager.user_data, event_id, source_id, event_data.address() });
    }
}

// Copies a file only the app's callbacks can read to the host. Gives an empty path if that fails.
static fs::path copy_source_to_cache(EmuEnvState &emuenv, ThreadState &thread, const SceAvPlayerFileManager &file_manager, Ptr<const char> path) {
    // Every source has its own file, as a player may still read the one before, or another Vita3K may
    // use the same folder
    std::error_code error;
    fs::create_directories(emuenv.cache_path, error);
    const fs::path temp_file_path = movie_copies(emuenv).make_path(".mp4");
    std::ofstream temp_file(temp_file_path, std::ios::out | std::ios::binary);
    if (!temp_file) {
        LOG_ERROR("Cannot create {}", temp_file_path);
        return {};
    }

    constexpr uint32_t BUFFER_SIZE = KiB(512);
    const Address buf = alloc(emuenv.mem, BUFFER_SIZE, "AvPlayer buffer");
    bool complete = false;
    if (buf) {
        const auto buf_ptr = Ptr<char>(buf).get(emuenv.mem);
        thread.call_guest(file_manager.open_file.address(), { file_manager.user_data, path.address() });
        // TODO: support file_size > 4GB (callback function returns uint64_t, but I dont know how to get high dword of uint64_t)
        const std::optional<uint32_t> file_size = thread.call_guest(file_manager.file_size.address(), { file_manager.user_data });
        // A call the thread's or the app's end cut short reads nothing
        if (file_size) {
            complete = true;
            auto remaining = *file_size;
            uint32_t offset = 0;
            while (remaining && complete) {
                const auto buf_size = std::min(BUFFER_SIZE, remaining);
                // zero in 5 parameter means high dword of uint64_t parameter. see previous todo
                complete = thread.call_guest(file_manager.read_file.address(), { file_manager.user_data, buf, offset, 0, buf_size }).has_value();
                temp_file.write(buf_ptr, buf_size);
                offset += buf_size;
                remaining -= buf_size;
            }
            thread.call_guest(file_manager.close_file.address(), { file_manager.user_data });
        }
        deallocate(emuenv.mem, buf);
        temp_file.close();
        complete = complete && !temp_file.fail();
        LOG_ERROR_IF(!complete, "File is corrupted or incomplete: {}", temp_file_path);
    }
    if (!complete) {
        temp_file.close();
        fs::remove(temp_file_path, error);
        return {};
    }
    return temp_file_path;
}

EXPORT(int32_t, sceAvPlayerAddSource, SceUID player_handle, Ptr<const char> path) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info || !path) {
        return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);
    }

    const auto thread = emuenv.kernel.get_thread(thread_id);

    const std::string source = resolve_overlays(emuenv.io, path.get(emuenv.mem), false, thread_id, emuenv.vita_fs_path);
    auto file_path = expand_path(emuenv.io, source.c_str(), emuenv.vita_fs_path);
    const auto &file_manager = player_info->file_manager;
    bool temporary = false;
    std::error_code error;
    if (!fs::exists(file_path, error) && file_manager.open_file && file_manager.close_file && file_manager.read_file && file_manager.file_size) {
        file_path = copy_source_to_cache(emuenv, *thread, file_manager, path);
        if (file_path.empty())
            return -1;
        temporary = true;
    }

    {
        const std::lock_guard<std::mutex> lock(player_info->mutex);
        if (player_info->closed) {
            if (temporary)
                fs::remove(file_path, error);
            return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);
        }
        // Which error a console gives for a file it can't play is not known
        if (!player_info->player.queue(fs_utils::path_to_utf8(file_path), temporary))
            return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);
    }
    run_event_callback(emuenv, *thread, player_info, SCE_AVPLAYER_STATE_BUFFERING, 0, Ptr<void>(0)); // may be important for sound
    run_event_callback(emuenv, *thread, player_info, SCE_AVPLAYER_STATE_READY, 0, Ptr<void>(0));
    return 0;
}

EXPORT(int, sceAvPlayerClose, SceUID player_handle) {
    const auto state = emuenv.kernel.obj_store.get<AvPlayerState>();
    PlayerPtr player_info;
    {
        const std::lock_guard<std::mutex> lock(state->mutex);
        const auto player = state->players.find(player_handle);
        if (player == state->players.end())
            return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);
        player_info = std::move(player->second);
        state->players.erase(player);
    }

    RetiredBuffers retired;
    {
        const std::lock_guard<std::mutex> lock(player_info->mutex);
        player_info->closed = true;
        player_info->player.stop();
        retired.buffers = std::move(player_info->old_buffers);
        for (auto *ring : { &player_info->video_ring, &player_info->audio_ring }) {
            for (const auto &buffer : ring->buffers) {
                if (buffer)
                    retired.buffers.push_back(buffer);
            }
            *ring = {};
        }
    }

    const auto thread = emuenv.kernel.get_thread(thread_id);
    run_event_callback(emuenv, *thread, player_info, SCE_AVPLAYER_STATE_STOP, 0, Ptr<void>(0));

    if (!retired.buffers.empty()) {
        const std::lock_guard<std::mutex> lock(state->mutex);
        retired.closed_at = current_time();
        state->retired.push_back(std::move(retired));
    }
    free_retired_buffers(emuenv, thread_id);
    return 0;
}

EXPORT(uint64_t, sceAvPlayerCurrentTime, SceUID player_handle) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info)
        return 0;

    const std::lock_guard<std::mutex> lock(player_info->mutex);
    return player_info->player.get_time_ms();
}

EXPORT(int, sceAvPlayerDisableStream) {
    return UNIMPLEMENTED();
}

EXPORT(int32_t, sceAvPlayerStreamCount, SceUID player_handle) {
    STUBBED("ALWAYS RETURN 2 (VIDEO AND AUDIO)");
    return 2;
}

EXPORT(int32_t, sceAvPlayerEnableStream, SceUID player_handle, uint32_t stream_no) {
    if (player_handle == 0) {
        return SCE_AVPLAYER_ERROR_ILLEGAL_ADDR;
    }
    if (stream_no > (uint32_t)(CALL_EXPORT(sceAvPlayerStreamCount, player_handle))) {
        return SCE_AVPLAYER_ERROR_INVALID_ARGUMENT;
    }
    return UNIMPLEMENTED();
}

static float aspect_ratio(const DecoderSize &size) {
    return size.height ? static_cast<float>(size.width) / static_cast<float>(size.height) : 0.f;
}

EXPORT(bool, sceAvPlayerGetAudioData, SceUID player_handle, SceAvPlayerFrameInfo *frame_info) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info || !frame_info) {
        return false;
    }

    const std::lock_guard<std::mutex> lock(player_info->mutex);
    PlayerAudioFrame frame;
    if (player_info->closed || player_info->player.is_paused() || !player_info->player.receive_audio(frame, current_time()) || frame.samples.empty())
        return false;

    const auto size = static_cast<uint32_t>(frame.samples.size() * sizeof(int16_t));
    const Ptr<uint8_t> buffer = store_frame(*player_info, player_info->audio_ring, emuenv.mem, frame.samples.data(), size, "Audio");
    if (!buffer)
        return false;

    frame_info->timestamp = frame.timestamp;
    frame_info->stream_details.audio.channels = frame.channels;
    frame_info->stream_details.audio.sample_rate = frame.sample_rate;
    frame_info->stream_details.audio.size = size;
    frame_info->data = buffer;

    strcpy(frame_info->stream_details.audio.language, "ENG");
    return true;
}

EXPORT(uint32_t, sceAvPlayerGetStreamInfo, SceUID player_handle, SceUInt32 stream_no, SceAvPlayerStreamInfo *stream_info) {
    if (!stream_info) {
        return SCE_AVPLAYER_ERROR_ILLEGAL_ADDR;
    }
    if (player_handle == 0) {
        return SCE_AVPLAYER_ERROR_ILLEGAL_ADDR;
    }
    STUBBED("ALWAYS SUSPECTS 2 STREAMS: VIDEO AND AUDIO");
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info) {
        return SCE_AVPLAYER_ERROR_INVALID_ARGUMENT;
    }
    const std::lock_guard<std::mutex> lock(player_info->mutex);
    PlayerState &player = player_info->player;
    if (stream_no == 0) { // suspect always two streams: audio and video //first is video
        const DecoderSize size = player.get_size();
        stream_info->stream_type = MediaType::VIDEO;
        stream_info->stream_details.video.width = size.width;
        stream_info->stream_details.video.height = size.height;
        stream_info->stream_details.video.aspect_ratio = aspect_ratio(size);
        strcpy(stream_info->stream_details.video.language, "ENG");
        stream_info->duration = player.get_video_duration_ms();
        stream_info->start_time = player.get_video_start_time_ms();
    } else if (stream_no == 1) { // audio
        const PlayerAudioFrame format = player.get_audio_format();
        stream_info->stream_type = MediaType::AUDIO;
        stream_info->stream_details.audio.channels = format.channels;
        stream_info->stream_details.audio.sample_rate = format.sample_rate;
        stream_info->stream_details.audio.size = format.channels * format.sample_count * sizeof(int16_t);
        strcpy(stream_info->stream_details.audio.language, "ENG");
        stream_info->duration = player.get_audio_duration_ms();
        stream_info->start_time = player.get_audio_start_time_ms();
    } else {
        return SCE_AVPLAYER_ERROR_INVALID_ARGUMENT;
    }
    return 0;
}

EXPORT(bool, sceAvPlayerGetVideoData, SceUID player_handle, SceAvPlayerFrameInfo *frame_info) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info || !frame_info) {
        return false;
    }

    const std::lock_guard<std::mutex> lock(player_info->mutex);
    // Only a new frame counts as data, so the app keeps the last one until the next is due
    PlayerVideoFrame frame;
    const uint64_t now = current_time();
    if (player_info->closed || !player_info->player.video_frame_due(now) || !player_info->player.receive_video(frame, now))
        return false;

    const Ptr<uint8_t> buffer = store_frame(*player_info, player_info->video_ring, emuenv.mem, frame.data.data(), static_cast<uint32_t>(frame.data.size()), "Video");
    if (!buffer)
        return false;
    // TODO: catch eof error and call
    // uint32_t buf = SCE_AVPLAYER_ERROR_MAYBE_EOF;
    // run_event_callback(emuenv, thread_id, player_info, SCE_AVPLAYER_STATE_ERROR, 0, &buf);

    frame_info->timestamp = frame.timestamp;
    frame_info->stream_details.video.width = frame.size.width;
    frame_info->stream_details.video.height = frame.size.height;
    frame_info->stream_details.video.aspect_ratio = aspect_ratio(frame.size);
    strcpy(frame_info->stream_details.video.language, "ENG");
    frame_info->data = buffer;
    return true;
}

EXPORT(bool, sceAvPlayerGetVideoDataEx, SceUID player_handle, SceAvPlayerFrameInfo *frame_info) {
    STUBBED("Use GetVideoData");
    return CALL_EXPORT(sceAvPlayerGetVideoData, player_handle, frame_info);
}

EXPORT(SceUID, sceAvPlayerInit, SceAvPlayerInfo *info) {
    free_retired_buffers(emuenv, thread_id);

    const auto state = emuenv.kernel.obj_store.get<AvPlayerState>();
    SceUID player_handle = emuenv.kernel.get_next_uid();
    PlayerPtr player = std::make_shared<PlayerInfoState>();
    player->memory_allocator = info->memory_allocator;
    player->file_manager = info->file_manager;
    player->event_manager = info->event_manager;

    const std::lock_guard<std::mutex> lock(state->mutex);
    state->players[player_handle] = std::move(player);

    // Result is defined as a void *, but I just call it SceUID because it is easier to deal with. Same size.
    return player_handle;
}

EXPORT(bool, sceAvPlayerIsActive, SceUID player_handle) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info)
        return false;

    const std::lock_guard<std::mutex> lock(player_info->mutex);
    if (player_info->closed)
        return false;
    player_info->player.update(current_time());
    return player_info->player.is_playing();
}

EXPORT(int, sceAvPlayerJumpToTime, SceUID player_handle, uint64_t offset) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info)
        return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);

    const std::lock_guard<std::mutex> lock(player_info->mutex);
    if (!player_info->player.seek(offset))
        return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);
    return 0;
}

EXPORT(int, sceAvPlayerPause, SceUID player_handle) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info)
        return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);

    {
        const std::lock_guard<std::mutex> lock(player_info->mutex);
        player_info->player.pause(current_time());
    }
    const auto thread = emuenv.kernel.get_thread(thread_id);
    run_event_callback(emuenv, *thread, player_info, SCE_AVPLAYER_STATE_PAUSE, 0, Ptr<void>(0));
    return 0;
}

EXPORT(int, sceAvPlayerPostInit) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceAvPlayerResume, SceUID player_handle) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info)
        return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);

    bool was_paused;
    {
        const std::lock_guard<std::mutex> lock(player_info->mutex);
        was_paused = player_info->player.is_paused();
        player_info->player.resume(current_time());
    }
    if (was_paused) {
        const auto thread = emuenv.kernel.get_thread(thread_id);
        run_event_callback(emuenv, *thread, player_info, SCE_AVPLAYER_STATE_PLAY, 0, Ptr<void>(0));
    }
    return 0;
}

EXPORT(int, sceAvPlayerSetLooping, SceUID player_handle, bool do_loop) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info)
        return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);

    const std::lock_guard<std::mutex> lock(player_info->mutex);
    player_info->player.looping = do_loop;
    return 0;
}

EXPORT(int, sceAvPlayerSetTrickSpeed) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceAvPlayerStart, SceUID player_handle) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info)
        return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);

    {
        const std::lock_guard<std::mutex> lock(player_info->mutex);
        player_info->player.start();
    }
    const auto thread = emuenv.kernel.get_thread(thread_id);
    run_event_callback(emuenv, *thread, player_info, SCE_AVPLAYER_STATE_PLAY, 0, Ptr<void>(0));
    return 0;
}

EXPORT(int, sceAvPlayerStop, SceUID player_handle) {
    const PlayerPtr player_info = find_player(emuenv, player_handle);
    if (!player_info)
        return RET_ERROR(SCE_AVPLAYER_ERROR_INVALID_ARGUMENT);

    {
        const std::lock_guard<std::mutex> lock(player_info->mutex);
        player_info->player.stop();
    }
    const auto thread = emuenv.kernel.get_thread(thread_id);
    run_event_callback(emuenv, *thread, player_info, SCE_AVPLAYER_STATE_STOP, 0, Ptr<void>(0));
    return 0;
}
