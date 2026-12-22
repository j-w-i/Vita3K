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
#include <io/functions.h>
#include <io/host_names.h>
#include <io/state.h>

#include <gtest/gtest.h>

#include <chrono>
#include <fstream>
#include <random>

// A directory of its own for a test, removed at its end
class HostDirectory {
public:
    const fs::path path = fs::temp_directory_path() / ("vita3k-io-tests-" + std::to_string(std::random_device{}()));

    HostDirectory() { fs::create_directories(path); }
    ~HostDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    void add_file(const fs::path &name) const {
        fs::create_directories((path / name).parent_path());
        std::ofstream(path / name) << "x";
    }
};

TEST(NormalizePath, MakesOneForm) {
    EXPECT_EQ(device::normalize_path("ux0:data/a"), "ux0:/data/a");
    EXPECT_EQ(device::normalize_path("ux0://data\\\\a//"), "ux0:/data/a");
    EXPECT_EQ(device::normalize_path("ux0:data/./b/../a"), "ux0:/data/a");
    EXPECT_EQ(device::normalize_path("ux0:"), "ux0:/");
    EXPECT_EQ(device::normalize_path("/archive/"), "/archive");
    EXPECT_EQ(device::normalize_path("name"), "name");
    EXPECT_EQ(device::normalize_path(""), "");
}

TEST(ExpandPath, StaysInsideTheVitaFolder) {
    const HostDirectory host;
    IOState io;
    io.redirect_stdio = false;
    io.app_path = "PCSX00000";
    init_device_paths(io);
    const auto expand = [&](const char *path) { return expand_path(io, path, host.path); };
    EXPECT_EQ(expand("ux0:../../etc/passwd"), host.path / "ux0/etc/passwd");
    EXPECT_EQ(expand("ux0:data/../../../etc"), host.path / "ux0/etc");
    EXPECT_EQ(expand("app0:..\\..\\x"), host.path / "ux0/app/PCSX00000/x");
    EXPECT_EQ(expand("app0:a/b/../c"), host.path / "ux0/app/PCSX00000/a/c");
    EXPECT_EQ(expand("app0:ux0:/../../x"), host.path / "ux0/x");
}

TEST(HostNames, FoldsTheLettersOfTheVitaFonts) {
    EXPECT_EQ(HostNames::fold_case("CaseFile.BIN"), "casefile.bin");
    EXPECT_EQ(HostNames::fold_case("ÀÖ×ØÞß"), "àö×øþß");
    EXPECT_EQ(HostNames::fold_case("ΑΟΠΡΣΩ"), "αοπρσω");
    EXPECT_EQ(HostNames::fold_case("ЀЏАПРЯ"), "ѐџапря");
    EXPECT_EQ(HostNames::fold_case("ＡＺ"), "ａｚ");
    EXPECT_EQ(HostNames::fold_case("日本語"), "日本語");
    // Not valid UTF-8, and cut short
    EXPECT_EQ(HostNames::fold_case("\xC3"), "\xC3");
    EXPECT_EQ(HostNames::fold_case("\xEF\xBC"), "\xEF\xBC");
}

TEST(HostNames, FindsAnyLetterCase) {
    const HostDirectory host;
    host.add_file("Data/SubDir/File.Bin");
    if (fs::exists(host.path / "data"))
        GTEST_SKIP() << "The host finds any letter case itself";
    HostNames names;
    const auto find = [&](const char *path) { return names.find(host.path, host.path / path); };
    EXPECT_EQ(find("Data/SubDir/File.Bin"), host.path / "Data/SubDir/File.Bin");
    EXPECT_EQ(find("data/SUBDIR/file.bin"), host.path / "Data/SubDir/File.Bin");
    EXPECT_EQ(find("DATA/subdir"), host.path / "Data/SubDir");
    // A name that isn't there stays as given in the directory that is
    EXPECT_EQ(find("data/subdir/New.File"), host.path / "Data/SubDir/New.File");
    EXPECT_EQ(find("data/Missing/New.File"), host.path / "Data/Missing/New.File");

    // An entry added after the directory was listed is found, and an exact name goes first
    host.add_file("Data/SubDir/NEW.file");
    EXPECT_EQ(find("data/subdir/New.File"), host.path / "Data/SubDir/NEW.file");
    host.add_file("Data/SubDir/New.File");
    EXPECT_EQ(find("data/subdir/New.File"), host.path / "Data/SubDir/New.File");
    fs::remove(host.path / "Data/SubDir/New.File");
    EXPECT_EQ(find("data/subdir/New.File"), host.path / "Data/SubDir/NEW.file");
}

TEST(HostNames, SeesAChangeOfAnOldDirectory) {
    const HostDirectory host;
    host.add_file("Dir/One");
    if (fs::exists(host.path / "dir"))
        GTEST_SKIP() << "The host finds any letter case itself";
    // Old enough that its listing is kept
    fs::last_write_time(host.path / "Dir", fs::file_time_type::clock::now() - std::chrono::hours(1));
    HostNames names;
    EXPECT_EQ(names.find(host.path, host.path / "Dir/ONE"), host.path / "Dir/One");
    EXPECT_EQ(names.find(host.path, host.path / "Dir/TWO"), host.path / "Dir/TWO");
    host.add_file("Dir/Two");
    EXPECT_EQ(names.find(host.path, host.path / "Dir/TWO"), host.path / "Dir/Two");
    fs::remove(host.path / "Dir/Two");
    EXPECT_EQ(names.find(host.path, host.path / "Dir/TWO"), host.path / "Dir/TWO");
}
