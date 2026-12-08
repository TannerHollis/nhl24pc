// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Round-trip times between the players of a P2P session, measured by the emulator itself.
// Probes travel on the session's own UDP socket as datagrams from and to Wire::LinkProbeVport;
// builds without this code drop them as datagrams for an unbound vport. Each probe carries the
// sender's own round-trip table, so every player learns the whole mesh.

#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/types.h"
#include "core/net/p2p_link_view.h"
#include "core/net/p2p_transport.h"

namespace Core::Net::P2P {

class LinkMonitor {
public:
    // Called when a link crosses the slow threshold (slow == true) and when it recovers.
    using SlowLinkEvent = std::function<void(const std::string& name, float rtt_ms, bool slow)>;

    static constexpr auto ProbeInterval = std::chrono::seconds{1};
    static constexpr auto PeerTimeout = std::chrono::seconds{10};

    explicit LinkMonitor(SlowLinkEvent on_slow_link = {});

    /// Game traffic from a peer keeps it on the list; peers silent for PeerTimeout drop off.
    void NoteHeard(const Endpoint& from, Clock::time_point now);
    /// False if the payload is not a link probe. *reply gets what to send back, if anything.
    bool HandleProbe(std::span<const u8> payload, const Endpoint& from, Clock::time_point now,
                     std::vector<u8>* reply);
    /// Probes that are due.
    std::vector<std::pair<Endpoint, std::vector<u8>>> Tick(Clock::time_point now);
    std::optional<Clock::time_point> NextDeadline() const;
    void SetServerRtt(std::optional<u32> us);
    LinkView View() const;

private:
    struct Peer {
        LinkPeer info;
        Clock::time_point last_heard{};
        Clock::time_point next_probe{};
        bool slow = false;
    };

    std::vector<u8> Encode(bool reply, u64 echo_us) const;
    void NoteRtt(Peer& peer, float sample_ms);

    const u64 self_id_;
    SlowLinkEvent on_slow_link_;
    std::optional<u32> server_rtt_ms_;
    std::map<Endpoint, Peer> peers_;
};

} // namespace Core::Net::P2P
