// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/types.h"

namespace Core::Net::P2P {

/// Name sent to the other players (the name the game shows for this player).
void SetLocalLinkName(std::string name);
/// Round trips at or above this are reported once, and again when they recover.
void SetSlowLinkThresholdMs(u32 ms);
u32 SlowLinkThresholdMs();

struct LinkPeer {
    u64 id = 0;
    std::string name;
    std::optional<float> rtt_ms;             // measured by this player
    std::optional<u32> server_rtt_ms;        // that player's round trip to its game server
    std::vector<std::pair<u64, u32>> rtt_to; // that player's round trips to others, by id
};

struct LinkView {
    u64 self_id = 0;
    std::string self_name;
    std::optional<u32> self_server_rtt_ms;
    std::vector<LinkPeer> peers; // only peers that have answered
};

} // namespace Core::Net::P2P
