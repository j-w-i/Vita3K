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

#include <io/types.h>
#include <mem/ptr.h>

struct EmuEnvState;

// The overlay calls of SceFios2Kernel. The older syscalls, the "02" ones and the kernel exports share them and one table.

// The block of the resolve calls without an order range
struct SceFiosResolveSyncArgs {
    Ptr<char> out_path;
    // The longest path the resolve handles, with its terminator
    SceSize max_path;
    // Not read
    SceSize in_path_size;
    // How many bytes are copied to out_path
    SceSize out_path_size;
    SceUInt32 reserved[2];
};
static_assert(sizeof(SceFiosResolveSyncArgs) == 0x18);

// The block of the resolve calls with an order range, which the "02" call reads one more word of
struct SceFiosResolveWithRangeSyncArgs {
    Ptr<char> out_path;
    SceSize max_path;
    SceUInt8 min_order;
    SceUInt8 max_order;
    SceUInt8 reserved0[2];
    // Not read
    SceSize in_path_size;
    SceSize out_path_size;
    SceUInt32 reserved1;
};
static_assert(sizeof(SceFiosResolveWithRangeSyncArgs) == 0x18);

struct SceFiosGetListArgs {
    Ptr<SceUID> out_ids;
    SceSize max_ids;
    Ptr<SceSize> actual_ids;
    SceSize out_ids_size;
    SceUInt32 reserved[2];
};
static_assert(sizeof(SceFiosGetListArgs) == 0x18);

int fios_overlay_add(EmuEnvState &emuenv, SceUID pid, Ptr<const SceFiosProcessOverlay> overlay, Ptr<SceUID> out_id, const char *export_name);
int fios_overlay_modify(EmuEnvState &emuenv, SceUID pid, SceUID id, Ptr<const SceFiosProcessOverlay> overlay, const char *export_name);
int fios_overlay_remove(EmuEnvState &emuenv, SceUID pid, SceUID id, const char *export_name);
int fios_overlay_get_info(EmuEnvState &emuenv, SceUID pid, SceUID id, Ptr<SceFiosProcessOverlay> out, const char *export_name);
int fios_overlay_get_list(EmuEnvState &emuenv, SceUID pid, SceUInt8 min_order, SceUInt8 max_order, Ptr<SceUID> out_ids, SceSize max_ids, Ptr<SceSize> actual_ids, const char *export_name);
int fios_overlay_get_list(EmuEnvState &emuenv, SceUID pid, SceUInt8 min_order, SceUInt8 max_order, Ptr<const SceFiosGetListArgs> args, const char *export_name);
int fios_overlay_resolve(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, int write, Ptr<const char> in_path, Ptr<char> out_path, SceSize out_path_size, SceSize max_path, int min_order, int max_order, const char *export_name);
int fios_overlay_resolve(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, int write, Ptr<const char> in_path, Ptr<const SceFiosResolveSyncArgs> args, const char *export_name);
int fios_overlay_resolve(EmuEnvState &emuenv, SceUID thread_id, SceUID pid, int write, Ptr<const char> in_path, Ptr<const SceFiosResolveWithRangeSyncArgs> args, const char *export_name);
// The scheduler of a path: the second one for a hostN: path when there is more than one
int fios_recommended_scheduler(EmuEnvState &emuenv, int scheduler_count, Ptr<const char> path);

// The orders of every overlay
constexpr int FIOS_ORDER_MIN = 0;
constexpr int FIOS_ORDER_MAX = 0xFF;
