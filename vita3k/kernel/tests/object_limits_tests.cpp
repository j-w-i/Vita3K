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

#include <kernel/kernel_object.h>

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {
class TestObject final : public WithClass<TestObject, KernelObject> {
public:
    static constexpr UidClass uid_class = UidClass::semaphore;

    explicit TestObject(std::string_view name, bool openable = false, SceUInt32 pages = 0)
        : WithClass(name)
        , openable(openable)
        , pages(pages) {}

    bool is_openable() const override { return openable; }
    SceUInt32 pipe_pages() const override { return pages; }
    SceSize memory_size() const override { return 128; }

private:
    const bool openable;
    const SceUInt32 pages;
};

class TestThread final : public WithClass<TestThread, KernelObject> {
public:
    static constexpr UidClass uid_class = UidClass::thread;

    TestThread()
        : WithClass("thread") {}
};

// The objects of an app, with the UIDs its creates gave
class App {
public:
    KernelObjects objects;
    SceUID next_uid = 1;

    SceUID create(ObjectOwner owner = ObjectOwner::app, bool openable = false, SceUInt32 pages = 0) {
        const SceUID uid = next_uid++;
        return objects.add(Ref<TestObject>::make(std::to_string(uid), openable, pages), uid, owner);
    }
    SceUID create_thread() { return objects.add(Ref<TestThread>::make(), next_uid++, ObjectOwner::app); }
    SceUID open(SceUID uid) { return objects.open(objects.find(uid), next_uid++); }

    // Creates until one fails, returns the UIDs and gives the error
    template <typename Create>
    static std::vector<SceUID> fill(Create make, SceInt32 &error) {
        std::vector<SceUID> uids;
        while ((error = make()) > 0)
            uids.push_back(error);
        return uids;
    }
};
} // namespace

TEST(ObjectLimits, PlainOpenableAndThreadsAreApart) {
    App app;
    app.objects.start_app();
    SceInt32 error;
    const auto plain = App::fill([&] { return app.create(); }, error);
    EXPECT_EQ(plain.size(), 0x800 - 16);
    EXPECT_EQ(error, static_cast<SceInt32>(SCE_KERNEL_ERROR_UID_RL_OVERFLOW));
    const auto openable = App::fill([&] { return app.create(ObjectOwner::app, true); }, error);
    EXPECT_EQ(openable.size(), 0x100 - 20);
    EXPECT_EQ(error, static_cast<SceInt32>(SCE_KERNEL_ERROR_UID_RL_OVERFLOW));
    const auto threads = App::fill([&] { return app.create_thread(); }, error);
    EXPECT_EQ(threads.size(), 0x80);

    // One that goes leaves room for one of its own pool
    EXPECT_TRUE(app.objects.remove<TestObject>(plain[5], 0));
    EXPECT_LT(app.create(ObjectOwner::app, true), 0);
    EXPECT_GT(app.create(), 0);
    EXPECT_LT(app.create(), 0);
    app.objects.erase(threads[3]);
    EXPECT_GT(app.create_thread(), 0);
    EXPECT_LT(app.create_thread(), 0);

    // The emulator's own never fail
    EXPECT_GT(app.create(ObjectOwner::system), 0);

    app.objects.clear();
    EXPECT_EQ(App::fill([&] { return app.create(); }, error).size(), 0x800);
}

TEST(ObjectLimits, FirmwareModulesUseTheSystemPlaces) {
    App app;
    for (int i = 0; i < 10; i++)
        app.create();
    app.objects.start_app();
    SceInt32 error;
    EXPECT_EQ(App::fill([&] { return app.create(); }, error).size(), 0x800 - 16);
}

TEST(ObjectLimits, TheLastUidGivesThePlaceBack) {
    App app;
    SceInt32 error;
    const auto uids = App::fill([&] { return app.create(ObjectOwner::app, true); }, error);
    const SceUID opened = app.open(uids[0]);
    EXPECT_GT(opened, 0);
    EXPECT_TRUE(app.objects.remove<TestObject>(uids[0], 0));
    EXPECT_LT(app.create(ObjectOwner::app, true), 0);
    EXPECT_TRUE(app.objects.close<TestObject>(opened, 0));
    EXPECT_GT(app.create(ObjectOwner::app, true), 0);
    EXPECT_LT(app.create(ObjectOwner::app, true), 0);
}

TEST(ObjectLimits, OpensOfOneObject) {
    App app;
    const SceUID uid = app.create(ObjectOwner::app, true);
    const SceUID other = app.create(ObjectOwner::app, true);
    app.objects.find(other)->max_opens = 0;
    SceInt32 error;
    const auto opened = App::fill([&] { return app.open(uid); }, error);
    EXPECT_EQ(opened.size(), 238);
    EXPECT_EQ(error, static_cast<SceInt32>(SCE_KERNEL_ERROR_UID_MAX_OPEN));
    EXPECT_EQ(app.open(other), static_cast<SceInt32>(SCE_KERNEL_ERROR_UID_MAX_OPEN));
    EXPECT_TRUE(app.objects.close<TestObject>(opened[7], 0));
    EXPECT_GT(app.open(uid), 0);
    EXPECT_LT(app.open(uid), 0);
}

TEST(ObjectLimits, PipeBuffers) {
    App app;
    app.objects.start_app();
    const auto create_pipe = [&](SceUInt32 pages) { return app.create(ObjectOwner::app, false, pages); };
    EXPECT_EQ(create_pipe(0x2000), static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_SIZE));
    const SceUID pipe = create_pipe(0x2000 - 28);
    EXPECT_GT(pipe, 0);
    EXPECT_EQ(create_pipe(1), static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_SIZE));
    EXPECT_TRUE(app.objects.remove<TestObject>(pipe, 0));

    // A create that finds no place keeps the pages it took
    SceInt32 error;
    const auto plain = App::fill([&] { return app.create(); }, error);
    EXPECT_EQ(create_pipe(0x1000), static_cast<SceInt32>(SCE_KERNEL_ERROR_UID_RL_OVERFLOW));
    EXPECT_TRUE(app.objects.remove<TestObject>(plain[0], 0));
    EXPECT_EQ(create_pipe(0x1000), static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_SIZE));
    EXPECT_GT(create_pipe(0x1000 - 28), 0);
}

TEST(ObjectLimits, MemoryOfTheApp) {
    App app;
    // None for the emulator's own, one for an open of it, whose page is kept
    const SceUID own = app.create(ObjectOwner::system, true);
    EXPECT_EQ(app.objects.memory_used(), 0);
    const SceUID opened = app.open(own);
    EXPECT_EQ(app.objects.memory_used(), KiB(4));
    EXPECT_TRUE(app.objects.close<TestObject>(opened, 0));
    EXPECT_TRUE(app.objects.remove<TestObject>(own, 0));
    EXPECT_EQ(app.objects.memory_used(), KiB(4));

    // The places of the ones that went are used again, and the creates and opens that fail take none
    SceInt32 error;
    for (int round = 0; round < 3; round++) {
        const auto plain = App::fill([&] { return app.create(); }, error);
        EXPECT_EQ(plain.size(), 0x800);
        for (int i = 0; i < 0x200; i++)
            EXPECT_LT(app.create(), 0);
        EXPECT_EQ(app.objects.memory_used(), 0x800 * (128 + 32));
        for (const SceUID uid : plain)
            EXPECT_TRUE(app.objects.remove<TestObject>(uid, 0));
        EXPECT_EQ(app.objects.memory_used(), 0x800 * (128 + 32));
    }
}
