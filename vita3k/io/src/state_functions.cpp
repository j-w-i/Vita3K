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

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <io.h>
#else
#define _FILE_OFFSET_BITS 64
#include <cstdio>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <io/state.h>
#include <mem/functions.h>
#include <mem/host_access.h>

#include <algorithm>
#include <cerrno>
#include <limits>
#include <vector>

static const uint32_t page_size = []() -> uint32_t {
#ifdef _WIN32
    SYSTEM_INFO system_info = {};
    GetSystemInfo(&system_info);
    return system_info.dwPageSize;
#else
    return static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
#endif
}();

static void touch_input_byte(volatile uint8_t *input_addr, size_t index) {
    notify_write_access(const_cast<uint8_t *>(input_addr + index));
    const uint8_t value = input_addr[index];
    input_addr[index] = value;
}

// Whether a host call failed because it can't access the memory it was given
static bool memory_refused() {
#ifdef _WIN32
    // The runtime has no errno for it
    unsigned long error = 0;
    _get_doserrno(&error);
    if (error == ERROR_NOACCESS)
        return true;
#endif
    return errno == EFAULT;
}

// Moves size bytes at offset of the host file with transfer, which can stop short. A host call doesn't wait
// for guest memory that is protected or on its way to another place, so transfer_copy, which moves the bytes
// through a buffer, goes on from there.
template <typename Transfer, typename TransferCopy>
static SceOff transfer_all(const SceSize size, const SceOff offset, const Transfer &transfer, const TransferCopy &transfer_copy) {
    // The most bytes a host call takes everywhere
    constexpr SceSize step_max = 0x40000000;
    constexpr SceSize copy_max = 0x100000;
    SceOff done = 0;
    while (done < size) {
        const auto step = static_cast<SceSize>(std::min<SceOff>(size - done, step_max));
        SceOff moved = transfer(done, step, offset + done);
        if (moved < 0 && memory_refused()) {
            std::vector<uint8_t> copy(std::min<SceSize>(step, copy_max));
            moved = transfer_copy(done, copy, offset + done);
        }
        if (moved < 0 && errno == EINTR)
            continue;
        if (moved < 0)
            return done > 0 ? done : -1;
        if (moved == 0)
            break;
        done += moved;
    }
    return done;
}

SceOff FileStats::read_at(void *data, const SceSize size, const SceOff offset) const {
    if (size == 0)
        return 0;
    // An offset past what the host can hold is past the end too, which isn't an error
    if (offset > std::numeric_limits<uint32_t>::max() && offset >= this->size())
        return 0;

    // Notify protected-memory callbacks before preserving each byte, then touch each page for host I/O.
    volatile uint8_t *input_addr = static_cast<volatile uint8_t *>(data);
    for (size_t i = 0; i < size; i += page_size)
        touch_input_byte(input_addr, i);
    touch_input_byte(input_addr, size - 1);

    const auto read = [this](uint8_t *to, const SceSize step, const SceOff at) -> SceOff {
#ifdef _WIN32
        // The host position is only used here and in write_at, under the lock of the file
        const int file = _fileno(get_file_pointer());
        return _lseeki64(file, at, SEEK_SET) < 0 ? -1 : _read(file, to, step);
#else
        return pread(fileno(get_file_pointer()), to, step, static_cast<off_t>(at));
#endif
    };
    uint8_t *const to = static_cast<uint8_t *>(data);
    return transfer_all(
        size, offset, [&](const SceOff done, const SceSize step, const SceOff at) { return read(to + done, step, at); },
        [&](const SceOff done, std::vector<uint8_t> &copy, const SceOff at) -> SceOff {
            const SceOff moved = read(copy.data(), static_cast<SceSize>(copy.size()), at);
            if (moved <= 0 || write_guest_at(to + done, copy.data(), static_cast<uint32_t>(moved)))
                return moved;
            errno = EFAULT;
            return -1;
        });
}

SceOff FileStats::write_at(const void *data, const SceSize size, const SceOff offset) const {
    const auto write = [this](const uint8_t *from, const SceSize step, const SceOff at) -> SceOff {
#ifdef _WIN32
        const int file = _fileno(get_file_pointer());
        return _lseeki64(file, at, SEEK_SET) < 0 ? -1 : _write(file, from, step);
#else
        return pwrite(fileno(get_file_pointer()), from, step, static_cast<off_t>(at));
#endif
    };
    const uint8_t *const from = static_cast<const uint8_t *>(data);
    return transfer_all(
        size, offset, [&](const SceOff done, const SceSize step, const SceOff at) { return write(from + done, step, at); },
        [&](const SceOff done, std::vector<uint8_t> &copy, const SceOff at) -> SceOff {
            if (read_guest_at(copy.data(), from + done, static_cast<uint32_t>(copy.size())))
                return write(copy.data(), static_cast<SceSize>(copy.size()), at);
            errno = EFAULT;
            return -1;
        });
}

SceOff FileStats::size() const {
#ifdef _WIN32
    return _filelengthi64(_fileno(get_file_pointer()));
#else
    struct ::stat entry;
    return fstat(fileno(get_file_pointer()), &entry) == 0 ? static_cast<SceOff>(entry.st_size) : -1;
#endif
}

int FileStats::truncate(const SceOff size) const {
#ifdef _WIN32
    return _chsize_s(_fileno(get_file_pointer()), size);
#else
    return ftruncate(fileno(get_file_pointer()), size);
#endif
}

int FileStats::sync() const {
#ifdef _WIN32
    return _commit(_fileno(get_file_pointer()));
#else
    return fsync(fileno(get_file_pointer()));
#endif
}

bool FileStats::seek(const SceOff offset, const SceIoSeekMode seek_mode) {
    SceOff base = 0;
    if (seek_mode == SCE_SEEK_CUR)
        base = position;
    else if (seek_mode == SCE_SEEK_END)
        base = size();
    constexpr SceOff offset_end = std::numeric_limits<SceOff>::max();
    // The base is never below 0, so only the upper end can overflow
    if (base < 0 || (offset > 0 && base >= offset_end - offset) || base + offset < 0)
        return false;
    position = base + offset;
    return true;
}
