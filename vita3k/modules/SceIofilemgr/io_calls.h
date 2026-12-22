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
#include <mem/ptr.h>

#include <string>

struct EmuEnvState;

// Copies the path of an io call to host, and takes it through the app's overlays for a call that
// changes the entry or only reads it. Gives the error of a path that can't be copied. A null path isn't
// read, the lookup refuses it.
int read_guest_path(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, bool write, std::string &host);

// Open a file or directory for the app, which can hold a limited number of descriptors. The path is
// null or one read_guest_path gave.
SceUID open_app_file(EmuEnvState &emuenv, SceUID thread_id, const char *path, int flags, SceMode mode, const char *export_name);
SceUID open_app_dir(EmuEnvState &emuenv, SceUID thread_id, const char *path, const char *export_name);

// The async io calls. Each one checks what a Vita checks at the call, queues its work and gives the UID
// of an event that is set when the work ends. The user data of the event is the result of the work, or
// the address of the parameter block when there is one, and the block holds the result.
using AsyncParam = Ptr<SceIoAsyncParam>;
SceUID open_async(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, int flags, SceMode mode, AsyncParam param, const char *export_name);
SceUID close_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, AsyncParam param, const char *export_name);
SceUID read_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, Address buf, SceSize size, AsyncParam param, const char *export_name);
SceUID write_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, Address buf, SceSize size, AsyncParam param, const char *export_name);
SceUID pread_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, Address buf, SceSize size, SceOff offset, AsyncParam param, const char *export_name);
SceUID pwrite_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, Address buf, SceSize size, SceOff offset, AsyncParam param, const char *export_name);
SceUID lseek_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, SceOff offset, SceIoSeekMode whence, AsyncParam param, const char *export_name);
SceUID sync_async(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> device, AsyncParam param, const char *export_name);
SceUID sync_by_fd_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, AsyncParam param, const char *export_name);
SceUID getstat_async(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<SceIoStat> stat, AsyncParam param, const char *export_name);
SceUID getstat_by_fd_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, Ptr<SceIoStat> stat, AsyncParam param, const char *export_name);
SceUID chstat_async(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, Ptr<const SceIoStat> stat, int bits, AsyncParam param, const char *export_name);
SceUID chstat_by_fd_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, Ptr<const SceIoStat> stat, int bits, AsyncParam param, const char *export_name);
SceUID remove_async(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, AsyncParam param, const char *export_name);
SceUID rename_async(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> old_name, Ptr<const char> new_name, AsyncParam param, const char *export_name);
SceUID mkdir_async(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, SceMode mode, AsyncParam param, const char *export_name);
SceUID rmdir_async(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, AsyncParam param, const char *export_name);
SceUID dopen_async(EmuEnvState &emuenv, SceUID thread_id, Ptr<const char> path, AsyncParam param, const char *export_name);
SceUID dread_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, Ptr<SceIoDirent> entry, AsyncParam param, const char *export_name);
SceUID dclose_async(EmuEnvState &emuenv, SceUID thread_id, SceUID fd, AsyncParam param, const char *export_name);

// Ends a request whose result was taken from its event
int complete_async(EmuEnvState &emuenv, SceUID thread_id, SceUID uid, const char *export_name);
// Takes a request that didn't start out of the queue
int cancel_async(EmuEnvState &emuenv, SceUID thread_id, SceUID uid, const char *export_name);
