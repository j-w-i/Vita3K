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

#include <mem/util.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>

// The main memory the pages of an app's kernel objects take. Objects are kept in pages with places of
// one size, the power of two that holds them. A free place is used again, but a page never goes back.
class ObjectMemory {
public:
    // The place of the entry each UID has
    static constexpr uint32_t UID_SIZE = 32;

    // Counts a new object of size bytes, one of 0 takes nothing. Call them with one lock held.
    void take(uint32_t size) {
        if (!size)
            return;
        Places &places = of(size);
        if (++places.used <= places.made)
            return;
        places.made += PAGE_BYTES / std::bit_ceil(size);
        taken.fetch_add(PAGE_BYTES, std::memory_order_relaxed);
    }
    void give_back(uint32_t size) {
        if (size)
            --of(size).used;
    }
    void clear() {
        sizes = {};
        taken = 0;
    }
    // The bytes of all the pages, which needs no lock
    uint32_t bytes() const { return taken.load(std::memory_order_relaxed); }

private:
    static constexpr uint32_t PAGE_BYTES = KiB(4);
    struct Places {
        uint32_t used = 0;
        uint32_t made = 0;
    };
    // Sizes over a page aren't used
    Places &of(uint32_t size) { return sizes[std::bit_width(std::min(size, PAGE_BYTES) - 1)]; }

    std::array<Places, 13> sizes{};
    std::atomic<uint32_t> taken = 0;
};
