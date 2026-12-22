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

#include "fios_overlay.h"

#include <io/device.h>
#include <io/functions.h>
#include <io/overlay.h>
#include <io/state.h>
#include <kernel/sync_primitives.h>
#include <module/module.h>

#include <algorithm>
#include <array>
#include <string>

// The size of the path buffers in the kernel
constexpr SceSize FIOS_PATH_SIZE = 0x400;

int fios_overlay_add(EmuEnvState &emuenv, const SceUID pid, const Ptr<const SceFiosProcessOverlay> overlay, const Ptr<SceUID> out_id, const char *export_name) {
    if (!out_id)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_PTR);
    SceFiosProcessOverlay added;
    if (!copy_from_guest(emuenv.mem, &added, overlay.address(), sizeof(added)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // The ID is written also for an overlay that is refused
    SceUID id = 0;
    const int error = pid == PROCESS_ID ? emuenv.io.overlays.add(added, PROCESS_ID, id) : SCE_FIOS_ERROR_BAD_PROCESS;
    if (!copy_to_guest(emuenv.mem, out_id.address(), &id, sizeof(id))) {
        if (error == 0)
            emuenv.io.overlays.remove(id);
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    return error == 0 ? 0 : RET_ERROR(error);
}

int fios_overlay_modify(EmuEnvState &emuenv, const SceUID pid, const SceUID id, const Ptr<const SceFiosProcessOverlay> overlay, const char *export_name) {
    SceFiosProcessOverlay modified;
    if (!copy_from_guest(emuenv.mem, &modified, overlay.address(), sizeof(modified)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const int error = pid == PROCESS_ID ? emuenv.io.overlays.modify(id, modified) : SCE_FIOS_ERROR_BAD_PROCESS;
    return error == 0 ? 0 : RET_ERROR(error);
}

int fios_overlay_remove(EmuEnvState &emuenv, const SceUID pid, const SceUID id, const char *export_name) {
    const int error = pid == PROCESS_ID ? emuenv.io.overlays.remove(id) : SCE_FIOS_ERROR_BAD_PROCESS;
    return error == 0 ? 0 : RET_ERROR(error);
}

int fios_overlay_get_info(EmuEnvState &emuenv, const SceUID pid, const SceUID id, const Ptr<SceFiosProcessOverlay> out, const char *export_name) {
    SceFiosProcessOverlay info;
    const int error = pid == PROCESS_ID ? emuenv.io.overlays.info(id, info) : SCE_FIOS_ERROR_BAD_PROCESS;
    if (error != 0)
        return RET_ERROR(error);
    if (!copy_to_guest(emuenv.mem, out.address(), &info, sizeof(info)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return 0;
}

int fios_overlay_get_list(EmuEnvState &emuenv, const SceUID pid, const SceUInt8 min_order, const SceUInt8 max_order, const Ptr<SceUID> out_ids, const SceSize max_ids, const Ptr<SceSize> actual_ids, const char *export_name) {
    if (pid != PROCESS_ID)
        return RET_ERROR(SCE_FIOS_ERROR_BAD_PROCESS);
    const std::vector<SceUID> ids = emuenv.io.overlays.list(min_order, max_order);
    const auto listed = std::min(static_cast<SceSize>(ids.size()), max_ids);
    // The count is of every overlay in the range, also the ones the buffer has no room for
    const auto count = static_cast<SceSize>(ids.size());
    if ((listed != 0 && !copy_to_guest(emuenv.mem, out_ids.address(), ids.data(), listed * sizeof(SceUID)))
        || (actual_ids && !copy_to_guest(emuenv.mem, actual_ids.address(), &count, sizeof(count))))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return 0;
}

int fios_overlay_get_list(EmuEnvState &emuenv, const SceUID pid, const SceUInt8 min_order, const SceUInt8 max_order, const Ptr<const SceFiosGetListArgs> args, const char *export_name) {
    SceFiosGetListArgs block;
    if (!copy_from_guest(emuenv.mem, &block, args.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const auto max_ids = std::min(block.max_ids, static_cast<SceSize>(block.out_ids_size / sizeof(SceUID)));
    return fios_overlay_get_list(emuenv, pid, min_order, max_order, block.out_ids, max_ids, block.actual_ids, export_name);
}

// Resolves in_path in path, a buffer that is copied to the app whatever the result
static int resolve_in_buffer(EmuEnvState &emuenv, const SceUID thread_id, const SceUID pid, const int write, const Ptr<const char> in_path, std::array<char, FIOS_PATH_SIZE> &path, const SceSize max_path, int min_order, const int max_order) {
    if (pid != PROCESS_ID)
        return SCE_FIOS_ERROR_BAD_PROCESS;
    if (max_path > path.size())
        return SCE_FIOS_ERROR_BAD_SIZE;
    std::array<char, FIOS_PATH_SIZE> given;
    const int length = strncpy_from_guest(emuenv.mem, given.data(), in_path.address(), given.size());
    if (length < 0)
        return SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS;
    if (static_cast<SceSize>(length) >= max_path)
        return SCE_FIOS_ERROR_PATH_TOO_LONG;
    std::copy_n(given.data(), length, path.data());
    if (write != 0 && write != 1)
        return SCE_FIOS_ERROR_BAD_RESOLVE_TYPE;
    // A thread that turned the overlays of the app off gets the ones of the system only
    if (emuenv.io.overlays.is_thread_disabled(thread_id))
        min_order = SCE_FIOS_OVERLAY_ORDER_SYSTEM;
    if (min_order > max_order)
        return SCE_FIOS_ERROR_BAD_ORDER;
    // The '/' after the device name can make the path too long for the limit
    const std::string plain = device::normalize_path({ given.data(), static_cast<size_t>(length) });
    if (plain.size() >= max_path)
        return SCE_FIOS_ERROR_BAD_PATH;
    const std::string resolved = emuenv.io.overlays.resolve(plain, write == 1, min_order, max_order,
        [&](const std::string &entry) { return find_overlay_entry(emuenv.io, entry, emuenv.vita_fs_path); });
    path.fill('\0');
    if (resolved.size() >= max_path)
        return SCE_FIOS_ERROR_PATH_TOO_LONG;
    resolved.copy(path.data(), resolved.size());
    return 0;
}

int fios_overlay_resolve(EmuEnvState &emuenv, const SceUID thread_id, const SceUID pid, const int write, const Ptr<const char> in_path, const Ptr<char> out_path, const SceSize out_path_size, const SceSize max_path, const int min_order, const int max_order, const char *export_name) {
    std::array<char, FIOS_PATH_SIZE> path{};
    if (out_path_size > path.size())
        return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
    const int error = resolve_in_buffer(emuenv, thread_id, pid, write, in_path, path, max_path, min_order, max_order);
    if (out_path_size != 0 && !copy_to_guest(emuenv.mem, out_path.address(), path.data(), out_path_size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return error == 0 ? 0 : RET_ERROR(error);
}

int fios_overlay_resolve(EmuEnvState &emuenv, const SceUID thread_id, const SceUID pid, const int write, const Ptr<const char> in_path, const Ptr<const SceFiosResolveSyncArgs> args, const char *export_name) {
    SceFiosResolveSyncArgs block;
    if (!copy_from_guest(emuenv.mem, &block, args.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return fios_overlay_resolve(emuenv, thread_id, pid, write, in_path, block.out_path, block.out_path_size, block.max_path, FIOS_ORDER_MIN, FIOS_ORDER_MAX, export_name);
}

int fios_overlay_resolve(EmuEnvState &emuenv, const SceUID thread_id, const SceUID pid, const int write, const Ptr<const char> in_path, const Ptr<const SceFiosResolveWithRangeSyncArgs> args, const char *export_name) {
    SceFiosResolveWithRangeSyncArgs block;
    if (!copy_from_guest(emuenv.mem, &block, args.address(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return fios_overlay_resolve(emuenv, thread_id, pid, write, in_path, block.out_path, block.out_path_size, block.max_path, block.min_order, block.max_order, export_name);
}

int fios_recommended_scheduler(EmuEnvState &emuenv, const int scheduler_count, const Ptr<const char> path) {
    std::array<char, 6> device{};
    if (!path || strncpy_from_guest(emuenv.mem, device.data(), path.address(), device.size()) < 0)
        return 0;
    return scheduler_count > 1 && std::string_view(device.data(), 4) == "host" && device[4] >= '0' && device[4] <= '9' && device[5] == ':';
}
