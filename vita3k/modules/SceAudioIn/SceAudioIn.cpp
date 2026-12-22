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

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_timer.h>
#include <audio/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <util/tracy.h>

// A process has one port at most, and the port IDs start at 0x80
#define PORT_ID 0x80
// The mic gain a port opens with
#define DEFAULT_MIC_GAIN 0x1060

TRACY_MODULE_NAME(SceAudioIn);

enum SceAudioInPortType {
    SCE_AUDIO_IN_PORT_TYPE_VOICE = 0,
    SCE_AUDIO_IN_PORT_TYPE_RAW = 2
};

// The types that sceAudioInOpenPort takes and that have no name in the SDK
constexpr int PORT_TYPE_VOICE_ALT = 0x10;
constexpr int PORT_TYPE_RAW_ALT = 0x12;
constexpr int PORT_TYPE_RAW_48K = 0x1F;
// A flag of the type that changes nothing for the checks
constexpr int PORT_TYPE_FLAG = 0x400;

enum SceAudioInParam {
    SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO = 0,
    SCE_AUDIO_IN_GETSTATUS_MUTE = 1
};

template <>
std::string to_debug_str<SceAudioInPortType>(const MemState &mem, SceAudioInPortType type) {
    switch (type) {
    case SceAudioInPortType::SCE_AUDIO_IN_PORT_TYPE_VOICE: return "SCE_AUDIO_IN_PORT_TYPE_VOICE"; break;
    case SceAudioInPortType::SCE_AUDIO_IN_PORT_TYPE_RAW: return "SCE_AUDIO_IN_PORT_TYPE_RAW"; break;
    default: return to_debug_str(mem, static_cast<std::underlying_type_t<SceAudioInPortType>>(type));
    }
}

template <>
std::string to_debug_str<SceAudioInParam>(const MemState &mem, SceAudioInParam type) {
    switch (type) {
    case SceAudioInParam::SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO: return "SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO"; break;
    case SceAudioInParam::SCE_AUDIO_IN_GETSTATUS_MUTE: return "SCE_AUDIO_IN_GETSTATUS_MUTE"; break;
    default: return to_debug_str(mem, static_cast<std::underlying_type_t<SceAudioInParam>>(type));
    }
}

enum SceAudioInErrorCode : uint32_t {
    //! Undefined error
    SCE_AUDIO_IN_ERROR_FATAL = 0x80260100,
    //! Bad value of port number
    SCE_AUDIO_IN_ERROR_INVALID_PORT = 0x80260101,
    //! Invalid sample length
    SCE_AUDIO_IN_ERROR_INVALID_SIZE = 0x80260102,
    //! Invalid sample frequency
    SCE_AUDIO_IN_ERROR_INVALID_SAMPLE_FREQ = 0x80260103,
    //! Invalid port type
    SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE = 0x80260104,
    //! Invalid pointer value
    SCE_AUDIO_IN_ERROR_INVALID_POINTER = 0x80260105,
    //! Invalid port param
    SCE_AUDIO_IN_ERROR_INVALID_PORT_PARAM = 0x80260106,
    //! Cannot open no ports
    SCE_AUDIO_IN_ERROR_PORT_FULL = 0x80260107,
    //! Not enough memory
    SCE_AUDIO_IN_ERROR_OUT_OF_MEMORY = 0x80260108,
    //! Port is not opened
    SCE_AUDIO_IN_ERROR_NOT_OPENED = 0x80260109,
    //! Tried to input while busy
    SCE_AUDIO_IN_ERROR_BUSY = 0x8026010A,
    //! Invalid parameter
    SCE_AUDIO_IN_ERROR_INVALID_PARAMETER = 0x8026010B
};

EXPORT(int, sceAudioInGetAdopt, SceAudioInPortType portType) {
    TRACY_FUNC(sceAudioInGetAdopt, portType);
    if (portType != SCE_AUDIO_IN_PORT_TYPE_VOICE && portType != SCE_AUDIO_IN_PORT_TYPE_RAW) {
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE);
    }
    // The app in the foreground gets the input, once it has a port
    return emuenv.audio.in_port.running ? 1 : 0;
}

EXPORT(int, sceAudioInGetInput) {
    TRACY_FUNC(sceAudioInGetInput);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioInGetMicGain, int port) {
    TRACY_FUNC(sceAudioInGetMicGain, port);
    if (port != PORT_ID || !emuenv.audio.in_port.running)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE);

    // Bit 30 of a negative gain is cleared, which tells it from an error
    return static_cast<int>(static_cast<uint32_t>(static_cast<int32_t>(emuenv.audio.in_port.mic_gain)) & ~0x40000000U);
}

EXPORT(int, sceAudioInGetStatus, int select) {
    TRACY_FUNC(sceAudioInGetStatus, select);
    if (select != SCE_AUDIO_IN_GETSTATUS_MUTE) {
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PARAMETER);
    }
    return emuenv.audio.in_port.running ? 0 : 1;
}

EXPORT(int, sceAudioInInput, int port, Ptr<void> destPtr) {
    TRACY_FUNC(sceAudioInInput, port, destPtr);
    AudioInPort &in_port = emuenv.audio.in_port;
    if (port != PORT_ID || !in_port.running) {
        return RET_ERROR(SCE_AUDIO_IN_ERROR_NOT_OPENED);
    }
    if (!destPtr || !is_writable_addr_len(emuenv.mem, destPtr.address(), in_port.len_bytes)) {
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_POINTER);
    }

    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_FATAL);
    const ThreadState::HostWait waiting(*thread);

    auto *dest = destPtr.cast<uint8_t>().get(emuenv.mem);
    int to_read = in_port.len_bytes;
    while (true) {
        {
            const std::lock_guard<std::mutex> lock(emuenv.audio.mutex);
            // The port may be released or the app may end while this waits
            if (!in_port.running)
                return RET_ERROR(SCE_AUDIO_IN_ERROR_NOT_OPENED);
            const int bytes_read = SDL_GetAudioStreamData(static_cast<SDL_AudioStream *>(in_port.id), dest, to_read);
            if (bytes_read < 0) {
                LOG_ERROR("AudioIn: Error while reading audio stream: {}", SDL_GetError());
                return RET_ERROR(SCE_AUDIO_IN_ERROR_FATAL);
            }
            to_read -= bytes_read;
            dest += bytes_read;
        }
        if (to_read <= 0)
            return 0;
        // The microphone gives its samples in real time
        SDL_Delay(1);
    }
}

EXPORT(int, sceAudioInInputWithInputDeviceState) {
    TRACY_FUNC(sceAudioInInputWithInputDeviceState);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioInOpenPort, SceAudioInPortType portType, int grain, int freq, SceAudioInParam param) {
    TRACY_FUNC(sceAudioInOpenPort, portType, grain, freq, param);
    bool valid_freq = false;
    bool valid_grain = false;
    switch (static_cast<int>(portType) & ~PORT_TYPE_FLAG) {
    case SCE_AUDIO_IN_PORT_TYPE_VOICE:
    case PORT_TYPE_VOICE_ALT:
        valid_freq = freq == 16000;
        valid_grain = grain == 256 || grain == 512;
        break;
    case SCE_AUDIO_IN_PORT_TYPE_RAW:
    case PORT_TYPE_RAW_ALT:
        valid_freq = freq == 16000 || freq == 48000;
        valid_grain = grain == (freq == 16000 ? 256 : 768);
        break;
    case PORT_TYPE_RAW_48K:
        valid_freq = freq == 48000;
        valid_grain = grain == 768;
        break;
    default:
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE);
    }
    if (!valid_freq)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_SAMPLE_FREQ);
    if (!valid_grain)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_SIZE);
    if (param != SCE_AUDIO_IN_PARAM_FORMAT_S16_MONO)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_PARAM);

    AudioInPort &in_port = emuenv.audio.in_port;
    const std::lock_guard<std::mutex> lock(emuenv.audio.mutex);
    if (in_port.running)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_PORT_FULL);

    SDL_AudioSpec desired = {
        .format = SDL_AUDIO_S16LE,
        .channels = 1,
        .freq = freq
    };
    in_port.id = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &desired, nullptr, nullptr);
    if (!in_port.id) {
        LOG_ERROR("AudioIn: Error while opening the recording device: {}", SDL_GetError());
        return RET_ERROR(SCE_AUDIO_IN_ERROR_FATAL);
    }

    SDL_ResumeAudioStreamDevice(static_cast<SDL_AudioStream *>(in_port.id));

    in_port.len_bytes = grain * 2;
    in_port.mic_gain = DEFAULT_MIC_GAIN;
    in_port.running = true;
    return PORT_ID;
}

EXPORT(int, sceAudioInOpenPortForDiag) {
    TRACY_FUNC(sceAudioInOpenPortForDiag);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioInReleasePort, int port) {
    TRACY_FUNC(sceAudioInReleasePort, port);
    AudioInPort &in_port = emuenv.audio.in_port;
    const std::lock_guard<std::mutex> lock(emuenv.audio.mutex);
    if (port != PORT_ID || !in_port.running) {
        return RET_ERROR(SCE_AUDIO_IN_ERROR_NOT_OPENED);
    }
    in_port.running = false;
    SDL_DestroyAudioStream(static_cast<SDL_AudioStream *>(in_port.id));
    in_port.id = nullptr;
    return 0;
}

EXPORT(int, sceAudioInSelectInput) {
    TRACY_FUNC(sceAudioInSelectInput);
    return UNIMPLEMENTED();
}

EXPORT(int, sceAudioInSetMicGain, int port, int gain) {
    TRACY_FUNC(sceAudioInSetMicGain, port, gain);
    if (port != PORT_ID || !emuenv.audio.in_port.running)
        return RET_ERROR(SCE_AUDIO_IN_ERROR_INVALID_PORT_TYPE);

    // The low 16 bits are kept. The host sets the level of its own microphone.
    emuenv.audio.in_port.mic_gain = static_cast<int16_t>(gain);
    return 0;
}

EXPORT(int, sceAudioInSetMute) {
    TRACY_FUNC(sceAudioInSetMute);
    return UNIMPLEMENTED();
}
