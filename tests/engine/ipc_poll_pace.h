// SPDX-License-Identifier: GPL-2.0-or-later
//
// Pace for test loops that send one IPC request per turn.
//
// IpcServer closes a session that sends more than 128 requests
// in one second (IpcServerOptions::rate_limit_per_sec). A short
// sleep only stays under that by luck: with the default Windows
// timer 2-5 ms really takes ~15 ms, with a 1 ms timer (EngineHost
// asks for one) it is as short as written, and the session dies
// with rate_limited. 20 ms is at most 50 requests/s either way.

#pragma once

#include <chrono>

namespace ipc_test
{

constexpr std::chrono::milliseconds kIpcPollPace{ 20 };

} /* namespace ipc_test */
