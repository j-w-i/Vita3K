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

#include <util/guest_mspace.h>

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <random>
#include <vector>

namespace {

constexpr uint32_t MIB = 0x100000;
constexpr uint32_t ADDRESS = 0x81230000;

struct Buffer {
    explicit Buffer(uint32_t size)
        : storage(size + 4096)
        , base(storage.data() + (4096 - reinterpret_cast<uintptr_t>(storage.data()) % 4096)) {
    }
    std::vector<uint8_t> storage;
    uint8_t *base;
};

} // namespace

TEST(guest_mspace, sizes_of_the_vita) {
    Buffer buffer(MIB);
    ASSERT_TRUE(GuestMspace::create(buffer.base, MIB));
    GuestMspace space(buffer.base, ADDRESS);
    EXPECT_EQ(space.stats().in_use, 0x280u);
    EXPECT_TRUE(space.empty());
    const std::pair<uint32_t, uint32_t> sizes[] = { { 0, 0xC }, { 1, 0xC }, { 9, 0xC }, { 24, 0x1C }, { 25, 0x1C }, { 100, 0x6C }, { 4096, 0x100C }, { 65536, 0x1000C } };
    for (const auto &[size, usable] : sizes) {
        const uint32_t data = space.malloc(size);
        ASSERT_NE(data, 0u);
        EXPECT_EQ((ADDRESS + data) % 16, 0u);
        EXPECT_EQ(GuestMspace::usable_size(buffer.base + data), usable);
        EXPECT_TRUE(space.free(data));
        EXPECT_FALSE(space.free(data));
    }
    EXPECT_TRUE(space.empty());
    EXPECT_FALSE(GuestMspace::create(buffer.base, 64));
}

TEST(guest_mspace, whole_space_is_usable) {
    Buffer buffer(MIB);
    ASSERT_TRUE(GuestMspace::create(buffer.base, MIB));
    GuestMspace space(buffer.base, ADDRESS);
    const uint32_t all = space.malloc(MIB - GuestMspace::OVERHEAD - 4);
    ASSERT_NE(all, 0u);
    EXPECT_EQ(space.malloc(0), 0u);
    EXPECT_EQ(space.stats().in_use, MIB);
    EXPECT_TRUE(space.free(all));
    EXPECT_EQ(space.malloc(UINT32_MAX), 0u);
    EXPECT_EQ(space.memalign(0x80000000, 16), 0u);
    EXPECT_FALSE(space.corrupted());
}

TEST(guest_mspace, random_calls_keep_the_data) {
    Buffer buffer(MIB);
    ASSERT_TRUE(GuestMspace::create(buffer.base, MIB));
    std::mt19937 random(1);
    struct Allocation {
        uint32_t size;
        uint8_t fill;
    };
    std::map<uint32_t, Allocation> allocations;
    const auto check = [&](uint32_t data, uint32_t size, uint8_t fill) {
        for (uint32_t i = 0; i < size; i++)
            ASSERT_EQ(buffer.base[data + i], fill);
    };
    for (int step = 0; step < 100000; step++) {
        GuestMspace space(buffer.base, ADDRESS);
        const uint32_t size = random() % (random() % 8 == 0 ? 60000 : 600);
        const uint8_t fill = static_cast<uint8_t>(random());
        const uint32_t call = random() % 8;
        // The plain calls align to 16 bytes
        const uint32_t alignment = call == 0 || call == 4 ? 1u << (random() % 13) : 16;
        uint32_t data = 0;
        if (call >= 4 && !allocations.empty()) {
            auto it = allocations.lower_bound(random() % MIB);
            if (it == allocations.end())
                it = allocations.begin();
            const auto [old_data, old] = *it;
            check(old_data, old.size, old.fill);
            if (call == 4) {
                data = space.realloc(old_data, size, alignment);
                if (data) {
                    check(data, std::min(size, old.size), old.fill);
                    allocations.erase(it);
                }
            } else {
                ASSERT_TRUE(space.free(old_data));
                allocations.erase(it);
            }
        } else {
            data = alignment == 16 ? space.malloc(size) : space.memalign(alignment, size);
        }
        if (data) {
            ASSERT_EQ((ADDRESS + data) % alignment, 0u);
            ASSERT_GE(GuestMspace::usable_size(buffer.base + data), size);
            std::memset(buffer.base + data, fill, size);
            allocations[data] = { size, fill };
        }
        ASSERT_FALSE(space.corrupted());
    }
    GuestMspace space(buffer.base, ADDRESS);
    uint32_t in_use = GuestMspace::OVERHEAD;
    for (const auto &[data, allocation] : allocations)
        in_use += GuestMspace::usable_size(buffer.base + data) + 4;
    EXPECT_EQ(space.stats().in_use, in_use);
    for (const auto &[data, allocation] : allocations) {
        check(data, allocation.size, allocation.fill);
        ASSERT_TRUE(space.free(data));
    }
    EXPECT_TRUE(space.empty());
    // All the free chunks merged back into one
    EXPECT_NE(space.malloc(MIB - GuestMspace::OVERHEAD - 4), 0u);
}

// The guest can write anything over the bookkeeping, no call may leave the space for it
TEST(guest_mspace, overwritten_chunks) {
    constexpr uint32_t size = 0x4000;
    std::mt19937 random(2);
    for (int round = 0; round < 3000; round++) {
        const auto storage = std::make_unique<uint8_t[]>(size + 16);
        uint8_t *base = storage.get() + (16 - reinterpret_cast<uintptr_t>(storage.get()) % 16) % 16;
        ASSERT_TRUE(GuestMspace::create(base, size));
        std::vector<uint32_t> data;
        for (int step = 0; step < 200; step++) {
            GuestMspace space(base, ADDRESS);
            if (step % 20 == 19) {
                // Past the size, which the caller checks against the memory
                const uint32_t position = 8 + (random() % (size - 12)) / 4 * 4;
                const uint32_t value = random() % 2 ? random() : random() % (2 * size);
                std::memcpy(base + position, &value, sizeof(value));
            }
            if (random() % 2 || data.empty()) {
                const uint32_t allocation = random() % 4 ? space.malloc(random() % 500) : space.memalign(64, random() % 500);
                if (allocation)
                    data.push_back(allocation);
            } else if (random() % 4) {
                space.free(data[random() % data.size()]);
            } else {
                space.realloc(data[random() % data.size()], random() % 900);
            }
        }
    }
}
