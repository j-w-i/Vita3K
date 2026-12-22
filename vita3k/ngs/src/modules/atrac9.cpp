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

#include <ngs/modules/atrac9.h>
#include <util/log.h>

#include <cassert>
#include <cmath>
#include <cstring>

namespace ngs {

std::unique_ptr<ModuleLogicalState> Atrac9Module::create_logical_state() const {
    return std::make_unique<Atrac9LogicalState>();
}

std::unique_ptr<ModuleRuntimeState> Atrac9Module::create_runtime_state() const {
    return std::make_unique<Atrac9RuntimeState>();
}

void Atrac9Module::on_state_change(const MemState &mem, ModuleData &data, const VoiceState previous) {
    SceNgsAT9States *state = data.get_state<SceNgsAT9States>();
    Atrac9LogicalState *logical = data.get_logical_state<Atrac9LogicalState>();

    if (data.parent->state == VOICE_STATE_ACTIVE && previous == VOICE_STATE_AVAILABLE) {
        state->samples_generated_since_key_on = 0;
        state->bytes_consumed_since_key_on = 0;
        state->current_byte_position_in_buffer = 0;
        logical->current_loop_count = 0;
        state->current_buffer = 0;
        logical->decoded_pcm.clear();
        logical->rate_resampler.reset();
        logical->superframe_staging.clear();
        std::memset(&logical->saved_state, 0, sizeof(logical->saved_state));
    } else if (data.parent->is_keyed_off) {
        state->current_byte_position_in_buffer = 0;
        logical->current_loop_count = 0;
        state->current_buffer = 0;
        logical->rate_resampler.reset();
    }
}

void Atrac9Module::on_param_change(const MemState &mem, ModuleData &data) {
    Atrac9LogicalState *logical = data.get_logical_state<Atrac9LogicalState>();
    const SceNgsAT9Params *old_params = reinterpret_cast<SceNgsAT9Params *>(data.last_info.data());
    const SceNgsAT9Params *new_params = static_cast<SceNgsAT9Params *>(data.info.data.get(mem));

    if (old_params->playback_frequency != new_params->playback_frequency || old_params->playback_scalar != new_params->playback_scalar) {
        logical->rate_resampler.reset();
    }
}

Atrac9Module::DecodeResult Atrac9Module::decode_more_data(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, const SceNgsAT9Params *params, SceNgsAT9States *state, Atrac9LogicalState *logical, Atrac9RuntimeState *runtime, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) {
    if (!has_data(params, state->current_buffer)) {
        // An empty buffer leads to the next one, like in the player
        const bool in_range = state->current_buffer >= 0 && state->current_buffer < SCE_NGS_AT9_MAX_BUFFER_PARAMS;
        const int32_t next_index = in_range ? params->buffer_params[state->current_buffer].next_buffer_index : -1;
        if (!has_data(params, next_index))
            return DecodeResult::Finished;

        state->current_buffer = next_index;
        state->current_byte_position_in_buffer = 0;
        logical->current_loop_count = 0;
        return DecodeResult::BufferEnd;
    }
    const SceNgsAT9BufferParams &bufparam = params->buffer_params[state->current_buffer];

    const bool config_changed = (params->config_data != logical->decoder_config);

    // re-create the decoder if necessary
    if (!runtime->decoder || config_changed) {
        runtime->decoder = std::make_unique<Atrac9DecoderState>(params->config_data);
        if (config_changed) {
            logical->decoder_config = params->config_data;
            std::memset(&logical->saved_state, 0, sizeof(logical->saved_state));
            logical->superframe_staging.clear();
        }
    }

    const uint32_t superframe_size = runtime->decoder->get(DecoderQuery::AT9_SUPERFRAME_SIZE);
    const uint32_t samples_per_superframe = runtime->decoder->get(DecoderQuery::AT9_SAMPLE_PER_SUPERFRAME);
    if (superframe_size == 0 || samples_per_superframe == 0) {
        // The config data is wrong, so nothing can be decoded
        const bool still_playing = data.invoke_callback(kern, mem, thread_id, scheduler_lock, voice_lock, SCE_NGS_AT9_HEADER_ERROR, state->current_byte_position_in_buffer, bufparam.buffer.address());
        return still_playing ? DecodeResult::Finished : DecodeResult::Interrupted;
    }

    // re-apply the logical decoder state before we resume decoding
    runtime->decoder->load_state(&logical->saved_state);

    if (state->current_byte_position_in_buffer >= bufparam.bytes_count) {
        const int32_t prev_index = state->current_buffer;

        bool still_playing;

        logical->current_loop_count++;
        state->current_byte_position_in_buffer = 0;

        if ((bufparam.loop_count != -1) && (logical->current_loop_count > bufparam.loop_count)) {
            state->current_buffer = bufparam.next_buffer_index;
            logical->current_loop_count = 0;

            if (!has_data(params, state->current_buffer)) {
                // we are done
                still_playing = data.invoke_callback(kern, mem, thread_id, scheduler_lock, voice_lock, SCE_NGS_AT9_END_OF_DATA, 0, 0);
                return still_playing ? DecodeResult::Finished : DecodeResult::Interrupted;
            } else {
                still_playing = data.invoke_callback(kern, mem, thread_id, scheduler_lock, voice_lock, SCE_NGS_AT9_SWAPPED_BUFFER, prev_index,
                    params->buffer_params[state->current_buffer].buffer.address());
            }
        } else {
            still_playing = data.invoke_callback(kern, mem, thread_id, scheduler_lock, voice_lock, SCE_NGS_AT9_LOOPED_BUFFER, logical->current_loop_count,
                params->buffer_params[state->current_buffer].buffer.address());
        }

        // re-call this function
        return still_playing ? DecodeResult::BufferEnd : DecodeResult::Interrupted;
    }

    const int32_t sample_rate = data.parent->rack->system->sample_rate;
    const bool needs_resampling = params->playback_scalar != 1 || std::round(params->playback_frequency) != static_cast<float>(sample_rate);
    if (needs_resampling) {
        LOG_INFO_ONCE("The currently running game requests playback rate scaling when decoding audio. Audio might crackle.");
        // Nothing is taken from the buffer if it can't be played
        const int source_rate = get_playback_rate(params->playback_frequency, params->playback_scalar);
        if (source_rate == 0 || !ensure_stereo_rate_resampler(runtime->rate_resampler, logical->rate_resampler, source_rate, sample_rate))
            return DecodeResult::Waiting;
    }

    // now we are sure we have a buffer with some data in it
    uint8_t *input = bufparam.buffer.cast<uint8_t>().get(mem) + state->current_byte_position_in_buffer;

    uint32_t frame_bytes_gotten = bufparam.bytes_count - state->current_byte_position_in_buffer;

    // some games (like Muramasa) send the atrac9 files with the header, we need to skip it
    if (logical->superframe_staging.empty() && frame_bytes_gotten >= 3 * sizeof(uint32_t)
        && std::memcmp(input, "RIFF", 4) == 0 && std::memcmp(input + 8, "WAVE", 4) == 0) {
        const int32_t header_position = state->current_byte_position_in_buffer;
        constexpr uint64_t chunk_header_size = 2 * sizeof(uint32_t);
        // file header is 12 bytes long
        uint64_t position = 3 * sizeof(uint32_t);
        bool found_data = false;
        while (!found_data && position + chunk_header_size <= frame_bytes_gotten) {
            // each chunk has a 4-byte identifier followed by its size (minus 8) in an int32
            found_data = std::memcmp(input + position, "data", 4) == 0;
            uint32_t chunk_size;
            std::memcpy(&chunk_size, input + position + 4, sizeof(chunk_size));
            position += chunk_header_size + (found_data ? 0 : chunk_size);
        }
        if (found_data) {
            state->current_byte_position_in_buffer += static_cast<int32_t>(position);
            return DecodeResult::Skipped;
        }

        // The header takes all of the buffer, or its sizes are wrong
        state->current_byte_position_in_buffer = bufparam.bytes_count;
        return data.invoke_callback(kern, mem, thread_id, scheduler_lock, voice_lock, SCE_NGS_AT9_HEADER_ERROR, header_position, bufparam.buffer.address())
            ? DecodeResult::Skipped
            : DecodeResult::Interrupted;
    }

    if (frame_bytes_gotten < superframe_size || !logical->superframe_staging.empty()) {
        // the superframe overlaps two buffers...
        uint32_t bytes_transferred = std::min<uint32_t>(frame_bytes_gotten, superframe_size - static_cast<uint32_t>(logical->superframe_staging.size()));
        uint32_t old_size = static_cast<uint32_t>(logical->superframe_staging.size());
        logical->superframe_staging.resize(old_size + bytes_transferred);
        std::memcpy(logical->superframe_staging.data() + old_size, input, bytes_transferred);

        if (logical->superframe_staging.size() < superframe_size) {
            // continue getting data
            state->current_byte_position_in_buffer = bufparam.bytes_count;
            return DecodeResult::Decoded;
        }

        // make the byte position negative, will be positive at the end
        state->current_byte_position_in_buffer = -static_cast<int32_t>(old_size);
        input = logical->superframe_staging.data();
    }

    const uint32_t samples_per_frame = runtime->decoder->get(DecoderQuery::AT9_SAMPLE_PER_FRAME);
    // we need to account for sampled skipped at the beginning or the end of the buffer
    uint32_t decoded_size = samples_per_superframe;
    uint32_t decoded_start_offset = 0;

    // if the superframe is across two buffers, I don't know how to interpret the skipped samples (which are in the middle of the frame)...
    if (logical->superframe_staging.empty()) {
        // remove skipped samples at the beginning and the end of the buffer
        // in case you have more than a superframe of samples skipped (I don't know if this can happen)
        const uint32_t sample_index = (state->current_byte_position_in_buffer / superframe_size) * samples_per_superframe;
        if (bufparam.samples_discard_start_off > sample_index) {
            // first chunk
            const uint32_t skipped_samples = std::min(samples_per_superframe, static_cast<uint32_t>(bufparam.samples_discard_start_off - sample_index));
            decoded_start_offset += skipped_samples;
            decoded_size -= skipped_samples;
        }

        const uint32_t samples_left_after = (frame_bytes_gotten / superframe_size - 1) * samples_per_superframe;
        if (bufparam.samples_discard_end_off > samples_left_after) {
            // last chunk
            decoded_size -= std::min(decoded_size, static_cast<uint32_t>(bufparam.samples_discard_end_off - samples_left_after));
        }
    }

    runtime->decoded_superframe_samples.resize(static_cast<size_t>(samples_per_superframe) * sizeof(float) * 2);
    bool got_decode_error = false;

    // decode a whole superframe at a time
    const int32_t superframe_start_position = state->current_byte_position_in_buffer;
    const uint8_t *const superframe_end = input + superframe_size;
    uint32_t decoded_superframe_pos = 0;
    for (uint32_t frame = 0; frame < runtime->decoder->get(DecoderQuery::AT9_FRAMES_IN_SUPERFRAME); frame++) {
        // don't let frames start past their superframe's end
        if (input >= superframe_end) {
            got_decode_error = true;
            break;
        }
        if (!runtime->decoder->send(input, static_cast<uint32_t>(superframe_end - input))) {
            got_decode_error = true;
            break;
        }

        // convert from int16 to float
        const uint32_t channel_count = runtime->decoder->get(DecoderQuery::CHANNELS);
        runtime->temporary_bytes.resize(static_cast<size_t>(samples_per_frame) * sizeof(int16_t) * channel_count);
        DecoderSize decoder_size;
        runtime->decoder->receive(runtime->temporary_bytes.data(), &decoder_size);

        convert_s16_to_stereo_float(runtime->temporary_bytes.data(), channel_count, decoder_size.samples,
            runtime->decoded_superframe_samples.data() + decoded_superframe_pos);

        decoded_superframe_pos += decoder_size.samples * sizeof(float) * 2;
        input += runtime->decoder->get_es_size();
        state->current_byte_position_in_buffer += runtime->decoder->get_es_size();
    }

    // a frame with a decode error can leave its data around, so silence it by filling with zeroes instead
    if (got_decode_error && decoded_superframe_pos < runtime->decoded_superframe_samples.size()) {
        std::memset(runtime->decoded_superframe_samples.data() + decoded_superframe_pos, 0,
            runtime->decoded_superframe_samples.size() - decoded_superframe_pos);
    }

    const bool has_audio = decoded_size > 0;
    if (needs_resampling) {
        // assume skipped samples happen before playback-rate scaling
        decoded_size = process_stereo_rate_resampler(runtime->rate_resampler, logical->rate_resampler,
            runtime->decoded_superframe_samples.data() + decoded_start_offset * sizeof(float) * 2, decoded_size,
            logical->decoded_pcm);

    } else {
        logical->decoded_pcm.append_bytes(runtime->decoded_superframe_samples.data() + decoded_start_offset * sizeof(float) * 2, decoded_size);
    }

    logical->superframe_staging.clear();

    state->samples_generated_since_key_on += decoded_size * params->channels;
    state->samples_generated_total += decoded_size * params->channels;
    state->bytes_consumed_since_key_on += superframe_size;
    state->total_bytes_consumed += superframe_size;
    const int32_t error_position = state->current_byte_position_in_buffer;
    if (got_decode_error) {
        // go on with the next superframe, the same one would fail again
        state->current_byte_position_in_buffer = superframe_start_position + static_cast<int32_t>(superframe_size);
        // flush or we'll get an error next time we want to decode
        runtime->decoder->flush();
    }
    runtime->decoder->export_state(&logical->saved_state);

    // The state is complete before the callback, which may stop the voice and play it again
    if (got_decode_error
        && !data.invoke_callback(kern, mem, thread_id, scheduler_lock, voice_lock, SCE_NGS_AT9_DECODE_ERROR, error_position, bufparam.buffer.address())) {
        return DecodeResult::Interrupted;
    }

    return has_audio ? DecodeResult::Decoded : DecodeResult::Skipped;
}

bool Atrac9Module::process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) {
    SceNgsAT9States *state = data.get_state<SceNgsAT9States>();
    Atrac9LogicalState *logical = data.get_logical_state<Atrac9LogicalState>();
    Atrac9RuntimeState *runtime = data.get_runtime_state<Atrac9RuntimeState>();
    assert(state);

    logical->decoded_pcm.compact();

    bool is_finished = false;
    int silent_buffer_ends = 0;
    while (static_cast<int32_t>(logical->decoded_pcm.available_frames()) < data.parent->rack->system->granularity) {
        // A callback may have locked or unlocked the parameters, which moves them
        const SceNgsAT9Params *params = data.get_parameters<SceNgsAT9Params>(mem);
        const DecodeResult result = decode_more_data(kern, mem, thread_id, data, params, state, logical, runtime, scheduler_lock, voice_lock);
        if (result == DecodeResult::Decoded)
            silent_buffer_ends = 0;
        else if (result == DecodeResult::BufferEnd)
            silent_buffer_ends++;

        is_finished = result == DecodeResult::Finished || silent_buffer_ends > MAX_SILENT_BUFFER_ENDS;
        if (is_finished || result == DecodeResult::Waiting || result == DecodeResult::Interrupted)
            break;
    }

    data.output_grain(logical->decoded_pcm);

    return is_finished;
}

void Atrac9Module::cleanup_voice_state(ModuleData &data) {
    if (auto *runtime = static_cast<Atrac9RuntimeState *>(data.runtime_state.get())) {
        destroy_stereo_rate_resampler(runtime->rate_resampler);
    }
    data.runtime_state.reset();
}

} // namespace ngs
