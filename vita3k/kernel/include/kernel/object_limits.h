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

#include <kernel/types.h>
#include <mem/functions.h>
#include <mem/util.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>

// Who a kernel object belongs to, which decides if it counts against the app's limits and takes the
// app's main memory
enum class ObjectOwner : uint8_t {
    // The emulator's own, like the objects an HLE library makes where the real one may make others or
    // none. It never takes a place or memory from the app.
    system,
    // Made by guest code through the thread manager, by the app or by a guest module it loaded, or a
    // memory block with a UID, whoever made it, since its pages are the app's too
    app,
};

// The pool a place in the object table is taken from
enum class ObjectPool : uint8_t {
    // Every thread manager object that can't be opened by name, of any class but thread
    plain,
    // Every object that can be opened by name
    openable,
    thread,
};
constexpr std::size_t OBJECT_POOL_COUNT = 3;

// What an app may hold of the kernel
// ==================================
//
// As VitaAutotests measured it on a PS Vita TV on firmware 3.65.
//
//  - Each process has places for 0x800 plain objects, 0x100 openable ones and 0x80 threads. All
//    classes but threads share the first two. A create with no place left gives UID_RL_OVERFLOW.
//  - The system modules in the process hold 16 plain and 20 openable objects when the app starts,
//    which leaves it 2032 and 236. The main thread counts, so an app can create 127 more, and so
//    does the thread that runs a module's start or stop function.
//  - An object keeps its place until its last UID goes, also if that is one an open made. A thread
//    that ended keeps its place until it is deleted.
//  - The UID an open makes takes no place, but one object has at most 238 of them, or as many as the
//    option of a message pipe says. The next open gives UID_MAX_OPEN.
//  - The buffers of a process's message pipes take at most 32 MiB in whole pages, 28 pages of
//    which the system modules hold. A create past that gives ILLEGAL_SIZE. The buffer is taken before
//    the object's place, and a create that then finds no place never gives it back.
//  - Memory blocks and their UIDs are in none of the pools.
//
// Only an object owned by ObjectOwner::app counts. The objects of an HLE library don't, so an app
// can at most make a few more than on a Vita, but is never refused one that a Vita has room for.
// For the same reason the places of the system modules aren't added to those that firmware modules
// loaded as guest code took before the app started, see start_app().
//
// The lock of the object table guards it.
class ObjectLimits {
public:
    // The UIDs that opens may make on one object
    static constexpr SceUInt32 MAX_OPENS = 238;
    static constexpr SceSize MAX_PIPE_BYTES = MiB(32);

    // Takes a place from pool and the pages of a message pipe's buffer, or gives the error for the
    // one that ran out
    SceInt32 take(ObjectPool pool, SceUInt32 pipe_pages) {
        if (pipe_pages > MAX_PIPE_PAGES - used_pipe_pages)
            return SCE_KERNEL_ERROR_ILLEGAL_SIZE;
        // Kept if there is no place, as on a Vita
        used_pipe_pages += pipe_pages;
        SceUInt32 &count = used[index(pool)];
        if (count >= PLACES[index(pool)])
            return SCE_KERNEL_ERROR_UID_RL_OVERFLOW;
        ++count;
        return SCE_KERNEL_OK;
    }

    void give_back(ObjectPool pool, SceUInt32 pipe_pages) {
        assert(used[index(pool)] > 0 && used_pipe_pages >= pipe_pages);
        --used[index(pool)];
        used_pipe_pages -= pipe_pages;
    }

    // Counts what the system modules of a Vita hold when an app starts. The firmware modules that ran
    // as guest code before took a part of it already.
    void start_app() {
        used[index(ObjectPool::plain)] = std::max(used[index(ObjectPool::plain)], SYSTEM_PLAIN);
        used[index(ObjectPool::openable)] = std::max(used[index(ObjectPool::openable)], SYSTEM_OPENABLE);
        used_pipe_pages = std::max(used_pipe_pages, SYSTEM_PIPE_PAGES);
    }

private:
    static constexpr std::size_t index(ObjectPool pool) { return static_cast<std::size_t>(pool); }

    static constexpr std::array<SceUInt32, OBJECT_POOL_COUNT> PLACES{ 0x800, 0x100, 0x80 };
    static constexpr SceUInt32 MAX_PIPE_PAGES = MAX_PIPE_BYTES / GUEST_PAGE_SIZE;
    static constexpr SceUInt32 SYSTEM_PLAIN = 16;
    static constexpr SceUInt32 SYSTEM_OPENABLE = 20;
    static constexpr SceUInt32 SYSTEM_PIPE_PAGES = 28;

    std::array<SceUInt32, OBJECT_POOL_COUNT> used{};
    SceUInt32 used_pipe_pages = 0;
};
