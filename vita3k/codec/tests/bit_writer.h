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

#include <bit>
#include <cstdint>
#include <vector>

// Writes the fields of a hand-made stream, the highest bit first
class BitWriter {
public:
    std::vector<uint8_t> data;

    void put(uint32_t value, int count) {
        for (int bit = count - 1; bit >= 0; bit--) {
            if (used % 8 == 0)
                data.push_back(0);
            data.back() |= ((value >> bit) & 1) << (7 - used % 8);
            used++;
        }
    }

    // Exp-Golomb code
    void put_ue(uint32_t value) {
        const int size = std::bit_width(value + 1);
        put(value + 1, 2 * size - 1);
    }
    void align(bool first_bit = false) {
        while (used % 8 != 0) {
            put(first_bit, 1);
            first_bit = false;
        }
    }

private:
    size_t used = 0;
};
