// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "common/path_util.h"
#include "common/logging/redact.h"
#include "common/thread.h"
#include "core/libraries/net/net_trace.h"
#include "core/libraries/np/port_account.h"

namespace Libraries::Net::Trace {

namespace {

std::mutex g_mutex;
std::FILE* g_file{};
std::unordered_map<std::string, u32> g_seen;
const auto g_start = std::chrono::steady_clock::now();

void Write(const std::string& line) {
    if (g_file == nullptr) {
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                          "nhl24_net_trace.log";
#ifdef _WIN32
        g_file = _wfopen(path.c_str(), L"w");
#else
        g_file = std::fopen(path.c_str(), "w");
#endif
        if (g_file == nullptr) {
            return;
        }
    }
    const double t =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    std::fprintf(g_file, "[%9.3f] (%s) %s\n", t, Common::GetCurrentThreadName().c_str(),
                 Common::Log::Redact(line).c_str()); // no tokens in any log
    std::fflush(g_file);
}

} // namespace

bool Logging() {
    static const bool logging = [] {
        const char* v = std::getenv("NHLPORT_NET_TRACE");
        return v != nullptr && v[0] == '1';
    }();
    return logging;
}

bool Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_NET_TRACE");
        if (v != nullptr && v[0] != '\0') {
            return v[0] == '1';
        }
        return PortAccount::PlayOnlineAtStart();
    }();
    return enabled;
}

int PlayerIndex() {
    static const int index = [] {
        const char* v = std::getenv("NHLPORT_TRACE_PLAYER");
        const int n = v != nullptr ? std::atoi(v) : 1;
        return n >= 1 && n <= 99 ? n : 1;
    }();
    return index;
}

u16 HostPortFor(u16 port) {
    return static_cast<u16>(port + (PlayerIndex() - 1) * 100);
}

namespace {
constexpr u64 PlaceholderAccountBase = 0x0102030405060708ull;
constexpr u64 PlaceholderPlayerStride = 0x100000ull;
} // namespace

u64 PlaceholderAccountId(s32 user_id) {
    return PlaceholderAccountBase + static_cast<u64>(PlayerIndex() - 1) * PlaceholderPlayerStride +
           static_cast<u64>(user_id);
}

s32 PlaceholderUserId(u64 account_id) {
    const u64 uid = account_id - PlaceholderAccountBase -
                    static_cast<u64>(PlayerIndex() - 1) * PlaceholderPlayerStride;
    return uid > 0 && uid < 0x10000 ? static_cast<s32>(uid) : -1;
}

void Note(const std::string& line) {
    if (!Logging()) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    Write(line);
}

void NoteOnce(const std::string& line) {
    if (!Logging()) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    const u32 count = ++g_seen[line];
    if (count == 1) {
        Write(line);
    } else if (count == 10 || count == 100 || count == 1000) {
        Write(line + "   (seen " + std::to_string(count) + " times)");
    }
}

namespace {

#ifdef _WIN32
using SinkSocket = SOCKET;
constexpr SinkSocket BadSocket = INVALID_SOCKET;
void CloseSink(SinkSocket s) {
    closesocket(s);
}
#else
using SinkSocket = int;
constexpr SinkSocket BadSocket = -1;
void CloseSink(SinkSocket s) {
    close(s);
}
#endif

std::string HexDump(const unsigned char* data, int size) {
    static const char* digits = "0123456789abcdef";
    std::string hex;
    std::string text;
    for (int i = 0; i < size; ++i) {
        hex += digits[data[i] >> 4];
        hex += digits[data[i] & 15];
        if (i % 4 == 3) {
            hex += ' ';
        }
        text += (data[i] >= 0x20 && data[i] < 0x7f) ? static_cast<char>(data[i]) : '.';
    }
    return hex + " | " + text;
}

// Accepts connections on 127.0.0.1:BlazeSinkPort and records what arrives. It never answers:
// the point is to see what the game sends first.
void SinkThread() {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    const SinkSocket listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == BadSocket) {
        Note("blaze-sink could not create a socket");
        return;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(BlazeSinkPort);
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listener, 4) != 0) {
        Note("blaze-sink could not listen on 127.0.0.1:" + std::to_string(BlazeSinkPort));
        CloseSink(listener);
        return;
    }
    Note("blaze-sink listening on 127.0.0.1:" + std::to_string(BlazeSinkPort));
    int connection = 0;
    for (;;) {
        const SinkSocket peer = accept(listener, nullptr, nullptr);
        if (peer == BadSocket) {
            break;
        }
        const int id = ++connection;
        Note("blaze-sink connection #" + std::to_string(id) + " opened");
        std::thread([peer, id] {
            unsigned char buffer[4096];
            long long total = 0;
            for (;;) {
                const int got = recv(peer, reinterpret_cast<char*>(buffer), sizeof(buffer), 0);
                if (got <= 0) {
                    break;
                }
                if (total == 0 && buffer[0] == 0x16) {
                    Note("blaze-sink #" + std::to_string(id) +
                         " starts with an encrypted (TLS) hello: the game ignored 'not encrypted'");
                }
                total += got;
                for (int off = 0; off < got && off < 1024; off += 64) {
                    Note("blaze-sink #" + std::to_string(id) + " +" + std::to_string(off) + ": " +
                         HexDump(buffer + off, std::min(64, got - off)));
                }
                if (got > 1024) {
                    Note("blaze-sink #" + std::to_string(id) + " ... " + std::to_string(got) +
                         " bytes in this piece, first 1024 shown");
                }
            }
            Note("blaze-sink connection #" + std::to_string(id) + " closed after " +
                 std::to_string(total) + " bytes");
            CloseSink(peer);
        }).detach();
    }
}

} // namespace

std::string RedirectorReply() {
    static std::once_flag started;
    if (ServerAddress() == 0 && Logging()) {
        std::call_once(started, [] { std::thread{SinkThread}.detach(); });
    }
    const u32 ip_host_order = ServerAddress() != 0 ? ntohl(ServerAddress()) : 0x7f000001u;
    // ServerInstanceInfo in the same XML dialect as the game's request: address is a union
    // (member 0 = IP address), ip as a host-order integer.
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<serverinstanceinfo>\n"
           "  <address member=\"0\">\n"
           "    <valu>\n"
           "      <hostname>" +
           ServerHost() +
           "</hostname>\n"
           "      <ip>" +
           std::to_string(ip_host_order) +
           "</ip>\n"
           "      <port>" +
           std::to_string(BlazeSinkPort) +
           "</port>\n"
           "    </valu>\n"
           "  </address>\n"
           "  <secure>0</secure>\n"
           "  <trialservicename></trialservicename>\n"
           "  <defaultdnsaddress>0</defaultdnsaddress>\n"
           "</serverinstanceinfo>\n";
}

bool IsLoopback(u32 addr_be) {
    return (addr_be & 0xff) == 127; // first octet, address is in network byte order
}

bool IsThisPC(u32 addr_be) {
    if (IsLoopback(addr_be)) {
        return true;
    }
    static const std::vector<u32> own = [] {
        std::vector<u32> list;
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        char name[256] = {};
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* found = nullptr;
        if (gethostname(name, sizeof(name)) == 0 && getaddrinfo(name, nullptr, &hints, &found) == 0) {
            for (const addrinfo* a = found; a != nullptr; a = a->ai_next) {
                list.push_back(reinterpret_cast<const sockaddr_in*>(a->ai_addr)->sin_addr.s_addr);
            }
            freeaddrinfo(found);
        }
        return list;
    }();
    return std::find(own.begin(), own.end(), addr_be) != own.end();
}

namespace {
u32 ServerFromEnv() {
    const char* v = std::getenv("NHLPORT_SERVER");
    in_addr parsed{};
    if (v == nullptr || *v == '\0') {
        return 0;
    }
    if (inet_pton(AF_INET, v, &parsed) != 1) {
        Note(std::string{"NHLPORT_SERVER '"} + v + "' is not an IPv4 address; using this PC");
        return 0;
    }
    return static_cast<u32>(parsed.s_addr);
}

const u32 g_server_env = ServerFromEnv();
std::atomic<u32> g_server{g_server_env};
std::atomic<bool> g_server_known{g_server_env != 0};
} // namespace

u32 ServerAddress() {
    return g_server.load(std::memory_order_relaxed);
}

void SetServerAddress(u32 addr_be) {
    if (g_server_env != 0) {
        return;
    }
    const u32 address = IsThisPC(addr_be) ? 0 : addr_be;
    const bool changed = g_server.exchange(address) != address;
    g_server_known = true;
    if (changed) {
        Note("stand-in is now at " + ServerHost() + " (the account server)");
    }
}

bool ServerKnown() {
    return Logging() || g_server_known;
}

std::string ServerHost() {
    const u32 address = ServerAddress();
    if (address == 0) {
        return "127.0.0.1";
    }
    char text[INET_ADDRSTRLEN] = {};
    in_addr a{};
    a.s_addr = address;
    inet_ntop(AF_INET, &a, text, sizeof(text));
    return text;
}

bool IsStandinHost(u32 addr_be) {
    return IsThisPC(addr_be) || (ServerAddress() != 0 && addr_be == ServerAddress());
}

} // namespace Libraries::Net::Trace
