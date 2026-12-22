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
#include <io/filesystem.h>
#include <io/functions.h>
#include <io/host_names.h>
#include <io/overlay.h>
#include <io/state.h>
#include <mem/functions.h>
#include <mem/ptr.h>
#include <mem/state.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <random>
#include <thread>
#include <vector>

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

TEST(HostNames, KeepsTheListingOverItsOwnChanges) {
    const HostDirectory host;
    host.add_file("Dir/One");
    if (fs::exists(host.path / "dir"))
        GTEST_SKIP() << "The host finds any letter case itself";
    const fs::path dir = host.path / "Dir";
    HostNames names;
    const auto find = [&](const char *name) { return names.find(host.path, dir / name); };
    EXPECT_EQ(find("TWO"), dir / "TWO");
    {
        const HostNames::Change change(names, dir / "Two");
        host.add_file("Dir/Two");
    }
    EXPECT_EQ(find("TWO"), dir / "Two");
    EXPECT_EQ(find("ONE"), dir / "One");

    // An entry that comes behind the back of a kept listing, with the time put back, isn't seen, so
    // this tells that the directory isn't listed again
    const auto modified = fs::last_write_time(dir);
    host.add_file("Dir/Hidden");
    fs::last_write_time(dir, modified);
    EXPECT_EQ(find("HIDDEN"), dir / "HIDDEN");

    // A change of something else between two own ones is seen
    host.add_file("Dir/Three");
    {
        const HostNames::Change change(names, dir / "Four/");
        fs::create_directory(dir / "Four");
    }
    EXPECT_EQ(find("THREE"), dir / "Three");
    EXPECT_EQ(find("HIDDEN"), dir / "Hidden");
    EXPECT_EQ(find("FOUR"), dir / "Four");

    {
        const HostNames::Change old_change(names, dir / "Two");
        const HostNames::Change new_change(names, dir / "Five");
        fs::rename(dir / "Two", dir / "Five");
    }
    EXPECT_EQ(find("TWO"), dir / "TWO");
    EXPECT_EQ(find("FIVE"), dir / "Five");
    {
        // A change that fails leaves the listing as it was
        const HostNames::Change change(names, dir / "Six");
    }
    EXPECT_EQ(find("SIX"), dir / "SIX");
}

TEST(HostNames, RenamesInANewDirectory) {
    const HostDirectory host;
    host.add_file("Dir/One");
    if (fs::exists(host.path / "dir"))
        GTEST_SKIP() << "The host finds any letter case itself";
    const fs::path dir = host.path / "Dir";
    HostNames names;
    EXPECT_EQ(names.find(host.path, dir / "ONE"), dir / "One");
    {
        const HostNames::Change old_change(names, dir / "One");
        const HostNames::Change new_change(names, dir / "Two");
        fs::rename(dir / "One", dir / "Two");
    }
    EXPECT_EQ(names.find(host.path, dir / "ONE"), dir / "ONE");
    EXPECT_EQ(names.find(host.path, dir / "TWO"), dir / "Two");
}

TEST(HostNames, SeesTheDirectoriesItMakes) {
    const HostDirectory host;
    host.add_file("Dir/One");
    if (fs::exists(host.path / "dir"))
        GTEST_SKIP() << "The host finds any letter case itself";
    const fs::path dir = host.path / "Dir";
    HostNames names;
    const auto find = [&](const char *name) { return names.find(host.path, dir / name); };
    EXPECT_EQ(find("TWO"), dir / "TWO");
    {
        const HostNames::Change change(names, dir / "Two");
        host.add_file("Dir/Two");
    }
    // A host whose times step leaves the time of the change before
    const auto modified = fs::last_write_time(dir);
    std::error_code error;
    names.create_directories(dir / "Sub/Deep/", error);
    EXPECT_FALSE(error);
    fs::last_write_time(dir, modified);
    EXPECT_EQ(find("SUB/DEEP"), dir / "Sub/Deep");

    // One that is there is fine, one below a file isn't
    names.create_directories(dir / "Sub", error);
    EXPECT_FALSE(error);
    names.create_directories(dir / "One/Sub", error);
    EXPECT_TRUE(error);
}

TEST(HostNames, RemovesOneOfTwoLetterCases) {
    const HostDirectory host;
    host.add_file("Dir/Name");
    if (fs::exists(host.path / "dir"))
        GTEST_SKIP() << "The host finds any letter case itself";
    host.add_file("Dir/name");
    const fs::path dir = host.path / "Dir";
    HostNames names;
    EXPECT_EQ(names.find(host.path, dir / "NAME"), dir / "Name");
    {
        const HostNames::Change change(names, dir / "Name");
        fs::remove(dir / "Name");
    }
    EXPECT_EQ(names.find(host.path, dir / "NAME"), dir / "name");
}

TEST(TemporaryFiles, DeletesTheOnesOfAKilledProcess) {
    const HostDirectory host;
    const auto count = [&] { return std::distance(fs::directory_iterator(host.path), fs::directory_iterator()); };
    host.add_file("movie_00000001_0.mp4");
    host.add_file("movie_00000001_1.mp4");
    host.add_file("movies.txt");
    {
        TemporaryFiles files(host.path, "movie");
        // The lock and the file with another name
        EXPECT_EQ(count(), 2);
        const fs::path first = files.make_path(".mp4");
        const fs::path second = files.make_path(".mp4");
        EXPECT_NE(first, second);
        host.add_file(first.filename());
        host.add_file(second.filename());

        // The files stay while anyone may use them
        const TemporaryFiles other(host.path, "movie");
        EXPECT_TRUE(fs::exists(first));
        EXPECT_TRUE(fs::exists(second));
    }
    EXPECT_EQ(count(), 4);
    const TemporaryFiles next(host.path, "movie");
    EXPECT_EQ(count(), 2);
    EXPECT_TRUE(fs::exists(host.path / "movies.txt"));
}

static SceUID add_overlay(FiosOverlays &overlays, const SceFiosOverlayType type, const uint8_t order, const std::string_view dst, const std::string_view src) {
    SceFiosProcessOverlay overlay{};
    overlay.type = type;
    overlay.order = order;
    dst.copy(overlay.dst, sizeof(overlay.dst) - 1);
    src.copy(overlay.src, sizeof(overlay.src) - 1);
    SceUID id = 0;
    EXPECT_EQ(overlays.add(overlay, 1, id), 0);
    return id;
}

TEST(FiosOverlays, KeepsTheOrder) {
    FiosOverlays overlays;
    const SceUID last = add_overlay(overlays, SCE_FIOS_OVERLAY_TYPE_OPAQUE, 5, "ux0:a", "ux0:b");
    const SceUID second = add_overlay(overlays, SCE_FIOS_OVERLAY_TYPE_OPAQUE, 1, "ux0:a", "ux0:b");
    const SceUID first = add_overlay(overlays, SCE_FIOS_OVERLAY_TYPE_OPAQUE, 1, "ux0:a", "ux0:b");
    EXPECT_EQ(overlays.list(0, 0xFF), (std::vector{ first, second, last }));
    EXPECT_EQ(overlays.list(2, 0xFF), std::vector{ last });
    // A changed order moves the overlay, its ID stays
    SceFiosProcessOverlay overlay;
    ASSERT_EQ(overlays.info(last, overlay), 0);
    overlay.order = 0;
    EXPECT_EQ(overlays.modify(last, overlay), 0);
    EXPECT_EQ(overlays.list(0, 0xFF), (std::vector{ last, first, second }));
    EXPECT_EQ(overlays.remove(first), 0);
    EXPECT_EQ(overlays.remove(first), SCE_FIOS_ERROR_BAD_OVERLAY);
}

TEST(FiosOverlays, ResolvesWholeNamesInOnePass) {
    FiosOverlays overlays;
    add_overlay(overlays, SCE_FIOS_OVERLAY_TYPE_OPAQUE, 1, "app0:data", "ux0:patch");
    add_overlay(overlays, SCE_FIOS_OVERLAY_TYPE_WRITABLE, 2, "ux0:patch/save", "ux0:save");
    const auto none = [](const std::string &) { return std::optional<FiosOverlays::Entry>{}; };
    const auto resolve = [&](const char *path, const bool write) { return overlays.resolve(path, write, 0, 0xFF, none); };
    EXPECT_EQ(resolve("app0:/data/x", false), "ux0:/patch/x");
    EXPECT_EQ(resolve("app0:/data", false), "ux0:/patch");
    EXPECT_EQ(resolve("app0:/database", false), "app0:/database");
    EXPECT_EQ(resolve("app0:/data/save/1", true), "ux0:/save/1");
    EXPECT_EQ(resolve("app0:/data/save/1", false), "ux0:/patch/save/1");
}

// A file and guest memory for its bytes, some of which the renderer protects
struct GuestTransferTest : testing::Test {
    static constexpr uint32_t SIZE = KiB(256);
    HostDirectory directory;
    MemState mem;
    Address buffer = 0;
    std::unique_ptr<FileStats> file;

    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        buffer = alloc(mem, SIZE, "buffer");
        const fs::path path = directory.path / "file";
        file = std::make_unique<FileStats>("ux0:file", "file", path, SCE_O_RDWR, FilePtr(fopen(path.string().c_str(), "w+b"), fclose));
        ASSERT_TRUE(file->get_file_pointer());
    }

    void TearDown() override {
        deinit_mem(mem);
    }

    uint8_t *host() {
        return Ptr<uint8_t>(buffer).get(mem);
    }

    void protect(uint32_t offset, uint32_t size, MemPerm perm) {
        add_protect(mem, buffer + offset, size, perm, [](Address, bool) { return true; });
    }
};

TEST_F(GuestTransferTest, a_write_reads_protected_memory) {
    std::fill_n(host(), SIZE, 0x5A);
    protect(0x10000, 0x8000, MemPerm::None);
    ASSERT_EQ(file->write_at(host(), SIZE, 0), SIZE);
    std::vector<uint8_t> data(SIZE);
    ASSERT_EQ(file->read_at(data.data(), SIZE, 0), SIZE);
    EXPECT_EQ(data, std::vector<uint8_t>(SIZE, 0x5A));
}

TEST_F(GuestTransferTest, a_read_goes_on_when_its_memory_gets_protected) {
    const std::vector<uint8_t> data(SIZE, 0xA5);
    ASSERT_EQ(file->write_at(data.data(), SIZE, 0), SIZE);
    std::atomic<bool> stop = false;
    std::thread protector([&] {
        while (!stop)
            protect(0x8000, SIZE - 0x10000, MemPerm::ReadOnly);
    });
    for (int i = 0; i < 200; i++) {
        std::fill_n(host(), SIZE, 0);
        EXPECT_EQ(file->read_at(host(), SIZE, 0), SIZE);
        EXPECT_TRUE(std::equal(data.begin(), data.end(), host()));
    }
    stop = true;
    protector.join();
}

TEST_F(GuestTransferTest, a_transfer_with_unmapped_memory_fails) {
    std::fill_n(host(), SIZE, 0x5A);
    unmap_from_guest(mem, buffer + SIZE / 2, SIZE / 2);
    EXPECT_EQ(file->write_at(host(), SIZE, 0), SIZE / 2);
    EXPECT_EQ(file->write_at(host() + SIZE / 2, SIZE / 2, 0), -1);
}
