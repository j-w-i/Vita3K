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

#include "ngs_test.h"

using ngs::BussType;

// A stereo sound of one level on each channel
static std::vector<int16_t> constant_sound(const int16_t left, const int16_t right, const int frames = 4 * GRANULARITY) {
    std::vector<int16_t> samples;
    for (int i = 0; i < frames; i++) {
        samples.push_back(left);
        samples.push_back(right);
    }
    return samples;
}

TEST_F(NgsTest, source_queued_before_its_bus) {
    ngs::Voice *master = make_voice(BussType::BUSS_MASTER);
    ngs::Voice *bus = make_voice(BussType::BUSS_MIXER);
    ngs::Voice *source = make_player(constant_sound(1000, -2000));
    connect(source, bus);
    connect(bus, master);

    EXPECT_TRUE(play(master));
    EXPECT_TRUE(play(source));
    EXPECT_TRUE(play(bus));
    update();
    EXPECT_EQ(output(master)[0], 1000);
    EXPECT_EQ(output(master)[1], -2000);
}

TEST_F(NgsTest, bus_resumed_after_its_sources) {
    ngs::Voice *master = make_voice(BussType::BUSS_MASTER);
    ngs::Voice *second_bus = make_voice(BussType::BUSS_MIXER);
    ngs::Voice *first_bus = make_voice(BussType::BUSS_MIXER);
    ngs::Voice *source = make_player(constant_sound(1000, -2000));
    ngs::Voice *other_source = make_player(constant_sound(10, 20));
    connect(source, first_bus);
    connect(first_bus, second_bus);
    connect(second_bus, master);
    connect(other_source, second_bus);
    connect(other_source, master);

    ngs::VoiceScheduler &scheduler = system->voice_scheduler;
    for (ngs::Voice *voice : { master, second_bus, first_bus })
        EXPECT_TRUE(play(voice));
    EXPECT_TRUE(scheduler.pause(mem, second_bus));
    EXPECT_TRUE(scheduler.pause(mem, first_bus));
    EXPECT_TRUE(play(source));
    EXPECT_TRUE(play(other_source));
    update();
    EXPECT_EQ(output(master)[0], 10);
    EXPECT_TRUE(scheduler.resume(mem, second_bus));
    EXPECT_TRUE(scheduler.resume(mem, first_bus));
    update();
    EXPECT_EQ(output(master)[0], 1020);
    EXPECT_EQ(output(master)[1], -1960);
}

TEST_F(NgsTest, route_made_while_playing) {
    ngs::Voice *master = make_voice(BussType::BUSS_MASTER);
    ngs::Voice *bus = make_voice(BussType::BUSS_MIXER);
    ngs::Voice *source = make_player(constant_sound(1000, -2000));
    for (ngs::Voice *voice : { master, bus, source })
        EXPECT_TRUE(play(voice));
    connect(source, bus);
    connect(bus, master);
    update();
    EXPECT_EQ(output(master)[0], 1000);
}

TEST_F(NgsTest, cycles_are_refused) {
    ngs::Voice *first = make_voice(BussType::BUSS_MIXER);
    ngs::Voice *second = make_voice(BussType::BUSS_MIXER);
    ngs::Voice *third = make_voice(BussType::BUSS_MIXER);
    EXPECT_EQ(try_connect(first, first).error(), ngs::PatchError::Dependency);

    connect(first, second);
    connect(second, third);
    EXPECT_EQ(try_connect(third, first).error(), ngs::PatchError::Dependency);
    EXPECT_EQ(try_connect(second, first).error(), ngs::PatchError::Dependency);
    // The refused routes took no slot, and a second way to a voice is no cycle
    connect(first, third);
    connect(third, make_voice(BussType::BUSS_MASTER));
    for (ngs::Voice *voice : { third, second, first })
        EXPECT_TRUE(play(voice));
    EXPECT_EQ(system->voice_scheduler.queue, (std::vector<ngs::Voice *>{ first, second, third }));
}

TEST_F(NgsTest, route_errors) {
    ngs::Voice *source = make_voice(BussType::BUSS_MIXER, 2, 1);
    ngs::Voice *dest = make_voice(BussType::BUSS_MIXER);
    connect(source, dest);
    EXPECT_EQ(try_connect(source, dest).error(), ngs::PatchError::NotAvailable);

    ngs::Voice *elsewhere = make_voice(BussType::BUSS_MASTER, 2, 1, make_system());
    EXPECT_EQ(try_connect(dest, elsewhere).error(), ngs::PatchError::SystemMismatch);
}
