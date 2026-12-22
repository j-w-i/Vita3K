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

#include <glutil/object_array.h>
#include <renderer/gl/fence.h>

#include <array>
#include <cstdint>
#include <utility>

namespace renderer::gl {

struct RingBuffer {
private:
    static constexpr std::size_t segment_count = 4;
    static constexpr std::size_t no_segment = segment_count;

    GLObjectArray<1> buffer_;
    // One fence per segment, a segment is only written again once the draws that read it are done
    std::array<Fence, segment_count> segment_fences_;
    // Segments that were written since their last fence
    std::array<bool, segment_count> segment_unfenced_{};
    // Segment being filled
    std::size_t current_segment_ = no_segment;

    std::uint8_t *base_;
    std::size_t cursor_;
    std::size_t capacity_;

    GLenum purpose_;

    void create_and_map();
    void enter_segment(const std::size_t segment);

public:
    explicit RingBuffer(GLenum purpose, const std::size_t capacity);
    ~RingBuffer();

    // Allocate new data from ring buffer, return offset of the data resided in the buffer
    // When the data goes into another segment, it will wait for the fence telling that the previous draw commands have finished
    // using this segment
    std::pair<std::uint8_t *, std::size_t> allocate(const std::size_t data_size);

    // Notify the buffer that a draw call is done. This inserts a fence for the segments that have been filled
    void draw_call_done();

    GLint handle() const {
        return buffer_[0];
    }
};

} // namespace renderer::gl
