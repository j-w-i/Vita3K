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

// NOTE: I revised algorithm from RPCS3's GLHelpers.h. Please look at the class fence. Asked kd for advice.
// I (pent0) mostly rewritten to understand it, other contributors in future can see the rpcs3 code.

#include <renderer/gl/fence.h>
#include <util/log.h>

namespace renderer::gl {

Fence::Fence()
    : sync_(nullptr) {
}

Fence::~Fence() {
    if (sync_) {
        glDeleteSync(sync_);
    }
}

void Fence::insert() {
    // a newer fence is only signaled after an older one
    if (sync_) {
        glDeleteSync(sync_);
    }

    sync_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!sync_) {
        LOG_ERROR("Unable to create fence sync object!");
    }
}

bool Fence::wait_for_signal() {
    if (!sync_) {
        return true;
    }

    constexpr GLuint64 timeout_ns = 1'000'000'000;
    GLenum result;
    do {
        result = glClientWaitSync(sync_, GL_SYNC_FLUSH_COMMANDS_BIT, timeout_ns);
    } while (result == GL_TIMEOUT_EXPIRED);

    glDeleteSync(sync_);
    sync_ = nullptr;

    return (result == GL_ALREADY_SIGNALED) || (result == GL_CONDITION_SATISFIED);
}

} // namespace renderer::gl
