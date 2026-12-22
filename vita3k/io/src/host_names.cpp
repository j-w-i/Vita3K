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

#include <io/host_names.h>

// How many directories are kept
constexpr size_t DIRECTORIES_MAX = 1024;
// How much older than its listing the last change of a directory must be for the listing to be kept.
// The modification times of some host file systems step by 2 seconds.
constexpr std::time_t MODIFIED_STEP = 3;

std::string HostNames::fold_case(const std::string_view name) {
    std::string folded(name);
    const auto byte = [&](const size_t i) { return i < folded.size() ? static_cast<unsigned char>(folded[i]) : 0; };
    const auto between = [](const int value, const int first, const int last) { return value >= first && value <= last; };
    const auto put = [&](const size_t i, const int value) { folded[i] = static_cast<char>(value); };
    // The capitals of ASCII, Latin 1, Greek, Cyrillic and the full width Latin letters. A byte is
    // looked at with the ones before it, so a name that isn't valid UTF-8 is only compared as it is.
    for (size_t i = 0; i < folded.size(); i++) {
        const int first = byte(i);
        const int second = byte(i + 1);
        if (between(first, 'A', 'Z')) {
            put(i, first + 0x20);
        } else if (first == 0xC3 && between(second, 0x80, 0x9E) && second != 0x97) {
            put(i + 1, second + 0x20);
        } else if (first == 0xCE && between(second, 0x91, 0x9F)) {
            put(i + 1, second + 0x20);
        } else if (first == 0xCE && between(second, 0xA0, 0xA9)) {
            put(i, 0xCF);
            put(i + 1, second - 0x20);
        } else if (first == 0xD0 && between(second, 0x80, 0x8F)) {
            put(i, 0xD1);
            put(i + 1, second + 0x10);
        } else if (first == 0xD0 && between(second, 0x90, 0x9F)) {
            put(i + 1, second + 0x20);
        } else if (first == 0xD0 && between(second, 0xA0, 0xAF)) {
            put(i, 0xD1);
            put(i + 1, second - 0x20);
        } else if (first == 0xEF && second == 0xBC && between(byte(i + 2), 0xA1, 0xBA)) {
            put(i + 1, 0xBD);
            put(i + 2, byte(i + 2) - 0x20);
        }
        // The bytes after a lead byte are done
        if (first >= 0xC0)
            i += first >= 0xE0 ? 2 : 1;
    }
    return folded;
}

void HostNames::Directory::add(const std::string &name) {
    const auto [same, added] = names.try_emplace(fold_case(name), Name{ name, false });
    if (added || same->second.name == name)
        return;
    same->second.shared = true;
    // Of names that differ only in letter case the same one is always taken
    if (name < same->second.name)
        same->second.name = name;
}

bool HostNames::Directory::is_settled() const {
    if (own_change)
        return true;
    // A change right after the listing can leave the time as it was, so a directory that had just
    // changed when it was listed is listed again. A time further in the future, like the one of a
    // file server with another clock, only says that it didn't change.
    const std::time_t changed = fs_utils::to_time_t(modified);
    return changed + MODIFIED_STEP <= listed || changed > listed + MODIFIED_STEP;
}

HostNames::DirectoryPtr HostNames::list(const fs::path &path) {
    std::error_code error;
    const fs::file_time_type modified = fs::last_write_time(path, error);
    if (error)
        return nullptr;
    {
        const std::lock_guard lock(mutex);
        const auto known = directories.find(path.native());
        if (known != directories.end() && known->second->modified == modified && known->second->is_settled())
            return known->second;
    }

    const auto directory = std::make_shared<Directory>();
    directory->modified = modified;
    directory->listed = std::time(nullptr);
    for (fs::directory_iterator entry(path, error), end; !error && entry != end; entry.increment(error))
        directory->add(fs_utils::path_to_utf8(entry->path().filename()));
    if (error)
        return nullptr;

    const std::lock_guard lock(mutex);
    if (directories.size() >= DIRECTORIES_MAX)
        directories.clear();
    directories[path.native()] = directory;
    return directory;
}

fs::path HostNames::find(const fs::path &base, const fs::path &path) {
    std::error_code error;
    // The part of the path that exists is most of it, so it is looked for from the end
    if (path == base || !path.has_relative_path() || fs::exists(path, error))
        return path;
    const fs::path name = path.filename();
    const fs::path parent = find(base, path.parent_path());
    if (name.empty())
        return parent / "";
    fs::path same = parent / name;
    // The parent may have had another letter case
    if (parent != path.parent_path() && fs::exists(same, error))
        return same;
    const DirectoryPtr directory = list(parent);
    if (!directory)
        return same;
    const std::string folded = fold_case(fs_utils::path_to_utf8(name));
    const std::lock_guard lock(mutex);
    const auto entry = directory->names.find(folded);
    return entry == directory->names.end() ? same : parent / fs_utils::utf8_to_path(entry->second.name);
}

void HostNames::update(const fs::path &path) {
    const std::string name = fs_utils::path_to_utf8(path.filename());
    const std::string folded = fold_case(name);
    const std::lock_guard lock(mutex);
    const auto known = directories.find(path.parent_path().native());
    if (known == directories.end())
        return;
    const DirectoryPtr directory = known->second;
    // The time is read before the entry, so another change in between shows as a new time
    std::error_code error;
    const fs::file_time_type modified = fs::last_write_time(path.parent_path(), error);
    if (error) {
        directories.erase(known);
        return;
    }
    const bool exists = fs::exists(fs::symlink_status(path, error));
    const auto entry = directory->names.find(folded);
    const bool listed = entry != directory->names.end() && (entry->second.name == name || entry->second.shared);
    // Without a change here, a new time comes from something else
    if (exists == listed)
        return;
    if (exists) {
        directory->add(name);
    } else if (entry->second.shared) {
        // The other name isn't known
        directories.erase(known);
        return;
    } else {
        directory->names.erase(entry);
    }
    directory->modified = modified;
    directory->own_change = true;
}

HostNames::Change::Change(HostNames &names, const fs::path &path)
    : names(names)
    // A directory can be given with a separator at its end
    , path(path.has_filename() ? path : path.parent_path()) {
    const fs::path parent = this->path.parent_path();
    {
        const std::lock_guard lock(names.mutex);
        if (!names.directories.contains(parent.native()))
            return;
    }
    // Something else may have changed the directory since it was listed
    listed = names.list(parent) != nullptr;
}

HostNames::Change::~Change() {
    if (listed)
        names.update(path);
}

void HostNames::create_directories(const fs::path &path, std::error_code &error) {
    std::vector<fs::path> missing;
    for (fs::path directory = path.has_filename() ? path : path.parent_path(); directory.has_relative_path() && !fs::exists(directory, error); directory = directory.parent_path())
        missing.push_back(directory);
    for (auto directory = missing.rbegin(); directory != missing.rend(); ++directory) {
        const Change change(*this, *directory);
        if (!fs::create_directory(*directory, error))
            break;
    }
    // This finds every directory made, or tells why one can't be
    fs::create_directories(path, error);
}

void HostNames::clear() {
    const std::lock_guard lock(mutex);
    directories.clear();
}
