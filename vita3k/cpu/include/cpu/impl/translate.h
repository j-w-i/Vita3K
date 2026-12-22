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

#include <mem/util.h> // Address.

#include <cstdint>

namespace Dynarmic::A32 {
class IREmitter;
}

// The parts of the instruction set that Dynarmic doesn't translate like a Vita's CPU works, which
// ArmDynarmicCallback translates before Dynarmic reads the instruction
namespace translate {

// Host code that a block calls before an exclusive access, with user, the address and the size in
// bytes. It faults if the address isn't a multiple of the size.
using CheckAlignment = void (*)(uint64_t user, uint64_t address, uint64_t size);

// Handles instruction, the one at the emitter's location. A 32-bit Thumb instruction has its first
// halfword in the high bits. Returns true if Dynarmic goes on with the instruction, after code that
// may have been emitted here, or false if this translated it and ended the block.
bool instruction(uint32_t instruction, bool thumb, Dynarmic::A32::IREmitter &ir, CheckAlignment check_alignment, uint64_t user);

} // namespace translate
