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

#include <mem/functions.h>

#include <cstddef>
#include <cstdint>

// The host OS's side of guest memory: one reservation, whose pages are committed, protected and given
// back, and pages of it that several of its ranges show at once. Every address and size is a multiple
// of a host page.
namespace host_memory {

uint32_t page_size();

// Reserves size bytes with no access, or returns null
uint8_t *reserve(size_t size);
void release(uint8_t *memory, size_t size);

// Gives the pages memory of their own to read and write
bool commit(uint8_t *start, size_t size);
// Takes the memory of the pages away, so an access to them faults
void decommit(uint8_t *start, size_t size);
bool protect(uint8_t *start, size_t size, MemPerm perm);

// Pages of the reservation that can show at more than one place of it
class SharedPages {
public:
    SharedPages() = default;
    ~SharedPages();
    SharedPages(const SharedPages &) = delete;
    SharedPages &operator=(const SharedPages &) = delete;

    // Makes the committed pages at start ones that map_view can show elsewhere. They keep their
    // contents, end up with no access, and take the reads of other threads meanwhile, but not their
    // writes, which fault. False when the host can't, which leaves them as they were but for the access.
    bool create(uint8_t *start, size_t size);
    // Shows the pages at a range of the reservation that has no memory, with no access
    bool map_view(uint8_t *start);
    // Takes the pages away from a range, the one of create too, which is as reserved then
    static void unmap_view(uint8_t *start, size_t size);

private:
    size_t size = 0;
#ifdef _WIN32
    void *section = nullptr;
#elif defined(__APPLE__)
    // Where the pages show, for the next view to be made from
    uint8_t *source = nullptr;
#else
    int fd = -1;
#endif
};

} // namespace host_memory
