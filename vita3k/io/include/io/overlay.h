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

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

// The errors of the overlay calls
constexpr int SCE_FIOS_ERROR_BAD_PATH = 0x80820005;
constexpr int SCE_FIOS_ERROR_BAD_PTR = 0x80820006;
constexpr int SCE_FIOS_ERROR_BAD_SIZE = 0x80820008;
constexpr int SCE_FIOS_ERROR_BAD_PROCESS = 0x80820013;
constexpr int SCE_FIOS_ERROR_PATH_TOO_LONG = 0x80820018;
constexpr int SCE_FIOS_ERROR_TOO_MANY_OVERLAYS = 0x80820019;
constexpr int SCE_FIOS_ERROR_BAD_OVERLAY = 0x8082001A;
constexpr int SCE_FIOS_ERROR_BAD_ORDER = 0x8082001B;
constexpr int SCE_FIOS_ERROR_BAD_RESOLVE_TYPE = 0x80820020;

// The FIOS overlays of the process. An overlay shows what is in its src directory in place of or on
// top of its dst directory, which games use for patches and additional content.
class FiosOverlays {
public:
    // What an overlay looks at in an entry to choose between its dst and its src
    struct Entry {
        bool is_directory;
        // In microseconds
        int64_t modified;
    };
    // Looks up a path, nothing when there is no such entry
    using Lookup = std::function<std::optional<Entry>(const std::string &path)>;

    // Checks and adds an overlay and gives its id, or an error
    int add(const SceFiosProcessOverlay &overlay, SceUID process_id, SceUID &id);
    // Replaces an overlay, which keeps its id
    int modify(SceUID id, const SceFiosProcessOverlay &overlay);
    int remove(SceUID id);
    int info(SceUID id, SceFiosProcessOverlay &out) const;
    // The ids of the overlays with an order from min_order to max_order, in the order they apply
    std::vector<SceUID> list(int min_order, int max_order) const;
    void clear();
    bool empty() const { return count == 0; }

    // Takes a path in the form device::normalize_path() gives through the overlays with an order from min_order to
    // max_order
    std::string resolve(std::string path, bool write, int min_order, int max_order, const Lookup &lookup) const;

    // Turns the overlays of the app off and on for a thread, the ones of the system stay on
    void set_thread_disabled(SceUID thread_id, bool disabled);
    bool is_thread_disabled(SceUID thread_id) const;

private:
    using Table = std::vector<SceFiosProcessOverlay>;

    // Checks an overlay and gives in out the form the table keeps
    static int check(const SceFiosProcessOverlay &overlay, SceFiosProcessOverlay &out);
    // Puts an overlay in its place in the table
    static void insert(Table &table, const SceFiosProcessOverlay &overlay);
    // Replaces the table, with the mutex held
    void publish(Table table);

    mutable std::mutex mutex;
    // In the order they apply. A change replaces the table, so a resolve reads the host files with no
    // lock held.
    std::shared_ptr<const Table> table = std::make_shared<const Table>();
    std::atomic<size_t> count = 0;
    SceUID next_id = 1;
    std::set<SceUID> disabled_threads;
};
