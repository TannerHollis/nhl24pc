// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <random>

#include "core/net/p2p_link_monitor.h"

namespace Core::Net::P2P {

namespace {

// "NLNK" ver type id:8 echo_us:8 server_ms:2 name_len:1 name n:1 { id:8 rtt_ms:2 } * n
constexpr std::array<u8, 4> Magic{'N', 'L', 'N', 'K'};
constexpr u8 Version = 1;
constexpr u8 TypeProbe = 0;
constexpr u8 TypeReply = 1;
constexpr u16 Unknown = 0xFFFF;
constexpr size_t MaxName = 32;
constexpr size_t MaxEntries = 16;

std::mutex g_name_mutex;
std::string g_local_name;
std::atomic<u32> g_slow_ms{150};

u64 NowUs(Clock::time_point t) {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count());
}

u64 NewId() {
    std::random_device device;
    const u64 id = (static_cast<u64>(device()) << 32) ^ device() ^
                   static_cast<u64>(Clock::now().time_since_epoch().count());
    return id != 0 ? id : 1;
}

void Put(std::vector<u8>& out, u64 value, int bytes) {
    for (int i = bytes - 1; i >= 0; --i) {
        out.push_back(static_cast<u8>(value >> (i * 8)));
    }
}

class Reader {
public:
    explicit Reader(std::span<const u8> data) : data_(data) {}
    bool Get(u64& value, int bytes) {
        if (offset_ + bytes > data_.size()) {
            return false;
        }
        value = 0;
        for (int i = 0; i < bytes; ++i) {
            value = (value << 8) | data_[offset_++];
        }
        return true;
    }
    bool Get(std::string& value, size_t length) {
        if (offset_ + length > data_.size()) {
            return false;
        }
        value.assign(reinterpret_cast<const char*>(data_.data() + offset_), length);
        offset_ += length;
        return true;
    }

private:
    std::span<const u8> data_;
    size_t offset_ = 0;
};

u16 ToWireMs(std::optional<float> ms) {
    return ms ? static_cast<u16>(std::clamp(*ms + 0.5f, 0.0f, 65534.0f)) : Unknown;
}

} // namespace

void SetLocalLinkName(std::string name) {
    std::scoped_lock lock{g_name_mutex};
    g_local_name = std::move(name);
}

void SetSlowLinkThresholdMs(u32 ms) {
    g_slow_ms.store(std::max<u32>(ms, 1));
}

u32 SlowLinkThresholdMs() {
    return g_slow_ms.load();
}

LinkMonitor::LinkMonitor(SlowLinkEvent on_slow_link)
    : self_id_(NewId()), on_slow_link_(std::move(on_slow_link)) {}

void LinkMonitor::NoteHeard(const Endpoint& from, Clock::time_point now) {
    auto [it, added] = peers_.try_emplace(from);
    it->second.last_heard = now;
    if (added) {
        it->second.next_probe = now;
    }
}

std::vector<u8> LinkMonitor::Encode(bool reply, u64 echo_us) const {
    std::string name;
    {
        std::scoped_lock lock{g_name_mutex};
        name = g_local_name.substr(0, MaxName);
    }
    std::vector<u8> out(Magic.begin(), Magic.end());
    out.push_back(Version);
    out.push_back(reply ? TypeReply : TypeProbe);
    Put(out, self_id_, 8);
    Put(out, echo_us, 8);
    Put(out, server_rtt_ms_ ? std::min<u32>(*server_rtt_ms_, 65534) : Unknown, 2);
    out.push_back(static_cast<u8>(name.size()));
    out.insert(out.end(), name.begin(), name.end());
    const size_t count_at = out.size();
    out.push_back(0);
    for (const auto& [_, peer] : peers_) {
        if (out[count_at] == MaxEntries) {
            break;
        }
        if (peer.info.id != 0 && peer.info.rtt_ms) {
            Put(out, peer.info.id, 8);
            Put(out, ToWireMs(peer.info.rtt_ms), 2);
            ++out[count_at];
        }
    }
    return out;
}

bool LinkMonitor::HandleProbe(std::span<const u8> payload, const Endpoint& from,
                              Clock::time_point now, std::vector<u8>* reply) {
    reply->clear();
    if (payload.size() < Magic.size() + 2 ||
        !std::equal(Magic.begin(), Magic.end(), payload.begin()) ||
        payload[Magic.size()] != Version) {
        return false;
    }
    const u8 type = payload[Magic.size() + 1];
    Reader in(payload.subspan(Magic.size() + 2));
    u64 id = 0, echo_us = 0, server_ms = 0, name_len = 0, count = 0;
    std::string name;
    if (!in.Get(id, 8) || !in.Get(echo_us, 8) || !in.Get(server_ms, 2) || !in.Get(name_len, 1) ||
        name_len > MaxName || !in.Get(name, name_len) || !in.Get(count, 1) ||
        count > MaxEntries || id == 0 || id == self_id_) {
        return false;
    }
    std::vector<std::pair<u64, u32>> rtt_to;
    for (u64 i = 0; i < count; ++i) {
        u64 other = 0, ms = 0;
        if (!in.Get(other, 8) || !in.Get(ms, 2)) {
            return false;
        }
        if (ms != Unknown) {
            rtt_to.emplace_back(other, static_cast<u32>(ms));
        }
    }

    // A probe alone does not keep a peer listed (NoteHeard does), but it may start the listing:
    // the other side heard game traffic from us first.
    auto [it, added] = peers_.try_emplace(from);
    Peer& peer = it->second;
    if (added) {
        peer.last_heard = now;
        peer.next_probe = now;
    }
    peer.info.id = id;
    peer.info.name = std::move(name);
    peer.info.server_rtt_ms =
        server_ms != Unknown ? std::optional<u32>{static_cast<u32>(server_ms)} : std::nullopt;
    peer.info.rtt_to = std::move(rtt_to);

    if (type == TypeProbe) {
        *reply = Encode(true, echo_us);
    } else if (type == TypeReply) {
        const u64 now_us = NowUs(now);
        if (echo_us <= now_us && now_us - echo_us < 60'000'000) {
            NoteRtt(peer, static_cast<float>(now_us - echo_us) / 1000.0f);
        }
    }
    return true;
}

void LinkMonitor::NoteRtt(Peer& peer, float sample_ms) {
    auto& rtt = peer.info.rtt_ms;
    rtt = rtt ? *rtt * 0.7f + sample_ms * 0.3f : sample_ms;
    const float threshold = static_cast<float>(SlowLinkThresholdMs());
    // Some hysteresis, so a link sitting at the threshold is not reported every second.
    const bool slow = peer.slow ? *rtt >= threshold * 0.8f : *rtt >= threshold;
    if (slow != peer.slow) {
        peer.slow = slow;
        if (on_slow_link_) {
            on_slow_link_(peer.info.name, *rtt, slow);
        }
    }
}

std::vector<std::pair<Endpoint, std::vector<u8>>> LinkMonitor::Tick(Clock::time_point now) {
    std::erase_if(peers_, [&](const auto& entry) {
        return now - entry.second.last_heard > PeerTimeout;
    });
    std::vector<std::pair<Endpoint, std::vector<u8>>> due;
    for (auto& [endpoint, peer] : peers_) {
        if (peer.next_probe <= now) {
            peer.next_probe = now + ProbeInterval;
            due.emplace_back(endpoint, Encode(false, NowUs(now)));
        }
    }
    return due;
}

std::optional<Clock::time_point> LinkMonitor::NextDeadline() const {
    std::optional<Clock::time_point> earliest;
    for (const auto& [_, peer] : peers_) {
        const auto d = std::min(peer.next_probe, peer.last_heard + PeerTimeout);
        if (!earliest || d < *earliest) {
            earliest = d;
        }
    }
    return earliest;
}

void LinkMonitor::SetServerRtt(std::optional<u32> us) {
    server_rtt_ms_ = us ? std::optional<u32>{(*us + 500) / 1000} : std::nullopt;
}

LinkView LinkMonitor::View() const {
    LinkView view;
    view.self_id = self_id_;
    {
        std::scoped_lock lock{g_name_mutex};
        view.self_name = g_local_name;
    }
    view.self_server_rtt_ms = server_rtt_ms_;
    for (const auto& [_, peer] : peers_) {
        if (peer.info.id != 0) {
            view.peers.push_back(peer.info);
        }
    }
    return view;
}

} // namespace Core::Net::P2P
