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

#include <io/filesystem.h>
#include <io/util.h>

#include <util/log.h>

#include <cerrno>
#include <cstdio>
#include <random>

#ifdef _WIN32
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/attr.h>
#endif
#endif
#ifdef __linux__
#include <sys/syscall.h>
#include <sys/xattr.h>
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif
#endif

#ifdef _WIN32
// To open wide files for Boost.Filesystem, we also need the appropriate wide mode flags for Windows, and normal flags for other OS
const wchar_t *translate_open_mode(const int flags) {
    // An APPEND write goes to the end of the file in write_file, so no host mode appends
    if (flags & SCE_O_WRONLY)
        return L"rb+";
    return L"rb";
}
#else
const char *translate_open_mode(const int flags) {
    // An APPEND write goes to the end of the file in write_file, so no host mode appends
    if (flags & SCE_O_WRONLY)
        return "rb+";
    return "rb";
}
#endif

int create_new_file(const fs::path &path) {
#ifdef _WIN32
    FILE *const file = _wfopen(path.generic_wstring().c_str(), L"wbx");
#else
    FILE *const file = std::fopen(path.generic_string().c_str(), "wbx");
#endif
    if (!file)
        return errno;
    std::fclose(file);
    return 0;
}

std::error_code rename_no_replace(const fs::path &from, const fs::path &to) {
#ifdef _WIN32
    if (MoveFileExW(from.generic_wstring().c_str(), to.generic_wstring().c_str(), 0))
        return {};
    return std::error_code(static_cast<int>(GetLastError()), std::system_category());
#elif defined(__APPLE__)
    if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0)
        return {};
    return std::error_code(errno, std::generic_category());
#elif defined(__linux__)
    if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0)
        return {};
    if (errno != ENOSYS && errno != EINVAL)
        return std::error_code(errno, std::generic_category());
    // A kernel or filesystem without the flag gets the check and the rename as two steps
    std::error_code error;
    if (fs::exists(to, error))
        return std::make_error_code(std::errc::file_exists);
    if (error)
        return error;
    fs::rename(from, to, error);
    return error;
#else
    std::error_code error;
    if (fs::exists(to, error))
        return std::make_error_code(std::errc::file_exists);
    if (error)
        return error;
    fs::rename(from, to, error);
    return error;
#endif
}

// Each object holds a shared lock while its files may exist, and the host drops the lock when the process
// ends in any way. So whoever gets the lock alone knows that nothing uses the files that are there.
TemporaryFiles::TemporaryFiles(const fs::path &directory, const std::string &name)
    : directory(directory)
    , name(name)
    , tag(std::random_device{}()) {
    std::error_code error;
    fs::create_directories(directory, error);
    const fs::path lock_path = directory / (name + ".lock");
#ifdef _WIN32
    lock = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) {
        LOG_WARN("Cannot open {}: {}", lock_path, std::system_category().message(static_cast<int>(GetLastError())));
        return;
    }
    OVERLAPPED start{};
    if (LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &start)) {
        delete_leftovers();
        UnlockFileEx(lock, 0, 1, 0, &start);
    }
    LockFileEx(lock, 0, 0, 1, 0, &start);
#else
    lock = open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock < 0) {
        LOG_WARN("Cannot open {}: {}", lock_path, std::generic_category().message(errno));
        return;
    }
    if (flock(lock, LOCK_EX | LOCK_NB) == 0)
        delete_leftovers();
    // Waits only while another process deletes leftovers
    while (flock(lock, LOCK_SH) != 0 && errno == EINTR) {
    }
#endif
}

TemporaryFiles::~TemporaryFiles() {
#ifdef _WIN32
    if (lock != INVALID_HANDLE_VALUE)
        CloseHandle(lock);
#else
    if (lock >= 0)
        close(lock);
#endif
}

fs::path TemporaryFiles::make_path(const std::string &extension) {
    return directory / fmt::format("{}_{:08x}_{}{}", name, tag, count++, extension);
}

void TemporaryFiles::delete_leftovers() const {
    const std::string prefix = name + '_';
    std::error_code error;
    for (fs::directory_iterator entry(directory, error), end; !error && entry != end; entry.increment(error)) {
        if (!fs_utils::path_to_utf8(entry->path().filename()).starts_with(prefix))
            continue;
        std::error_code remove_error;
        fs::remove(entry->path(), remove_error);
        LOG_WARN_IF(remove_error, "Cannot delete {}: {}", entry->path(), remove_error.message());
    }
}

constexpr HostTime MICROSECONDS = 1000000;

#ifdef _WIN32
// The 100 ns steps of a FILETIME from its start in 1601 to 1970
constexpr HostTime FILETIME_UNIX_EPOCH = 116444736000000000;

static HostTime from_filetime(const FILETIME &time) {
    const HostTime steps = (static_cast<HostTime>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    return (steps - FILETIME_UNIX_EPOCH) / 10;
}

static FILETIME to_filetime(const HostTime time) {
    const HostTime steps = time * 10 + FILETIME_UNIX_EPOCH;
    return { static_cast<DWORD>(steps), static_cast<DWORD>(steps >> 32) };
}

// Opens an entry, a directory too, for its attributes only
static HANDLE open_attributes(const fs::path &path, const DWORD access) {
    return CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

bool stat_host(const fs::path &path, HostStat &stat) {
    const HANDLE handle = open_attributes(path, FILE_READ_ATTRIBUTES);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION info;
    const bool found = GetFileInformationByHandle(handle, &info);
    CloseHandle(handle);
    if (!found)
        return false;
    stat.is_directory = info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    stat.is_file = !stat.is_directory;
    stat.read_only = info.dwFileAttributes & FILE_ATTRIBUTE_READONLY;
    stat.size = (static_cast<std::int64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    stat.created = from_filetime(info.ftCreationTime);
    stat.accessed = from_filetime(info.ftLastAccessTime);
    stat.modified = from_filetime(info.ftLastWriteTime);
    return true;
}

int set_host_times(const fs::path &path, const std::optional<HostTime> created, const std::optional<HostTime> accessed, const std::optional<HostTime> modified) {
    const HANDLE handle = open_attributes(path, FILE_WRITE_ATTRIBUTES);
    if (handle == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_ACCESS_DENIED ? EACCES : EIO;
    const FILETIME created_time = to_filetime(created.value_or(0));
    const FILETIME accessed_time = to_filetime(accessed.value_or(0));
    const FILETIME modified_time = to_filetime(modified.value_or(0));
    const bool set = SetFileTime(handle, created ? &created_time : nullptr, accessed ? &accessed_time : nullptr, modified ? &modified_time : nullptr);
    CloseHandle(handle);
    return set ? 0 : EIO;
}
#else
static HostTime from_timespec(const timespec &time) {
    return static_cast<HostTime>(time.tv_sec) * MICROSECONDS + time.tv_nsec / 1000;
}

static timespec to_timespec(const HostTime time) {
    // The nanoseconds count up from the second before a time before 1970
    const HostTime rest = (time % MICROSECONDS + MICROSECONDS) % MICROSECONDS;
    timespec result{};
    result.tv_sec = static_cast<time_t>((time - rest) / MICROSECONDS);
    result.tv_nsec = static_cast<long>(rest * 1000);
    return result;
}

#ifdef __linux__
// Linux has no call that sets the creation time of a file, so it is kept in this attribute
constexpr const char *CREATED_ATTRIBUTE = "user.vita3k.created";

static HostTime creation_time(const fs::path &path, const struct ::stat &entry) {
    HostTime created;
    if (getxattr(path.c_str(), CREATED_ATTRIBUTE, &created, sizeof(created)) == sizeof(created))
        return created;
    // The time of the last change of the entry stands in for it
    return from_timespec(entry.st_ctim);
}

static int set_creation_time(const fs::path &path, const HostTime created) {
    if (setxattr(path.c_str(), CREATED_ATTRIBUTE, &created, sizeof(created), 0) == 0)
        return 0;
    if (errno != EACCES)
        return errno == ENOTSUP ? 0 : errno;
    // An attribute needs write access to the entry, which a read only one gets for the change
    struct ::stat entry;
    if (::stat(path.c_str(), &entry) != 0)
        return errno;
    if ((entry.st_mode & S_IWUSR) || chmod(path.c_str(), (entry.st_mode & 07777) | S_IWUSR) != 0)
        return EACCES;
    const int error = setxattr(path.c_str(), CREATED_ATTRIBUTE, &created, sizeof(created), 0) == 0 ? 0 : errno;
    chmod(path.c_str(), entry.st_mode & 07777);
    return error;
}
#elif defined(__APPLE__)
static HostTime creation_time(const fs::path &, const struct ::stat &entry) {
    return from_timespec(entry.st_birthtimespec);
}

static int set_creation_time(const fs::path &path, const HostTime created) {
    attrlist attributes{};
    attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
    attributes.commonattr = ATTR_CMN_CRTIME;
    timespec time = to_timespec(created);
    if (setattrlist(path.c_str(), &attributes, &time, sizeof(time), 0) == 0)
        return 0;
    return errno == ENOTSUP ? 0 : errno;
}
#else
static HostTime creation_time(const fs::path &, const struct ::stat &entry) {
    return from_timespec(entry.st_ctim);
}

static int set_creation_time(const fs::path &, const HostTime) {
    return 0;
}
#endif

bool stat_host(const fs::path &path, HostStat &stat) {
    struct ::stat entry;
    if (::stat(path.c_str(), &entry) != 0)
        return false;
    stat.is_file = S_ISREG(entry.st_mode);
    stat.is_directory = S_ISDIR(entry.st_mode);
    stat.read_only = !(entry.st_mode & S_IWUSR);
    stat.size = entry.st_size;
    stat.created = creation_time(path, entry);
#ifdef __APPLE__
    stat.accessed = from_timespec(entry.st_atimespec);
    stat.modified = from_timespec(entry.st_mtimespec);
#else
    stat.accessed = from_timespec(entry.st_atim);
    stat.modified = from_timespec(entry.st_mtim);
#endif
    return true;
}

int set_host_times(const fs::path &path, const std::optional<HostTime> created, const std::optional<HostTime> accessed, const std::optional<HostTime> modified) {
#ifdef __APPLE__
    struct ::stat entry;
    const bool keep_created = modified && !created && ::stat(path.c_str(), &entry) == 0;
#endif
    timespec times[2]{};
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_nsec = UTIME_OMIT;
    if (accessed)
        times[0] = to_timespec(*accessed);
    if (modified)
        times[1] = to_timespec(*modified);
    if ((accessed || modified) && utimensat(AT_FDCWD, path.c_str(), times, 0) != 0)
        return errno;
    // The creation time goes last, since macOS moves it back to a modification time before it
    if (created)
        return set_creation_time(path, *created);
#ifdef __APPLE__
    if (keep_created && *modified < from_timespec(entry.st_birthtimespec))
        return set_creation_time(path, from_timespec(entry.st_birthtimespec));
#endif
    return 0;
}
#endif
