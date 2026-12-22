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

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

// Guest memory for the parts of Vita3K that give its host addresses to the host OS or the GPU driver, or
// that keep what they found out about it

struct MemState;

// Changes when kernel calls may do something else with any guest page, so a check of a range holds as long
// as this gives the same as before the check
uint64_t guest_access_version();

// Copy size bytes at a host address in the guest memory for a call of the host OS, which gives an error
// where an access of Vita3K itself would wait in the fault handler. False and nothing copied when it isn't
// guest memory that kernel calls may read or write. The size bytes are one run of host memory.
bool read_guest_at(void *dst, const uint8_t *address, uint32_t size);
bool write_guest_at(uint8_t *address, const void *src, uint32_t size);

// The other addresses that show the memory at addr. Takes no lock when no memory shows twice.
std::vector<Address> other_views(MemState &state, Address addr);

// Does the move that alias_moves_memory tells of for the size bytes at original, ahead of the first
// alias_memory. When it fails, the memory stays as it is and nothing shows twice from then on.
void prepare_alias(MemState &state, Address original, uint32_t size);
// Gives usable a piece of the kind of memory that alias_memory moves to, as its start and size. When it
// gives false, alias_memory leaves all memory where it is and fails outside of page table mode, until
// the next deinit_mem. Call it before there is any alias.
void check_shared_memory(const std::function<bool(void *, size_t)> &usable);
