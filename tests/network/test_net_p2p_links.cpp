// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Link probes between players: round trips, shared tables, peer expiry, slow-link reports.

#include <gtest/gtest.h>

#include "core/net/p2p_link_monitor.h"

using namespace Core::Net::P2P;
using namespace std::chrono_literals;

namespace {

const Endpoint kA = Endpoint::IPv4("192.0.2.10", 3658);
const Endpoint kB = Endpoint::IPv4("192.0.2.11", 3658);
const Endpoint kC = Endpoint::IPv4("192.0.2.12", 3658);

// One probe from `from` to `to` and the reply back, with `delay` each way.
void RoundTrip(LinkMonitor& from, const Endpoint& from_ep, LinkMonitor& to, const Endpoint& to_ep,
               Clock::time_point& now, Clock::duration delay) {
    const auto probes = from.Tick(now);
    std::vector<u8> probe;
    for (const auto& [endpoint, bytes] : probes) {
        if (endpoint == to_ep) {
            probe = bytes;
        }
    }
    ASSERT_FALSE(probe.empty());
    now += delay;
    std::vector<u8> reply;
    ASSERT_TRUE(to.HandleProbe(probe, from_ep, now, &reply));
    ASSERT_FALSE(reply.empty());
    now += delay;
    std::vector<u8> none;
    ASSERT_TRUE(from.HandleProbe(reply, to_ep, now, &none));
    EXPECT_TRUE(none.empty());
}

const LinkPeer* Find(const LinkView& view, u64 id) {
    for (const auto& peer : view.peers) {
        if (peer.id == id) {
            return &peer;
        }
    }
    return nullptr;
}

} // namespace

TEST(NetP2PLinks, MeasuresRoundTripAndLearnsPeer) {
    LinkMonitor a, b;
    auto now = Clock::now();
    a.NoteHeard(kB, now);
    b.SetServerRtt(31'400);
    RoundTrip(a, kA, b, kB, now, 20ms);

    const auto view = a.View();
    ASSERT_EQ(view.peers.size(), 1u);
    EXPECT_EQ(view.peers[0].id, b.View().self_id);
    ASSERT_TRUE(view.peers[0].rtt_ms);
    EXPECT_NEAR(*view.peers[0].rtt_ms, 40.0f, 0.5f);
    EXPECT_EQ(view.peers[0].server_rtt_ms, 31u);
    // b learned of a from the probe, but has not measured it yet.
    ASSERT_EQ(b.View().peers.size(), 1u);
    EXPECT_FALSE(b.View().peers[0].rtt_ms);
}

TEST(NetP2PLinks, SharesTablesSoEveryPlayerSeesTheMesh) {
    LinkMonitor a, b, c;
    auto now = Clock::now();
    b.NoteHeard(kC, now);
    RoundTrip(b, kB, c, kC, now, 30ms); // b measures b-c = 60 ms
    a.NoteHeard(kB, now);
    RoundTrip(a, kA, b, kB, now, 5ms); // b's reply carries its table

    const auto view = a.View();
    const auto* peer_b = Find(view, b.View().self_id);
    ASSERT_NE(peer_b, nullptr);
    ASSERT_EQ(peer_b->rtt_to.size(), 1u);
    EXPECT_EQ(peer_b->rtt_to[0].first, c.View().self_id);
    EXPECT_EQ(peer_b->rtt_to[0].second, 60u);
}

TEST(NetP2PLinks, ProbesOncePerIntervalAndDropsSilentPeers) {
    LinkMonitor a;
    auto now = Clock::now();
    a.NoteHeard(kB, now);
    EXPECT_EQ(a.Tick(now).size(), 1u);
    EXPECT_TRUE(a.Tick(now + 500ms).empty());
    EXPECT_EQ(a.Tick(now + LinkMonitor::ProbeInterval).size(), 1u);
    EXPECT_TRUE(a.Tick(now + LinkMonitor::PeerTimeout + 1s).empty());
    EXPECT_FALSE(a.NextDeadline());
}

TEST(NetP2PLinks, IgnoresOtherPayloads) {
    LinkMonitor a;
    std::vector<u8> reply;
    const std::vector<u8> game{'N', 'L', 'N', 'K', 9, 0};
    EXPECT_FALSE(a.HandleProbe(game, kB, Clock::now(), &reply));
    EXPECT_FALSE(a.HandleProbe(std::vector<u8>{1, 2, 3}, kB, Clock::now(), &reply));
    EXPECT_TRUE(a.View().peers.empty());
}

TEST(NetP2PLinks, ReportsSlowLinkOnceAndRecovery) {
    SetSlowLinkThresholdMs(100);
    std::vector<bool> events;
    LinkMonitor a([&](const std::string&, float, bool slow) { events.push_back(slow); });
    LinkMonitor b;
    auto now = Clock::now();
    a.NoteHeard(kB, now);
    for (int i = 0; i < 3; ++i) {
        RoundTrip(a, kA, b, kB, now, 100ms); // 200 ms
        now += LinkMonitor::ProbeInterval;
        a.NoteHeard(kB, now);
    }
    for (int i = 0; i < 12; ++i) {
        RoundTrip(a, kA, b, kB, now, 5ms);
        now += LinkMonitor::ProbeInterval;
        a.NoteHeard(kB, now);
    }
    EXPECT_EQ(events, (std::vector<bool>{true, false}));
    SetSlowLinkThresholdMs(150);
}
