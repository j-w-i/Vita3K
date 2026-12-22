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

#include <io/state.h>
#include <kernel/sync_primitives.h>
#include <module/module.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceFios2Kernel);

EXPORT(int, sceFiosKernelOverlayAddForProcess02, const SceUID pid, Ptr<const SceFiosProcessOverlay> overlay, Ptr<SceUID> out_id) {
    TRACY_FUNC(sceFiosKernelOverlayAddForProcess02, pid, overlay, out_id);
    return fios_overlay_add(emuenv, pid, overlay, out_id, export_name);
}

EXPORT(int, sceFiosKernelOverlayGetInfoForProcess02, const SceUID pid, const SceUID id, Ptr<SceFiosProcessOverlay> out) {
    TRACY_FUNC(sceFiosKernelOverlayGetInfoForProcess02, pid, id, out);
    return fios_overlay_get_info(emuenv, pid, id, out, export_name);
}

EXPORT(int, sceFiosKernelOverlayGetList02, const SceUID pid, const SceUInt32 min_order, const SceUInt32 max_order, Ptr<const SceFiosGetListArgs> args) {
    TRACY_FUNC(sceFiosKernelOverlayGetList02, pid, min_order, max_order, args);
    return fios_overlay_get_list(emuenv, pid, min_order, max_order, args, export_name);
}

EXPORT(int, sceFiosKernelOverlayGetRecommendedScheduler02, const int scheduler_count, Ptr<const char> path) {
    TRACY_FUNC(sceFiosKernelOverlayGetRecommendedScheduler02, scheduler_count, path);
    return fios_recommended_scheduler(emuenv, scheduler_count, path);
}

EXPORT(int, sceFiosKernelOverlayModifyForProcess02, const SceUID pid, const SceUID id, Ptr<const SceFiosProcessOverlay> overlay) {
    TRACY_FUNC(sceFiosKernelOverlayModifyForProcess02, pid, id, overlay);
    return fios_overlay_modify(emuenv, pid, id, overlay, export_name);
}

EXPORT(int, sceFiosKernelOverlayRemoveForProcess02, const SceUID pid, const SceUID id) {
    TRACY_FUNC(sceFiosKernelOverlayRemoveForProcess02, pid, id);
    return fios_overlay_remove(emuenv, pid, id, export_name);
}

EXPORT(int, sceFiosKernelOverlayResolveSync02, const SceUID pid, const int write, Ptr<const char> in_path, Ptr<const SceFiosResolveSyncArgs> args) {
    TRACY_FUNC(sceFiosKernelOverlayResolveSync02, pid, write, in_path, args);
    return fios_overlay_resolve(emuenv, thread_id, pid, write, in_path, args, export_name);
}

EXPORT(int, sceFiosKernelOverlayResolveWithRangeSync02, const SceUID pid, const int write, Ptr<const char> in_path, Ptr<const SceFiosResolveWithRangeSyncArgs> args) {
    TRACY_FUNC(sceFiosKernelOverlayResolveWithRangeSync02, pid, write, in_path, args);
    return fios_overlay_resolve(emuenv, thread_id, pid, write, in_path, args, export_name);
}

EXPORT(int, sceFiosKernelOverlayThreadIsDisabled02) {
    TRACY_FUNC(sceFiosKernelOverlayThreadIsDisabled02);
    return emuenv.io.overlays.is_thread_disabled(thread_id);
}

EXPORT(int, sceFiosKernelOverlayThreadSetDisabled02, const int disabled) {
    TRACY_FUNC(sceFiosKernelOverlayThreadSetDisabled02, disabled);
    emuenv.io.overlays.set_thread_disabled(thread_id, disabled != 0);
    return 0;
}
