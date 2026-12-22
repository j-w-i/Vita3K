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

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <iterator>

// A sceClib memory space, a heap that keeps all its bookkeeping in the memory it hands out.
//
// The chunks have the 32 bit layout of the Vita's: 16 byte steps with 4 bytes of overhead each, and
// 0x280 bytes for the space itself. A heap with the host's pointer size would take more, and a game
// that sized its space to fit could run out.
//
// All positions are offsets from the start of the space, and each one is checked before it is used, as
// the guest can overwrite any of them. The caller holds a lock around every call.
class GuestMspace {
public:
    // What sceClibMspaceMallocStats gives
    struct Stats {
        uint32_t capacity;
        uint32_t capacity2;
        uint32_t peak_in_use;
        uint32_t in_use;
    };

    // The bytes a new space takes for itself
    static constexpr uint32_t OVERHEAD = 0x280;
    static constexpr uint32_t ALIGNMENT = 16;

    // Makes a space of size bytes at base, false when it doesn't fit. Both are multiples of ALIGNMENT.
    static bool create(uint8_t *base, uint32_t size) {
        if (size < OVERHEAD + MIN_CHUNK || size % ALIGNMENT != 0)
            return false;
        Header &header = *reinterpret_cast<Header *>(base);
        header = {};
        header.magic = MAGIC;
        header.size = size;
        header.in_use = OVERHEAD;
        header.peak = OVERHEAD;
        GuestMspace space(base, 0);
        // The last word is a used chunk that nothing merges with
        space.word(space.end()) = USED;
        space.insert(FIRST_CHUNK, space.end() - FIRST_CHUNK, PREVIOUS_USED);
        return true;
    }

    // address is the guest address of base, the alignments are those of guest addresses
    GuestMspace(uint8_t *base, uint32_t address)
        : base(base)
        , address(address)
        , header(*reinterpret_cast<Header *>(base)) {
    }

    // Whether a space was created here and not destroyed
    bool valid() const {
        return header.magic == MAGIC;
    }

    void destroy() {
        header.magic = 0;
    }

    // Whether a call found a position that can't be, which the guest wrote there
    bool corrupted() const {
        return is_corrupted;
    }

    Stats stats() const {
        return { header.size, header.size, header.peak, header.in_use };
    }

    bool empty() const {
        return header.in_use == OVERHEAD;
    }

    // The bytes an allocation has room for, from the word ahead of it
    static uint32_t usable_size(const uint8_t *data) {
        uint32_t head;
        std::memcpy(&head, data - HEAD_SIZE, sizeof(head));
        return (head & USED) ? (head & SIZE_MASK) - HEAD_SIZE : 0;
    }

    // The allocations are offsets from the base, 0 when there is no room

    uint32_t malloc(uint32_t size) {
        const uint32_t chunk = allocate(size);
        update_peak();
        return chunk ? chunk + HEAD_SIZE : 0;
    }

    uint32_t memalign(uint32_t alignment, uint32_t size) {
        if (alignment <= ALIGNMENT)
            return malloc(size);
        if (alignment > header.size || size > header.size)
            return 0;
        // Only powers of two are alignments, others go up to the next one
        alignment = std::bit_ceil(alignment);
        // Room to move to the alignment and leave a whole chunk ahead of it
        uint32_t chunk = allocate(chunk_size(size) + alignment + MIN_CHUNK);
        if (!chunk)
            return 0;
        const uint32_t misalignment = (address + chunk + HEAD_SIZE) & (alignment - 1);
        if (misalignment) {
            uint32_t lead = alignment - misalignment;
            if (lead < MIN_CHUNK)
                lead += alignment;
            const uint32_t total = size_of(chunk);
            const uint32_t front = chunk;
            chunk += lead;
            word(chunk) = (total - lead) | USED;
            word(front) = lead | USED | (word(front) & PREVIOUS_USED);
            word(chunk) |= PREVIOUS_USED;
            release(front);
        }
        shrink(chunk, chunk_size(size));
        update_peak();
        return chunk + HEAD_SIZE;
    }

    // Keeps the allocation where it is when it fits there, 0 leaves it as it was
    uint32_t realloc(uint32_t data, uint32_t size, uint32_t alignment = 0) {
        if (!data)
            return memalign(alignment, size);
        const uint32_t chunk = data - HEAD_SIZE;
        if (!is_used_chunk(chunk) || size > header.size || alignment > header.size)
            return 0;
        const bool aligned = alignment <= ALIGNMENT || ((address + data) & (std::bit_ceil(alignment) - 1)) == 0;
        const uint32_t wanted = chunk_size(size);
        const uint32_t old_size = size_of(chunk);
        if (aligned) {
            const uint32_t next = chunk + old_size;
            if (old_size < wanted && !(word(next) & USED) && old_size + size_of(next) >= wanted) {
                const uint32_t next_size = size_of(next);
                remove(next, next_size);
                if (is_corrupted || next_size > end() - next)
                    return 0;
                word(chunk) += next_size;
                word(chunk + old_size + next_size) |= PREVIOUS_USED;
                header.in_use += next_size;
            }
            if (size_of(chunk) >= wanted) {
                shrink(chunk, wanted);
                update_peak();
                return data;
            }
        }
        const uint32_t moved = memalign(alignment, size);
        if (!moved)
            return 0;
        // The two only overlap when the guest broke a size
        std::memmove(base + moved, base + data, std::min(old_size - HEAD_SIZE, size));
        free(data);
        return moved;
    }

    // False when data is no allocation of this space
    bool free(uint32_t data) {
        const uint32_t chunk = data - HEAD_SIZE;
        if (!is_used_chunk(chunk))
            return false;
        release(chunk);
        return true;
    }

private:
    // Bins of one size each for the small chunks, then four for every power of two
    static constexpr uint32_t SMALL_BINS = 32;
    static constexpr uint32_t LARGE_BINS = 64;
    static constexpr uint32_t BINS = SMALL_BINS + LARGE_BINS;

    struct Header {
        uint32_t magic;
        uint32_t size;
        uint32_t in_use;
        uint32_t peak;
        // A bit for each bin that has a chunk
        uint32_t map[BINS / 32];
        // The first free chunk of each bin
        uint32_t bins[BINS];
    };

    static constexpr uint32_t MAGIC = 0x4350534D;
    static constexpr uint32_t HEAD_SIZE = 4;
    static constexpr uint32_t MIN_CHUNK = 16;
    // The allocations are 16 byte aligned, so the chunks start 4 bytes ahead of that
    static constexpr uint32_t FIRST_CHUNK = OVERHEAD - HEAD_SIZE;
    static_assert(sizeof(Header) <= FIRST_CHUNK);

    // A chunk starts with its size and these flags. A free one then has the next and the previous
    // chunk of its bin, and its size again in its last word.
    static constexpr uint32_t PREVIOUS_USED = 1;
    static constexpr uint32_t USED = 2;
    static constexpr uint32_t SIZE_MASK = ~15u;

    uint8_t *base;
    uint32_t address;
    Header &header;
    bool is_corrupted = false;
    uint32_t dummy = USED | PREVIOUS_USED;

    uint32_t end() const {
        return header.size - HEAD_SIZE;
    }

    uint32_t &word(uint32_t position) {
        if (position < FIRST_CHUNK || position > end() || position % 4 != 0) {
            is_corrupted = true;
            dummy = USED | PREVIOUS_USED;
            return dummy;
        }
        return *reinterpret_cast<uint32_t *>(base + position);
    }

    uint32_t size_of(uint32_t chunk) {
        return word(chunk) & SIZE_MASK;
    }

    uint32_t &next_of(uint32_t chunk) {
        return word(chunk + 4);
    }

    uint32_t &previous_of(uint32_t chunk) {
        return word(chunk + 8);
    }

    static uint32_t chunk_size(uint32_t size) {
        return std::max((size + HEAD_SIZE + ALIGNMENT - 1) & SIZE_MASK, MIN_CHUNK);
    }

    static uint32_t bin_of(uint32_t size) {
        if (size < SMALL_BINS * ALIGNMENT)
            return size / ALIGNMENT;
        const uint32_t log = std::bit_width(size) - 1;
        const uint32_t quarter = (size >> (log - 2)) & 3;
        constexpr uint32_t first_log = 9;
        return SMALL_BINS + std::min((log - first_log) * 4 + quarter, LARGE_BINS - 1);
    }

    bool is_used_chunk(uint32_t chunk) {
        if (chunk < FIRST_CHUNK || chunk >= end() || (chunk + HEAD_SIZE) % ALIGNMENT != 0)
            return false;
        const uint32_t head = word(chunk);
        const uint32_t size = head & SIZE_MASK;
        return (head & USED) && size >= MIN_CHUNK && size <= end() - chunk && (word(chunk + size) & PREVIOUS_USED);
    }

    void update_peak() {
        header.peak = std::max(header.peak, header.in_use);
    }

    // Makes a free chunk and puts it in its bin
    void insert(uint32_t chunk, uint32_t size, uint32_t flags) {
        word(chunk) = size | flags;
        word(chunk + size - 4) = size;
        const uint32_t bin = bin_of(size);
        const uint32_t first = header.bins[bin];
        next_of(chunk) = first;
        previous_of(chunk) = 0;
        if (first)
            previous_of(first) = chunk;
        header.bins[bin] = chunk;
        header.map[bin / 32] |= 1u << (bin % 32);
    }

    // Takes a free chunk out of its bin
    void remove(uint32_t chunk, uint32_t size) {
        const uint32_t bin = bin_of(size);
        const uint32_t next = next_of(chunk);
        const uint32_t previous = previous_of(chunk);
        if (next)
            previous_of(next) = previous;
        if (previous)
            next_of(previous) = next;
        else
            header.bins[bin] = next;
        if (!header.bins[bin])
            header.map[bin / 32] &= ~(1u << (bin % 32));
    }

    // The smallest chunk of a bin with at least size bytes, 0 for none
    uint32_t best_of_bin(uint32_t bin, uint32_t size) {
        uint32_t best = 0;
        uint32_t best_size = UINT32_MAX;
        // A list the guest broke can go round in circles
        uint32_t steps = header.size / MIN_CHUNK;
        for (uint32_t chunk = header.bins[bin]; chunk && best_size != size; chunk = next_of(chunk)) {
            const uint32_t candidate = size_of(chunk);
            if (is_corrupted || steps-- == 0) {
                is_corrupted = true;
                return 0;
            }
            if (candidate >= size && candidate < best_size) {
                best = chunk;
                best_size = candidate;
            }
        }
        return best;
    }

    uint32_t find(uint32_t size) {
        const uint32_t bin = bin_of(size);
        // The chunks of a large bin differ in size, so its own may all be too small
        if (const uint32_t chunk = best_of_bin(bin, size))
            return chunk;
        for (uint32_t index = (bin + 1) / 32; index < std::size(header.map); index++) {
            uint32_t map = header.map[index];
            if (index == (bin + 1) / 32)
                map &= ~0u << ((bin + 1) % 32);
            if (map)
                return best_of_bin(index * 32 + std::countr_zero(map), size);
        }
        return 0;
    }

    // A used chunk with room for size bytes
    uint32_t allocate(uint32_t size) {
        if (size > header.size)
            return 0;
        const uint32_t wanted = chunk_size(size);
        const uint32_t chunk = find(wanted);
        if (!chunk || is_corrupted)
            return 0;
        const uint32_t found = size_of(chunk);
        if (found > end() - chunk) {
            is_corrupted = true;
            return 0;
        }
        remove(chunk, found);
        if (is_corrupted)
            return 0;
        word(chunk) |= USED;
        word(chunk + found) |= PREVIOUS_USED;
        header.in_use += found;
        shrink(chunk, wanted);
        return chunk;
    }

    // Frees what a used chunk has past size bytes
    void shrink(uint32_t chunk, uint32_t size) {
        const uint32_t old_size = size_of(chunk);
        if (old_size < size + MIN_CHUNK)
            return;
        word(chunk) -= old_size - size;
        word(chunk + size) = (old_size - size) | USED | PREVIOUS_USED;
        release(chunk + size);
    }

    // Frees a used chunk, together with the free ones next to it
    void release(uint32_t chunk) {
        uint32_t size = size_of(chunk);
        header.in_use -= size;
        const uint32_t next = chunk + size;
        if (!(word(next) & USED)) {
            const uint32_t next_size = size_of(next);
            remove(next, next_size);
            size += next_size;
        }
        uint32_t flags = word(chunk) & PREVIOUS_USED;
        if (!flags) {
            const uint32_t previous_size = word(chunk - 4) & SIZE_MASK;
            const uint32_t previous = chunk - previous_size;
            flags = word(previous) & PREVIOUS_USED;
            remove(previous, previous_size);
            chunk = previous;
            size += previous_size;
        }
        // A chunk the guest broke isn't handed out again
        if (is_corrupted || size > end() - chunk)
            return;
        word(chunk + size) &= ~PREVIOUS_USED;
        insert(chunk, size, flags);
    }
};
