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

#include <util/fs.h>

#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

// The names of a Vita's file systems keep their letter case and are found by any. This finds the host
// entry of a name on a host that tells the cases apart. The directories it listed are kept, each one
// until its modification time shows a change, so entries that anything adds or removes are seen. A
// change the emulator makes itself updates the listing, so an app that writes many files in one
// directory doesn't have it listed again for each. Two changes can leave the same time, so while an
// app runs each one has to go through a Change: one made without it right after another isn't seen.
class HostNames {
public:
    // Goes around a host call that adds or removes the entry at a path
    class Change {
    public:
        Change(HostNames &names, const fs::path &path);
        ~Change();
        Change(const Change &) = delete;
        Change &operator=(const Change &) = delete;

    private:
        HostNames &names;
        fs::path path;
        // The parent had a listing, which was right before the change
        bool listed = false;
    };

    // Returns path with each name below base that the host doesn't have replaced by the entry which
    // differs from it only in letter case. A name with no such entry stays, for a create.
    fs::path find(const fs::path &base, const fs::path &path);
    // Makes a directory and the missing ones above it, each as a change of its own
    void create_directories(const fs::path &path, std::error_code &error);
    void clear();

    // The form of a UTF-8 name that its spellings in other letter cases share
    static std::string fold_case(std::string_view name);

private:
    struct Name {
        std::string name;
        // Another entry differs from this one only in letter case
        bool shared;
    };

    struct Directory {
        fs::file_time_type modified;
        // The time before it was listed
        std::time_t listed;
        // The last change was one of the emulator, which names has
        bool own_change = false;
        // The names by their folded form
        std::unordered_map<std::string, Name> names;

        void add(const std::string &name);
        // Tells if the listing holds as long as the modification time stays
        bool is_settled() const;
    };
    using DirectoryPtr = std::shared_ptr<Directory>;

    // The listing of a host directory, or null when the host can't list it. Its names need the mutex.
    DirectoryPtr list(const fs::path &path);
    // Brings the listing of the parent up to date with the entry at path
    void update(const fs::path &path);

    std::mutex mutex;
    std::unordered_map<fs::path::string_type, DirectoryPtr> directories;
};
