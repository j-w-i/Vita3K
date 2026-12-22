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

#include <audio/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <util/lock_and_find.h>
#include <util/tracy.h>

#include <algorithm>
#include <array>
#include <optional>

TRACY_MODULE_NAME(SceAudio);

enum SceAudioOutMode {
    SCE_AUDIO_OUT_MODE_MONO = 0,
    SCE_AUDIO_OUT_MODE_STEREO = 1
};

enum SceAudioOutAlcMode {
    SCE_AUDIO_ALC_OFF,
    SCE_AUDIO_ALC_MODE1,
    SCE_AUDIO_ALC_MODE_MAX
};

enum SceAudioOutPortType {
    //! Used for main audio output, freq must be set to 48000 Hz
    SCE_AUDIO_OUT_PORT_TYPE_MAIN = 0,
    //! Used for Background Music port
    SCE_AUDIO_OUT_PORT_TYPE_BGM = 1,
    //! Used for voice chat port
    SCE_AUDIO_OUT_PORT_TYPE_VOICE = 2
};

enum SceAudioOutErrorCode : uint32_t {
    SCE_AUDIO_OUT_ERROR_NOT_OPENED = 0x80260001,
    SCE_AUDIO_OUT_ERROR_BUSY = 0x80260002,
    SCE_AUDIO_OUT_ERROR_INVALID_PORT = 0x80260003,
    SCE_AUDIO_OUT_ERROR_INVALID_POINTER = 0x80260004,
    SCE_AUDIO_OUT_ERROR_PORT_FULL = 0x80260005,
    SCE_AUDIO_OUT_ERROR_INVALID_SIZE = 0x80260006,
    SCE_AUDIO_OUT_ERROR_INVALID_FORMAT = 0x80260007,
    SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ = 0x80260008,
    SCE_AUDIO_OUT_ERROR_INVALID_VOLUME = 0x80260009,
    SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE = 0x8026000A,
    SCE_AUDIO_OUT_ERROR_INVALID_FX_TYPE = 0x8026000B,
    SCE_AUDIO_OUT_ERROR_INVALID_CONF_TYPE = 0x8026000C,
    SCE_AUDIO_OUT_ERROR_OUT_OF_MEMORY = 0x8026000D
};

enum SceAudioOutChannelFlag {
    SCE_AUDIO_VOLUME_FLAG_L_CH = 1, //!< Left Channel
    SCE_AUDIO_VOLUME_FLAG_R_CH = 2 //!< Right Channel
};

enum SceAudioOutConfigType {
    SCE_AUDIO_OUT_CONFIG_TYPE_LEN,
    SCE_AUDIO_OUT_CONFIG_TYPE_FREQ,
    SCE_AUDIO_OUT_CONFIG_TYPE_MODE
};

template <>
std::string to_debug_str<SceAudioOutPortType>(const MemState &mem, SceAudioOutPortType type) {
    switch (type) {
    case SCE_AUDIO_OUT_PORT_TYPE_MAIN:
        return "SCE_AUDIO_OUT_PORT_TYPE_MAIN";
    case SCE_AUDIO_OUT_PORT_TYPE_BGM:
        return "SCE_AUDIO_OUT_PORT_TYPE_BGM";
    case SCE_AUDIO_OUT_PORT_TYPE_VOICE:
        return "SCE_AUDIO_OUT_PORT_TYPE_VOICE";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceAudioOutConfigType>(const MemState &mem, SceAudioOutConfigType type) {
    switch (type) {
    case SCE_AUDIO_OUT_CONFIG_TYPE_LEN:
        return "SCE_AUDIO_OUT_CONFIG_TYPE_LEN";
    case SCE_AUDIO_OUT_CONFIG_TYPE_FREQ:
        return "SCE_AUDIO_OUT_CONFIG_TYPE_FREQ";
    case SCE_AUDIO_OUT_CONFIG_TYPE_MODE:
        return "SCE_AUDIO_OUT_CONFIG_TYPE_MODE";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceAudioOutMode>(const MemState &mem, SceAudioOutMode type) {
    switch (type) {
    case SCE_AUDIO_OUT_MODE_MONO:
        return "SCE_AUDIO_OUT_MODE_MONO";
    case SCE_AUDIO_OUT_MODE_STEREO:
        return "SCE_AUDIO_OUT_MODE_STEREO";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceAudioOutAlcMode>(const MemState &mem, SceAudioOutAlcMode type) {
    switch (type) {
    case SCE_AUDIO_ALC_OFF:
        return "SCE_AUDIO_ALC_OFF";
    case SCE_AUDIO_ALC_MODE1:
        return "SCE_AUDIO_ALC_MODE1";
    case SCE_AUDIO_ALC_MODE_MAX:
        return "SCE_AUDIO_ALC_MODE_MAX";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceAudioOutChannelFlag>(const MemState &mem, SceAudioOutChannelFlag type) {
    switch (static_cast<uint32_t>(type)) {
    case SCE_AUDIO_VOLUME_FLAG_L_CH:
        return "SCE_AUDIO_VOLUME_FLAG_L_CH";
    case SCE_AUDIO_VOLUME_FLAG_R_CH:
        return "SCE_AUDIO_VOLUME_FLAG_R_CH";
        // Third case for special flag SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH
        // passed by games to set the volume of both channels at the same time
    case (SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH):
        return "SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH";
    }
    return std::to_string(type);
}

EXPORT(int, sceAudioOutGetAdopt, SceAudioOutPortType type) {
    TRACY_FUNC(sceAudioOutGetAdopt, type);
    // this is used in case the vita is using voice chat, not useful for us
    // all types of audio ports are always enabled
    return 1;
}

// A port ID holds the port's type in its second byte and its index in the type's ports in the first
static constexpr int port_id_type(const int port) {
    return port >> 8;
}

static constexpr int port_id_index(const int port) {
    return port & 0xFF;
}

// How many ports of a type a process can have open at once
static constexpr int max_ports(const int type) {
    return type == SCE_AUDIO_OUT_PORT_TYPE_MAIN ? 8 : 1;
}

// Gives the open port of the ID, or null and the error of an ID that isn't open
static AudioOutPortPtr find_port(AudioState &audio, const int port, SceAudioOutErrorCode &error) {
    AudioOutPortPtr prt = lock_and_find(port, audio.out_ports, audio.mutex);
    if (!prt) {
        const int type = port_id_type(port);
        if (type < SCE_AUDIO_OUT_PORT_TYPE_MAIN || type > SCE_AUDIO_OUT_PORT_TYPE_VOICE)
            error = SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE;
        else if (port_id_index(port) >= max_ports(type))
            error = SCE_AUDIO_OUT_ERROR_INVALID_PORT;
        else
            error = SCE_AUDIO_OUT_ERROR_NOT_OPENED;
    }
    return prt;
}

static bool is_valid_len(const int len) {
    return len >= 64 && len <= 65472 && len % 64 == 0;
}

static bool is_valid_freq(const int type, const int freq) {
    if (type == SCE_AUDIO_OUT_PORT_TYPE_MAIN)
        return freq == 48000;

    constexpr std::array valid_freqs = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };
    return std::ranges::find(valid_freqs, freq) != valid_freqs.end();
}

static bool is_valid_mode(const int mode) {
    return mode == SCE_AUDIO_OUT_MODE_MONO || mode == SCE_AUDIO_OUT_MODE_STEREO;
}

EXPORT(int, sceAudioOutGetConfig, int port, SceAudioOutConfigType type) {
    TRACY_FUNC(sceAudioOutGetConfig, port, type);
    SceAudioOutErrorCode error;
    const AudioOutPortPtr prt = find_port(emuenv.audio, port, error);
    if (!prt)
        return RET_ERROR(error);

    switch (type) {
    case SCE_AUDIO_OUT_CONFIG_TYPE_LEN:
        return prt->len;
    case SCE_AUDIO_OUT_CONFIG_TYPE_FREQ:
        return prt->freq;
    case SCE_AUDIO_OUT_CONFIG_TYPE_MODE:
        return prt->mode;
    default:
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_CONF_TYPE);
    }
}

EXPORT(int, sceAudioOutGetPortVolume_forUser) {
    TRACY_FUNC(sceAudioOutGetPortVolume_forUser);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutOpenPort, SceAudioOutPortType type, int len, int freq, SceAudioOutMode mode) {
    TRACY_FUNC(sceAudioOutOpenPort, type, len, freq, mode);
    if (type < SCE_AUDIO_OUT_PORT_TYPE_MAIN || type > SCE_AUDIO_OUT_PORT_TYPE_VOICE) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE);
    }
    if (!is_valid_freq(type, freq)) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ);
    }
    if (!is_valid_mode(mode)) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_FORMAT);
    }
    if (!is_valid_len(len)) {
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_SIZE);
    }

    // The first ID of the type with no open port, with the state's mutex held
    const auto find_free_id = [&]() -> std::optional<int> {
        for (int index = 0; index < max_ports(type); index++) {
            const int id = (type << 8) | index;
            if (!emuenv.audio.out_ports.contains(id))
                return id;
        }
        return std::nullopt;
    };
    {
        const std::lock_guard<std::mutex> lock(emuenv.audio.mutex);
        if (!find_free_id())
            return RET_ERROR(SCE_AUDIO_OUT_ERROR_PORT_FULL);
    }

    const int channels = (mode == SCE_AUDIO_OUT_MODE_MONO) ? 1 : 2;

    // The host stream is opened without the mutex, which the outputs of the other ports take
    AudioOutPortPtr port = emuenv.audio.open_port(channels, freq, len);
    if (!port)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_NOT_OPENED);

    // Save the port configuration
    port->type = type;
    port->len = len;
    port->freq = freq;
    port->mode = mode;

    const std::lock_guard<std::mutex> lock(emuenv.audio.mutex);
    const std::optional<int> port_id = find_free_id();
    if (!port_id)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_PORT_FULL);
    emuenv.audio.out_ports.emplace(*port_id, port);

    return *port_id;
}

EXPORT(int, sceAudioOutOutput, int port, Ptr<const void> buf) {
    TRACY_FUNC(sceAudioOutOutput, port, buf);
    SceAudioOutErrorCode error;
    const AudioOutPortPtr prt = find_port(emuenv.audio, port, error);
    if (!prt)
        return RET_ERROR(error);

    // Empty "buf" variable is valid. It mean wait until sound output is completed.
    // Because this function always returns when all sound is out, then on empty buf it returns immediately.
    // Return value is the number of samples (value of 0 or greater) registered to the audio driver for normal termination.
    if (!buf)
        return 0;
    if (!is_valid_addr_len(emuenv.mem, buf.address(), prt->len_bytes))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_POINTER);

    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_PORT);
    const ThreadState::HostWait waiting(*thread);
    emuenv.audio.audio_output(*prt, buf.get(emuenv.mem));
    return prt->len;
}

EXPORT(int, sceAudioOutGetRestSample, int port) {
    TRACY_FUNC(sceAudioOutGetRestSample, port);
    SceAudioOutErrorCode error;
    const AudioOutPortPtr prt = find_port(emuenv.audio, port, error);
    if (!prt)
        return RET_ERROR(error);
    int samples_available = emuenv.audio.get_rest_sample(*prt);
    if (prt->type == SCE_AUDIO_OUT_PORT_TYPE_MAIN) {
        samples_available = std::clamp(samples_available, 0, prt->len);
    } else {
        // for other port types only the granularity value set for the len argument or 0 can be returned.
        if (samples_available < prt->len / 2)
            samples_available = 0;
        else
            samples_available = prt->len;
    }
    return samples_available;
}

EXPORT(int, sceAudioOutOpenExtPort) {
    TRACY_FUNC(sceAudioOutOpenExtPort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutReleasePort, int port) {
    TRACY_FUNC(sceAudioOutReleasePort, port);
    SceAudioOutErrorCode error;
    const AudioOutPortPtr prt = find_port(emuenv.audio, port, error);
    if (!prt)
        return RET_ERROR(error);

    // Another thread may have released it since. The host stream ends after the mutex.
    const std::lock_guard<std::mutex> guard(emuenv.audio.mutex);
    if (!emuenv.audio.out_ports.erase(port))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_NOT_OPENED);

    return 0;
}

EXPORT(int, sceAudioOutSetAdoptMode) {
    TRACY_FUNC(sceAudioOutSetAdoptMode);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetAdopt_forUser) {
    TRACY_FUNC(sceAudioOutSetAdopt_forUser);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetAlcMode, SceAudioOutAlcMode mode) {
    TRACY_FUNC(sceAudioOutSetAlcMode, mode);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetCompress) {
    TRACY_FUNC(sceAudioOutSetCompress);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetConfig, int port, int len, int freq, int mode) {
    TRACY_FUNC(sceAudioOutSetConfig, port, len, freq, mode);
    SceAudioOutErrorCode error;
    const AudioOutPortPtr prt = find_port(emuenv.audio, port, error);
    if (!prt)
        return RET_ERROR(error);

    // A negative value keeps the port's
    if (len >= 0 && !is_valid_len(len))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_SIZE);
    if (freq >= 0 && !is_valid_freq(prt->type, freq))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ);
    if (mode >= 0 && !is_valid_mode(mode))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_FORMAT);

    const auto set_len = len >= 0 ? len : prt->len;
    const auto set_freq = freq >= 0 ? freq : prt->freq;
    const auto set_mode = mode >= 0 ? mode : prt->mode;

    if ((set_len == prt->len) && (set_freq == prt->freq) && (set_mode == prt->mode))
        return 0;

    const auto channels = (set_mode == SCE_AUDIO_OUT_MODE_MONO) ? 1 : 2;

    const AudioOutPortPtr new_port = emuenv.audio.open_port(channels, set_freq, set_len);
    if (!new_port)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_NOT_OPENED);

    // Save the port configuration, the type and the volumes stay
    new_port->type = prt->type;
    new_port->freq = set_freq;
    new_port->len = set_len;
    new_port->mode = set_mode;
    new_port->left_channel_volume = prt->left_channel_volume;
    new_port->right_channel_volume = prt->right_channel_volume;
    emuenv.audio.set_volume(*new_port, prt->volume);

    // The port is replaced in one step, so the other threads that use it always find one
    const std::lock_guard<std::mutex> lock(emuenv.audio.mutex);
    const auto it = emuenv.audio.out_ports.find(port);
    if (it == emuenv.audio.out_ports.end())
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_NOT_OPENED);
    it->second = new_port;

    return 0;
}

EXPORT(int, sceAudioOutSetEffectType) {
    TRACY_FUNC(sceAudioOutSetEffectType);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetPortVolume_forUser) {
    TRACY_FUNC(sceAudioOutSetPortVolume_forUser);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioOutSetVolume, int port, SceAudioOutChannelFlag ch, Ptr<const int> vol) {
    TRACY_FUNC(sceAudioOutSetVolume, port, ch, vol);
    if (ch == 0) // no channel selected, no changes
        return 0;

    SceAudioOutErrorCode error;
    const AudioOutPortPtr prt = find_port(emuenv.audio, port, error);
    if (!prt)
        return RET_ERROR(error);

    std::array<int, 2> volumes;
    if (!vol || !copy_from_guest(emuenv.mem, volumes.data(), vol.address(), sizeof(volumes)))
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_POINTER);

    const int left = (ch & SCE_AUDIO_VOLUME_FLAG_L_CH) ? volumes[0] : prt->left_channel_volume;
    const int right = (ch & SCE_AUDIO_VOLUME_FLAG_R_CH) ? volumes[1] : prt->right_channel_volume;
    if (left < 0 || left > SCE_AUDIO_OUT_MAX_VOL || right < 0 || right > SCE_AUDIO_OUT_MAX_VOL)
        return RET_ERROR(SCE_AUDIO_OUT_ERROR_INVALID_VOLUME);
    const float volume_level = (static_cast<float>(left + right) / static_cast<float>(SCE_AUDIO_VOLUME_0DB * 2));

    // then update channel volumes in case there was a change
    prt->left_channel_volume = left;
    prt->right_channel_volume = right;
    emuenv.audio.set_volume(*prt, volume_level);

    return 0;
}
