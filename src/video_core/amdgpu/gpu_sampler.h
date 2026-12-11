// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace NhlSampler {

/// Starts sampling the calling thread's call stacks if NHLPORT_SAMPLER=1; otherwise does nothing.
void StartForCurrentThread();

} // namespace NhlSampler
