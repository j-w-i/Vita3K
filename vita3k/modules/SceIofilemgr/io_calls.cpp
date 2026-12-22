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

#include "io_calls.h"

#include <io/functions.h>
#include <io/io.h>
#include <kernel/state.h>
#include <kernel/sync_primitives.h>
#include <module/module.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <thread>
#include <utility>

int read_guest_path(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> path, const bool write, std::string &host) {
    if (!path)
        return 0;
    std::array<char, IO_PATH_COPY_MAX> buffer;
    const int length = strncpy_from_guest(emuenv.mem, buffer.data(), path.address(), IO_PATH_COPY_MAX);
    if (length < 0)
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (length == IO_PATH_COPY_MAX)
        return SCE_KERNEL_ERROR_NO_MEMORY;
    host.assign(buffer.data(), length);
    host = resolve_overlays(emuenv.io, host, write, thread_id, emuenv.vita_fs_path);
    return 0;
}

SceUID open_app_file(EmuEnvState &emuenv, const SceUID thread_id, const char *path, const int flags, const SceMode mode, const char *export_name) {
    if (path && is_descriptor_limit_reached(emuenv.io))
        return RET_ERROR(SCE_ERROR_ERRNO_EMFILE);
    const SceUID fd = open_file(emuenv.io, path, flags, mode, emuenv.vita_fs_path, export_name);
    if (fd >= 0)
        give_descriptor_to_app(emuenv.io, fd, thread_id);
    return fd;
}

SceUID open_app_dir(EmuEnvState &emuenv, const SceUID thread_id, const char *path, const char *export_name) {
    if (path && is_descriptor_limit_reached(emuenv.io))
        return RET_ERROR(SCE_ERROR_ERRNO_EMFILE);
    const SceUID fd = open_dir(emuenv.io, path, emuenv.vita_fs_path, export_name);
    if (fd >= 0)
        give_descriptor_to_app(emuenv.io, fd, thread_id);
    return fd;
}

// The bit of a request's event that its end sets
constexpr SceUInt32 ASYNC_DONE = SCE_KERNEL_EVENT_IN;
// The bytes written to the guest at a time, as each write holds the memory lock
constexpr uint32_t GUEST_WRITE_STEP = 0x40000;

// What a request works on
struct AsyncTarget {
    // The descriptor, 0 for none
    SceUID fd = 0;
    bool closes = false;
};

// Copies a result to the guest from the thread of a request, false when the app may not write there
static bool write_result(EmuEnvState &emuenv, const Address dst, const void *src, const uint32_t size) {
    if (emuenv.kernel.is_read_only_module_range(dst, size) || !is_writable_addr_len(emuenv.mem, dst, size))
        return false;
    for (uint32_t done = 0; done < size;) {
        const uint32_t step = std::min(size - done, GUEST_WRITE_STEP);
        if (!write_guest(emuenv.mem, dst + done, static_cast<const uint8_t *>(src) + done, step))
            return false;
        done += step;
    }
    return true;
}

static SceUID submit(EmuEnvState &emuenv, const SceUID thread_id, const AsyncTarget target, const AsyncParam param, AsyncQueue::Work work, const char *export_name) {
    if (param && !is_writable_addr_len(emuenv.mem, param.address(), sizeof(SceIoAsyncParam)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const auto event = SimpleEventRef::make(SCE_KERNEL_EVENT_ATTR_AUTO_RESET, "SceIoAsync", 0, thread_id);
    // The event starts with no bits, not even the one of its creation
    event->cancel(0, 0, nullptr);
    const SceUID uid = emuenv.kernel.objects.add(event, emuenv.kernel.get_next_uid());

    if (param) {
        work = [&emuenv, param, uid, thread_id, work = std::move(work)] {
            const SceInt64 result = work();
            SceIoAsyncParam block{};
            // The word of the caller stays. What a Vita puts in the two after it isn't known, only that it isn't 0.
            read_guest(emuenv.mem, &block, param.address(), sizeof(block));
            block.result = result;
            block.reserved[0] = uid;
            block.reserved[1] = thread_id;
            block.end = 0;
            write_result(emuenv, param.address(), &block, sizeof(block));
            return result;
        };
    }
    auto finish = [event, param](const SceInt64 result) {
        const SceUInt64 user_data = param ? param.address() : static_cast<SceUInt64>(result);
        event->set_system_event(ASYNC_DONE, user_data);
    };

    // A request on a descriptor that isn't open still runs, and gives the error as its result
    int priority = target.fd != 0 ? get_priority(emuenv.io, target.fd, export_name) : -1;
    if (priority < 0)
        priority = get_thread_priority(emuenv.io, thread_id);
    if (target.closes)
        emuenv.io.async.submit_close(uid, target.fd, priority, std::move(work), std::move(finish));
    else
        emuenv.io.async.submit(uid, target.fd, priority, std::move(work), std::move(finish));
    return uid;
}

// Queues a call on a descriptor, which must be open
static SceUID submit_on_descriptor(EmuEnvState &emuenv, const SceUID thread_id, const AsyncTarget target, const AsyncParam param, AsyncQueue::Work work, const char *export_name) {
    if (const int priority = get_priority(emuenv.io, target.fd, export_name); priority < 0)
        return priority;
    return submit(emuenv, thread_id, target, param, std::move(work), export_name);
}

// Queues work(path) for a call on a path, whose form is checked at the call
template <typename Work>
static SceUID submit_on_path(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> path, const bool write, const AsyncParam param, Work work, const char *export_name) {
    std::string host_path;
    if (const int error = read_guest_path(emuenv, thread_id, path, write, host_path); error < 0)
        return RET_ERROR(error);
    if (const int error = check_path_form(path ? host_path.c_str() : nullptr, export_name); error < 0)
        return error;
    return submit(
        emuenv, thread_id, {}, param,
        [host_path = std::move(host_path), work = std::move(work)]() -> SceInt64 { return work(host_path.c_str()); }, export_name);
}

SceUID open_async(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> path, const int flags, const SceMode mode, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, thread_id, flags, mode, export_name](const char *host_path) {
        if (const int delay = emuenv.cfg.current_config.file_loading_delay; delay > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        return open_app_file(emuenv, thread_id, host_path, flags, mode, export_name);
    };
    return submit_on_path(emuenv, thread_id, path, (flags & SCE_O_WRONLY) != 0, param, work, export_name);
}

SceUID close_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, export_name] { return close_file(emuenv.io, fd, export_name); };
    return submit_on_descriptor(emuenv, thread_id, { fd, true }, param, work, export_name);
}

// Reads into host memory with read(data) and copies what it gave to the guest. A null data stands for a
// buffer the app may not write.
template <typename Read>
static SceInt64 read_to_guest(EmuEnvState &emuenv, const Address buf, const SceSize size, const Read &read) {
    // The guest may free its buffer while the read runs, so the host never reads into it
    std::unique_ptr<uint8_t[]> data;
    if (is_writable_addr_len(emuenv.mem, buf, size))
        data = std::make_unique_for_overwrite<uint8_t[]>(size);
    const SceSSize result = read(data.get());
    if (result > 0 && !write_result(emuenv, buf, data.get(), result))
        return SCE_ERROR_ERRNO_EFAULT;
    return result;
}

SceUID read_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const Address buf, const SceSize size, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, buf, size, export_name] {
        return read_to_guest(emuenv, buf, size, [&](void *data) { return read_file(data, emuenv.io, fd, size, export_name); });
    };
    return submit_on_descriptor(emuenv, thread_id, { fd }, param, work, export_name);
}

SceUID pread_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const Address buf, const SceSize size, const SceOff offset, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, buf, size, offset, export_name] {
        return read_to_guest(emuenv, buf, size, [&](void *data) { return pread_file(emuenv.io, fd, data, size, offset, export_name); });
    };
    return submit_on_descriptor(emuenv, thread_id, { fd }, param, work, export_name);
}

// Copies a guest buffer and writes it with write(data), where a null data stands for one that isn't mapped
template <typename Write>
static SceInt64 write_from_guest(EmuEnvState &emuenv, const Address buf, const SceSize size, const Write &write) {
    std::unique_ptr<uint8_t[]> data;
    if (is_valid_addr_len(emuenv.mem, buf, size)) {
        data = std::make_unique_for_overwrite<uint8_t[]>(size);
        if (!read_guest(emuenv.mem, data.get(), buf, size))
            data.reset();
    }
    return write(data.get());
}

SceUID write_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const Address buf, const SceSize size, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, buf, size, export_name] {
        return write_from_guest(emuenv, buf, size, [&](const void *data) { return write_file(fd, data, size, emuenv.io, export_name); });
    };
    return submit_on_descriptor(emuenv, thread_id, { fd }, param, work, export_name);
}

SceUID pwrite_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const Address buf, const SceSize size, const SceOff offset, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, buf, size, offset, export_name] {
        return write_from_guest(emuenv, buf, size, [&](const void *data) { return pwrite_file(emuenv.io, fd, data, size, offset, export_name); });
    };
    return submit_on_descriptor(emuenv, thread_id, { fd }, param, work, export_name);
}

SceUID lseek_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const SceOff offset, const SceIoSeekMode whence, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, offset, whence, export_name] { return seek_file(fd, offset, whence, emuenv.io, export_name); };
    return submit_on_descriptor(emuenv, thread_id, { fd }, param, work, export_name);
}

SceUID sync_async(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> device, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, export_name](const char *host_path) { return sync_path(emuenv.io, host_path, emuenv.vita_fs_path, export_name); };
    return submit_on_path(emuenv, thread_id, device, false, param, work, export_name);
}

SceUID sync_by_fd_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, export_name] { return sync_file(emuenv.io, fd, export_name); };
    return submit_on_descriptor(emuenv, thread_id, { fd }, param, work, export_name);
}

// Copies the stat of a getstat to the guest like the sync calls do, also after a failed lookup
static int finish_stat(EmuEnvState &emuenv, const Ptr<SceIoStat> stat, const SceIoStat &result, const int error) {
    if (!stat)
        return error < 0 ? error : SCE_ERROR_ERRNO_EINVAL;
    return write_result(emuenv, stat.address(), &result, sizeof(result)) ? error : static_cast<int>(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
}

SceUID getstat_async(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> path, const Ptr<SceIoStat> stat, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, stat, export_name](const char *host_path) {
        SceIoStat result{};
        const int error = stat_file(emuenv.io, host_path, &result, emuenv.vita_fs_path, export_name);
        return finish_stat(emuenv, stat, result, error);
    };
    return submit_on_path(emuenv, thread_id, path, false, param, work, export_name);
}

SceUID getstat_by_fd_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const Ptr<SceIoStat> stat, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, stat, export_name] {
        SceIoStat result{};
        const int error = stat_file_by_fd(emuenv.io, fd, &result, emuenv.vita_fs_path, export_name);
        return finish_stat(emuenv, stat, result, error);
    };
    return submit_on_descriptor(emuenv, thread_id, { fd }, param, work, export_name);
}

SceUID chstat_async(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> path, const Ptr<const SceIoStat> stat, const int bits, const AsyncParam param, const char *export_name) {
    SceIoStat change{};
    if (stat && !copy_from_guest(emuenv.mem, &change, stat.address(), sizeof(change)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto work = [&emuenv, change, has_stat = static_cast<bool>(stat), bits, export_name](const char *host_path) {
        return change_stat(emuenv.io, host_path, has_stat ? &change : nullptr, bits, emuenv.vita_fs_path, export_name);
    };
    return submit_on_path(emuenv, thread_id, path, true, param, work, export_name);
}

SceUID chstat_by_fd_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const Ptr<const SceIoStat> stat, const int bits, const AsyncParam param, const char *export_name) {
    SceIoStat change{};
    if (stat && !copy_from_guest(emuenv.mem, &change, stat.address(), sizeof(change)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto work = [&emuenv, fd, change, has_stat = static_cast<bool>(stat), bits, export_name] {
        return change_stat_by_fd(emuenv.io, fd, has_stat ? &change : nullptr, bits, export_name);
    };
    return submit_on_descriptor(emuenv, thread_id, { fd }, param, work, export_name);
}

SceUID remove_async(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> path, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, export_name](const char *host_path) { return remove_file(emuenv.io, host_path, emuenv.vita_fs_path, export_name); };
    return submit_on_path(emuenv, thread_id, path, true, param, work, export_name);
}

SceUID rename_async(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> old_name, const Ptr<const char> new_name, const AsyncParam param, const char *export_name) {
    std::string host_new_name;
    if (const int error = read_guest_path(emuenv, thread_id, new_name, true, host_new_name); error < 0)
        return RET_ERROR(error);
    if (!new_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    // The new name can be one with no device, so only the rename checks it
    const auto work = [&emuenv, host_new_name, export_name](const char *host_old_name) {
        return rename(emuenv.io, host_old_name, host_new_name.c_str(), emuenv.vita_fs_path, export_name);
    };
    return submit_on_path(emuenv, thread_id, old_name, true, param, work, export_name);
}

SceUID mkdir_async(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> path, const SceMode mode, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, mode, export_name](const char *host_path) { return create_dir(emuenv.io, host_path, mode, emuenv.vita_fs_path, export_name); };
    return submit_on_path(emuenv, thread_id, path, true, param, work, export_name);
}

SceUID rmdir_async(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> path, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, export_name](const char *host_path) { return remove_dir(emuenv.io, host_path, emuenv.vita_fs_path, export_name); };
    return submit_on_path(emuenv, thread_id, path, true, param, work, export_name);
}

SceUID dopen_async(EmuEnvState &emuenv, const SceUID thread_id, const Ptr<const char> path, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, thread_id, export_name](const char *host_path) { return open_app_dir(emuenv, thread_id, host_path, export_name); };
    return submit_on_path(emuenv, thread_id, path, false, param, work, export_name);
}

// Unlike the file calls, the ones on a directory give the error of a closed descriptor as their result
SceUID dread_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const Ptr<SceIoDirent> entry, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, entry, export_name] {
        SceIoDirent result{};
        const int error = read_dir(emuenv.io, fd, entry ? &result : nullptr, emuenv.vita_fs_path, export_name);
        // The entry is written also when the read fails
        if (entry && !write_result(emuenv, entry.address(), &result, sizeof(result)))
            return static_cast<int>(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        return error;
    };
    return submit(emuenv, thread_id, { fd }, param, work, export_name);
}

SceUID dclose_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID fd, const AsyncParam param, const char *export_name) {
    const auto work = [&emuenv, fd, export_name] { return close_dir(emuenv.io, fd, export_name); };
    return submit(emuenv, thread_id, { fd, true }, param, work, export_name);
}

int complete_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID uid, const char *export_name) {
    const auto result_taken = [&] {
        // An event the app deleted has no result left
        const SimpleEventRef event = emuenv.kernel.objects.find<SimpleEvent>(uid);
        SceUInt32 pattern = 0;
        return !event || event->get_pattern(pattern) != SCE_KERNEL_OK || !(pattern & ASYNC_DONE);
    };
    switch (emuenv.io.async.release(uid, result_taken)) {
    case AsyncQueue::Release::busy:
        return RET_ERROR(SCE_ERROR_ERRNO_EBUSY);
    case AsyncQueue::Release::released:
        emuenv.kernel.objects.remove<SimpleEvent>(uid, thread_id);
        return 0;
    case AsyncQueue::Release::unknown:
        break;
    }
    return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID);
}

int cancel_async(EmuEnvState &emuenv, const SceUID thread_id, const SceUID uid, const char *export_name) {
    switch (emuenv.io.async.cancel(uid)) {
    case AsyncQueue::Cancel::cancelled:
        emuenv.kernel.objects.remove<SimpleEvent>(uid, thread_id);
        return 0;
    case AsyncQueue::Cancel::running:
        return RET_ERROR(SCE_ERROR_ERRNO_EBUSY);
    case AsyncQueue::Cancel::finished:
        return RET_ERROR(SCE_ERROR_ERRNO_ENOENT);
    case AsyncQueue::Cancel::unknown:
        break;
    }
    // A UID of anything else, a descriptor too, is of the wrong class
    if (emuenv.kernel.objects.find(uid) || get_priority(emuenv.io, uid, export_name) >= 0)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID_CLASS);
    return RET_ERROR(SCE_KERNEL_ERROR_INVALID_UID);
}
