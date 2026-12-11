// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>

namespace Common {

std::string GetCurrentThreadName() { return "shadPS4::Test"; }

} // namespace Common

// nhlport: the diagnostic log (common/diag_log.cpp) is not part of the tests.
#include <string_view>
namespace Diag {
void NoteLog(std::string_view, int, const char*, int, const char*, std::string_view) {}
} // namespace Diag
