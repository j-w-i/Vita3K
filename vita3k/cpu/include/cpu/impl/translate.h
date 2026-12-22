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

#include <array>
#include <cstdint>
#include <optional>

namespace Dynarmic::A32 {
class IREmitter;
}

// The parts of the instruction set that Dynarmic doesn't translate like a Vita's CPU works, which
// ArmDynarmicCallback translates before Dynarmic reads the instruction
namespace translate {

// Host code that the blocks call, each with user first
struct Hooks {
    uint64_t user;
    // Called before an exclusive access with the address and the size in bytes. It faults if the address
    // isn't a multiple of the size.
    void (*check_alignment)(uint64_t user, uint64_t address, uint64_t size);
    // Called before each instruction that is translated here, with its address and whether it is a Thumb
    // one, or null
    void (*trace)(uint64_t user, uint64_t address, uint64_t is_thumb);
};

// Handles instruction, the one at the emitter's location. A 32-bit Thumb instruction has its first
// halfword in the high bits. Returns true if Dynarmic goes on with the instruction, after code that
// may have been emitted here, or false if this translated it and ended the block.
bool instruction(uint32_t instruction, bool thumb, Dynarmic::A32::IREmitter &ir, const Hooks &hooks);

// A base register and its value
struct BaseValue {
    uint8_t reg;
    uint32_t value;
};

// Dynarmic writes the address back to the base register of some loads and stores before the access, where
// a Vita leaves the register alone when the access faults. Gives the value from before instruction, whose
// access to fault_address faulted, or nothing when the base has it still. The registers and the carry flag
// are the ones after the fault. A Thumb instruction is like the one instruction() takes.
std::optional<BaseValue> base_before_fault(uint32_t instruction, bool thumb, const std::array<uint32_t, 16> &regs, bool carry, uint32_t fault_address);

} // namespace translate
