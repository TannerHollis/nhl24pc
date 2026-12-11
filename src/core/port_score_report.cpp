// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "core/libraries/net/net_trace.h"
#include "core/libraries/np/np_handler.h"
#include "core/libraries/np/port_account.h"
#include "core/libraries/system/userservice.h"
#include "core/port_score_report.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Core::ScoreReport {

// NHLPORT_REPORT_SCORE=0 is the off switch. Unset, it is on when an account server is configured
// (the score then goes over the account service, signed with the session token); with no server
// and no account, offline play is not touched. =1 also works without an account (plain HTTP to
// NHLPORT_REPORT_URL, for the stand-in test harness).
bool Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_REPORT_SCORE");
        if (v != nullptr && v[0] != '\0') {
            return v[0] == '1';
        }
        return PortAccount::ServerConfigured();
    }();
    return enabled;
}

#ifdef _WIN32
namespace {

constexpr u64 ModuleVtable = 0xa448760;
constexpr u64 EbootSpan = 0x10000000;
constexpr s32 MaxUserRows = 64;
constexpr u64 ViewSpan = 0xa000;
constexpr auto RepeatWindow = std::chrono::seconds(120);
constexpr const char* DefaultPath = "/standin/match-result";

std::atomic<u64> g_module{0};

template <typename T>
bool Read(u64 address, T& out) {
    SIZE_T got = 0;
    return address > 0x10000 &&
           ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address), &out, sizeof(T),
                             &got) &&
           got == sizeof(T);
}

/// A column of a GameData table view: data pointer, first row and stride, 0x18 bytes apart.
template <typename T>
bool Cell(u64 view, u64 column, s64 row, T& out) {
    u64 data = 0;
    s32 first = 0;
    s64 stride = 0;
    if (!Read(view + column, data) || !Read(view + column + 0x18, first) ||
        !Read(view + column + 0x20, stride)) {
        return false;
    }
    const s64 index = row - first;
    return index >= 0 && index < 0x10000 && stride >= 0 && stride < 0x100000 &&
           Read(data + index * stride, out);
}

void Skip(const std::string& why) {
    LOG_CRITICAL(Debug, "score report: not sent: {}", why);
}

// The score goes to the account service over its pinned TLS connection, with the session token the
// game signed in with: the server takes the player from the token alone. The body has no id.
bool PostSigned(const nlohmann::json& body) {
    const std::string text = body.dump();
    LOG_CRITICAL(Debug, "score report: POST match-result {}", text);
    const auto reply = PortAccount::PostSigned("match-result", text);
    if (!reply.signed_in) {
        return false;
    }
    if (!reply.reached) {
        Skip(reply.text);
    } else {
        LOG_CRITICAL(Debug, "score report: reply {} {}", reply.status, reply.text);
    }
    return true;
}

void Post(nlohmann::json body) {
    if (PostSigned(body)) {
        return;
    }
    const char* only = std::getenv("NHLPORT_REPORT_SCORE");
    if (only == nullptr || only[0] != '1') {
        return Skip("not signed in to an account");
    }
    s32 user_id = -1;
    Libraries::UserService::sceUserServiceGetInitialUser(&user_id);
    const u64 account_id = Libraries::Np::NpHandler::GetInstance().GetAccountId(user_id);
    if (account_id == 0) {
        Skip(fmt::format("no account id for user {}", user_id));
        return;
    }
    body["psn_id"] = account_id;

    const char* env = std::getenv("NHLPORT_REPORT_URL");
    const std::string url = env && *env
                                ? std::string{env}
                                : fmt::format("http://{}:{}{}", Libraries::Net::Trace::ServerHost(),
                                              Libraries::Net::Trace::WebSinkPort, DefaultPath);
    const auto path_start = url.find('/', sizeof("http://") - 1);
    if (!url.starts_with("http://") || path_start == std::string::npos) {
        Skip(fmt::format("NHLPORT_REPORT_URL must be http://host:port/path, got '{}'", url));
        return;
    }
    httplib::Client client(url.substr(0, path_start));
    client.set_connection_timeout(3);
    client.set_read_timeout(5);
    const std::string text = body.dump();
    LOG_CRITICAL(Debug, "score report: POST {} {}", url, text);
    const auto result = client.Post(url.substr(path_start), text, "application/json");
    if (!result) {
        Skip(fmt::format("POST failed: {}", httplib::to_string(result.error())));
        return;
    }
    LOG_CRITICAL(Debug, "score report: reply {} {}", result->status, result->body);
}

void Report(u64 eboot_base, u64 game_object, std::vector<u64>& snapshot_roots) {
    const u64 module = g_module.load();
    u64 vtable = 0, manager = 0, factory = 0, game = 0, team = 0, user = 0;
    if (!Read(module, vtable) || vtable != eboot_base + ModuleVtable) {
        return Skip(fmt::format("module {:#x} has vtable {:#x}", module, vtable));
    }
    if (!Read(module + 0x60, manager) || !Read(manager + 0x28, factory) ||
        !Read(factory + 0x20, game) || !Read(factory + 0x50, team) || !Read(factory + 0x58, user)) {
        return Skip(fmt::format("no tables (module {:#x} manager {:#x} factory {:#x})", module,
                                manager, factory));
    }
    LOG_CRITICAL(Debug,
                 "score report: eboot={:#x} module={:#x} factory={:#x} views game={:#x} "
                 "team={:#x} user={:#x}",
                 eboot_base, module, factory, game, team, user);
    static bool snapshot_taken = false;
    if (const char* v = std::getenv("NHLPORT_REPORT_SNAPSHOT");
        v && v[0] == '1' && !snapshot_taken) {
        snapshot_taken = true;
        snapshot_roots = {module, factory, game_object};
        for (const u64 view : {game, team, user}) {
            for (u64 offset = 0; offset < ViewSpan; offset += 0x1000) {
                snapshot_roots.push_back(view + offset);
            }
        }
    }

    s32 over = -1, overtime = -1, shootout = -1, period = -1, periods = -1, time_left = -1;
    const bool game_ok = Cell(game, 0xb88, 0, over) && Cell(game, 0x1398, 0, overtime) &&
                         Cell(game, 0x17b8, 0, shootout);
    Cell(game, 0x1548, 0, period);
    Cell(game, 0x15a8, 0, periods);
    Cell(game, 0x288, 0, time_left);

    s32 goals[2] = {-1, -1}, team_id[2] = {-1, -1}, shots[2] = {-1, -1};
    bool goals_ok = true;
    for (s32 side = 0; side < 2; ++side) {
        goals_ok &= Cell(team, 0x3648, side, goals[side]);
        Cell(team, 0xfa8, side, team_id[side]);
        Cell(team, 0x3708, side, shots[side]);
    }

    // The table's last row index comes from its virtual getter.
    u64 table = 0, table_vtable = 0, getter = 0;
    s32 first = 0, last = -1;
    const auto in_eboot = [eboot_base](u64 p) {
        return p >= eboot_base && p - eboot_base < EbootSpan;
    };
    const bool rows_ok = Read(user + 0x20, table) && Read(table, table_vtable) &&
                         in_eboot(table_vtable) && Read(table_vtable + 0x20, getter) &&
                         in_eboot(getter) && Read(user + 0x30, first);
    if (rows_ok) {
        using LastRow = s32(PS4_SYSV_ABI*)(u64);
        last = reinterpret_cast<LastRow>(getter)(table);
    }

    auto players = nlohmann::json::array();
    std::string user_text;
    bool seen_side[2] = {};
    const bool count_ok = rows_ok && last >= first && last - first < MaxUserRows;
    for (s32 row = first; count_ok && row <= last; ++row) {
        u64 id = 0;
        s32 counted = -1, side = -1;
        const bool ok = Cell(user, 0x18, row, id) && Cell(user, 0x588, row, counted) &&
                        Cell(user, 0x738, row, side);
        user_text += fmt::format(" {}:id={} counted={} side={}{}", row, id, counted, side,
                                 ok ? "" : " (unreadable)");
        if (ok && counted == 1 && id != 0 && (side == 0 || side == 1)) {
            players.push_back({{"id", id}, {"side", side}});
            seen_side[side] = true;
        }
    }

    u32 error = 0, user_left = 0;
    Read(game_object + 0x98, error);
    Read(game_object + 0x198, user_left);
    LOG_CRITICAL(Debug,
                 "score report: over={} ot={} so={} period={} periods={} time_left={} "
                 "goals={}-{} teams={},{} shots={},{} rows={}..{} getter={:#x} users[{}] "
                 "game+0x98={:#x} game+0x198={:#x}",
                 over, overtime, shootout, period, periods, time_left, goals[0], goals[1],
                 team_id[0], team_id[1], shots[0], shots[1], first, last,
                 getter ? getter - eboot_base : 0, user_text, error, user_left);

    if (!game_ok || over != 1) {
        return Skip("the game is not over");
    }
    if (!goals_ok || goals[0] < 0 || goals[0] > 99 || goals[1] < 0 || goals[1] > 99) {
        return Skip("goals unreadable or out of range");
    }
    if (!seen_side[0] || !seen_side[1]) {
        return Skip("no counted user on both sides");
    }

    nlohmann::json body = {
        {"goals_by_game_side", {goals[0], goals[1]}},
        {"players", players},
        {"ending", shootout == 1   ? "shootout"
                   : overtime == 1 ? "overtime"
                                   : "regulation"},
    };

    static std::string sent_body;
    static std::chrono::steady_clock::time_point sent_at;
    const auto now = std::chrono::steady_clock::now();
    if (body.dump() == sent_body && now - sent_at < RepeatWindow) {
        return Skip("already sent for this match");
    }
    sent_body = body.dump();
    sent_at = now;
    std::thread{Post, std::move(body)}.detach();
}

} // namespace

std::vector<u64> OnHook(u64 eboot_base, u64 offset, u64 rdi) {
    std::vector<u64> snapshot_roots;
    if (offset == ModuleInitHook) {
        g_module = rdi;
        LOG_CRITICAL(Debug, "score report: reporting module at {:#x}", rdi);
    } else if (offset == PostGameHook) {
        Report(eboot_base, rdi, snapshot_roots);
    }
    return snapshot_roots;
}

#else
std::vector<u64> OnHook(u64, u64, u64) {
    return {};
}
#endif

} // namespace Core::ScoreReport
