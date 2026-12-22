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

#include <io/device.h>
#include <io/overlay.h>

#include <algorithm>
#include <cstring>
#include <iterator>

int FiosOverlays::check(const SceFiosProcessOverlay &overlay, SceFiosProcessOverlay &out) {
    if (overlay.type > SCE_FIOS_OVERLAY_TYPE_WRITABLE)
        return SCE_FIOS_ERROR_BAD_OVERLAY;
    out = {};
    out.type = overlay.type;
    out.order = overlay.order;
    // The lengths, the process and the id the app filled in aren't read
    const auto copy_path = [](const auto &in, auto &path, uint16_t &length) {
        const size_t in_length = strnlen(in, std::size(in));
        if (in_length == std::size(in))
            return SCE_FIOS_ERROR_PATH_TOO_LONG;
        const std::string plain = device::normalize_path({ in, in_length });
        // The root of a device can't be overlaid
        if (plain.empty() || plain.ends_with('/'))
            return SCE_FIOS_ERROR_BAD_PATH;
        if (plain.size() >= std::size(path))
            return SCE_FIOS_ERROR_PATH_TOO_LONG;
        plain.copy(path, plain.size());
        length = static_cast<uint16_t>(plain.size());
        return 0;
    };
    if (const int error = copy_path(overlay.dst, out.dst, out.dst_length); error != 0)
        return error;
    return copy_path(overlay.src, out.src, out.src_length);
}

void FiosOverlays::insert(Table &table, const SceFiosProcessOverlay &overlay) {
    // Of overlays of one order the last one added applies first
    const auto place = std::ranges::lower_bound(table, overlay.order, {}, &SceFiosProcessOverlay::order);
    table.insert(place, overlay);
}

void FiosOverlays::publish(Table new_table) {
    count = new_table.size();
    table = std::make_shared<const Table>(std::move(new_table));
}

int FiosOverlays::add(const SceFiosProcessOverlay &overlay, const SceUID process_id, SceUID &id) {
    SceFiosProcessOverlay added;
    if (const int error = check(overlay, added); error != 0)
        return error;
    const std::lock_guard lock(mutex);
    if (table->size() >= SCE_FIOS_OVERLAY_MAX_OVERLAYS)
        return SCE_FIOS_ERROR_TOO_MANY_OVERLAYS;
    added.process_id = process_id;
    added.id = next_id++;
    id = added.id;
    Table changed = *table;
    insert(changed, added);
    publish(std::move(changed));
    return 0;
}

int FiosOverlays::modify(const SceUID id, const SceFiosProcessOverlay &overlay) {
    SceFiosProcessOverlay modified;
    if (const int error = check(overlay, modified); error != 0)
        return error;
    const std::lock_guard lock(mutex);
    Table changed = *table;
    const auto entry = std::ranges::find(changed, id, &SceFiosProcessOverlay::id);
    if (entry == changed.end())
        return SCE_FIOS_ERROR_BAD_OVERLAY;
    modified.process_id = entry->process_id;
    modified.id = id;
    if (modified.order == entry->order) {
        *entry = modified;
    } else {
        changed.erase(entry);
        insert(changed, modified);
    }
    publish(std::move(changed));
    return 0;
}

int FiosOverlays::remove(const SceUID id) {
    const std::lock_guard lock(mutex);
    Table changed = *table;
    if (std::erase_if(changed, [&](const SceFiosProcessOverlay &overlay) { return overlay.id == id; }) == 0)
        return SCE_FIOS_ERROR_BAD_OVERLAY;
    publish(std::move(changed));
    return 0;
}

int FiosOverlays::info(const SceUID id, SceFiosProcessOverlay &out) const {
    const std::lock_guard lock(mutex);
    const auto entry = std::ranges::find(*table, id, &SceFiosProcessOverlay::id);
    if (entry == table->end())
        return SCE_FIOS_ERROR_BAD_OVERLAY;
    out = *entry;
    return 0;
}

std::vector<SceUID> FiosOverlays::list(const int min_order, const int max_order) const {
    const std::lock_guard lock(mutex);
    std::vector<SceUID> ids;
    for (const SceFiosProcessOverlay &overlay : *table) {
        if (overlay.order >= min_order && overlay.order <= max_order)
            ids.push_back(overlay.id);
    }
    return ids;
}

void FiosOverlays::clear() {
    const std::lock_guard lock(mutex);
    publish({});
    next_id = 1;
    disabled_threads.clear();
}

// Tells if a path that both dst and src may have is taken from src
static bool takes_src(const SceFiosOverlayType type, const bool write, const std::string &dst, const std::string &src, const FiosOverlays::Lookup &lookup) {
    if (type == SCE_FIOS_OVERLAY_TYPE_OPAQUE || (type == SCE_FIOS_OVERLAY_TYPE_WRITABLE && write))
        return true;
    const auto src_entry = lookup(src);
    if (!src_entry)
        return false;
    if (type != SCE_FIOS_OVERLAY_TYPE_NEWER)
        return true;
    // A directory that both have stays the one of dst
    const auto dst_entry = lookup(dst);
    return !dst_entry || (!dst_entry->is_directory && src_entry->modified > dst_entry->modified);
}

std::string FiosOverlays::resolve(std::string path, const bool write, const int min_order, const int max_order, const Lookup &lookup) const {
    std::shared_ptr<const Table> overlays;
    {
        const std::lock_guard lock(mutex);
        overlays = table;
    }
    // Each overlay takes the path the ones before it gave
    for (const SceFiosProcessOverlay &overlay : *overlays) {
        if (overlay.order < min_order || overlay.order > max_order)
            continue;
        const std::string_view dst(overlay.dst, overlay.dst_length);
        // Only whole names match, in the same letter case
        if (!path.starts_with(dst) || (path.size() > dst.size() && path[dst.size()] != '/'))
            continue;
        std::string src = std::string(overlay.src, overlay.src_length) + path.substr(dst.size());
        if (takes_src(overlay.type, write, path, src, lookup))
            path = std::move(src);
    }
    return path;
}

void FiosOverlays::set_thread_disabled(const SceUID thread_id, const bool disabled) {
    const std::lock_guard lock(mutex);
    if (disabled)
        disabled_threads.insert(thread_id);
    else
        disabled_threads.erase(thread_id);
}

bool FiosOverlays::is_thread_disabled(const SceUID thread_id) const {
    const std::lock_guard lock(mutex);
    return disabled_threads.contains(thread_id);
}
