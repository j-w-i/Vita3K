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

#include "SceIofilemgr.h"
#include "io_calls.h"

#include <io/device.h>
#include <io/functions.h>
#include <io/io.h>
#include <kernel/state.h>
#include <kernel/types.h>

#include <array>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceIofilemgr);

// The kernel exports these functions, so a call to one is a system call
#undef EXPORT
#define EXPORT SYSCALL_EXPORT

// Copies a result to the guest up to the first unmapped page, false when it stops or a read only module is in the way
static bool copy_result(EmuEnvState &emuenv, Address dst, const void *src, SceSize size) {
    if (emuenv.kernel.is_read_only_module_range(dst, size))
        return false;
    return copy_to_guest(emuenv.mem, dst, src, size);
}

// Copies the block of a path syscall, which isn't read, false when any of it is unmapped. The block
// is copied before the paths.
template <typename T>
static bool copy_path_block(const MemState &mem, Ptr<const T> opt) {
    T block;
    return copy_from_guest(mem, &block, opt.address(), sizeof(block));
}

// The path is copied first, then the stat is copied before the lookup
static int chstat(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> path, Ptr<const SceIoStat> stat, int bits) {
    std::string host_path;
    if (const int error = read_guest_path(emuenv, thread_id, path, true, host_path); error < 0)
        return RET_ERROR(error);
    SceIoStat stat_copy{};
    if (stat && !copy_from_guest(emuenv.mem, &stat_copy, stat.address(), sizeof(stat_copy)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!path)
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    return change_stat(emuenv.io, host_path.c_str(), stat ? &stat_copy : nullptr, bits, emuenv.vita_fs_path, export_name);
}

static int chstat_by_fd(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<const SceIoStat> stat, int bits) {
    SceIoStat stat_copy{};
    if (stat && !copy_from_guest(emuenv.mem, &stat_copy, stat.address(), sizeof(stat_copy)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return change_stat_by_fd(emuenv.io, fd, stat ? &stat_copy : nullptr, bits, export_name);
}

EXPORT(int, _sceIoChstat, Ptr<const char> path, Ptr<const SceIoStat> stat, const int bits, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoChstat, path, stat, bits, opt);
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return chstat(emuenv, thread_id, export_name, path, stat, bits);
}

EXPORT(int, _sceIoChstatAsync) {
    TRACY_FUNC(_sceIoChstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoChstatByFd, const SceUID fd, Ptr<const SceIoStat> stat, const int bits) {
    TRACY_FUNC(_sceIoChstatByFd, fd, stat, bits);
    return chstat_by_fd(emuenv, export_name, fd, stat, bits);
}

EXPORT(int, _sceIoCompleteMultiple) {
    TRACY_FUNC(_sceIoCompleteMultiple);
    return UNIMPLEMENTED();
}

// The entry is read into a copy of the guest buffer, which is copied back also when the read fails
static int dread(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<SceIoDirent> dir) {
    if (!dir)
        return read_dir(emuenv.io, fd, nullptr, emuenv.vita_fs_path, export_name);
    SceIoDirent entry;
    if (!copy_from_guest(emuenv.mem, &entry, dir.address(), sizeof(entry)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const int ret = read_dir(emuenv.io, fd, &entry, emuenv.vita_fs_path, export_name);
    if (!copy_result(emuenv, dir.address(), &entry, sizeof(entry)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

EXPORT(int, _sceIoDevctl, Ptr<const char> dev, SceInt cmd, Ptr<const void> indata, Ptr<const _sceIoControlOpt> opt) {
    TRACY_FUNC(_sceIoDevctl, dev, cmd, indata, opt);
    // The syscall copies 0x18 bytes of the block
    _sceIoControlOpt block;
    if (!is_valid_addr_len(emuenv.mem, opt.address(), 0x18) || !copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return devctl_guest(emuenv.io, emuenv.mem, emuenv.vita_fs_path, dev.address(), cmd, indata.address(), block.inlen, block.outdata.address(), block.outlen, export_name);
}

EXPORT(int, _sceIoDevctlAsync) {
    TRACY_FUNC(_sceIoDevctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoDopen, Ptr<const char> dir, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoDopen, dir, opt);
    ThreadState::release_core();
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_dir;
    if (const int error = read_guest_path(emuenv, thread_id, dir, false, host_dir); error < 0)
        return RET_ERROR(error);
    return open_app_dir(emuenv, thread_id, dir ? host_dir.c_str() : nullptr, export_name);
}

EXPORT(int, _sceIoDread, const SceUID fd, Ptr<SceIoDirent> dir) {
    TRACY_FUNC(_sceIoDread, fd, dir);
    ThreadState::release_core();
    return dread(emuenv, export_name, fd, dir);
}

// The stat is filled in a zeroed copy and copied out after the lookup, also after a failed one
static int getstat(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> path, Ptr<SceIoStat> stat) {
    std::string host_path;
    if (const int error = read_guest_path(emuenv, thread_id, path, false, host_path); error < 0)
        return RET_ERROR(error);
    SceIoStat result{};
    const int ret = path ? stat_file(emuenv.io, host_path.c_str(), &result, emuenv.vita_fs_path, export_name) : RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    if (!stat)
        return ret < 0 ? ret : RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!copy_result(emuenv, stat.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

static int getstat_by_fd(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<SceIoStat> stat) {
    SceIoStat result{};
    const int ret = stat_file_by_fd(emuenv.io, fd, &result, emuenv.vita_fs_path, export_name);
    if (!stat)
        return ret < 0 ? ret : RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!copy_result(emuenv, stat.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ret;
}

EXPORT(int, _sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoGetstat, file, stat, opt);
    ThreadState::release_core();
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return getstat(emuenv, thread_id, export_name, file, stat);
}

EXPORT(int, _sceIoGetstatAsync) {
    TRACY_FUNC(_sceIoGetstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoGetstatByFd, const SceUID fd, Ptr<SceIoStat> stat) {
    TRACY_FUNC(_sceIoGetstatByFd, fd, stat);
    return getstat_by_fd(emuenv, export_name, fd, stat);
}

EXPORT(int, _sceIoIoctl, SceUID fd, int cmd, Ptr<const void> argp, Ptr<const _sceIoControlOpt> opt) {
    TRACY_FUNC(_sceIoIoctl, fd, cmd, argp, opt);
    // The syscall copies 0x10 bytes of the block
    _sceIoControlOpt block;
    if (!is_valid_addr_len(emuenv.mem, opt.address(), 0x10) || !copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return ioctl_guest(emuenv.io, emuenv.mem, fd, cmd, argp.address(), block.inlen, block.outdata.address(), block.outlen, export_name);
}

EXPORT(int, _sceIoIoctlAsync) {
    TRACY_FUNC(_sceIoIoctlAsync);
    return UNIMPLEMENTED();
}

// The block is copied in and not written back, the offset is the result
EXPORT(SceOff, _sceIoLseek, const SceUID fd, Ptr<const _sceIoLseekOpt> opt) {
    TRACY_FUNC(_sceIoLseek, fd, opt);
    _sceIoLseekOpt block;
    if (!copy_from_guest(emuenv.mem, &block, opt.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return seek_file(fd, block.offset, block.whence, emuenv.io, export_name);
}

EXPORT(int, _sceIoLseekAsync) {
    TRACY_FUNC(_sceIoLseekAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoMkdir, Ptr<const char> dir, const SceMode mode, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoMkdir, dir, mode, opt);
    ThreadState::release_core();
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_dir;
    if (const int error = read_guest_path(emuenv, thread_id, dir, true, host_dir); error < 0)
        return RET_ERROR(error);
    return create_dir(emuenv.io, dir ? host_dir.c_str() : nullptr, mode, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoMkdirAsync) {
    TRACY_FUNC(_sceIoMkdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoOpen, Ptr<const char> file, const int flags, const SceMode mode, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoOpen, file, flags, mode, opt);
    ThreadState::release_core();
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_file;
    if (const int error = read_guest_path(emuenv, thread_id, file, (flags & SCE_O_WRONLY) != 0, host_file); error < 0)
        return RET_ERROR(error);
    if (file)
        LOG_INFO("Opening file: {}", host_file);
    return open_app_file(emuenv, thread_id, file ? host_file.c_str() : nullptr, flags, mode, export_name);
}

EXPORT(int, _sceIoOpenAsync) {
    TRACY_FUNC(_sceIoOpenAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, _sceIoPread, SceUID fd, Ptr<void> buf, SceSize size, Ptr<const _sceIoOffsetOpt> offset) {
    TRACY_FUNC(_sceIoPread, fd, buf, size, offset);
    ThreadState::release_core();
    // The syscall copies 0x10 bytes of the block
    _sceIoOffsetOpt block;
    if (!is_valid_addr_len(emuenv.mem, offset.address(), 0x10) || !copy_from_guest(emuenv.mem, &block, offset.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return pread_guest_buffer(emuenv.io, emuenv.mem, fd, buf.address(), size, (static_cast<SceOff>(block.high) << 32) | block.low, export_name);
}

EXPORT(int, _sceIoPreadAsync) {
    TRACY_FUNC(_sceIoPreadAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, _sceIoPwrite, SceUID fd, Ptr<const void> buf, SceSize size, Ptr<const _sceIoOffsetOpt> offset) {
    TRACY_FUNC(_sceIoPwrite, fd, buf, size, offset);
    ThreadState::release_core();
    // The syscall copies 0x10 bytes of the block
    _sceIoOffsetOpt block;
    if (!is_valid_addr_len(emuenv.mem, offset.address(), 0x10) || !copy_from_guest(emuenv.mem, &block, offset.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return pwrite_guest_buffer(emuenv.io, emuenv.mem, fd, buf.address(), size, (static_cast<SceOff>(block.high) << 32) | block.low, export_name);
}

EXPORT(int, _sceIoPwriteAsync) {
    TRACY_FUNC(_sceIoPwriteAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRemove, Ptr<const char> path, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoRemove, path, opt);
    ThreadState::release_core();
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_path;
    if (const int error = read_guest_path(emuenv, thread_id, path, true, host_path); error < 0)
        return RET_ERROR(error);
    return remove_file(emuenv.io, path ? host_path.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRemoveAsync) {
    TRACY_FUNC(_sceIoRemoveAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRename, Ptr<const char> old_name, Ptr<const char> new_name, Ptr<const _sceIoRenameOpt> opt) {
    TRACY_FUNC(_sceIoRename, old_name, new_name, opt);
    ThreadState::release_core();
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_old_name;
    if (const int error = read_guest_path(emuenv, thread_id, old_name, true, host_old_name); error < 0)
        return RET_ERROR(error);
    std::string host_new_name;
    if (const int error = read_guest_path(emuenv, thread_id, new_name, true, host_new_name); error < 0)
        return RET_ERROR(error);
    return rename(emuenv.io, old_name ? host_old_name.c_str() : nullptr, new_name ? host_new_name.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRenameAsync) {
    TRACY_FUNC(_sceIoRenameAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRmdir, Ptr<const char> path, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoRmdir, path, opt);
    ThreadState::release_core();
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_path;
    if (const int error = read_guest_path(emuenv, thread_id, path, true, host_path); error < 0)
        return RET_ERROR(error);
    return remove_dir(emuenv.io, path ? host_path.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRmdirAsync) {
    TRACY_FUNC(_sceIoRmdirAsync);
    return UNIMPLEMENTED();
}

// The flag is for the sync of a mounted device, which the host has nothing for
EXPORT(int, _sceIoSync, Ptr<const char> device, const SceUInt32 flag, Ptr<const _sceIoPathOpt> opt) {
    TRACY_FUNC(_sceIoSync, device, flag, opt);
    ThreadState::release_core();
    if (!copy_path_block(emuenv.mem, opt))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    std::string host_device;
    if (const int error = read_guest_path(emuenv, thread_id, device, false, host_device); error < 0)
        return RET_ERROR(error);
    return sync_path(emuenv.io, device ? host_device.c_str() : nullptr, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoSyncAsync) {
    TRACY_FUNC(_sceIoSyncAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoCancel, const SceUID uid) {
    TRACY_FUNC(sceIoCancel, uid);
    return cancel_async(emuenv, thread_id, uid, export_name);
}

EXPORT(SceUID, sceIoChstatByFdAsync, const SceUID fd, Ptr<const SceIoStat> stat, const int bits, Ptr<SceIoAsyncParam> param) {
    TRACY_FUNC(sceIoChstatByFdAsync, fd, stat, bits, param);
    return chstat_by_fd_async(emuenv, thread_id, fd, stat, bits, param, export_name);
}

EXPORT(int, sceIoClose, const SceUID fd) {
    TRACY_FUNC(sceIoClose, fd);
    // Waits for the async requests of the descriptor
    ThreadState::release_core();
    // The async requests on the descriptor still get their file
    emuenv.io.async.wait_for_descriptor(fd);
    return close_file(emuenv.io, fd, export_name);
}

EXPORT(SceUID, sceIoCloseAsync, const SceUID fd, Ptr<SceIoAsyncParam> param) {
    TRACY_FUNC(sceIoCloseAsync, fd, param);
    return close_async(emuenv, thread_id, fd, param, export_name);
}

EXPORT(int, sceIoComplete, const SceUID uid) {
    TRACY_FUNC(sceIoComplete, uid);
    return complete_async(emuenv, thread_id, uid, export_name);
}

EXPORT(int, sceIoDclose, const SceUID fd) {
    TRACY_FUNC(sceIoDclose, fd);
    emuenv.io.async.wait_for_descriptor(fd);
    return close_dir(emuenv.io, fd, export_name);
}

EXPORT(SceUID, sceIoDcloseAsync, const SceUID fd, Ptr<SceIoAsyncParam> param) {
    TRACY_FUNC(sceIoDcloseAsync, fd, param);
    return dclose_async(emuenv, thread_id, fd, param, export_name);
}

EXPORT(SceUID, sceIoDopenAsync, Ptr<const char> dir, Ptr<SceIoAsyncParam> param) {
    TRACY_FUNC(sceIoDopenAsync, dir, param);
    return dopen_async(emuenv, thread_id, dir, param, export_name);
}

EXPORT(SceUID, sceIoDreadAsync, const SceUID fd, Ptr<SceIoDirent> dir, Ptr<SceIoAsyncParam> param) {
    TRACY_FUNC(sceIoDreadAsync, fd, dir, param);
    return dread_async(emuenv, thread_id, fd, dir, param, export_name);
}

EXPORT(int, sceIoFlockForSystem) {
    TRACY_FUNC(sceIoFlockForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetPriority, const SceUID fd) {
    TRACY_FUNC(sceIoGetPriority, fd);
    return get_priority(emuenv.io, fd, export_name);
}

EXPORT(int, sceIoGetPriorityForSystem) {
    TRACY_FUNC(sceIoGetPriorityForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetProcessDefaultPriority) {
    TRACY_FUNC(sceIoGetProcessDefaultPriority);
    return get_process_priority(emuenv.io);
}

EXPORT(int, sceIoGetThreadDefaultPriority) {
    TRACY_FUNC(sceIoGetThreadDefaultPriority);
    return get_thread_priority(emuenv.io, thread_id);
}

EXPORT(int, sceIoGetThreadDefaultPriorityForSystem) {
    TRACY_FUNC(sceIoGetThreadDefaultPriorityForSystem);
    return UNIMPLEMENTED();
}

EXPORT(SceUID, sceIoGetstatByFdAsync, const SceUID fd, Ptr<SceIoStat> stat, Ptr<SceIoAsyncParam> param) {
    TRACY_FUNC(sceIoGetstatByFdAsync, fd, stat, param);
    return getstat_by_fd_async(emuenv, thread_id, fd, stat, param, export_name);
}

EXPORT(int, sceIoLseek32, const SceUID fd, const int32_t offset, const SceIoSeekMode whence) {
    TRACY_FUNC(sceIoLseek32, fd, offset, whence);
    return static_cast<int>(seek_file(fd, offset, whence, emuenv.io, export_name));
}

EXPORT(int, sceIoRead, const SceUID fd, Ptr<void> data, const SceSize size) {
    TRACY_FUNC(sceIoRead, fd, data, size);
    ThreadState::release_core();
    return read_guest_buffer(emuenv.io, emuenv.mem, fd, data.address(), size, export_name);
}

EXPORT(SceUID, sceIoReadAsync, const SceUID fd, Ptr<void> data, const SceSize size, Ptr<SceIoAsyncParam> param) {
    TRACY_FUNC(sceIoReadAsync, fd, data, size, param);
    return read_async(emuenv, thread_id, fd, data.address(), size, param, export_name);
}

EXPORT(int, sceIoSetPriority, const SceUID fd, const int priority) {
    TRACY_FUNC(sceIoSetPriority, fd, priority);
    return set_priority(emuenv.io, fd, priority, export_name);
}

EXPORT(int, sceIoSetPriorityForSystem) {
    TRACY_FUNC(sceIoSetPriorityForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSetProcessDefaultPriority, const int priority) {
    TRACY_FUNC(sceIoSetProcessDefaultPriority, priority);
    return set_process_priority(emuenv.io, priority, export_name);
}

EXPORT(int, sceIoSetThreadDefaultPriority, const int priority) {
    TRACY_FUNC(sceIoSetThreadDefaultPriority, priority);
    return set_thread_priority(emuenv.io, thread_id, priority, export_name);
}

EXPORT(int, sceIoSetThreadDefaultPriorityForSystem) {
    TRACY_FUNC(sceIoSetThreadDefaultPriorityForSystem);
    return UNIMPLEMENTED();
}

// The flag isn't read
EXPORT(int, sceIoSyncByFd, const SceUID fd, const int flag) {
    TRACY_FUNC(sceIoSyncByFd, fd, flag);
    ThreadState::release_core();
    return sync_file(emuenv.io, fd, export_name);
}

EXPORT(SceUID, sceIoSyncByFdAsync, const SceUID fd, const int flag, Ptr<SceIoAsyncParam> param) {
    TRACY_FUNC(sceIoSyncByFdAsync, fd, flag, param);
    return sync_by_fd_async(emuenv, thread_id, fd, param, export_name);
}

EXPORT(int, sceIoWrite, const SceUID fd, Ptr<const void> data, const SceSize size) {
    TRACY_FUNC(sceIoWrite, fd, data, size);
    ThreadState::release_core();
    return write_guest_buffer(emuenv.io, emuenv.mem, fd, data.address(), size, export_name);
}

EXPORT(SceUID, sceIoWriteAsync, const SceUID fd, Ptr<const void> data, const SceSize size, Ptr<SceIoAsyncParam> param) {
    TRACY_FUNC(sceIoWriteAsync, fd, data, size, param);
    return write_async(emuenv, thread_id, fd, data.address(), size, param, export_name);
}
