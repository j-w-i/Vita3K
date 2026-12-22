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

#include "host_memory.h"

#include <mem/functions.h>
#include <mem/host_access.h>
#include <mem/ptr.h>
#include <mem/state.h>

#include <util/align.h>
#include <util/log.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
const char *guest_memory_pool_name = "Guest Memory";
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <csignal>
#endif

constexpr size_t TOTAL_MEM_SIZE = GiB(4);
#ifdef NDEBUG
constexpr bool PAGE_NAME_TRACKING = false;
#else
constexpr bool PAGE_NAME_TRACKING = true;
#endif

// The memory whose faults the handler takes, the one of the last init
static std::atomic<MemState *> fault_state = nullptr;
static void install_fault_handler();

static Address alloc_inner(MemState &state, uint32_t start_page, uint32_t page_count, std::string_view name, bool has_memory = true);

// How much memory shows twice, for a check without a lock
static std::atomic<uint32_t> share_count = 0;
// Whether host memory may move to pages that show twice, which not every GPU driver takes
static std::atomic<bool> can_share_pages = true;

MemShare::MemShare() {
    ++share_count;
}

MemShare::~MemShare() {
    --share_count;
}

bool init(MemState &state, const bool use_page_table) {
    state.host_page_size = host_memory::page_size();

    // A host page holds whole guest pages
    assert(state.host_page_size >= GUEST_PAGE_SIZE);

    state.invalid_access_logged.clear();

    state.memory = Memory(host_memory::reserve(TOTAL_MEM_SIZE), [](uint8_t *memory) {
        host_memory::release(memory, TOTAL_MEM_SIZE);
    });
    if (!state.memory)
        return false;

    const size_t table_length = TOTAL_MEM_SIZE / GUEST_PAGE_SIZE;
    state.alloc_table = AllocPageTable(new AllocMemPage[table_length]);
    memset(state.alloc_table.get(), 0, sizeof(AllocMemPage) * table_length);

    state.allocator.set_maximum(table_length);
    state.pages = std::make_unique<std::atomic<uint8_t>[]>(table_length);

    fault_state = &state;
    // Once per process, so the JIT's handler, which comes later and hands on what isn't its own, stays
    // in front of it for every app
    static std::once_flag fault_handler_installed;
    std::call_once(fault_handler_installed, install_fault_handler);

    // The null pages are an allocation that is never mapped to the guest, so every access to them
    // faults
    const Address null_address = alloc_inner(state, 0, state.host_page_size / GUEST_PAGE_SIZE, "null");
    assert(null_address == 0);

    state.use_page_table = use_page_table;
    if (use_page_table) {
        state.page_table = PageTable(new PagePtr[TOTAL_MEM_SIZE / GUEST_PAGE_SIZE]);
        // we use an absolute offset (it is faster), so each entry is the same
        std::fill_n(state.page_table.get(), TOTAL_MEM_SIZE / GUEST_PAGE_SIZE, state.memory.get());
        state.jit_page_table = std::make_unique<PagePtr[]>(TOTAL_MEM_SIZE / GUEST_PAGE_SIZE);
    }

    return true;
}

// Calls function with the base and the size of each range that shows the same memory as a part of the
// size bytes at addr: these bytes themselves first, then their parts in the other views of shared
// memory. Stops when function gives false.
template <typename F>
static void for_each_view(const MemState &state, uint64_t addr, uint64_t size, F function) {
    if (!function(addr, size) || state.shares.empty())
        return;
    const uint64_t end = addr + size;
    auto it = state.shares.upper_bound(static_cast<Address>(std::min<uint64_t>(addr, UINT32_MAX)));
    if (it != state.shares.begin())
        --it;
    for (; it != state.shares.end() && it->first < end; ++it) {
        const auto &[base, share] = *it;
        const uint64_t part_start = std::max<uint64_t>(base, addr);
        const uint64_t part_end = std::min(static_cast<uint64_t>(base) + share->size, end);
        if (part_start >= part_end)
            continue;
        for (const Address view : share->views) {
            if (view != base && !function(view + (part_start - base), part_end - part_start))
                return;
        }
    }
}

// Whether a view of shared memory is in the size bytes at addr
static bool has_shared_page(const MemState &state, uint64_t addr, uint64_t size) {
    if (state.shares.empty())
        return false;
    const auto it = state.shares.lower_bound(static_cast<Address>(std::min<uint64_t>(addr + size, UINT32_MAX)));
    if (it == state.shares.begin())
        return false;
    const auto &[base, share] = *std::prev(it);
    return base < addr + size && base + static_cast<uint64_t>(share->size) > addr;
}

// Gives the JIT the entries of page_count pages from start_page on that it may use
static void update_jit_table(MemState &state, uint32_t start_page, uint32_t page_count) {
    if (!state.use_page_table)
        return;
    for (uint32_t page = start_page; page < start_page + page_count; page++) {
        const uint8_t bits = state.pages[page].load(std::memory_order_relaxed);
        state.jit_page_table[page] = (bits & PAGE_PERM_MASK) && !(bits & PAGE_STORE_FAULTS) ? state.page_table[page] : nullptr;
    }
}

// One for all the memory there is, so a check from before an init doesn't hold after it
static std::atomic<uint64_t> access_version = 0;

uint64_t guest_access_version() {
    return access_version.load(std::memory_order_acquire);
}

// Sets what the guest may do with page_count pages from start_page on
static void set_guest_perm(MemState &state, uint32_t start_page, uint32_t page_count, MemPerm perm, uint8_t flags) {
    for (uint32_t page = start_page; page < start_page + page_count; page++)
        state.pages[page].store(static_cast<uint8_t>(perm) | flags);
    access_version.fetch_add(1, std::memory_order_release);
    update_jit_table(state, start_page, page_count);
}

bool is_valid_addr(const MemState &state, Address addr) {
    const uint32_t page_num = addr / GUEST_PAGE_SIZE;
    return addr && (state.pages[page_num].load(std::memory_order_relaxed) & PAGE_PERM_MASK);
}

// Whether condition holds for the state of each page of the len bytes at addr
template <typename F>
static bool all_pages(const MemState &state, Address addr, uint32_t len, F condition) {
    // An empty range reads nothing
    if (len == 0)
        return true;
    // The null pages are reserved, not guest memory
    if (addr < state.host_page_size)
        return false;
    const uint64_t end = static_cast<uint64_t>(addr) + len;
    if (end > (UINT64_C(1) << 32))
        return false;
    const uint32_t start_page = addr / GUEST_PAGE_SIZE;
    const uint32_t end_page = static_cast<uint32_t>((end + GUEST_PAGE_SIZE - 1) / GUEST_PAGE_SIZE);
    for (uint32_t page = start_page; page < end_page; page++) {
        if (!condition(state.pages[page].load(std::memory_order_relaxed)))
            return false;
    }
    return true;
}

bool is_valid_addr_len(const MemState &state, Address addr, uint32_t len) {
    return all_pages(state, addr, len, [](uint8_t bits) { return (bits & PAGE_PERM_MASK) != 0; });
}

bool is_writable_addr_len(const MemState &state, Address addr, uint32_t len) {
    return all_pages(state, addr, len, [](uint8_t bits) { return (bits & PAGE_PERM_MASK) == static_cast<uint8_t>(MemPerm::ReadWrite); });
}

bool is_storable_addr_len(const MemState &state, Address addr, uint32_t len) {
    return all_pages(state, addr, len, [](uint8_t bits) { return (bits & PAGE_PERM_MASK) && !(bits & PAGE_STORE_FAULTS); });
}

bool is_runnable_addr_len(const MemState &state, Address addr, uint32_t len) {
    return all_pages(state, addr, len, [](uint8_t bits) { return (bits & PAGE_PERM_MASK) && !(bits & PAGE_NO_EXECUTE); });
}

// The bytes from addr to the end of its page, at most left
static uint32_t page_chunk(Address addr, uint32_t left) {
    return std::min(left, GUEST_PAGE_SIZE - addr % GUEST_PAGE_SIZE);
}

uint32_t host_run_len(const MemState &state, Address addr, uint32_t size) {
    if (!state.use_page_table)
        return size;
    // Pages with the same table entry are one run of host memory
    const uint32_t first_page = addr / GUEST_PAGE_SIZE;
    uint32_t len = page_chunk(addr, size);
    for (uint32_t page = first_page + 1; len < size && page < TOTAL_MEM_SIZE / GUEST_PAGE_SIZE && state.page_table[page] == state.page_table[first_page]; page++)
        len += std::min(size - len, GUEST_PAGE_SIZE);
    return len;
}

bool copy_from_guest(const MemState &state, void *dst, Address src, uint32_t size) {
    if (!is_valid_addr_len(state, src, size))
        return false;
    // Each page can have its own host memory
    for (uint32_t copied = 0; copied < size;) {
        const Address addr = src + copied;
        const uint32_t count = page_chunk(addr, size - copied);
        std::memcpy(static_cast<uint8_t *>(dst) + copied, Ptr<const uint8_t>(addr).get(state), count);
        copied += count;
    }
    return true;
}

bool copy_to_guest(const MemState &state, Address dst, const void *src, uint32_t size) {
    for (uint32_t copied = 0; copied < size;) {
        const Address addr = dst + copied;
        const uint32_t count = page_chunk(addr, size - copied);
        if (!is_writable_addr_len(state, addr, count))
            return false;
        std::memcpy(Ptr<uint8_t>(addr).get(state), static_cast<const uint8_t *>(src) + copied, count);
        copied += count;
    }
    return true;
}

int strncpy_from_guest(const MemState &state, char *dst, Address src, uint32_t max) {
    for (uint32_t copied = 0; copied < max;) {
        const Address addr = src + copied;
        const uint32_t count = page_chunk(addr, max - copied);
        if (!is_valid_addr_len(state, addr, count))
            return -1;
        // The terminator is looked for in the copy, so another thread writing the string meanwhile can't
        // leave the copy without one
        std::memcpy(dst + copied, Ptr<const char>(addr).get(state), count);
        if (const void *const end = std::memchr(dst + copied, '\0', count))
            return static_cast<int>(static_cast<const char *>(end) - dst);
        copied += count;
    }
    return static_cast<int>(max);
}

static void refresh_host_access(MemState &state, uint64_t addr, uint64_t size, bool close = false);

// Takes page_count pages from start_page on, which must be free, filled with zeros unless they get no
// memory, and not mapped to the guest
static Address alloc_inner(MemState &state, uint32_t start_page, uint32_t page_count, std::string_view name, bool has_memory) {
    // No pages, from a size of 0 or one that wrapped when rounded up to pages, would reserve nothing
    if (page_count == 0)
        return 0;
    if (state.allocator.allocate_at(start_page, page_count) < 0)
        return 0;
    const uint32_t page_num = start_page;

    const uint32_t size = page_count * GUEST_PAGE_SIZE;
    const Address addr = page_num * GUEST_PAGE_SIZE;

    if (has_memory) {
        const Address commit_start = align_down(addr, state.host_page_size);
        const uint64_t commit_end = align(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(state.host_page_size));

        // Make memory chunk available to access
        host_memory::commit(&state.memory[commit_start], commit_end - commit_start);
        std::memset(&state.memory[addr], 0, size);
        // Until they are mapped to the guest the CPU faults on them
        refresh_host_access(state, addr, size, true);
    }

    AllocMemPage &page = state.alloc_table[page_num];
    assert(!page.allocated);
    page.allocated = 1;
    page.size = page_count;

    if (PAGE_NAME_TRACKING) {
        state.page_name_map.emplace(page_num, name);
    }

#ifdef TRACY_ENABLE
    if (TracyIsConnected) {
        TracyAllocN(reinterpret_cast<void *>(static_cast<uintptr_t>(addr)), size, guest_memory_pool_name);
        const uint32_t total_allocated = (state.allocator.max_offset - state.allocator.free_slot_count(0, state.allocator.max_offset)) * GUEST_PAGE_SIZE;
        TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);
        TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_allocated));
    }
#endif

    return addr;
}

static void align_to_page(Address &addr, uint32_t &size) {
    const Address end = align(addr + size, GUEST_PAGE_SIZE);
    addr = align_down(addr, GUEST_PAGE_SIZE);
    size = end - addr;
}

// The access left when protections with a and b hold the same pages
static MemPerm most_restrictive_perm(MemPerm a, MemPerm b) {
    if (a == MemPerm::None || b == MemPerm::None)
        return MemPerm::None;
    if (a == MemPerm::ReadOnly || b == MemPerm::ReadOnly)
        return MemPerm::ReadOnly;
    if (a == MemPerm::WriteOnly || b == MemPerm::WriteOnly)
        return MemPerm::WriteOnly;
    return MemPerm::ReadWrite;
}

// The access the pages mapped to the guest that the host page at the guest address holds need, without
// the protections. None when it holds only free pages and ones unmapped from the guest.
static MemPerm guest_access(const MemState &state, uint64_t address) {
    // In page table mode the views of shared memory are all in the same host page, else each has its own
    const bool with_views = state.use_page_table && has_shared_page(state, address, state.host_page_size);
    MemPerm access = MemPerm::None;
    for_each_view(state, address, state.host_page_size, [&](uint64_t start, uint64_t size) {
        // A host page of an external mapping can start or end outside the guest's address space
        const uint64_t end = std::min(start + size, UINT64_C(1) << 32);
        for (uint64_t page = start / GUEST_PAGE_SIZE; page < end / GUEST_PAGE_SIZE; page++) {
            const uint8_t bits = state.pages[page].load();
            if (!(bits & PAGE_PERM_MASK))
                continue;
            // The JIT has no page table entry for a page its stores fault on, so the host can write it
            access = !(bits & PAGE_STORE_FAULTS) || state.use_page_table ? MemPerm::ReadWrite : std::max(access, MemPerm::ReadOnly);
        }
        return with_views;
    });
    return access;
}

// The access the protections leave the host page at the guest address, and in until the address up to
// which the host pages after it get the same
static MemPerm protection_of(const MemState &state, uint64_t address, uint64_t &until) {
    const uint64_t host_page = state.host_page_size;
    MemPerm perm = MemPerm::ReadWrite;
    until = UINT64_MAX;
    for_each_view(state, address, host_page, [&](uint64_t start, uint64_t size) {
        // The tree goes from the highest protection down, and its protections don't overlap
        const uint64_t end = start + size;
        auto it = state.protect_tree.lower_bound(static_cast<Address>(std::min<uint64_t>(end - 1, UINT32_MAX)));
        if (it != state.protect_tree.begin())
            until = std::min(until, address + align_down(std::prev(it)->first - start, host_page));
        for (; it != state.protect_tree.end() && static_cast<uint64_t>(it->first) + it->second.size > start; ++it) {
            perm = most_restrictive_perm(perm, it->second.perm);
            // One that starts inside the host page may have others before it there
            const uint64_t left = it->first > start ? host_page : align(it->first + static_cast<uint64_t>(it->second.size) - start, host_page);
            until = std::min(until, address + left);
        }
        return true;
    });
    // The other views of shared memory have protections of their own, so the result holds up to the first
    if (!state.shares.empty()) {
        const auto next = state.shares.lower_bound(static_cast<Address>(std::min<uint64_t>(address + host_page, UINT32_MAX)));
        if (has_shared_page(state, address, host_page))
            until = address + host_page;
        else if (next != state.shares.end())
            until = std::min(until, address + align_down(next->first - address, host_page));
    }
    return perm;
}

// The base of the host memory behind the guest address, which an external mapping places anywhere
static uint8_t *host_base(const MemState &state, Address addr) {
    return state.use_page_table ? state.page_table[addr / GUEST_PAGE_SIZE] : state.memory.get();
}

// refresh_host_access for one range, whose pages all have their memory at base
static void refresh_host_range(MemState &state, uint8_t *base, uint64_t addr, uint64_t size, bool close) {
    const size_t host_page = state.host_page_size;
    const auto target = reinterpret_cast<uintptr_t>(base) + addr;
    const auto end = reinterpret_cast<uint8_t *>(align(target + size, host_page));
    // The GPU driver may use an external mapping on the CPU while the guest can't reach it
    const bool external = target - reinterpret_cast<uintptr_t>(state.memory.get()) >= TOTAL_MEM_SIZE;
    // The access of the host pages from run_start on, which get it in one call
    uint8_t *run_start = nullptr;
    MemPerm run_perm = MemPerm::None;
    MemPerm protection = MemPerm::None;
    uint64_t protection_until = 0;
    uint8_t *page = reinterpret_cast<uint8_t *>(align_down(target, host_page));
    for (; page < end; page += host_page) {
        const uint64_t address = page - base;
        // An external mapping can start inside a host page, whose first bytes aren't the guest's
        const bool outside = address >= UINT64_C(1) << 32;
        MemPerm perm = external ? MemPerm::ReadWrite : guest_access(state, address);
        const bool skip = perm == MemPerm::None && !close;
        if (perm != MemPerm::None && !outside) {
            if (address >= protection_until)
                protection = protection_of(state, address, protection_until);
            perm = most_restrictive_perm(perm, protection);
        }
        if (run_start && (skip || perm != run_perm)) {
            host_memory::protect(run_start, page - run_start, run_perm);
            run_start = nullptr;
        }
        if (!skip && !run_start) {
            run_start = page;
            run_perm = perm;
        }
    }
    if (run_start)
        host_memory::protect(run_start, end - run_start, run_perm);
}

// Gives the host the access to the pages of the size bytes at addr, in all their views, that the guest
// and the protections leave it. A host page with no page mapped to the guest has none, so the CPU
// faults on it too, but for one of an external mapping. It keeps the access it has, unless close is set, since a free one has no memory.
static void refresh_host_access(MemState &state, uint64_t addr, uint64_t size, bool close) {
    for_each_view(state, addr, size, [&](uint64_t start, uint64_t view_size) {
        if (!state.use_page_table) {
            refresh_host_range(state, state.memory.get(), start, view_size, close);
            return true;
        }
        // Each part with one base
        const uint64_t end = std::min(start + view_size, UINT64_C(1) << 32);
        while (start < end) {
            uint8_t *const base = host_base(state, static_cast<Address>(start));
            uint64_t part_end = align_down(start, static_cast<uint64_t>(GUEST_PAGE_SIZE)) + GUEST_PAGE_SIZE;
            while (part_end < end && host_base(state, static_cast<Address>(part_end)) == base)
                part_end += GUEST_PAGE_SIZE;
            part_end = std::min(part_end, end);
            refresh_host_range(state, base, start, part_end - start, close);
            start = part_end;
        }
        return true;
    });
}

// Ends the protection at it the way an access to vaddr that faults does. Returns it for run_resolves.
static ProtectSegmentTrees::node_type end_protection(MemState &state, ProtectSegmentTrees::iterator it, Address vaddr, bool write) {
    for (auto &[block_addr, block] : it->second.blocks)
        block.callback(vaddr, write);

    ProtectSegmentTrees::node_type ended = state.protect_tree.extract(it);
    refresh_host_access(state, ended.key(), ended.mapped().size);
    return ended;
}

// Runs the resolve callbacks of a protection that ended. Call it with no lock held.
static void run_resolves(const ProtectSegmentTrees::node_type &ended, Address vaddr, bool write) {
    for (const auto &[block_addr, block] : ended.mapped().blocks) {
        if (block.resolve)
            block.resolve(vaddr, write);
    }
}

// A protection an access faults on, and the first address of the access in it. In another view of the
// memory than the access that is the address there.
struct HitProtection {
    ProtectSegmentTrees::iterator it;
    Address vaddr = 0;
};

// The first protection an access at addr faults on when the host pages from begin to end are its own, or
// the tree's end when it faults on none. A load faults only on a protection with no access.
static HitProtection find_protection(MemState &state, Address addr, uint64_t begin, uint64_t end, bool write) {
    HitProtection hit{ state.protect_tree.end() };
    if (state.protect_tree.empty())
        return hit;
    for_each_view(state, begin, end - begin, [&](uint64_t view_begin, uint64_t view_size) {
        // The tree goes from the highest protection down
        const uint64_t view_end = view_begin + view_size;
        auto it = state.protect_tree.lower_bound(static_cast<Address>(std::min<uint64_t>(view_end - 1, UINT32_MAX)));
        for (; it != state.protect_tree.end() && static_cast<uint64_t>(it->first) + it->second.size > view_begin; ++it) {
            if (!write && it->second.perm != MemPerm::None)
                continue;
            // The access itself starts after the begin of the first host page. A view that shows only a
            // part of the pages has it from their start.
            const uint64_t first = view_size == end - begin ? view_begin + (addr - begin) : view_begin;
            hit = { it, static_cast<Address>(std::max<uint64_t>(it->first, first)) };
            return false;
        }
        return true;
    });
    return hit;
}

// find_protection for the size guest bytes at addr
static HitProtection find_protection(MemState &state, Address addr, uint32_t size, bool write) {
    if (size == 0)
        return { state.protect_tree.end() };
    // A protection holds whole host pages
    const uint64_t begin = align_down(addr, state.host_page_size);
    const uint64_t end = align(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(state.host_page_size));
    return find_protection(state, addr, begin, end, write);
}

// Whether the page at addr or one that shows the same memory is mapped to the guest
static bool is_any_view_mapped(const MemState &state, Address addr) {
    bool mapped = false;
    for_each_view(state, align_down(addr, GUEST_PAGE_SIZE), GUEST_PAGE_SIZE, [&](uint64_t view, uint64_t) {
        mapped = is_valid_addr(state, static_cast<Address>(view));
        return !mapped;
    });
    return mapped;
}

// Takes the fault of an access to the host address addr, or without faulted ends what an access there would
// fault on. Returns whether the access can go again.
static bool handle_access_violation(MemState &state, uint8_t *addr, bool write, bool faulted = true) noexcept {
    const uintptr_t memory_addr = reinterpret_cast<uintptr_t>(state.memory.get());
    const uintptr_t fault_addr = reinterpret_cast<uintptr_t>(addr);

    Address vaddr = 0;
    std::unique_lock<std::mutex> lock(state.mutex);
    if (fault_addr < memory_addr || fault_addr >= memory_addr + TOTAL_MEM_SIZE) {
        if (!state.use_page_table)
            return false;
        // this may come from an external mapping
        const auto it = state.external_mapping.lower_bound(fault_addr);
        if (it == state.external_mapping.end() || fault_addr >= it->first + it->second.size)
            return false;
        vaddr = static_cast<Address>(fault_addr - it->first + it->second.address);
    } else {
        vaddr = static_cast<Address>(fault_addr - memory_addr);
        // The memory an external mapping took the place of is closed, but for an access that took its
        // pointer before
        if (state.use_page_table && host_base(state, vaddr) != state.memory.get()) {
            const auto view = state.shares.upper_bound(vaddr);
            const bool is_home = view == state.shares.begin() || vaddr - std::prev(view)->first >= std::prev(view)->second->size
                || std::prev(view)->second->home == std::prev(view)->first;
            if (!is_home || !is_any_view_mapped(state, vaddr))
                return false;
            LOG_CRITICAL("Access to the memory behind an external mapping. Address=0x{:X}", vaddr);
            return host_memory::protect(&state.memory[align_down(vaddr, state.host_page_size)], state.host_page_size, MemPerm::ReadWrite);
        }
    }

    // The guest has no memory there, so the fault is its own. In page table mode the host address is
    // the same for every view.
    if (!(state.use_page_table ? is_any_view_mapped(state, vaddr) : is_valid_addr(state, vaddr)))
        return false;

    // The access ends the protections of every view of the memory
    std::vector<std::pair<ProtectSegmentTrees::node_type, Address>> ended;
    // The host page that faulted. An external mapping can start anywhere in one.
    const uint32_t host_offset = std::min<uint32_t>(fault_addr % state.host_page_size, vaddr);
    const uint64_t host_page = vaddr - host_offset;
    while (true) {
        const HitProtection hit = find_protection(state, vaddr, host_page, host_page + state.host_page_size, write);
        if (hit.it == state.protect_tree.end())
            break;
        ended.emplace_back(end_protection(state, hit.it, hit.vaddr, write), hit.vaddr);
    }
    if (ended.empty()) {
        // The JIT takes its own faults, so this is a kernel call that writes for the guest with no
        // check, where a Vita gives an error. It goes through, and the page takes stores from then on.
        if (write && (state.pages[vaddr / GUEST_PAGE_SIZE].load() & PAGE_STORE_FAULTS)) {
            LOG_WARN_ONCE("Vita3K itself writes memory the app may only read, at 0x{:X}", vaddr);
            const uint32_t page = vaddr / GUEST_PAGE_SIZE;
            state.pages[page].store(state.pages[page].load() & ~PAGE_STORE_FAULTS);
            update_jit_table(state, page, 1);
        } else if (!faulted) {
            // Every change of the state gave the host its access already
            return true;
        }
        // Else another thread's fault gave the page back already
        refresh_host_access(state, host_page, state.host_page_size);
        return true;
    }

    // The memory is accessible now, so what the resolve callbacks wait for can write to it
    lock.unlock();
    for (const auto &[protection, ended_at] : ended)
        run_resolves(protection, ended_at, write);

    return true;
}

void notify_write_access(uint8_t *address) noexcept {
    if (MemState *const state = fault_state)
        static_cast<void>(handle_access_violation(*state, address, true, false));
}

// Ends the first protection an access to the size guest bytes at addr faults on, false when there is
// none. Run the resolve callbacks with run_resolves after.
static bool end_first_protection(MemState &state, Address addr, uint32_t size, bool write, ProtectSegmentTrees::node_type &ended, Address &vaddr) {
    const HitProtection hit = find_protection(state, addr, size, write);
    if (hit.it == state.protect_tree.end())
        return false;
    vaddr = hit.vaddr;
    ended = end_protection(state, hit.it, vaddr, write);
    return true;
}

bool read_guest(MemState &state, void *dst, Address src, uint32_t size) {
    while (true) {
        ProtectSegmentTrees::node_type ended;
        Address vaddr = 0;
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            // No memory before a game starts and after it ends
            if (!state.pages)
                return false;
            if (!is_valid_addr_len(state, src, size))
                return false;
            if (!end_first_protection(state, src, size, false, ended, vaddr))
                return copy_from_guest(state, dst, src, size);
        }
        run_resolves(ended, vaddr, false);
    }
}

bool write_guest(MemState &state, Address dst, const void *src, uint32_t size) {
    while (true) {
        ProtectSegmentTrees::node_type ended;
        Address vaddr = 0;
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            // No memory before a game starts and after it ends
            if (!state.pages)
                return false;
            // A host tool also writes what the guest may only read, like a debugger does
            if (!is_valid_addr_len(state, dst, size))
                return false;
            if (!end_first_protection(state, dst, size, true, ended, vaddr)) {
                const bool read_only = size && !state.use_page_table && !is_storable_addr_len(state, dst, size);
                const Address open_start = align_down(dst, state.host_page_size);
                const uint64_t open_size = align(static_cast<uint64_t>(dst) + size, static_cast<uint64_t>(state.host_page_size)) - open_start;
                if (read_only)
                    host_memory::protect(&state.memory[open_start], open_size, MemPerm::ReadWrite);
                // Each page can have its own host memory
                for (uint32_t copied = 0; copied < size;) {
                    const uint32_t count = page_chunk(dst + copied, size - copied);
                    std::memcpy(Ptr<uint8_t>(dst + copied).get(state), static_cast<const uint8_t *>(src) + copied, count);
                    copied += count;
                }
                if (read_only)
                    refresh_host_access(state, open_start, open_size);
                return true;
            }
        }
        run_resolves(ended, vaddr, true);
    }
}

// The guest address of size bytes at a host address where check holds for them, or nothing
template <typename F>
static std::optional<Address> find_guest_address(MemState &state, const uint8_t *address, uint32_t size, F check) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    // No memory before a game starts and after it ends
    if (!state.pages)
        return std::nullopt;
    const auto host = reinterpret_cast<uintptr_t>(address);
    const auto memory = reinterpret_cast<uintptr_t>(state.memory.get());
    Address addr = 0;
    if (host - memory < TOTAL_MEM_SIZE) {
        addr = static_cast<Address>(host - memory);
    } else {
        const auto it = state.external_mapping.lower_bound(host);
        if (it == state.external_mapping.end() || host - it->first >= it->second.size)
            return std::nullopt;
        addr = static_cast<Address>(host - it->first + it->second.address);
    }
    // In page table mode every view of shared memory has the same host address
    std::optional<Address> found;
    for_each_view(state, addr, size, [&](uint64_t view, uint64_t view_size) {
        if (view_size == size && check(state, static_cast<Address>(view), size))
            found = static_cast<Address>(view);
        return !found && state.use_page_table;
    });
    return found;
}

bool read_guest_at(void *dst, const uint8_t *address, uint32_t size) {
    MemState *const state = fault_state;
    if (!state)
        return false;
    const std::optional<Address> addr = find_guest_address(*state, address, size, is_valid_addr_len);
    return addr && read_guest(*state, dst, *addr, size);
}

bool write_guest_at(uint8_t *address, const void *src, uint32_t size) {
    MemState *const state = fault_state;
    if (!state)
        return false;
    const std::optional<Address> addr = find_guest_address(*state, address, size, is_writable_addr_len);
    return addr && write_guest(*state, *addr, src, size);
}

void end_protections(MemState &state, Address addr, uint32_t size) {
    while (true) {
        ProtectSegmentTrees::node_type ended;
        Address vaddr = 0;
        bool write = false;
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            const HitProtection hit = find_protection(state, addr, size, true);
            if (hit.it == state.protect_tree.end())
                return;
            // The read of an access comes first, and only one with no access faults on it
            write = hit.it->second.perm != MemPerm::None;
            vaddr = hit.vaddr;
            ended = end_protection(state, hit.it, vaddr, write);
        }
        run_resolves(ended, vaddr, write);
    }
}

bool add_protect(MemState &state, Address addr, const uint32_t size, const MemPerm perm, const ProtectCallback &callback, const ProtectResolveCallback &resolve) {
    // An empty range protects nothing
    if (size == 0)
        return true;
    const std::lock_guard<std::mutex> lock(state.mutex);
    ProtectSegmentInfo protect(size, perm);
    align_to_page(addr, protect.size);

    ProtectBlockInfo block;
    // All the pages it holds, which tell remove_protect the parts it reaches into
    block.size = protect.size;
    block.callback = callback;
    block.resolve = resolve;

    protect.blocks.emplace(addr, std::move(block));

    // Every protection it overlaps merges into it. The tree goes from the highest protection down.
    Address start = addr;
    Address last = addr + protect.size - 1;
    auto it = state.protect_tree.lower_bound(last);
    while (it != state.protect_tree.end() && it->first + (it->second.size - 1) >= addr) {
        start = std::min(start, it->first);
        last = std::max(last, it->first + (it->second.size - 1));
        protect.blocks.merge(it->second.blocks); // transfer blocks to the new protect
        protect.perm = most_restrictive_perm(protect.perm, it->second.perm);
        it = state.protect_tree.erase(it);
    }
    protect.size = last - start + 1;

    const uint32_t protected_size = protect.size;
    state.protect_tree.emplace(start, std::move(protect));
    refresh_host_access(state, start, protected_size);
    return true;
}

// remove_protect with the lock held
static void remove_protect_inner(MemState &state, Address addr, uint32_t size) {
    if (size == 0)
        return;
    // A protection holds whole host pages, so the range goes out to them
    const Address begin = align_down(addr, state.host_page_size);
    const uint64_t end = align(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(state.host_page_size));

    // The tree goes from the highest protection down
    auto it = state.protect_tree.lower_bound(static_cast<Address>(end - 1));
    while (it != state.protect_tree.end() && static_cast<uint64_t>(it->first) + it->second.size > begin) {
        const Address protect_start = it->first;
        const uint64_t protect_end = static_cast<uint64_t>(protect_start) + it->second.size;
        const ProtectSegmentInfo protect = std::move(it->second);
        it = state.protect_tree.erase(it);

        // The parts of it outside the range stay, each with the blocks that reach into it
        const auto keep = [&](uint64_t part_start, uint64_t part_end) {
            if (part_start >= part_end)
                return;
            ProtectSegmentInfo part(static_cast<uint32_t>(part_end - part_start), protect.perm);
            for (const auto &[block_addr, block] : protect.blocks) {
                // Only what it holds of this part, so one that reaches into both parts isn't whole in each
                const uint64_t block_start = std::max<uint64_t>(block_addr, part_start);
                const uint64_t block_end = std::min(static_cast<uint64_t>(block_addr) + block.size, part_end);
                if (block_start >= block_end)
                    continue;
                ProtectBlockInfo kept = block;
                kept.size = static_cast<uint32_t>(block_end - block_start);
                part.blocks.emplace(static_cast<Address>(block_start), std::move(kept));
            }
            state.protect_tree.emplace(static_cast<Address>(part_start), std::move(part));
        };
        keep(protect_start, begin);
        keep(end, protect_end);
        // Only its part in the range opens, so the parts that stay are protected all along
        const Address open_start = std::max(protect_start, begin);
        refresh_host_access(state, open_start, std::min(protect_end, end) - open_start);
    }
}

void remove_protect(MemState &state, Address addr, uint32_t size) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    remove_protect_inner(state, addr, size);
}

bool is_protecting(MemState &state, Address addr) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.protect_tree.lower_bound(addr);
    return it != state.protect_tree.end() && addr < it->first + it->second.size;
}

// The view of shared memory that holds addr, or the end of the shares
static std::map<Address, std::shared_ptr<MemShare>>::const_iterator find_view(const MemState &state, Address addr) {
    const auto it = state.shares.upper_bound(addr);
    if (it == state.shares.begin() || addr - std::prev(it)->first >= std::prev(it)->second->size)
        return state.shares.end();
    return std::prev(it);
}

// The address whose place in the reservation holds the memory at addr in page table mode, when no
// external mapping does
static Address home_of(const MemState &state, Address addr) {
    const auto view = find_view(state, addr);
    return view == state.shares.end() ? addr : view->second->home + (addr - view->first);
}

// Points the page at addr, in all its views, to the host memory at target
static void set_page_memory(MemState &mem, Address addr, uint8_t *target) {
    for_each_view(mem, addr, GUEST_PAGE_SIZE, [&](uint64_t view, uint64_t) {
        const auto page = static_cast<uint32_t>(view / GUEST_PAGE_SIZE);
        // The guest address is added to an entry
        mem.page_table[page] = reinterpret_cast<uint8_t *>(reinterpret_cast<uintptr_t>(target) - view);
        update_jit_table(mem, page, 1);
        return true;
    });
}

// Gives the host all access to the host pages that hold the size bytes at start
static void open_host_pages(const MemState &mem, uint8_t *start, uint32_t size) {
    const auto begin = align_down(reinterpret_cast<uintptr_t>(start), static_cast<uintptr_t>(mem.host_page_size));
    const auto end = align(reinterpret_cast<uintptr_t>(start) + size, static_cast<uintptr_t>(mem.host_page_size));
    host_memory::protect(reinterpret_cast<uint8_t *>(begin), end - begin, MemPerm::ReadWrite);
}

void add_external_mapping(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr) {
    assert(size % GUEST_PAGE_SIZE == 0);
    if (!mem.use_page_table)
        return;

    // this is not thread write safe, but hopefully not other thread is busy copying while this happens
    for (uint32_t offset = 0; offset < size; offset += GUEST_PAGE_SIZE)
        memcpy(addr_ptr + offset, Ptr<uint8_t>(addr + offset).get(mem), GUEST_PAGE_SIZE);

    const std::lock_guard<std::mutex> lock(mem.mutex);
    for (uint32_t offset = 0; offset < size; offset += GUEST_PAGE_SIZE)
        set_page_memory(mem, addr + offset, addr_ptr + offset);
    mem.external_mapping[std::bit_cast<uintptr_t>(addr_ptr)] = { addr, size };
    // The protections hold for the new memory
    refresh_host_access(mem, addr, size);

    // Close the original memory, only its host pages that are all in the mapping, so the memory next
    // to it stays open on a host with pages over 4 KiB
    const Address home = home_of(mem, addr);
    const uint64_t closed_start = align(static_cast<uint64_t>(home), static_cast<uint64_t>(mem.host_page_size));
    const uint64_t closed_end = align_down(static_cast<uint64_t>(home) + size, static_cast<uint64_t>(mem.host_page_size));
    if (closed_start < closed_end)
        host_memory::protect(&mem.memory[closed_start], closed_end - closed_start, MemPerm::None);
}

void remove_external_mapping(MemState &mem, uint8_t *addr_ptr, uint32_t size) {
    const std::lock_guard<std::mutex> lock(mem.mutex);
    if (!mem.use_page_table) {
        // End the protections on this range. Their parts outside it stay.
        remove_protect_inner(mem, static_cast<Address>(addr_ptr - mem.memory.get()), size);
        return;
    }

    const auto it = mem.external_mapping.find(std::bit_cast<uintptr_t>(addr_ptr));
    assert(it != mem.external_mapping.end());
    const MemExternalMapping mapping = it->second;
    mem.external_mapping.erase(it);
    remove_protect_inner(mem, mapping.address, mapping.size);

    // Copy back and reset the page table. Both memories are open now, so the copy takes no fault, and
    // with the lock held read_guest and write_guest don't see the pages half moved. The protections of
    // other views end for the external memory, which goes back to its owner.
    // this is not thread write safe, but hopefully not other thread is busy copying while this happens
    uint8_t *const home = &mem.memory[home_of(mem, mapping.address)];
    open_host_pages(mem, addr_ptr, mapping.size);
    open_host_pages(mem, home, mapping.size);
    for (uint32_t offset = 0; offset < mapping.size; offset += GUEST_PAGE_SIZE) {
        // Another mapping may have taken the page, by another view, and has its contents then
        if (Ptr<uint8_t>(mapping.address + offset).get(mem) != addr_ptr + offset)
            continue;
        memcpy(home + offset, addr_ptr + offset, GUEST_PAGE_SIZE);
        set_page_memory(mem, mapping.address + offset, home + offset);
    }
    refresh_host_access(mem, mapping.address, mapping.size, true);
}

uint8_t *external_memory_at(MemState &mem, Address addr, uint32_t size) {
    const std::lock_guard<std::mutex> lock(mem.mutex);
    if (!mem.use_page_table || size == 0)
        return nullptr;
    uint8_t *const start = Ptr<uint8_t>(addr).get(mem);
    const auto start_value = std::bit_cast<uintptr_t>(start);
    const auto it = mem.external_mapping.lower_bound(start_value);
    if (it == mem.external_mapping.end() || start_value + size > it->first + it->second.size)
        return nullptr;
    // All of it, also when a later mapping took some of its pages
    for (uint32_t offset = 0; offset < size; offset += GUEST_PAGE_SIZE) {
        if (Ptr<uint8_t>(addr + offset).get(mem) != start + offset)
            return nullptr;
    }
    return start;
}

bool alias_moves_memory(MemState &state, Address original) {
#ifdef __APPLE__
    return false;
#else
    const std::lock_guard<std::mutex> lock(state.mutex);
    return !state.use_page_table && can_share_pages && find_view(state, original) == state.shares.end();
#endif
}

// Whether the size bytes at both addresses can show the same memory, with the lock held
static bool can_alias(const MemState &state, Address original, uint32_t size, Address alias) {
    if (state.use_page_table)
        return true;
    if (!can_share_pages)
        return false;
    if ((original | alias | size) % state.host_page_size == 0)
        return true;
    // The memory next to it is in the same host pages, so they can't show elsewhere
    LOG_WARN_ONCE("Memory of 0x{:X} bytes at 0x{:X} can't show twice with host pages of 0x{:X} bytes", size, original, state.host_page_size);
    return false;
}

// The shared memory whose first view is the size bytes at original, which becomes one when it isn't yet, or
// null when the host can't, with the lock held
static std::shared_ptr<MemShare> share_memory(MemState &state, Address original, uint32_t size) {
    if (const auto known = state.shares.find(original); known != state.shares.end()) {
        assert(known->second->size == size);
        return known->second;
    }
    auto share = std::make_shared<MemShare>();
    share->size = size;
    share->home = original;
    share->views = { original };
    if (!state.use_page_table) {
        // Other threads may use the memory meanwhile. A write waits for the lock in the fault handler.
        share->pages = std::make_unique<host_memory::SharedPages>();
        const bool created = share->pages->create(&state.memory[original], size);
        refresh_host_access(state, original, size, true);
        if (!created) {
            LOG_WARN_ONCE("The host can't show memory at two addresses");
            return nullptr;
        }
    }
    state.shares.emplace(original, share);
    return share;
}

std::vector<Address> other_views(MemState &state, Address addr) {
    std::vector<Address> views;
    if (share_count.load(std::memory_order_relaxed) == 0)
        return views;
    const std::lock_guard<std::mutex> lock(state.mutex);
    for_each_view(state, addr, 1, [&](uint64_t view, uint64_t) {
        if (view != addr)
            views.push_back(static_cast<Address>(view));
        return true;
    });
    return views;
}

void prepare_alias(MemState &state, Address original, uint32_t size) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    // A later try must not move the memory once its user counts on the address
    if (can_alias(state, original, size, original) && !share_memory(state, original, size))
        can_share_pages = false;
}

void check_shared_memory(const std::function<bool(void *, size_t)> &usable) {
#ifndef __APPLE__
    constexpr size_t size = KiB(64);
    uint8_t *const memory = host_memory::reserve(size);
    if (!memory)
        return;
    bool ok = true;
    {
        host_memory::SharedPages pages;
        // Without such pages at all, alias_memory finds that out by itself
        if (host_memory::commit(memory, size) && pages.create(memory, size) && host_memory::protect(memory, size, MemPerm::ReadWrite))
            ok = usable(memory, size);
    }
    host_memory::release(memory, size);
    can_share_pages = ok;
#endif
}

bool alias_memory(MemState &state, Address original, uint32_t size, Address alias) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    if (!can_alias(state, original, size, alias))
        return false;
    const std::shared_ptr<MemShare> share = share_memory(state, original, size);
    if (!share || (!state.use_page_table && !share->pages->map_view(&state.memory[alias])))
        return false;
    share->views.push_back(alias);
    state.shares.emplace(alias, share);
    if (state.use_page_table) {
        for (uint32_t offset = 0; offset < size; offset += GUEST_PAGE_SIZE)
            set_page_memory(state, original + offset, Ptr<uint8_t>(original + offset).get(state));
    }
    return true;
}

// Takes the view of shared memory at base away. The others keep the memory, and the range is like one
// with no memory after.
static void drop_view(MemState &state, Address base) {
    const std::shared_ptr<MemShare> share = std::move(state.shares.extract(base).mapped());
    std::erase(share->views, base);
    if (!state.use_page_table) {
        host_memory::SharedPages::unmap_view(&state.memory[base], share->size);
    } else {
        const auto is_mapped = [&](Address view) { return (state.pages[view / GUEST_PAGE_SIZE].load() & PAGE_PERM_MASK) != 0; };
        if (share->home == base && !share->views.empty()) {
            // Another view takes the memory over, one that is still in use when there is one
            const auto used = std::ranges::find_if(share->views, is_mapped);
            share->home = used == share->views.end() ? share->views.front() : *used;
            // Its place in the reservation has no memory of its own yet
            const Address commit_start = align_down(share->home, state.host_page_size);
            const uint64_t commit_end = align(static_cast<uint64_t>(share->home) + share->size, static_cast<uint64_t>(state.host_page_size));
            host_memory::commit(&state.memory[commit_start], commit_end - commit_start);
            open_host_pages(state, &state.memory[base], share->size);
            for (uint32_t offset = 0; offset < share->size; offset += GUEST_PAGE_SIZE) {
                uint8_t *const old_memory = &state.memory[base + offset];
                // An external mapping keeps the page
                if (Ptr<uint8_t>(share->home + offset).get(state) != old_memory)
                    continue;
                uint8_t *const new_memory = &state.memory[share->home + offset];
                if (used != share->views.end())
                    memcpy(new_memory, old_memory, GUEST_PAGE_SIZE);
                set_page_memory(state, share->home + offset, new_memory);
            }
        }
        // An external mapping made by this view goes on by another one
        for (auto &[external, mapping] : state.external_mapping) {
            if (mapping.address - base < share->size && !share->views.empty())
                mapping.address = share->views.front() + (mapping.address - base);
        }
        const uint32_t first = base / GUEST_PAGE_SIZE;
        std::fill_n(&state.page_table[first], share->size / GUEST_PAGE_SIZE, state.memory.get());
        update_jit_table(state, first, share->size / GUEST_PAGE_SIZE);
    }
    // The protections made by this view don't hold for the others anymore
    if (!share->views.empty())
        refresh_host_access(state, share->views.front(), share->size, true);
}

// Allocates size bytes, for Vita3K itself, at a multiple of alignment, where 0 is any page,
// and maps them to the guest
Address alloc(MemState &state, uint32_t size, std::string_view name, uint32_t alignment) {
    Address addr = allocate(state, emulator_memory_start, emulator_memory_end - emulator_memory_start, size, alignment, name);
    // More than that is anywhere the app doesn't have a block yet
    if (!addr)
        addr = allocate(state, user_main_memory_start, emulator_memory_end - user_main_memory_start, size, alignment, name);
    if (addr)
        map_to_guest(state, addr, size, MemPerm::ReadWrite);
    return addr;
}

Address allocate_at(MemState &state, Address address, uint32_t size, std::string_view name) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    return allocate_at_locked(state, address, size, name);
}

Address allocate_at_locked(MemState &state, Address address, uint32_t size, std::string_view name, bool has_memory) {
    const uint32_t wanted_page = address / GUEST_PAGE_SIZE;
    // Not past the end of the address space
    const uint64_t end = static_cast<uint64_t>(address) + size;
    if (end > (UINT64_C(1) << 32))
        return 0;
    const auto page_count = static_cast<uint32_t>((end + GUEST_PAGE_SIZE - 1) / GUEST_PAGE_SIZE - wanted_page);
    const Address addr = alloc_inner(state, wanted_page, page_count, name, has_memory);
    return addr ? address : 0;
}

std::pair<Address, uint32_t> free_range_locked(const MemState &state, Address base, Address end) {
    const uint32_t end_page = end / GUEST_PAGE_SIZE + (end % GUEST_PAGE_SIZE != 0);
    const auto [first, last] = state.allocator.free_run(base / GUEST_PAGE_SIZE, end_page);
    return { first * GUEST_PAGE_SIZE, (last - first) * GUEST_PAGE_SIZE };
}

// The lowest address in the range_size bytes from base of size free bytes that is a multiple of
// alignment, a power of two, and of a page, or 0
static Address find_free(const MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment) {
    const auto page_count = static_cast<uint32_t>(align(static_cast<uint64_t>(size), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE);
    // Only whole pages inside the range count, and the alignment is at least one page
    const uint64_t first_page = align(static_cast<uint64_t>(base), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE;
    const uint64_t end_page = (static_cast<uint64_t>(base) + range_size) / GUEST_PAGE_SIZE;
    if (page_count == 0 || end_page <= first_page)
        return 0;
    const auto page_align = static_cast<uint32_t>(std::max<uint64_t>(align(static_cast<uint64_t>(alignment), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE, 1));
    const int page_num = state.allocator.find_aligned(static_cast<uint32_t>(first_page), static_cast<uint32_t>(end_page), page_count, page_align);
    return page_num < 0 ? 0 : static_cast<Address>(page_num) * GUEST_PAGE_SIZE;
}

Address allocate(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, std::string_view name) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const Address addr = find_free(state, base, range_size, size, alignment);
    if (!addr)
        return 0;
    return alloc_inner(state, addr / GUEST_PAGE_SIZE, static_cast<uint32_t>(align(static_cast<uint64_t>(size), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE), name);
}

// The pages that hold any of the size bytes at address, as the first one and their count
static std::pair<uint32_t, uint32_t> pages_of(Address address, uint32_t size) {
    const uint32_t first = address / GUEST_PAGE_SIZE;
    const auto end = static_cast<uint32_t>((static_cast<uint64_t>(address) + size + GUEST_PAGE_SIZE - 1) / GUEST_PAGE_SIZE);
    return { first, end - first };
}

void map_to_guest(MemState &state, Address address, uint32_t size, MemPerm perm, uint8_t flags) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto [first, count] = pages_of(address, size);
    assert(state.allocator.free_slot_count(first, first + count) == 0);
    set_guest_perm(state, first, count, perm, flags);
    refresh_host_access(state, address, size);
}

void allow_guest(MemState &state, Address address, uint32_t size, bool store, bool execute) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto [first, count] = pages_of(address, size);
    for (uint32_t page = first; page < first + count; page++) {
        uint8_t bits = state.pages[page].load();
        if (!(bits & PAGE_PERM_MASK))
            continue;
        // A page that already takes stores keeps what kernel calls may do with it
        if (store && (bits & PAGE_STORE_FAULTS))
            bits = (bits & ~PAGE_STORE_FAULTS) | static_cast<uint8_t>(MemPerm::ReadWrite);
        if (execute)
            bits &= ~PAGE_NO_EXECUTE;
        state.pages[page].store(bits);
    }
    access_version.fetch_add(1, std::memory_order_release);
    update_jit_table(state, first, count);
    refresh_host_access(state, address, size);
}

void unmap_from_guest(MemState &state, Address address, uint32_t size) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto [first, count] = pages_of(address, size);
    assert(state.allocator.free_slot_count(first, first + count) == 0);
    set_guest_perm(state, first, count, MemPerm::None, 0);
    refresh_host_access(state, address, size, true);
}

void deallocate(MemState &state, Address address) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const uint32_t page_num = address / GUEST_PAGE_SIZE;
    assert(page_num >= 0);

    AllocMemPage &page = state.alloc_table[page_num];
    if (!page.allocated) {
        LOG_CRITICAL("Freeing unallocated page");
    }
    page.allocated = 0;

    state.allocator.free(page_num, page.size);
    set_guest_perm(state, page_num, page.size, MemPerm::None, 0);
    if (PAGE_NAME_TRACKING) {
        state.page_name_map.erase(page_num);
    }

#ifdef TRACY_ENABLE
    if (TracyIsConnected) {
        TracyFreeN(reinterpret_cast<void *>(static_cast<uintptr_t>(page_num) * GUEST_PAGE_SIZE), guest_memory_pool_name);
        const uint32_t total_allocated = (state.allocator.max_offset - state.allocator.free_slot_count(0, state.allocator.max_offset)) * GUEST_PAGE_SIZE;
        TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);
        TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_allocated));
    }
#endif

    const Address region_start = page_num * GUEST_PAGE_SIZE;
    const Address region_end = region_start + page.size * GUEST_PAGE_SIZE;
    for (auto view = state.shares.lower_bound(region_start); view != state.shares.end() && view->first - region_start < region_end - region_start; view = state.shares.lower_bound(region_start))
        drop_view(state, view->first);

    Address host_page = align_down(region_start, state.host_page_size);
    Address batch_start = 0;
    uint32_t batch_size = 0;

    while (host_page < region_end) {
        Address host_page_end = host_page + state.host_page_size;
        uint32_t first_guest = host_page / GUEST_PAGE_SIZE;
        uint32_t last_guest = host_page_end / GUEST_PAGE_SIZE;

        if (state.allocator.free_slot_count(first_guest, last_guest) == (last_guest - first_guest)) {
            if (batch_size == 0)
                batch_start = host_page;
            batch_size += state.host_page_size;
        } else {
            if (batch_size > 0)
                host_memory::decommit(&state.memory[batch_start], batch_size);
            batch_size = 0;
            // A host page left with no mapped page takes no access from now on
            refresh_host_access(state, host_page, state.host_page_size, true);
        }
        host_page = host_page_end;
    }

    if (batch_size > 0)
        host_memory::decommit(&state.memory[batch_start], batch_size);
}

uint32_t mem_available(MemState &state) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    return state.allocator.free_slot_count(0, state.allocator.max_offset) * GUEST_PAGE_SIZE;
}

bool next_allocation(MemState &state, Address from, MemAllocation &allocation) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    // No memory before a game starts and after it ends
    if (!state.alloc_table)
        return false;
    const auto page_count = static_cast<uint32_t>(TOTAL_MEM_SIZE / GUEST_PAGE_SIZE);
    for (uint32_t page = from / GUEST_PAGE_SIZE + (from % GUEST_PAGE_SIZE != 0); page < page_count; page++) {
        if (!state.alloc_table[page].allocated)
            continue;
        allocation.address = page * GUEST_PAGE_SIZE;
        allocation.size = state.alloc_table[page].size * GUEST_PAGE_SIZE;
        const auto name = state.page_name_map.find(page);
        allocation.name = name == state.page_name_map.end() ? std::string() : name->second;
        return true;
    }
    return false;
}

void deinit_mem(MemState &state) {
    // Only when no later init took the handler
    MemState *served = &state;
    fault_state.compare_exchange_strong(served, nullptr);
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.protect_tree.clear();
    state.shares.clear();
    can_share_pages = true;

    state.memory.reset();
    state.alloc_table.reset();
    state.allocator.reset();
    state.pages.reset();
    access_version.fetch_add(1, std::memory_order_release);
    state.page_name_map.clear();
    state.page_table.reset();
    state.jit_page_table.reset();
    state.external_mapping.clear();
    state.use_page_table = false;
    state.host_page_size = 0;
}

#ifdef _WIN32

static LONG WINAPI exception_handler(PEXCEPTION_POINTERS pExp) noexcept {
    if (pExp->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && IsDebuggerPresent()) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto ptr = reinterpret_cast<uint8_t *>(pExp->ExceptionRecord->ExceptionInformation[1]);
    const bool is_writing = pExp->ExceptionRecord->ExceptionInformation[0] == 1;
    const bool is_executing = pExp->ExceptionRecord->ExceptionInformation[0] == 8;

    MemState *const state = fault_state;
    if (state && pExp->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && !is_executing) {
        if (handle_access_violation(*state, ptr, is_writing)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

static void install_fault_handler() {
    if (!AddVectoredExceptionHandler(1, exception_handler)) {
        LOG_CRITICAL("Failed to register an exception handler");
    }
}

#else

static void signal_handler(int sig, siginfo_t *info, void *uct) noexcept {
    auto context = static_cast<ucontext_t *>(uct);

#ifdef __aarch64__
#ifdef __APPLE__
    const uint32_t esr = context->uc_mcontext->__es.__esr;
#else
    _aarch64_ctx *ctx = reinterpret_cast<_aarch64_ctx *>(context->uc_mcontext.__reserved);
    // get the ESR register
    while (ctx->magic != ESR_MAGIC) {
        if (ctx->magic == 0)
            [[unlikely]]
            raise(SIGTRAP);
        else
            [[likely]]
            ctx = reinterpret_cast<_aarch64_ctx *>(reinterpret_cast<uint8_t *>(ctx) + ctx->size);
    }

    const uint64_t esr = reinterpret_cast<esr_context *>(ctx)->esr;
#endif
    // https://developer.arm.com/documentation/ddi0595/2021-03/AArch64-Registers/ESR-EL1--Exception-Syndrome-Register--EL1-
    const uint32_t exception_class = static_cast<uint32_t>(esr) >> 26;
    const bool is_executing = (exception_class == 0b100000) || (exception_class == 0b100001);
    const bool is_data_abort = (exception_class == 0b100100) || (exception_class == 0b100101);
    const bool is_writing = is_data_abort && (esr & (1 << 6));
#else
#ifdef __APPLE__
    const uint64_t err = context->uc_mcontext->__es.__err;
#else
    const uint64_t err = context->uc_mcontext.gregs[REG_ERR];
#endif
    const bool is_executing = err & 0x10;
    const bool is_writing = err & 0x2;
#endif

    MemState *const state = fault_state;
    if (state && !is_executing) {
        if (handle_access_violation(*state, reinterpret_cast<uint8_t *>(info->si_addr), is_writing)) {
            return;
        }
    }

    LOG_CRITICAL("Unhandled access to 0x{:X}", reinterpret_cast<uintptr_t>(info->si_addr));
    raise(SIGTRAP);
    return;
}

static void install_fault_handler() {
    struct sigaction sa;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = signal_handler;
    if (sigaction(SIGSEGV, &sa, nullptr) == -1) {
        LOG_CRITICAL("Failed to register an exception handler");
    }
#ifdef __APPLE__
    // When accessing memory region which is PROT_NONE on macOS, it is raising SIGBUS not SIGSEGV.
    // So apply same signal handler to SIGBUS
    if (sigaction(SIGBUS, &sa, nullptr) == -1) {
        LOG_CRITICAL("Failed to register an exception handler to SIGBUS");
    }
#endif
}

#endif
