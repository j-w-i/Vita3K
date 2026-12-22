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

#include <../SceFios2Kernel/fios_overlay.h>

#include <io/state.h>
#include <kernel/sync_primitives.h>
#include <module/module.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceFios2User);

EXPORT(int, sceFiosOverlayAddForProcess02, const SceUID pid, Ptr<const SceFiosProcessOverlay> overlay, Ptr<SceUID> out_id) {
    TRACY_FUNC(sceFiosOverlayAddForProcess02, pid, overlay, out_id);
    return fios_overlay_add(emuenv, pid, overlay, out_id, export_name);
}

EXPORT(int, sceFiosOverlayGetInfoForProcess02, const SceUID pid, const SceUID id, Ptr<SceFiosProcessOverlay> out) {
    TRACY_FUNC(sceFiosOverlayGetInfoForProcess02, pid, id, out);
    return fios_overlay_get_info(emuenv, pid, id, out, export_name);
}

EXPORT(int, sceFiosOverlayGetList02, const SceUID pid, const SceUInt32 min_order, const SceUInt32 max_order, Ptr<SceUID> out_ids, const SceSize max_ids, Ptr<SceSize> actual_ids) {
    TRACY_FUNC(sceFiosOverlayGetList02, pid, min_order, max_order, out_ids, max_ids, actual_ids);
    return fios_overlay_get_list(emuenv, pid, min_order, max_order, out_ids, max_ids, actual_ids, export_name);
}

EXPORT(int, sceFiosOverlayGetRecommendedScheduler02, const int scheduler_count, Ptr<const char> path) {
    TRACY_FUNC(sceFiosOverlayGetRecommendedScheduler02, scheduler_count, path);
    return fios_recommended_scheduler(emuenv, scheduler_count, path);
}

EXPORT(int, sceFiosOverlayModifyForProcess02, const SceUID pid, const SceUID id, Ptr<const SceFiosProcessOverlay> overlay) {
    TRACY_FUNC(sceFiosOverlayModifyForProcess02, pid, id, overlay);
    return fios_overlay_modify(emuenv, pid, id, overlay, export_name);
}

EXPORT(int, sceFiosOverlayRemoveForProcess02, const SceUID pid, const SceUID id) {
    TRACY_FUNC(sceFiosOverlayRemoveForProcess02, pid, id);
    return fios_overlay_remove(emuenv, pid, id, export_name);
}

EXPORT(int, sceFiosOverlayResolveSync02, const SceUID pid, const int write, Ptr<const char> in_path, Ptr<char> out_path, const SceSize max_path) {
    TRACY_FUNC(sceFiosOverlayResolveSync02, pid, write, in_path, out_path, max_path);
    return fios_overlay_resolve(emuenv, thread_id, pid, write, in_path, out_path, max_path, max_path, FIOS_ORDER_MIN, FIOS_ORDER_MAX, export_name);
}

EXPORT(int, sceFiosOverlayResolveWithRangeSync02, const SceUID pid, const int write, Ptr<const char> in_path, Ptr<char> out_path, const SceSize max_path, const SceUInt32 min_order, const SceUInt32 max_order) {
    TRACY_FUNC(sceFiosOverlayResolveWithRangeSync02, pid, write, in_path, out_path, max_path, min_order, max_order);
    return fios_overlay_resolve(emuenv, thread_id, pid, write, in_path, out_path, max_path, max_path, min_order & 0xFF, max_order & 0xFF, export_name);
}

EXPORT(int, sceFiosOverlayThreadIsDisabled02) {
    TRACY_FUNC(sceFiosOverlayThreadIsDisabled02);
    return emuenv.io.overlays.is_thread_disabled(thread_id);
}

EXPORT(int, sceFiosOverlayThreadSetDisabled02, const int disabled) {
    TRACY_FUNC(sceFiosOverlayThreadSetDisabled02, disabled);
    emuenv.io.overlays.set_thread_disabled(thread_id, disabled != 0);
    return 0;
}
