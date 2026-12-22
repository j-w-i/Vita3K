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

#include <mem/functions.h>
#include <mem/host_access.h>
#include <mem/ptr.h>
#include <mem/state.h>
#include <mem/util.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// Memory that shows at a second address, with the host mapping it twice and in page table mode
struct SharedMemoryTest : testing::TestWithParam<bool> {
    MemState mem;
    // A few host pages
    uint32_t size = 0;
    Address original = 0;
    Address alias = 0;

    void SetUp() override {
        ASSERT_TRUE(init(mem, GetParam()));
        size = 4 * mem.host_page_size;
        original = alloc(mem, size, "original", size);
        host(original)[0] = 0x11;
        host(original + size)[-1] = 0x22;
        alias = open(MemPerm::ReadWrite);
        ASSERT_NE(alias, 0u);
    }

    uint8_t *host(Address addr) {
        return Ptr<uint8_t>(addr).get(mem);
    }

    // Shows the original at another address
    Address open(MemPerm perm, uint8_t flags = 0) {
        Address address = 0;
        {
            const std::lock_guard<std::mutex> lock(mem.mutex);
            address = 0x90000000;
            while (!allocate_at_locked(mem, address, size, "alias", false))
                address += size;
        }
        if (!alias_memory(mem, original, size, address))
            return 0;
        map_to_guest(mem, address, size, perm, flags);
        return address;
    }

    // Protects size bytes at address, and counts the times it ends and notes where
    void protect(Address address, uint32_t protect_size, MemPerm perm) {
        ASSERT_TRUE(add_protect(mem, address, protect_size, perm, [this](Address at, bool) {
            ended++;
            ended_at = at;
            return true;
        }));
    }
    int ended = 0;
    Address ended_at = 0;
};

INSTANTIATE_TEST_SUITE_P(Mode, SharedMemoryTest, testing::Bool(), [](const auto &info) { return std::string(info.param ? "page_table" : "fastmem"); });

TEST_P(SharedMemoryTest, both_views_show_the_same_bytes) {
    EXPECT_EQ(host(alias)[0], 0x11);
    EXPECT_EQ(host(alias + size - 1)[0], 0x22);
    host(alias + 5)[0] = 0x33;
    EXPECT_EQ(host(original + 5)[0], 0x33);
    host(original + size / 2)[0] = 0x44;
    EXPECT_EQ(host(alias + size / 2)[0], 0x44);
    const Address third = open(MemPerm::ReadWrite);
    EXPECT_EQ(host(third + 5)[0], 0x33);
    host(third + 6)[0] = 0x55;
    EXPECT_EQ(host(original + 6)[0], 0x55);
    EXPECT_EQ(host(alias + 6)[0], 0x55);
}

TEST_P(SharedMemoryTest, the_other_views_of_an_address) {
    EXPECT_EQ(other_views(mem, original + 5), std::vector<Address>{ alias + 5 });
    EXPECT_EQ(other_views(mem, alias + size - 1), std::vector<Address>{ original + size - 1 });
    EXPECT_TRUE(other_views(mem, alias + size).empty());
    deallocate(mem, alias);
    EXPECT_TRUE(other_views(mem, original).empty());
}

TEST_P(SharedMemoryTest, permissions_are_per_view) {
    const Address read_only = open(MemPerm::ReadOnly, PAGE_STORE_FAULTS | PAGE_NO_EXECUTE);
    const uint32_t value = 0x12345678;
    EXPECT_FALSE(copy_to_guest(mem, read_only, &value, sizeof(value)));
    EXPECT_FALSE(is_writable_addr_len(mem, read_only, 4));
    EXPECT_FALSE(is_storable_addr_len(mem, read_only, 4));
    EXPECT_FALSE(is_runnable_addr_len(mem, read_only, 4));
    EXPECT_TRUE(is_storable_addr_len(mem, original, 4));
    EXPECT_TRUE(is_runnable_addr_len(mem, original, 4));
    EXPECT_TRUE(copy_to_guest(mem, original, &value, sizeof(value)));
    uint32_t read = 0;
    EXPECT_TRUE(copy_from_guest(mem, &read, read_only, sizeof(read)));
    EXPECT_EQ(read, value);
    // A host tool writes it anyway, and it is read only as before after that
    const uint32_t other = 0x9ABCDEF0;
    EXPECT_TRUE(write_guest(mem, read_only + 4, &other, sizeof(other)));
    EXPECT_EQ(std::memcmp(host(original + 4), &other, sizeof(other)), 0);
    EXPECT_FALSE(is_storable_addr_len(mem, read_only, 4));
}

TEST_P(SharedMemoryTest, the_jit_has_no_entry_for_what_faults) {
    if (!GetParam())
        GTEST_SKIP() << "Only in page table mode";
    const Address read_only = open(MemPerm::ReadOnly, PAGE_STORE_FAULTS);
    const auto entry = [&](Address addr) { return mem.jit_page_table[addr / GUEST_PAGE_SIZE]; };
    EXPECT_EQ(entry(read_only), nullptr);
    EXPECT_EQ(entry(alias) + alias, host(original));
    EXPECT_EQ(entry(original) + original, host(original));
    unmap_from_guest(mem, alias, size);
    EXPECT_EQ(entry(alias), nullptr);
    deallocate(mem, alias);
    EXPECT_EQ(entry(alias), nullptr);
    EXPECT_NE(entry(original), nullptr);
}

TEST_P(SharedMemoryTest, host_code_writes_a_read_only_page_like_before) {
    const Address read_only = open(MemPerm::ReadOnly, PAGE_STORE_FAULTS);
    // Kernel calls that don't check what they write are not the end of the emulator
    host(read_only + 8)[0] = 0x66;
    EXPECT_EQ(host(original + 8)[0], 0x66);
    EXPECT_FALSE(is_writable_addr_len(mem, read_only, 4));
}

TEST_P(SharedMemoryTest, allow_guest_makes_a_read_only_page_writable) {
    const Address read_only = open(MemPerm::ReadOnly, PAGE_STORE_FAULTS | PAGE_NO_EXECUTE);
    allow_guest(mem, read_only, GUEST_PAGE_SIZE, true, false);
    EXPECT_TRUE(is_writable_addr_len(mem, read_only, GUEST_PAGE_SIZE));
    EXPECT_FALSE(is_writable_addr_len(mem, read_only, GUEST_PAGE_SIZE + 1));
    EXPECT_FALSE(is_runnable_addr_len(mem, read_only, 4));
    allow_guest(mem, read_only, size, false, true);
    EXPECT_TRUE(is_runnable_addr_len(mem, read_only, size));
    EXPECT_FALSE(is_storable_addr_len(mem, read_only, size));
    host(read_only)[0] = 0x77;
    EXPECT_EQ(host(original)[0], 0x77);
}

TEST_P(SharedMemoryTest, a_write_through_an_alias_ends_the_protection_of_the_original) {
    protect(original + mem.host_page_size, mem.host_page_size, MemPerm::ReadOnly);
    EXPECT_EQ(host(alias + mem.host_page_size)[0], 0);
    EXPECT_EQ(ended, 0);
    host(alias)[1] = 1;
    EXPECT_EQ(ended, 0);
    host(alias + mem.host_page_size + 9)[0] = 0x88;
    EXPECT_EQ(ended, 1);
    // The callback gets the address its range has. In page table mode the host can't tell the views apart.
    EXPECT_EQ(ended_at, original + mem.host_page_size + 9);
    EXPECT_FALSE(is_protecting(mem, original + mem.host_page_size));
    EXPECT_EQ(host(original + mem.host_page_size + 9)[0], 0x88);
}

TEST_P(SharedMemoryTest, a_write_through_the_original_ends_the_protection_of_an_alias) {
    protect(alias, size, MemPerm::ReadOnly);
    host(original + size - 3)[0] = 0x99;
    EXPECT_EQ(ended, 1);
    EXPECT_EQ(ended_at, alias + size - 3);
    EXPECT_FALSE(is_protecting(mem, alias));
}

TEST_P(SharedMemoryTest, a_read_through_an_alias_ends_a_protection_with_no_access) {
    protect(original, size, MemPerm::None);
    EXPECT_EQ(host(alias)[0], 0x11);
    EXPECT_EQ(ended, 1);
    protect(alias, size, MemPerm::None);
    uint8_t value = 0;
    EXPECT_TRUE(read_guest(mem, &value, original, 1));
    EXPECT_EQ(ended, 2);
    EXPECT_EQ(value, 0x11);
}

TEST_P(SharedMemoryTest, a_write_ends_the_protections_of_every_view) {
    protect(original, size, MemPerm::ReadOnly);
    protect(alias, mem.host_page_size, MemPerm::None);
    host(original)[0] = 1;
    EXPECT_EQ(ended, 2);
    EXPECT_FALSE(is_protecting(mem, original));
    EXPECT_FALSE(is_protecting(mem, alias));
}

TEST_P(SharedMemoryTest, a_protection_of_one_view_stays_when_the_one_of_another_ends) {
    protect(original, 2 * mem.host_page_size, MemPerm::ReadOnly);
    protect(alias + mem.host_page_size, 2 * mem.host_page_size, MemPerm::ReadOnly);
    // Only in the first protection, which opens the second page too, but the other one holds that
    host(original)[0] = 1;
    EXPECT_EQ(ended, 1);
    host(original + mem.host_page_size)[0] = 1;
    EXPECT_EQ(ended, 2);
    // The same with a removed one
    protect(original, size, MemPerm::ReadOnly);
    protect(alias, size, MemPerm::ReadOnly);
    remove_protect(mem, original, size);
    host(original)[0] = 2;
    EXPECT_EQ(ended, 3);
    EXPECT_FALSE(is_protecting(mem, alias));
}

TEST_P(SharedMemoryTest, a_protection_ends_for_the_others_with_its_view) {
    protect(alias, size, MemPerm::ReadOnly);
    deallocate(mem, alias);
    host(original)[0] = 1;
    EXPECT_EQ(ended, 0);
}

TEST_P(SharedMemoryTest, end_protections_ends_those_of_every_view) {
    protect(original, mem.host_page_size, MemPerm::None);
    protect(alias + mem.host_page_size, mem.host_page_size, MemPerm::ReadOnly);
    end_protections(mem, original, size);
    EXPECT_EQ(ended, 2);
    EXPECT_FALSE(is_protecting(mem, original));
    EXPECT_FALSE(is_protecting(mem, alias + mem.host_page_size));
}

TEST_P(SharedMemoryTest, the_alias_goes_first) {
    deallocate(mem, alias);
    EXPECT_FALSE(is_valid_addr(mem, alias));
    EXPECT_EQ(host(original)[0], 0x11);
    host(original)[0] = 0x12;
    // Its range is ordinary memory for a new block, which doesn't show in the original
    ASSERT_EQ(allocate_at(mem, alias, 2 * size, "new"), alias);
    map_to_guest(mem, alias, 2 * size, MemPerm::ReadWrite);
    EXPECT_EQ(host(alias)[0], 0);
    std::memset(host(alias), 0x55, 2 * size);
    EXPECT_EQ(host(original)[0], 0x12);
    deallocate(mem, alias);
    deallocate(mem, original);
    EXPECT_TRUE(mem.shares.empty());
}

TEST_P(SharedMemoryTest, the_original_goes_first) {
    const Address other = open(MemPerm::ReadOnly, PAGE_STORE_FAULTS);
    // The app loses one of the two aliases with the original
    unmap_from_guest(mem, alias, size);
    deallocate(mem, original);
    EXPECT_FALSE(is_valid_addr(mem, original));
    EXPECT_FALSE(is_valid_addr(mem, alias));
    EXPECT_EQ(host(other)[0], 0x11);
    EXPECT_EQ(host(other + size - 1)[0], 0x22);
    // A new block takes the range of the original and has other memory
    ASSERT_EQ(allocate_at(mem, original, size, "new"), original);
    map_to_guest(mem, original, size, MemPerm::ReadWrite);
    EXPECT_EQ(host(original)[0], 0);
    std::memset(host(original), 0x55, size);
    EXPECT_EQ(host(other)[0], 0x11);
    deallocate(mem, other);
    deallocate(mem, alias);
    EXPECT_EQ(host(original)[0], 0x55);
    EXPECT_TRUE(mem.shares.empty());
}

TEST_P(SharedMemoryTest, the_original_stays_when_unmapped) {
    unmap_from_guest(mem, original, size);
    EXPECT_FALSE(is_valid_addr(mem, original));
    EXPECT_EQ(host(alias)[0], 0x11);
    host(alias)[0] = 0x13;
    map_to_guest(mem, original, size, MemPerm::ReadWrite);
    EXPECT_EQ(host(original)[0], 0x13);
}

TEST_P(SharedMemoryTest, writers_lose_nothing_while_a_view_is_made) {
    // Another thread counts in a word of a new block while it is opened again and again
    std::atomic<bool> stop = false;
    for (int round = 0; round < 20; round++) {
        const Address block = alloc(mem, size, "block", size);
        stop = false;
        uint32_t count = 0;
        std::thread writer([&] {
            auto *const word = reinterpret_cast<volatile uint32_t *>(host(block));
            while (!stop) {
                *word = *word + 1;
                count++;
            }
        });
        std::vector<Address> views;
        for (int i = 0; i < 4; i++) {
            const Address view = allocate_at(mem, 0xA0000000 + i * size, size, "view");
            deallocate(mem, view);
            {
                const std::lock_guard<std::mutex> lock(mem.mutex);
                allocate_at_locked(mem, view, size, "view", false);
            }
            ASSERT_TRUE(alias_memory(mem, block, size, view));
            map_to_guest(mem, view, size, MemPerm::ReadOnly, PAGE_STORE_FAULTS);
            views.push_back(view);
        }
        stop = true;
        writer.join();
        EXPECT_EQ(*reinterpret_cast<uint32_t *>(host(views.back())), count);
        for (const Address view : views)
            deallocate(mem, view);
        deallocate(mem, block);
    }
}

TEST_P(SharedMemoryTest, part_of_a_host_page_can_not_be_shared_by_the_host) {
    if (GetParam() || mem.host_page_size == GUEST_PAGE_SIZE)
        GTEST_SKIP() << "Every guest page is a host page, or the page table shows it";
    const Address small = alloc(mem, GUEST_PAGE_SIZE, "small");
    const Address target = allocate(mem, 0xA0000000, size, size, size, "target");
    EXPECT_FALSE(alias_memory(mem, small, GUEST_PAGE_SIZE, target));
}

// The GPU's memory takes the place of the block's in page table mode
struct SharedExternalTest : SharedMemoryTest {
    std::vector<uint8_t> storage;

    uint8_t *external_memory() {
        storage.resize(size + mem.host_page_size);
        const auto start = reinterpret_cast<uintptr_t>(storage.data());
        return storage.data() + (mem.host_page_size - start % mem.host_page_size) % mem.host_page_size;
    }
};

INSTANTIATE_TEST_SUITE_P(Mode, SharedExternalTest, testing::Values(true));

TEST_P(SharedExternalTest, a_mapping_of_one_view_holds_every_view) {
    uint8_t *const external = external_memory();
    add_external_mapping(mem, alias, size, external);
    EXPECT_EQ(external[0], 0x11);
    EXPECT_EQ(host(original), external);
    EXPECT_EQ(host(alias), external);
    EXPECT_EQ(external_memory_at(mem, original + GUEST_PAGE_SIZE, size - GUEST_PAGE_SIZE), external + GUEST_PAGE_SIZE);
    EXPECT_EQ(external_memory_at(mem, original, size + GUEST_PAGE_SIZE), nullptr);

    // A protection works on it, from both views
    protect(original, size, MemPerm::ReadOnly);
    host(alias + 4)[0] = 0x31;
    EXPECT_EQ(ended, 1);
    EXPECT_EQ(external[4], 0x31);

    remove_external_mapping(mem, external, size);
    EXPECT_NE(host(original), external);
    EXPECT_EQ(host(original), host(alias));
    EXPECT_EQ(host(original + 4)[0], 0x31);
}

TEST_P(SharedExternalTest, a_mapping_goes_on_when_its_original_is_freed) {
    uint8_t *const external = external_memory();
    add_external_mapping(mem, alias, size, external);
    unmap_from_guest(mem, alias, size);
    deallocate(mem, original);
    ASSERT_EQ(allocate_at(mem, original, size, "new"), original);
    map_to_guest(mem, original, size, MemPerm::ReadWrite);
    host(original)[0] = 0x41;
    EXPECT_EQ(external[0], 0x11);
    remove_external_mapping(mem, external, size);
    EXPECT_EQ(host(original)[0], 0x41);
    deallocate(mem, alias);
    EXPECT_EQ(host(original)[0], 0x41);
}

// The renderer moves the memory of a block that the GPU has mapped ahead of its first alias
TEST_P(SharedMemoryTest, memory_moves_once_ahead_of_its_alias) {
    const Address other = alloc(mem, size, "other", size);
    host(other)[1] = 0x77;
    protect(other, size, MemPerm::ReadOnly);
    EXPECT_EQ(alias_moves_memory(mem, other), !GetParam());
    prepare_alias(mem, other, size);
    EXPECT_FALSE(alias_moves_memory(mem, other));
    EXPECT_EQ(host(other)[1], 0x77);
    host(other)[2] = 0x78;
    EXPECT_EQ(ended, 1);

    original = other;
    const Address second = open(MemPerm::ReadWrite);
    ASSERT_NE(second, 0u);
    EXPECT_EQ(host(second)[1], 0x77);
    EXPECT_EQ(host(second)[2], 0x78);
    // Memory with only one view goes like any other
    const Address single = alloc(mem, size, "single", size);
    prepare_alias(mem, single, size);
    deallocate(mem, single);
    EXPECT_FALSE(is_valid_addr(mem, single));
}

// With a GPU driver that doesn't import shared pages, memory stays where it is
TEST_P(SharedMemoryTest, pages_the_gpu_cannot_use_are_not_shared) {
    deinit_mem(mem);
    void *piece = nullptr;
    check_shared_memory([&](void *memory, size_t) {
        piece = memory;
        static_cast<uint8_t *>(memory)[0] = 1;
        return false;
    });
    EXPECT_TRUE(piece);
    ASSERT_TRUE(init(mem, GetParam()));
    original = alloc(mem, size, "original", size);
    EXPECT_FALSE(alias_moves_memory(mem, original));
    EXPECT_EQ(open(MemPerm::ReadWrite) != 0, GetParam());
    host(original)[0] = 1;
    // The next app can have another renderer
    deinit_mem(mem);
    ASSERT_TRUE(init(mem, GetParam()));
    original = alloc(mem, size, "original", size);
    EXPECT_NE(open(MemPerm::ReadWrite), 0u);
}

// A check of a range holds as long as nothing changed what the guest may do
TEST_P(SharedMemoryTest, the_access_version_follows_the_pages) {
    const uint64_t version = guest_access_version();
    host(original)[3] = 1;
    EXPECT_EQ(guest_access_version(), version);
    unmap_from_guest(mem, original, size);
    EXPECT_NE(guest_access_version(), version);
}
