// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>

#include "common/types.h"

struct SDL_Window;

/// Shown in the game's window while the main thread is busy loading, before the first frame. It is
/// drawn from inside the slow loops: each calls Step, which also keeps the window responding.
/// Windows only; elsewhere, and on every thread except the one that called Open, these do nothing.
namespace Core::LoadingScreen {

void Open(SDL_Window* window);

/// A part of the loading with `total` steps. The numbers are shown if `show_count`.
void Begin(std::string_view text, u32 total, bool show_count);
void Step(u32 done);

void Close();

} // namespace Core::LoadingScreen
