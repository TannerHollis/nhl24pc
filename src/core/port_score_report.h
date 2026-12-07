// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include "common/types.h"

// nhlport: NHL 24 never puts the score of an online match on the wire, so with
// NHLPORT_REPORT_SCORE=1 it is read from the game's tables when the post-game state is entered and
// POSTed to NHLPORT_REPORT_URL.
namespace Core::ScoreReport {

/// Eboot offsets of the functions to hook. Both start with push rbp; mov rbp, rsp.
inline constexpr u64 ModuleInitHook = 0x51762e0; // ModuleOnlineGameReporting init, rdi = module
inline constexpr u64 PostGameHook = 0x503a570;   // network game enters post-game, rdi = game

bool Enabled();

/// Called on the guest thread that reached one of the hooks. Only reads the game's memory. With
/// NHLPORT_REPORT_SNAPSHOT=1 the first post-game hit returns the addresses a memory snapshot should
/// start from (the stat tables); otherwise nothing.
std::vector<u64> OnHook(u64 eboot_base, u64 offset, u64 rdi);

} // namespace Core::ScoreReport
