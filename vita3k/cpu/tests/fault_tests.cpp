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

#include <cpu/arm.h>
#include <cpu/state.h>
#include <mem/functions.h>
#include <mem/ptr.h>
#include <mem/state.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

// Guest code on a CPU with precise faults, like a thread with THREAD_ATTR_VM has
struct PreciseFaultTest : testing::Test {
    static constexpr uint32_t ARM_BKPT = 0xE1200070;
    // Not in any allocation
    static constexpr Address UNMAPPED = 0x90000000;

    MemState mem;
    CPUStatePtr cpu;
    Address code = 0;

    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        code = alloc(mem, KiB(4), "code");
        cpu = init_cpu(true, true, 1, 0, mem);
        ASSERT_TRUE(cpu);
    }

    void TearDown() override {
        cpu.reset();
        deinit_mem(mem);
    }

    // Puts ARM code at the start of the code and a BKPT after it
    void load(const std::vector<uint32_t> &instructions) {
        uint32_t *const words = Ptr<uint32_t>(code).get(mem);
        std::ranges::copy(instructions, words);
        words[instructions.size()] = ARM_BKPT;
        cpu->invalidate_jit_cache(code, KiB(4));
        cpu->set_pc(code);
    }

    GuestExit run() {
        return cpu->run(CPUState::RunMode::run);
    }

    void map(Address address) {
        ASSERT_EQ(allocate_at(mem, address, KiB(4), "mapped"), address);
        map_to_guest(mem, address, KiB(4), MemPerm::ReadWrite);
    }
};

struct WriteBack {
    uint32_t instruction;
    // What the instruction adds to r0, with r2 = 0x21 and the carry set
    int32_t offset;
    // Where it accesses memory, from r0 on
    int32_t access;
};

static const std::vector<WriteBack> write_backs = {
    { 0xE4801004, 4, 0 }, // str r1, [r0], #4
    { 0xE5B01004, 4, 4 }, // ldr r1, [r0, #4]!
    { 0xE5601003, -3, -3 }, // strb r1, [r0, #-3]!
    { 0xE6101082, -0x42, 0 }, // ldr r1, [r0], -r2, lsl #1
    { 0xE7A010C2, 0x10, 0x10 }, // str r1, [r0, r2, asr #1]!
    { 0xE6901062, static_cast<int32_t>(0x80000010), 0 }, // ldr r1, [r0], r2, rrx
    { 0xE05010B6, -6, 0 }, // ldrh r1, [r0], #-6
    { 0xE1B010D2, 0x21, 0x21 }, // ldrsb r1, [r0, r2]!
    { 0xE0C040F8, 8, 0 }, // strd r4, r5, [r0], #8
    { 0xECB00B04, 16, 0 }, // vldmia r0!, {d0, d1}
    { 0xED200A03, -12, -12 }, // vstmdb r0!, {s0-s2}
    { 0xE9200006, -8, -8 }, // stmdb r0!, {r1, r2}
    { 0xE4900004, 4, 0 }, // ldr r0, [r0], #4, which leaves the loaded value
    { 0xE5801004, 0, 4 }, // str r1, [r0, #4]
};

TEST_F(PreciseFaultTest, a_write_back_waits_for_the_access) {
    for (const WriteBack &test : write_backs) {
        SCOPED_TRACE(testing::Message() << std::hex << test.instruction);
        const Address base = UNMAPPED + 0x100;
        load({ test.instruction });
        cpu->set_cpsr(cpu->get_cpsr() | arm::CPSR_C);
        cpu->set_reg(0, base);
        cpu->set_reg(1, 0x11);
        cpu->set_reg(2, 0x21);
        const GuestExit fault = run();
        EXPECT_EQ(fault.kind, GuestExit::Kind::fault);
        EXPECT_EQ(fault.fault, GuestFault::data_abort);
        EXPECT_EQ(fault.value, base + test.access);
        EXPECT_EQ(cpu->get_pc(), code);
        EXPECT_EQ(cpu->get_reg(0), base);
        EXPECT_EQ(cpu->get_reg(1), 0x11u);

        // With memory there, the same instruction goes through
        map(UNMAPPED);
        EXPECT_EQ(run().kind, GuestExit::Kind::breakpoint);
        EXPECT_EQ(cpu->get_pc(), code + 4);
        EXPECT_EQ(cpu->get_reg(0), test.instruction == 0xE4900004 ? 0 : base + test.offset);
        deallocate(mem, UNMAPPED);
    }
}

TEST_F(PreciseFaultTest, a_later_word_of_a_multiple_access_faults) {
    // vldmia r0!, {d0, d1}
    load({ 0xECB00B04 });
    map(UNMAPPED);
    const Address base = UNMAPPED + KiB(4) - 8;
    cpu->set_reg(0, base);
    const GuestExit fault = run();
    EXPECT_EQ(fault.kind, GuestExit::Kind::fault);
    EXPECT_EQ(fault.value, UNMAPPED + KiB(4));
    EXPECT_EQ(cpu->get_reg(0), base);
}

TEST_F(PreciseFaultTest, an_offset_that_is_the_base_itself) {
    // str r1, [r0], r0
    load({ 0xE6801000 });
    cpu->set_reg(0, UNMAPPED);
    EXPECT_EQ(run().kind, GuestExit::Kind::fault);
    EXPECT_EQ(cpu->get_reg(0), UNMAPPED);
}

TEST_F(PreciseFaultTest, thumb_code_keeps_the_base) {
    // str r1, [r0], #4; ldrd r4, r5, [r0, #8]!; vldmia r0!, {d0, d1}
    for (const std::pair<uint16_t, uint16_t> instruction : { std::pair{ 0xF840, 0x1B04 }, std::pair{ 0xE9F0, 0x4502 }, std::pair{ 0xECB0, 0x0B04 } }) {
        SCOPED_TRACE(testing::Message() << std::hex << instruction.first);
        load({ static_cast<uint32_t>(instruction.second) << 16 | instruction.first });
        cpu->set_pc(code | arm::THUMB_BIT);
        cpu->set_reg(0, UNMAPPED);
        EXPECT_EQ(run().kind, GuestExit::Kind::fault);
        EXPECT_EQ(cpu->get_pc(), code);
        EXPECT_EQ(cpu->get_reg(0), UNMAPPED);
    }
}

TEST_F(PreciseFaultTest, registers_written_before_the_access_show) {
    // add r3, r3, #4; ldr r3, [r3]
    load({ 0xE2833004, 0xE5933000 });
    cpu->set_reg(3, UNMAPPED);
    const GuestExit fault = run();
    EXPECT_EQ(fault.kind, GuestExit::Kind::fault);
    EXPECT_EQ(fault.value, UNMAPPED + 4);
    EXPECT_EQ(cpu->get_pc(), code + 4);
    EXPECT_EQ(cpu->get_reg(3), UNMAPPED + 4);
}

// A trace of the code changes nothing about what it does
TEST_F(PreciseFaultTest, traced_code_with_conditions_goes_on) {
    // cmp r1, #0; movne r1, #7; moveq r1, #8; yield; strexne r2, r1, [r0]; streq r1, [r0], #4
    load({ 0xE3510000, 0x13A01007, 0x03A01008, 0xE320F001, 0x11802F91, 0x04801004 });
    cpu->set_log_code(true);
    cpu->set_pc(code);
    map(UNMAPPED);
    cpu->set_reg(0, UNMAPPED);
    cpu->set_reg(1, 0);
    EXPECT_EQ(run().kind, GuestExit::Kind::breakpoint);
    EXPECT_EQ(cpu->get_reg(1), 8u);
    EXPECT_EQ(cpu->get_reg(0), UNMAPPED + 4);
    EXPECT_EQ(*Ptr<uint32_t>(UNMAPPED).get(mem), 8u);
}
