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

#include <cpu/impl/translate.h>

#include <cpu/arm.h>

#include <dynarmic/frontend/A32/a32_ir_emitter.h>
#include <dynarmic/frontend/A32/a32_types.h>
#include <dynarmic/ir/acc_type.h>
#include <dynarmic/ir/basic_block.h>
#include <dynarmic/ir/cond.h>
#include <dynarmic/ir/terminal.h>

#include <bit>
#include <optional>

namespace translate {
namespace {

using Dynarmic::A32::IREmitter;
using Dynarmic::A32::Reg;
using Dynarmic::IR::AccType;
using Dynarmic::IR::Cond;
namespace IR = Dynarmic::IR;

constexpr uint32_t INSTRUCTION_SIZE = 4;

constexpr uint32_t bits(uint32_t instruction, uint32_t low, uint32_t count) {
    return (instruction >> low) & ((1U << count) - 1);
}

constexpr bool bit(uint32_t instruction, uint32_t index) {
    return bits(instruction, index, 1) != 0;
}

constexpr Reg reg(uint32_t instruction, uint32_t low) {
    return static_cast<Reg>(bits(instruction, low, 4));
}

// LDREX, STREX and their byte, halfword and doubleword forms
struct Exclusive {
    bool load;
    // In bytes
    uint32_t size;
    Reg address;
    uint32_t offset;
    // The loaded or stored registers, the second only for a doubleword
    Reg value;
    Reg value_high;
    // Gets the result of a store
    Reg status;

    // Dynarmic takes a store with these for unpredictable. A Vita stores the value and to the address
    // from before the instruction, and then writes the status, like with a register of its own.
    bool status_overlaps() const {
        return !load && (status == address || status == value);
    }
};

std::optional<Exclusive> decode_arm_exclusive(uint32_t instruction) {
    // cccc 0001 1ssL nnnn dddd 1111 1001 mmmm, where L has 1111 for m and the value in d
    if ((instruction & 0x0F800FF0) != 0x01800F90)
        return std::nullopt;
    const bool load = bit(instruction, 20);
    if (load && bits(instruction, 0, 4) != 0xF)
        return std::nullopt;
    constexpr uint32_t sizes[] = { 4, 8, 1, 2 };
    const uint32_t size = sizes[bits(instruction, 21, 2)];
    Exclusive exclusive{ load, size, reg(instruction, 16), 0, reg(instruction, load ? 12 : 0) };
    if (!load)
        exclusive.status = reg(instruction, 12);
    if (size == 8) {
        // The values are an even register and the next one, but not the PC
        if (bits(instruction, load ? 12 : 0, 1) != 0 || exclusive.value == Reg::LR)
            return std::nullopt;
        exclusive.value_high = exclusive.value + 1;
        // A Vita raises an undefined instruction here
        if (!load && (exclusive.status == exclusive.value || exclusive.status == exclusive.value_high))
            return std::nullopt;
    }
    return exclusive;
}

std::optional<Exclusive> decode_thumb_exclusive(uint32_t instruction) {
    Exclusive exclusive{ bit(instruction, 20), 4, reg(instruction, 16), 0, reg(instruction, 12) };
    // 1110 1000 010L nnnn tttt dddd iiii iiii, where L has 1111 for d
    if ((instruction & 0xFFE00000) == 0xE8400000) {
        if (exclusive.load && bits(instruction, 8, 4) != 0xF)
            return std::nullopt;
        exclusive.offset = bits(instruction, 0, 8) * 4;
        exclusive.status = reg(instruction, 8);
        return exclusive;
    }
    // 1110 1000 110L nnnn tttt uuuu 01ss dddd, where L has 1111 for d, and u is 1111 but for a doubleword
    if ((instruction & 0xFFE000C0) != 0xE8C00040 || (exclusive.load && bits(instruction, 0, 4) != 0xF))
        return std::nullopt;
    constexpr uint32_t sizes[] = { 1, 2, 0, 8 };
    exclusive.size = sizes[bits(instruction, 4, 2)];
    exclusive.status = reg(instruction, 0);
    exclusive.value_high = reg(instruction, 8);
    if (exclusive.size == 8) {
        if (exclusive.value_high == Reg::PC || (exclusive.load && exclusive.value == exclusive.value_high))
            return std::nullopt;
        // A Vita raises an undefined instruction here
        if (!exclusive.load && exclusive.status == exclusive.value_high)
            return std::nullopt;
    } else if (exclusive.size == 0 || exclusive.value_high != Reg::PC) {
        return std::nullopt;
    }
    return exclusive;
}

// A load or store with an immediate offset that writes the address back to the register it loads or
// stores. Dynarmic takes most of them for unpredictable. A Vita works like with two registers: a store
// writes the value from before the instruction, and a load leaves the loaded value.
struct SameRegister {
    bool load;
    // In bytes
    uint32_t size;
    bool sign_extend;
    Reg both;
    uint32_t offset;
    // Whether the access is at the address with the offset, or at the one before
    bool pre_index;
};

std::optional<SameRegister> decode_arm_same_register(uint32_t instruction) {
    const Reg both = reg(instruction, 16);
    const bool pre_index = bit(instruction, 24);
    const bool write_back_bit = bit(instruction, 21);
    // A post-index with W is an unprivileged access or another instruction
    if (both != reg(instruction, 12) || both == Reg::PC || pre_index != write_back_bit)
        return std::nullopt;
    const bool load = bit(instruction, 20);
    uint32_t size, offset;
    bool sign_extend = false;
    if ((instruction & 0x0E000000) == 0x04000000) {
        size = bit(instruction, 22) ? 1 : 4;
        offset = bits(instruction, 0, 12);
    } else if ((instruction & 0x0E400090) == 0x00400090 && bits(instruction, 5, 2) != 0) {
        // Without L, the signed forms are the doubleword accesses
        sign_extend = bit(instruction, 6);
        if (sign_extend && !load)
            return std::nullopt;
        size = bit(instruction, 5) ? 2 : 1;
        offset = bits(instruction, 8, 4) << 4 | bits(instruction, 0, 4);
    } else {
        return std::nullopt;
    }
    return SameRegister{ load, size, sign_extend, both, bit(instruction, 23) ? offset : 0 - offset, pre_index };
}

std::optional<SameRegister> decode_thumb_same_register(uint32_t instruction) {
    // 1111 100S 0ssL nnnn tttt 1PU1 iiii iiii
    if ((instruction & 0xFE800900) != 0xF8000900)
        return std::nullopt;
    const Reg both = reg(instruction, 16);
    const uint32_t size_bits = bits(instruction, 21, 2);
    const bool load = bit(instruction, 20);
    const bool sign_extend = bit(instruction, 24);
    if (both != reg(instruction, 12) || both == Reg::PC || size_bits == 3 || (sign_extend && (!load || size_bits == 2)))
        return std::nullopt;
    const uint32_t offset = bits(instruction, 0, 8);
    return SameRegister{ load, 1U << size_bits, sign_extend, both, bit(instruction, 9) ? offset : 0 - offset, bit(instruction, 10) };
}

constexpr bool matches(uint32_t instruction, uint32_t mask, uint32_t value) {
    return (instruction & mask) == value;
}

// A preload, YIELD, WFE or SEV. They do nothing here, and Dynarmic would leave the guest code for each.
bool is_hint(uint32_t instruction, bool thumb) {
    if (thumb) {
        return instruction == 0xBF10 || instruction == 0xBF20 || instruction == 0xBF40
            || instruction == 0xF3AF8001 || instruction == 0xF3AF8002 || instruction == 0xF3AF8004
            // PLD and PLDW with an offset up, down, in a register or from the PC
            || matches(instruction, 0xFFD0F000, 0xF890F000) || matches(instruction, 0xFFD0FF00, 0xF810FC00)
            || matches(instruction, 0xFFD0FFC0, 0xF810F000) || matches(instruction, 0xFF5FF000, 0xF81FF000)
            // PLI the same way
            || matches(instruction, 0xFFF0F000, 0xF990F000) || matches(instruction, 0xFFF0FF00, 0xF910FC00)
            || matches(instruction, 0xFFF0FFC0, 0xF910F000) || matches(instruction, 0xFF7FF000, 0xF91FF000);
    }
    if (instruction >> 28 != 0xF) {
        return matches(instruction, 0x0FFFFFFF, 0x0320F001) || matches(instruction, 0x0FFFFFFF, 0x0320F002)
            || matches(instruction, 0x0FFFFFFF, 0x0320F004);
    }
    // PLD and PLDW, then PLI, with an offset in the instruction or in a register
    return matches(instruction, 0xFF30F000, 0xF510F000) || matches(instruction, 0xFF30F010, 0xF710F000)
        || matches(instruction, 0xFF70F000, 0xF450F000) || matches(instruction, 0xFF70F010, 0xF650F000);
}

void emit(const Exclusive &exclusive, const IR::U32 &address, IREmitter &ir) {
    if (exclusive.load) {
        switch (exclusive.size) {
        case 1: ir.SetRegister(exclusive.value, ir.ZeroExtendByteToWord(ir.ExclusiveReadMemory8(address, AccType::ATOMIC))); break;
        case 2: ir.SetRegister(exclusive.value, ir.ZeroExtendHalfToWord(ir.ExclusiveReadMemory16(address, AccType::ATOMIC))); break;
        case 4: ir.SetRegister(exclusive.value, ir.ExclusiveReadMemory32(address, AccType::ATOMIC)); break;
        default: {
            const auto [low, high] = ir.ExclusiveReadMemory64(address, AccType::ATOMIC);
            ir.SetRegister(exclusive.value, low);
            ir.SetRegister(exclusive.value_high, high);
        }
        }
        return;
    }
    const IR::U32 value = ir.GetRegister(exclusive.value);
    IR::U32 status;
    switch (exclusive.size) {
    case 1: status = ir.ExclusiveWriteMemory8(address, ir.LeastSignificantByte(value), AccType::ATOMIC); break;
    case 2: status = ir.ExclusiveWriteMemory16(address, ir.LeastSignificantHalf(value), AccType::ATOMIC); break;
    case 4: status = ir.ExclusiveWriteMemory32(address, value, AccType::ATOMIC); break;
    default: status = ir.ExclusiveWriteMemory64(address, value, ir.GetRegister(exclusive.value_high), AccType::ATOMIC); break;
    }
    ir.SetRegister(exclusive.status, status);
}

void emit(const SameRegister &access, IREmitter &ir) {
    const IR::U32 base = ir.GetRegister(access.both);
    const IR::U32 written_back = ir.Add(base, ir.Imm32(access.offset));
    const IR::U32 address = access.pre_index ? written_back : base;
    if (access.load) {
        IR::U32 value;
        if (access.size == 4) {
            value = ir.ReadMemory32(address, AccType::NORMAL);
        } else if (access.size == 2) {
            const IR::U16 half = ir.ReadMemory16(address, AccType::NORMAL);
            value = access.sign_extend ? ir.SignExtendHalfToWord(half) : ir.ZeroExtendHalfToWord(half);
        } else {
            const IR::U8 byte = ir.ReadMemory8(address, AccType::NORMAL);
            value = access.sign_extend ? ir.SignExtendByteToWord(byte) : ir.ZeroExtendByteToWord(byte);
        }
        ir.SetRegister(access.both, value);
        return;
    }
    if (access.size == 4)
        ir.WriteMemory32(address, base, AccType::NORMAL);
    else if (access.size == 2)
        ir.WriteMemory16(address, ir.LeastSignificantHalf(base), AccType::NORMAL);
    else
        ir.WriteMemory8(address, ir.LeastSignificantByte(base), AccType::NORMAL);
    ir.SetRegister(access.both, written_back);
}

// Goes on after an instruction in a new block
void end_block(IREmitter &ir, uint32_t instruction_size) {
    ir.current_location = ir.current_location.AdvancePC(static_cast<int>(instruction_size)).AdvanceIT();
    if (ir.current_location.SingleStepping())
        ir.SetTerm(IR::Term::LinkBlock{ ir.current_location });
    else
        ir.SetTerm(IR::Term::LinkBlockFast{ ir.current_location });
}

} // namespace

bool instruction(uint32_t instruction, bool thumb, IREmitter &ir, const Hooks &hooks) {
    const auto trace = [&] {
        if (hooks.trace)
            ir.CallHostFunction(hooks.trace, ir.Imm64(hooks.user), ir.Imm64(ir.current_location.PC()), ir.Imm64(thumb));
    };
    if (is_hint(instruction, thumb)) {
        trace();
        end_block(ir, thumb && !arm::is_thumb32(instruction) ? sizeof(uint16_t) : INSTRUCTION_SIZE);
        return false;
    }
    const Cond cond = thumb ? ir.current_location.IT().Cond() : static_cast<Cond>(bits(instruction, 28, 4));
    // In ARM code, NV marks other instructions
    if (cond == Cond::NV)
        return true;
    std::optional<Exclusive> exclusive = thumb ? decode_thumb_exclusive(instruction) : decode_arm_exclusive(instruction);
    // Dynarmic raises its exception for the PC as an operand
    if (exclusive && (exclusive->address == Reg::PC || exclusive->value == Reg::PC || (!exclusive->load && exclusive->status == Reg::PC)))
        exclusive.reset();
    std::optional<SameRegister> same_register;
    if (!exclusive)
        same_register = thumb ? decode_thumb_same_register(instruction) : decode_arm_same_register(instruction);
    if (!exclusive && !same_register)
        return true;

    if (cond != Cond::AL) {
        // A condition applies to a whole block, so the instruction gets its own
        if (!ir.block.empty()) {
            ir.SetTerm(IR::Term::LinkBlockFast{ ir.current_location });
            return false;
        }
        ir.block.SetCondition(cond);
        ir.block.SetConditionFailedLocation(ir.current_location.AdvancePC(INSTRUCTION_SIZE).AdvanceIT());
    }
    // Dynarmic translates the rest of an exclusive access without a new block, and its hook traces it
    const bool dynarmic_goes_on = exclusive && cond == Cond::AL && !exclusive->status_overlaps();
    if (!dynarmic_goes_on)
        trace();
    if (exclusive) {
        IR::U32 address = ir.GetRegister(exclusive->address);
        if (exclusive->offset != 0)
            address = ir.Add(address, ir.Imm32(exclusive->offset));
        if (exclusive->size > 1)
            ir.CallHostFunction(hooks.check_alignment, ir.Imm64(hooks.user), ir.ZeroExtendWordToLong(address), ir.Imm64(exclusive->size));
        if (dynarmic_goes_on)
            return true;
        emit(*exclusive, address, ir);
    } else {
        emit(*same_register, ir);
    }
    end_block(ir, INSTRUCTION_SIZE);
    return false;
}

std::optional<BaseValue> base_before_fault(uint32_t instruction, bool thumb, const std::array<uint32_t, 16> &regs, bool carry, uint32_t fault_address) {
    const uint32_t base = bits(instruction, 16, 4);
    const bool pre_index = bit(instruction, 24);
    const bool up = bit(instruction, 23);
    const bool write_back_bit = bit(instruction, 21);
    if (base == 15 || (!thumb && instruction >> 28 == 0xF))
        return std::nullopt;

    // VLDM, VSTM, VPUSH and VPOP, the same in Thumb code: cccc 110P UDWL nnnn dddd 101s iiii iiii
    if (matches(instruction, 0x0E000E00, 0x0C000A00) && (!thumb || instruction >> 28 == 0xE)) {
        if (!write_back_bit || pre_index == up)
            return std::nullopt;
        const uint32_t size = bits(instruction, 0, 8) * 4;
        const uint32_t before = up ? regs[base] - size : regs[base] + size;
        // Any of the words can be the one that faulted
        if (fault_address - (up ? before : regs[base]) >= size)
            return std::nullopt;
        return BaseValue{ static_cast<uint8_t>(base), before };
    }

    // The other Thumb instructions write back after the access, and so do the ones that instruction()
    // translates, which have one register for the base and the value
    if (thumb || (pre_index && !write_back_bit) || base == bits(instruction, 12, 4))
        return std::nullopt;
    const uint32_t offset_reg = bits(instruction, 0, 4);
    const uint32_t reg_value = regs[offset_reg];
    bool is_reg = false;
    uint32_t offset = 0;
    if (matches(instruction, 0x0E000000, 0x04000000)) {
        // A word or a byte with an offset in the instruction
        offset = bits(instruction, 0, 12);
    } else if (matches(instruction, 0x0E000010, 0x06000000)) {
        // The same with an offset in a register
        is_reg = true;
        const uint32_t shift = bits(instruction, 7, 5);
        switch (bits(instruction, 5, 2)) {
        case 0: offset = reg_value << shift; break;
        case 1: offset = shift ? reg_value >> shift : 0; break;
        case 2: offset = static_cast<uint32_t>(static_cast<int32_t>(reg_value) >> (shift ? shift : 31)); break;
        // A rotation by 0 is one by a bit through the carry
        default: offset = shift ? std::rotr(reg_value, static_cast<int>(shift)) : static_cast<uint32_t>(carry) << 31 | reg_value >> 1; break;
        }
    } else if (matches(instruction, 0x0E000090, 0x00000090) && bits(instruction, 5, 2) != 0) {
        // A halfword, a doubleword or a signed byte
        is_reg = !bit(instruction, 22);
        offset = is_reg ? reg_value : bits(instruction, 8, 4) << 4 | bits(instruction, 0, 4);
    } else {
        return std::nullopt;
    }
    uint32_t before = up ? regs[base] - offset : regs[base] + offset;
    if (is_reg && offset_reg == base) {
        // The offset is lost with the old base, but an access before the write back was at the base
        if (pre_index)
            return std::nullopt;
        before = fault_address;
    }
    if (fault_address != (pre_index ? regs[base] : before))
        return std::nullopt;
    return BaseValue{ static_cast<uint8_t>(base), before };
}

} // namespace translate
