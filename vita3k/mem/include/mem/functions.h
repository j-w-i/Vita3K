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

#include <string>
#include <string_view>
#include <utility>

struct MemState;

// An allocation, with the name it was made with when names are kept
struct MemAllocation {
    Address address = 0;
    uint32_t size = 0;
    std::string name;
};

constexpr Address user_main_memory_start = 0x80000000U;
// Where Vita3K has its own allocations in the guest memory, past the partitions that hold an app's blocks,
// so they don't take the place of one
constexpr Address emulator_memory_start = 0xF0000000U;
// The last page stays free, so an allocation never ends where an address wraps
constexpr Address emulator_memory_end = 0xFFFFF000U;
// The size of a guest page
constexpr uint32_t GUEST_PAGE_SIZE = KiB(4);

// Permission when protecting a memory range
// Note: WriteOnly is actually not supported (ReadWrite used instead)
enum struct MemPerm {
    None = 0,
    ReadOnly = 1 << 0,
    WriteOnly = 1 << 1,
    ReadWrite = ReadOnly | WriteOnly
};

// What the guest's own code can't do with a page, next to the MemPerm of the kernel calls it makes
enum GuestPageFlags : uint8_t {
    // A store faults. Without it, the guest can store to a page a kernel call may only read, as code does
    // that writes itself.
    PAGE_STORE_FAULTS = 0x4,
    // Code doesn't run
    PAGE_NO_EXECUTE = 0x8,
};

bool init(MemState &state, const bool use_page_table);
void deinit_mem(MemState &state);
// Allocates size bytes of the user address space at a multiple of alignment, where 0 is any page,
// and maps them to the guest. Returns 0 when they don't fit and for a size of 0.
Address alloc(MemState &state, uint32_t size, std::string_view name, uint32_t alignment = 0);
bool add_protect(MemState &state, Address addr, const uint32_t size, const MemPerm perm, const ProtectCallback &callback, const ProtectResolveCallback &resolve = {});
// Ends the protections of the host pages that hold the size bytes at addr without running their
// callbacks. The parts of them outside those pages stay.
void remove_protect(MemState &state, Address addr, uint32_t size);
void add_external_mapping(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr);
void remove_external_mapping(MemState &mem, uint8_t *addr_ptr, uint32_t size);
// The host memory of one external mapping that all the size bytes at addr are in, or null
uint8_t *external_memory_at(MemState &mem, Address addr, uint32_t size);
// Ends the protections that hold the size bytes at addr the way accesses to all of them do
void end_protections(MemState &state, Address addr, uint32_t size);
// Whether a protection was made that holds the page at addr
bool is_protecting(MemState &state, Address addr);
bool is_valid_addr(const MemState &state, Address addr);
bool is_valid_addr_len(const MemState &state, Address addr, uint32_t len);
// Whether the guest may write all of the len bytes at addr
bool is_writable_addr_len(const MemState &state, Address addr, uint32_t len);
// Whether a store of the guest's code to all of the len bytes at addr goes through
bool is_storable_addr_len(const MemState &state, Address addr, uint32_t len);
// Whether the guest may run the len bytes at addr
bool is_runnable_addr_len(const MemState &state, Address addr, uint32_t len);
// The bytes from addr, at most size, that are one run of host memory, so one host pointer covers them
uint32_t host_run_len(const MemState &state, Address addr, uint32_t size);
// Copies size guest bytes to dst, false and nothing copied when any of them isn't mapped
bool copy_from_guest(const MemState &state, void *dst, Address src, uint32_t size);
// Copies size bytes to the guest up to the first page it may not write, false when it stops there
bool copy_to_guest(const MemState &state, Address dst, const void *src, uint32_t size);
// Copies a guest string up to its terminator or max bytes like sceKernelStrncpyFromUser. dst holds max
// bytes, and the bytes after the terminator are copied too up to the end of its page. Gives the length
// of the copy, max when no terminator is in it, -1 at an unmapped page.
int strncpy_from_guest(const MemState &state, char *dst, Address src, uint32_t max);
// Copies like copy_from_guest for a thread that isn't the guest's, like a debugger. Nothing frees or
// unmaps the pages meanwhile, and the copy takes no fault.
bool read_guest(MemState &state, void *dst, Address src, uint32_t size);
// Copies like copy_to_guest for a thread that isn't the guest's. It also writes the pages the guest may
// only read, like a debugger does.
bool write_guest(MemState &state, Address dst, const void *src, uint32_t size);
// Ends the protection of the host address like a write to it that faults does. For memory the host
// OS is about to write, which takes no fault.
void notify_write_access(uint8_t *address) noexcept;
// Allocates size bytes at the lowest address in the range_size bytes from base where they are free
// that is a multiple of alignment, a power of two, and of a page, or returns 0. They hold zeros and
// are not mapped to the guest.
Address allocate(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, std::string_view name);
// Allocates size bytes at address, or returns 0 when any of their pages is taken
Address allocate_at(MemState &state, Address address, uint32_t size, std::string_view name);
// allocate_at with the state's mutex held. Without has_memory the pages have none and can't be mapped
// to the guest, for alias_memory to give them some.
Address allocate_at_locked(MemState &state, Address address, uint32_t size, std::string_view name, bool has_memory = true);
// Makes the size bytes at alias, which are allocated with no memory, show the memory of the ones at
// original, which are allocated and may be mapped and in use. What the guest may do with each of the two
// is its own. A write through one ends the protections of the other. original and size are the same for
// every alias of the memory. When one is deallocated the others keep the memory.
// False when the host can't show memory twice: outside of page table mode it takes whole host pages, so
// that is a range that isn't a multiple of 16 KiB on a host with such pages, or Windows before 10 1803.
bool alias_memory(MemState &state, Address original, uint32_t size, Address alias);
// Whether alias_memory puts other host memory behind original the first time, so a pointer to it that the
// GPU driver holds goes stale
bool alias_moves_memory(MemState &state, Address original);
// The lowest run of free pages in [base, end), as its address and size, with a size of 0 when there is
// none, with the state's mutex held. base is a multiple of a page, and the page of end's last byte is in.
std::pair<Address, uint32_t> free_range_locked(const MemState &state, Address base, Address end);
// Gives back the allocation at address
void deallocate(MemState &state, Address address);
// Maps the pages of the size bytes at address, which an allocation holds, to the guest with what kernel
// calls may do with them for it, and the GuestPageFlags for its own code. The protections of them hold
// again.
void map_to_guest(MemState &state, Address address, uint32_t size, MemPerm perm, uint8_t flags = 0);
// Lets the guest's code also store to the mapped pages of the size bytes at address, or run them
void allow_guest(MemState &state, Address address, uint32_t size, bool store, bool execute);
// Takes the pages of the size bytes at address away from the guest. They read as unmapped and keep
// their contents, and no protection that starts or ends meanwhile gives the host access to them. A
// protection of them stays.
void unmap_from_guest(MemState &state, Address address, uint32_t size);
// The bytes no allocation holds
uint32_t mem_available(MemState &state);
// Gives the first allocation at or above from, false when there is none
bool next_allocation(MemState &state, Address from, MemAllocation &allocation);
