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

#include <util/log.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <mach/mach_vm.h>
#elif defined(__ANDROID__)
#include <android/sharedmem.h>
#endif
#endif

namespace host_memory {

// Only a hint, the OS chooses the address when it can't use it
static void *const PREFERRED_ADDRESS = reinterpret_cast<void *>(1ULL << 34);

#ifdef _WIN32

static std::string get_error_msg() {
    return std::system_category().message(GetLastError());
}

// The calls for placeholders came with Windows 10 1803, so they are looked up, and an older SDK
// doesn't have their flags
constexpr ULONG RESERVE_PLACEHOLDER = 0x00040000;
constexpr ULONG REPLACE_PLACEHOLDER = 0x00004000;
constexpr ULONG PRESERVE_PLACEHOLDER = 0x00000002;
constexpr ULONG COALESCE_PLACEHOLDERS = 0x00000001;

struct PlaceholderApi {
    using VirtualAlloc2Func = PVOID(WINAPI *)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
    using MapViewOfFile3Func = PVOID(WINAPI *)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
    using UnmapViewOfFile2Func = BOOL(WINAPI *)(HANDLE, PVOID, ULONG);

    VirtualAlloc2Func virtual_alloc = nullptr;
    MapViewOfFile3Func map_view = nullptr;
    UnmapViewOfFile2Func unmap_view = nullptr;

    PlaceholderApi() {
        const HMODULE module = GetModuleHandleW(L"kernelbase.dll");
        if (!module)
            return;
        virtual_alloc = reinterpret_cast<VirtualAlloc2Func>(reinterpret_cast<void *>(GetProcAddress(module, "VirtualAlloc2")));
        map_view = reinterpret_cast<MapViewOfFile3Func>(reinterpret_cast<void *>(GetProcAddress(module, "MapViewOfFile3")));
        unmap_view = reinterpret_cast<UnmapViewOfFile2Func>(reinterpret_cast<void *>(GetProcAddress(module, "UnmapViewOfFile2")));
    }

    explicit operator bool() const { return virtual_alloc && map_view && unmap_view; }
};

static const PlaceholderApi &placeholder_api() {
    static const PlaceholderApi api;
    return api;
}

// Makes a placeholder reserved memory again
static bool reserve_placeholder(uint8_t *start, size_t size) {
    return placeholder_api().virtual_alloc(GetCurrentProcess(), start, size, MEM_RESERVE | REPLACE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0) != nullptr;
}

// Calls function for each part of the range that is in one allocation, since the calls below take no
// more than that. Views split the reservation, so it is one allocation until the first one.
template <typename F>
static bool for_each_allocation(uint8_t *start, size_t size, F function) {
    uint8_t *const end = start + size;
    bool ok = true;
    while (start < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(start, &info, sizeof(info)))
            return false;
        const void *const allocation = info.AllocationBase;
        uint8_t *part_end = start;
        do {
            part_end = static_cast<uint8_t *>(info.BaseAddress) + info.RegionSize;
        } while (part_end < end && VirtualQuery(part_end, &info, sizeof(info)) && info.AllocationBase == allocation);
        part_end = std::min(part_end, end);
        ok &= function(start, static_cast<size_t>(part_end - start));
        start = part_end;
    }
    return ok;
}

uint32_t page_size() {
    SYSTEM_INFO system_info = {};
    GetSystemInfo(&system_info);
    return system_info.dwPageSize;
}

uint8_t *reserve(size_t size) {
    // Memory reserved over a placeholder can give a part of itself back as one, which a view then takes
    if (const PlaceholderApi &api = placeholder_api()) {
        void *memory = api.virtual_alloc(GetCurrentProcess(), PREFERRED_ADDRESS, size, MEM_RESERVE | RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
        if (!memory)
            memory = api.virtual_alloc(GetCurrentProcess(), nullptr, size, MEM_RESERVE | RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
        if (memory) {
            if (reserve_placeholder(static_cast<uint8_t *>(memory), size))
                return static_cast<uint8_t *>(memory);
            VirtualFree(memory, 0, MEM_RELEASE);
        }
    }
    void *memory = VirtualAlloc(PREFERRED_ADDRESS, size, MEM_RESERVE, PAGE_NOACCESS);
    if (!memory)
        memory = VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
    if (!memory)
        LOG_CRITICAL("VirtualAlloc failed: {}", get_error_msg());
    return static_cast<uint8_t *>(memory);
}

void release(uint8_t *memory, size_t size) {
    for_each_allocation(memory, size, [](uint8_t *start, size_t) {
        MEMORY_BASIC_INFORMATION info{};
        VirtualQuery(start, &info, sizeof(info));
        if (info.State == MEM_FREE)
            return true;
        const BOOL ret = info.Type == MEM_MAPPED ? UnmapViewOfFile(info.AllocationBase) : VirtualFree(info.AllocationBase, 0, MEM_RELEASE);
        LOG_CRITICAL_IF(!ret, "Releasing the guest memory failed: {}", get_error_msg());
        return true;
    });
}

bool commit(uint8_t *start, size_t size) {
    return for_each_allocation(start, size, [](uint8_t *part, size_t part_size) {
        const void *const ret = VirtualAlloc(part, part_size, MEM_COMMIT, PAGE_READWRITE);
        LOG_CRITICAL_IF(!ret, "VirtualAlloc failed: {}", get_error_msg());
        return ret != nullptr;
    });
}

void decommit(uint8_t *start, size_t size) {
    for_each_allocation(start, size, [](uint8_t *part, size_t part_size) {
        const BOOL ret = VirtualFree(part, part_size, MEM_DECOMMIT);
        LOG_CRITICAL_IF(!ret, "VirtualFree failed: {}", get_error_msg());
        return ret != FALSE;
    });
}

bool protect(uint8_t *start, size_t size, MemPerm perm) {
    const DWORD protection = perm == MemPerm::None ? PAGE_NOACCESS : perm == MemPerm::ReadOnly ? PAGE_READONLY
                                                                                               : PAGE_READWRITE;
    const auto protect_part = [protection](uint8_t *part, size_t part_size) {
        DWORD old_protect = 0;
        return VirtualProtect(part, part_size, protection, &old_protect) != FALSE;
    };
    // Nearly every range is in one allocation, so the parts are only looked for when the whole fails
    if (protect_part(start, size))
        return true;
    const bool ok = for_each_allocation(start, size, protect_part);
    LOG_CRITICAL_IF(!ok, "VirtualProtect failed: {}", get_error_msg());
    return ok;
}

SharedPages::~SharedPages() {
    // The views keep the pages until they are gone
    if (section)
        CloseHandle(section);
}

// Makes reserved or committed memory, which is lost, one placeholder. When the host can't, the parts it
// did get to are reserved again.
static bool make_placeholder(uint8_t *start, size_t size) {
    // A view that is gone leaves an allocation of its own, so the range can be in several
    std::vector<std::pair<uint8_t *, size_t>> parts;
    const bool ok = for_each_allocation(start, size, [&](uint8_t *part, size_t part_size) {
        // Part of a reservation only goes back to a placeholder with Windows' newer memory manager, so
        // this fails, and changes nothing, where it doesn't
        if (!VirtualFree(part, part_size, MEM_RELEASE | PRESERVE_PLACEHOLDER))
            return false;
        parts.emplace_back(part, part_size);
        return true;
    });
    // Only two or more join
    if (ok && (parts.size() == 1 || VirtualFree(start, size, MEM_RELEASE | COALESCE_PLACEHOLDERS)))
        return true;
    for (const auto &[part, part_size] : parts)
        LOG_CRITICAL_IF(!reserve_placeholder(part, part_size), "VirtualAlloc2 failed: {}", get_error_msg());
    return false;
}

// Whether all the pages have memory
static bool is_committed(uint8_t *start, size_t size) {
    uint8_t *const end = start + size;
    while (start < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(start, &info, sizeof(info)) || info.State != MEM_COMMIT)
            return false;
        start = static_cast<uint8_t *>(info.BaseAddress) + info.RegionSize;
    }
    return true;
}

// Shows the section at reserved or committed memory, which is lost. Leaves the memory reserved, or parts of
// it as they were, when the host can't.
static bool map_section(void *section, uint8_t *start, size_t size) {
    if (!make_placeholder(start, size))
        return false;
    if (placeholder_api().map_view(section, GetCurrentProcess(), start, 0, size, REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
        protect(start, size, MemPerm::None);
        return true;
    }
    LOG_ERROR("MapViewOfFile3 failed: {}", get_error_msg());
    LOG_CRITICAL_IF(!reserve_placeholder(start, size), "VirtualAlloc2 failed: {}", get_error_msg());
    return false;
}

bool SharedPages::create(uint8_t *start, size_t new_size) {
    if (!placeholder_api())
        return false;
    size = new_size;
    section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(static_cast<uint64_t>(size) >> 32), static_cast<DWORD>(size), nullptr);
    if (!section)
        return false;
    protect(start, size, MemPerm::ReadOnly);
    // A view elsewhere takes the contents over
    void *const copy = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, size);
    if (!copy)
        return false;
    std::memcpy(copy, start, size);
    const bool mapped = map_section(section, start, size);
    // The placeholder calls can fail once the old pages are gone, and the contents go back then
    if (!mapped && !is_committed(start, size) && commit(start, size) && protect(start, size, MemPerm::ReadWrite))
        std::memcpy(start, copy, size);
    UnmapViewOfFile(copy);
    return mapped;
}

bool SharedPages::map_view(uint8_t *start) {
    return map_section(section, start, size);
}

void SharedPages::unmap_view(uint8_t *start, size_t size) {
    const bool ok = placeholder_api().unmap_view(GetCurrentProcess(), start, PRESERVE_PLACEHOLDER) && reserve_placeholder(start, size);
    LOG_CRITICAL_IF(!ok, "Unmapping shared guest memory failed: {}", get_error_msg());
}

#else

static std::string get_error_msg() {
    return strerror(errno);
}

uint32_t page_size() {
    return static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
}

// Maps memory of its own with no access at address, or anywhere near it without MAP_FIXED
static uint8_t *map_reserved(void *address, size_t size, int extra_flags) {
    // http://man7.org/linux/man-pages/man2/mmap.2.html
    void *const memory = mmap(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | extra_flags, -1, 0);
    if (memory == MAP_FAILED) {
        LOG_CRITICAL("mmap failed {}", get_error_msg());
        return nullptr;
    }
    return static_cast<uint8_t *>(memory);
}

uint8_t *reserve(size_t size) {
    return map_reserved(PREFERRED_ADDRESS, size, 0);
}

void release(uint8_t *memory, size_t size) {
    munmap(memory, size);
}

bool commit(uint8_t *start, size_t size) {
    return protect(start, size, MemPerm::ReadWrite);
}

void decommit(uint8_t *start, size_t size) {
    protect(start, size, MemPerm::None);
    const int ret = madvise(start, size, MADV_DONTNEED);
    LOG_CRITICAL_IF(ret == -1, "madvise failed: {}", get_error_msg());
}

bool protect(uint8_t *start, size_t size, MemPerm perm) {
    const int ret = mprotect(start, size, (perm == MemPerm::None) ? PROT_NONE : ((perm == MemPerm::ReadOnly) ? PROT_READ : (PROT_READ | PROT_WRITE)));
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
    return ret != -1;
}

void SharedPages::unmap_view(uint8_t *start, size_t size) {
    // The same kind of memory as the rest of the reservation, so the OS joins them again
    map_reserved(start, size, MAP_FIXED);
}

#ifdef __APPLE__

SharedPages::~SharedPages() = default;

bool SharedPages::create(uint8_t *start, size_t new_size) {
    // Any pages can be shown again somewhere else
    source = start;
    size = new_size;
    return true;
}

bool SharedPages::map_view(uint8_t *start) {
    mach_vm_address_t target = reinterpret_cast<mach_vm_address_t>(start);
    vm_prot_t current_protection = VM_PROT_NONE;
    vm_prot_t max_protection = VM_PROT_NONE;
    const kern_return_t ret = mach_vm_remap(mach_task_self(), &target, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
        mach_task_self(), reinterpret_cast<mach_vm_address_t>(source), FALSE, &current_protection, &max_protection, VM_INHERIT_NONE);
    if (ret != KERN_SUCCESS) {
        LOG_ERROR("mach_vm_remap failed: {}", mach_error_string(ret));
        // What was there may be gone
        unmap_view(start, size);
        return false;
    }
    return protect(start, size, MemPerm::None);
}

#else

SharedPages::~SharedPages() {
    // The views keep the pages until they are gone
    if (fd != -1)
        close(fd);
}

#ifndef __ANDROID__
// Writes size bytes to the start of the file but leaves runs of zeros as holes, which take no memory
static bool write_contents(int fd, const uint8_t *data, size_t size) {
    constexpr size_t CHUNK = KiB(64);
    for (size_t offset = 0; offset < size;) {
        const uint8_t *const chunk = data + offset;
        const size_t count = std::min(CHUNK, size - offset);
        // All the same as the first byte, which is 0
        if (chunk[0] == 0 && std::memcmp(chunk, chunk + 1, count - 1) == 0) {
            offset += count;
            continue;
        }
        const ssize_t written = pwrite(fd, chunk, count, static_cast<off_t>(offset));
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return false;
        offset += written;
    }
    return true;
}
#endif

// Shows the file at the pages, in place of what is there. The change is one step for other threads.
static bool map_file(int fd, uint8_t *start, size_t size) {
    if (mmap(start, size, PROT_NONE, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED)
        return true;
    LOG_ERROR("mmap of shared guest memory failed: {}", get_error_msg());
    return false;
}

bool SharedPages::create(uint8_t *start, size_t new_size) {
    size = new_size;
#ifdef __ANDROID__
    fd = ASharedMemory_create("vita3k-shared", size);
    if (fd < 0) {
        fd = -1;
        return false;
    }
    // Old versions give a file that has no pwrite, so the contents go through a view
    protect(start, size, MemPerm::ReadOnly);
    void *const copy = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (copy == MAP_FAILED)
        return false;
    std::memcpy(copy, start, size);
    munmap(copy, size);
    return map_file(fd, start, size);
#else
    fd = memfd_create("vita3k-shared", MFD_CLOEXEC);
    if (fd == -1 || ftruncate(fd, static_cast<off_t>(size)) == -1) {
        LOG_ERROR("No shared memory for the guest: {}", get_error_msg());
        return false;
    }
    protect(start, size, MemPerm::ReadOnly);
    if (!write_contents(fd, start, size)) {
        LOG_ERROR("Filling shared guest memory failed: {}", get_error_msg());
        return false;
    }
    return map_file(fd, start, size);
#endif
}

bool SharedPages::map_view(uint8_t *start) {
    return map_file(fd, start, size);
}

#endif

#endif

} // namespace host_memory
