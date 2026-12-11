// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport: player accounts (see port_account.h and work/standin-rs/docs/ACCOUNTS.md).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <httplib.h>
#include <SDL3/SDL_events.h>
#include <imgui.h>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#pragma comment(lib, "crypt32.lib")
#endif
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#include <openssl/sha.h>
#endif

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/libraries/net/net_trace.h"
#include "core/libraries/np/port_account.h"
#include "core/libraries/pad/pad.h"
#include "core/net/p2p_link_view.h"
#include "core/user_settings.h"

namespace PortAccount {

namespace {

using json = nlohmann::json;
constexpr u16 DefaultPort = 10443;           // ACCOUNTS.md section 2
// Sent with every account request; the server refuses games older than it allows
// (STANDIN_MIN_CLIENT). Not the port's version: raise it only when a change means older games can
// no longer play online matches with this one.
constexpr int OnlineVersion = 1;
constexpr s64 RefreshAheadSeconds = 10 * 60; // renew the 12 h session token this early

s64 NowUnix() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// ---- Small helpers -------------------------------------------------------------------------

std::string Base64Encode(const std::string& in) {
    static constexpr char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    u32 val = 0;
    int bits = -6;
    for (const unsigned char c : in) {
        val = (val << 8) | c;
        bits += 8;
        while (bits >= 0) {
            out.push_back(table[(val >> bits) & 0x3F]);
            bits -= 6;
        }
    }
    if (bits > -6) {
        out.push_back(table[((val << 8) >> (bits + 8)) & 0x3F]);
    }
    while (out.size() % 4) {
        out.push_back('=');
    }
    return out;
}

std::string Base64Decode(const std::string& in) {
    std::string out;
    u32 val = 0;
    int bits = -8;
    for (const unsigned char c : in) {
        int d;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+' || c == '-') d = 62;
        else if (c == '/' || c == '_') d = 63;
        else continue;
        val = (val << 6) | static_cast<u32>(d);
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

// DPAPI, current user: only this Windows account on this PC can decrypt the saved token.
std::optional<std::string> Protect(const std::string& plain) {
#ifdef _WIN32
    DATA_BLOB in{static_cast<DWORD>(plain.size()),
                 reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"NHL 24 port account", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return std::nullopt;
    }
    std::string blob(reinterpret_cast<const char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return blob;
#else
    return std::nullopt; // never store a token unencrypted
#endif
}

std::optional<std::string> Unprotect(const std::string& blob) {
#ifdef _WIN32
    DATA_BLOB in{static_cast<DWORD>(blob.size()),
                 reinterpret_cast<BYTE*>(const_cast<char*>(blob.data()))};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                            &out)) {
        return std::nullopt;
    }
    std::string plain(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return plain;
#else
    return std::nullopt;
#endif
}

std::string ComputerName() {
#ifdef _WIN32
    char buf[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD len = sizeof(buf);
    if (GetComputerNameA(buf, &len)) {
        return std::string(buf, len);
    }
#endif
    return "PC";
}

// Ids may come as JSON numbers or as decimal / 0x-hex strings (64-bit ids do not survive a
// JavaScript-style double, so a server may prefer strings).
u64 JsonU64(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end()) {
        return 0;
    }
    if (it->is_number_unsigned()) {
        return it->get<u64>();
    }
    if (it->is_number_integer()) {
        return static_cast<u64>(it->get<s64>());
    }
    if (it->is_string()) {
        const std::string s = it->get<std::string>();
        return std::strtoull(s.c_str(), nullptr, s.rfind("0x", 0) == 0 ? 16 : 10);
    }
    return 0;
}

// Expiry times: unix seconds (number or string) or ISO 8601 UTC ("2026-12-03T17:00:00Z").
s64 JsonTime(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end()) {
        return 0;
    }
    if (it->is_number()) {
        return it->get<s64>();
    }
    if (!it->is_string()) {
        return 0;
    }
    const std::string s = it->get<std::string>();
    std::tm tm{};
    if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
                    &tm.tm_hour, &tm.tm_min, &tm.tm_sec) == 6) {
        tm.tm_year -= 1900;
        tm.tm_mon -= 1;
#ifdef _WIN32
        return static_cast<s64>(_mkgmtime(&tm));
#else
        return static_cast<s64>(timegm(&tm));
#endif
    }
    return std::strtoll(s.c_str(), nullptr, 10);
}

std::string JsonString(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

bool ValidUsername(const std::string& u) {
    if (u.size() < 3 || u.size() > 16) {
        return false;
    }
    return std::all_of(u.begin(), u.end(), [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '-' || c == '_';
    });
}

bool ValidPassword(const std::string& p) {
    return p.size() >= 8 && p.size() <= 128;
}

std::string ErrorMessage(const std::string& code, int status) {
    if (code == "invalid_username")
        return "Usernames are 3 to 16 characters: letters, digits, - and _.";
    if (code == "weak_password")
        return "Passwords need 8 to 128 characters.";
    if (code == "bad_credentials")
        return "Wrong username or password.";
    if (code == "session_expired")
        return "Your saved sign-in has expired or was revoked. Please sign in again.";
    if (code == "invite_invalid")
        return "That invite code is not valid (unknown, already used or expired).";
    if (code == "reset_invalid")
        return "That reset code is not valid for this username (unknown, used or expired).";
    if (code == "account_disabled")
        return "This account has been disabled by the server owner.";
    if (code == "username_taken")
        return "That username is already taken.";
    if (code == "update_required")
        return "Update needed: this version of the game is too old for this server. Get the newest "
               "version from the server owner, then start the game again.";
    if (code == "rate_limited")
        return "Too many failed attempts. Wait 15 minutes and try again.";
    return "The server refused the request (HTTP " + std::to_string(status) +
           (code.empty() ? std::string{")."} : ", " + code + ").");
}

// ---- State ---------------------------------------------------------------------------------

struct Session {
    std::string username;
    u64 account_id = 0;
    u64 blaze_id = 0;
    u64 psn_account_id = 0;
    std::string refresh_token;
    s64 refresh_expires = 0;
    std::string session_token;
    s64 session_expires = 0;
};

enum class Page { SignIn, Create, Reset };

struct State {
    std::mutex m;
    bool loaded = false;
    std::string server; // host[:port]; empty = accounts not set up
    std::string device;
    std::map<std::string, std::string> pins; // "host:port" -> SHA-256 of the certificate (hex)
    std::string remembered_user;
    std::string remembered_blob; // DPAPI-encrypted refresh token
    bool remember = false;       // keep the current session's refresh token on disk
    std::optional<Session> session;
    bool busy = false;
    bool start_check_done = false; // silent refresh at start finished (or not needed)
    bool open_at_start_used = false;
    // First run (trace mode, no autopilot, the player has not chosen to play without an
    // account): the game is told "not signed in to PSN yet" until the player signs in, creates
    // an account or picks "Play without an account", so a first sign-in needs no restart.
    bool hold = false;
    s64 released_at = 0; // unix seconds the hold ended by signing in (0 = not that way)
    std::string user_name_given; // last name sceUserServiceGetUserName gave the game
    int auth_requests = 0; // times the game asked for its PSN auth code (= went online)
    s64 first_auth_at = 0; // unix seconds of the first one
    bool play_without_account = false;
    std::function<void()> on_release;
    std::string message;
    bool message_is_error = false;
    std::string cert_warning;
    std::string cert_warning_address;
    // The player's own recovery code (no email): shown once after register / reset / recovery,
    // until the player confirms they wrote it down. Never saved to disk.
    std::string recovery_code;
    std::string recovery_reason;
    s64 next_upkeep_try = 0;
    // The account the game went online with (latched when it asked for its PSN auth code), so
    // a sign-in/out mid-session cannot change the ids under a running online game.
    bool game_latched = false;
    std::optional<GameIdentity> game_identity;
    Page page = Page::SignIn;
};
State g;

std::filesystem::path ConfigPath() {
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "account.json";
}

// Caller holds g.m.
void SaveLocked() {
    json j;
    j["server"] = g.server;
    j["device"] = g.device;
    j["pins"] = g.pins;
    j["play_without_account"] = g.play_without_account;
    if (!g.remembered_blob.empty()) {
        j["remembered"] = {{"username", g.remembered_user},
                           {"refresh_token_dpapi", Base64Encode(g.remembered_blob)}};
    }
    const auto path = ConfigPath();
    auto tmp = path;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            LOG_ERROR(Lib_NpManager, "account: cannot write {}", tmp.string());
            return;
        }
        f << j.dump(2);
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        LOG_ERROR(Lib_NpManager, "account: cannot replace {}: {}", path.string(), ec.message());
    }
}

void LoadLocked() {
    if (g.loaded) {
        return;
    }
    g.loaded = true;
    g.device = ComputerName();
    const bool autopilot = [] {
        const char* v = std::getenv("NHLPORT_AUTOPILOT");
        return v && std::atoll(v) > 0;
    }();
    std::ifstream f(ConfigPath(), std::ios::binary);
    if (f) {
        try {
            const json j = json::parse(f);
            g.server = JsonString(j, "server");
            if (const auto d = JsonString(j, "device"); !d.empty()) {
                g.device = d;
            }
            if (const auto it = j.find("pins"); it != j.end() && it->is_object()) {
                for (const auto& [k, v] : it->items()) {
                    if (v.is_string()) {
                        g.pins[k] = v.get<std::string>();
                    }
                }
            }
            if (const auto it = j.find("remembered"); it != j.end() && it->is_object()) {
                g.remembered_user = JsonString(*it, "username");
                g.remembered_blob = Base64Decode(JsonString(*it, "refresh_token_dpapi"));
            }
            if (const auto it = j.find("play_without_account"); it != j.end() && it->is_boolean()) {
                g.play_without_account = it->get<bool>();
            }
        } catch (const std::exception& e) {
            LOG_ERROR(Lib_NpManager, "account: {} is not valid JSON ({}); ignoring it",
                      ConfigPath().string(), e.what());
        }
    }
    // The account service runs inside the stand-in, so NHLPORT_SERVER moves it too.
    if (const char* env = std::getenv("NHLPORT_ACCOUNT_SERVER"); env && *env) {
        g.server = env;
    } else if (Libraries::Net::Trace::ServerAddress() != 0) {
        g.server = Libraries::Net::Trace::ServerHost();
    }
    if (g.server.empty() && Libraries::Net::Trace::Enabled()) {
        g.server = Libraries::Net::Trace::ServerHost();
    }
    g.hold = Libraries::Net::Trace::Enabled() && !autopilot && !g.play_without_account;
    if (g.hold) {
        LOG_INFO(Lib_NpManager, "account: holding the game's PSN sign-in until the player "
                                "signs in or chooses to play without an account");
    }
}

// "host", "host:port" or "https://host:port/" -> host, port.
bool SplitAddress(std::string address, std::string& host, u16& port) {
    if (const auto p = address.find("://"); p != std::string::npos) {
        address = address.substr(p + 3);
    }
    while (!address.empty() && (address.back() == '/' || address.back() == ' ')) {
        address.pop_back();
    }
    while (!address.empty() && address.front() == ' ') {
        address.erase(address.begin());
    }
    if (address.empty()) {
        return false;
    }
    port = DefaultPort;
    if (address.front() == '[') { // [IPv6]:port
        const auto close = address.find(']');
        if (close == std::string::npos) {
            return false;
        }
        host = address.substr(1, close - 1);
        if (close + 1 < address.size() && address[close + 1] == ':') {
            port = static_cast<u16>(std::atoi(address.c_str() + close + 2));
        }
    } else if (const auto colon = address.rfind(':');
               colon != std::string::npos && address.find(':') == colon) {
        host = address.substr(0, colon);
        port = static_cast<u16>(std::atoi(address.c_str() + colon + 1));
    } else {
        host = address;
    }
    return !host.empty() && port != 0;
}

// ---- Transport -----------------------------------------------------------------------------

struct Reply {
    bool reached = false; // an HTTP response arrived
    int status = 0;
    json body;
    std::string failure; // user-facing text when !reached
};

Reply Post(const std::string& endpoint, const json& request) {
    Reply reply;
    std::string address;
    std::string pinned;
    {
        std::scoped_lock lock{g.m};
        address = g.server;
    }
    std::string host;
    u16 port = 0;
    if (!SplitAddress(address, host, port)) {
        reply.failure = "Set the online server address first.";
        return reply;
    }
    const std::string key = (host.find(':') != std::string::npos ? "[" + host + "]" : host) +
                            ":" + std::to_string(port);
    {
        std::scoped_lock lock{g.m};
        if (const auto it = g.pins.find(key); it != g.pins.end()) {
            pinned = it->second;
        }
    }
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
    reply.failure = "This build has no TLS support, so it cannot reach the account server.";
    return reply;
#else
    std::string seen_fingerprint;
    bool changed = false;
    httplib::Client cli("https://" + key);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(15, 0);
    cli.set_write_timeout(15, 0);
    // Self-signed server certificate: trust on first use, then require the same one (as SSH).
    cli.set_session_verifier([&](httplib::tls::session_t session) {
        auto cert = httplib::tls::get_peer_cert(session);
        if (!cert) {
            return httplib::SSLVerifierResponse::CertificateRejected;
        }
        std::vector<unsigned char> der;
        const bool ok = httplib::tls::get_cert_der(cert, der);
        httplib::tls::free_cert(cert);
        if (!ok || der.empty()) {
            return httplib::SSLVerifierResponse::CertificateRejected;
        }
        unsigned char digest[SHA256_DIGEST_LENGTH];
        SHA256(der.data(), der.size(), digest);
        static constexpr char hex[] = "0123456789abcdef";
        seen_fingerprint.clear();
        for (const unsigned char b : digest) {
            seen_fingerprint.push_back(hex[b >> 4]);
            seen_fingerprint.push_back(hex[b & 15]);
        }
        if (!pinned.empty() && pinned != seen_fingerprint) {
            changed = true;
            return httplib::SSLVerifierResponse::CertificateRejected;
        }
        return httplib::SSLVerifierResponse::CertificateAccepted;
    });
    json sent = request;
    sent["client"] = OnlineVersion;
    const auto res = cli.Post("/account/v1/" + endpoint, sent.dump(), "application/json");
    if (changed) {
        std::scoped_lock lock{g.m};
        g.cert_warning = "The account server at " + key +
                         " presented a DIFFERENT certificate than the first time.\n"
                         "Saved:  " + pinned + "\nNow:    " + seen_fingerprint +
                         "\nThis can mean someone is intercepting the connection. Nothing was "
                         "sent. Only if the server owner confirms they replaced the certificate, "
                         "use \"Forget saved certificate\" and try again.";
        g.cert_warning_address = key;
        reply.failure = "Refused: the server certificate changed (see the warning above).";
        LOG_WARNING(Lib_NpManager, "account: certificate of {} changed ({} -> {}); refused", key,
                    pinned, seen_fingerprint);
        return reply;
    }
    if (!res) {
        reply.failure = "Could not reach the account server at " + key + " (" +
                        httplib::to_string(res.error()) + ").";
        return reply;
    }
    reply.reached = true;
    reply.status = res->status;
    try {
        reply.body = res->body.empty() ? json::object() : json::parse(res->body);
    } catch (...) {
        reply.body = json::object();
    }
    if (pinned.empty() && !seen_fingerprint.empty()) {
        std::scoped_lock lock{g.m};
        g.pins[key] = seen_fingerprint;
        SaveLocked();
        LOG_INFO(Lib_NpManager, "account: pinned certificate of {}: {}", key, seen_fingerprint);
    }
    return reply;
#endif
}

std::string ReplyError(const Reply& r) {
    if (!r.reached) {
        return r.failure;
    }
    return ErrorMessage(r.body.is_object() ? JsonString(r.body, "error") : std::string{}, r.status);
}

bool ReplyOk(const Reply& r) {
    return r.reached && r.status == 200;
}

// ---- Operations (run on a worker thread) ----------------------------------------------------

void SetMessage(std::string text, bool error) {
    std::scoped_lock lock{g.m};
    g.message = std::move(text);
    g.message_is_error = error;
}

// Caller holds g.m.
void RememberLocked(bool remember) {
    g.remember = remember;
    if (remember && g.session) {
        if (const auto blob = Protect(g.session->refresh_token)) {
            g.remembered_blob = *blob;
            g.remembered_user = g.session->username;
        } else {
            g.remembered_blob.clear();
            g.message = "Signed in, but Windows could not encrypt the saved sign-in, so it was "
                        "not remembered.";
            g.message_is_error = true;
        }
    } else {
        g.remembered_blob.clear();
        g.remembered_user.clear();
    }
    SaveLocked();
}

void ShowRecoveryCode(const std::string& code, const std::string& reason) {
    if (code.empty()) {
        return;
    }
    std::scoped_lock lock{g.m};
    g.recovery_code = code;
    g.recovery_reason = reason;
}

// Lets the game go online: it is told it is now signed in to PSN (state callback).
void ReleaseHold(const char* why) {
    std::function<void()> cb;
    {
        std::scoped_lock lock{g.m};
        if (!g.hold) {
            return;
        }
        g.hold = false;
        g.released_at = g.session ? NowUnix() : 0;
        cb = g.on_release;
    }
    LOG_INFO(Lib_NpManager, "account: releasing the game's PSN sign-in ({})", why);
    if (cb) {
        cb();
    }
}

const auto g_process_start = std::chrono::steady_clock::now();

// Run by work/auto/run_session.ps1 (NHLPORT_HARNESS=1, or NHLPORT_DIAG which it always sets).
bool UnderHarness() {
    const char* h = std::getenv("NHLPORT_HARNESS");
    return (h && *h == '1') || std::getenv("NHLPORT_DIAG") != nullptr;
}

// Caller holds g.m.
void LogRestartState(const char* why, const char* what) {
    const s64 now = NowUnix();
    const s64 front_end_ms = Libraries::Pad::GameFrontEndShownAtMs();
    const s64 now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    LOG_WARNING(Lib_NpManager,
                "account: restart {} ({}): hold={} signed_in={} game_online={} auth_requests={} "
                "since_sign_in={}s since_first_auth={}s front_end_for={}s process_up={}s "
                "harness={}",
                what, why, g.hold, g.session.has_value(), g.game_latched, g.auth_requests,
                g.released_at ? now - g.released_at : -1,
                g.first_auth_at ? now - g.first_auth_at : -1,
                front_end_ms ? (now_ms - front_end_ms) / 1000 : -1,
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() -
                                                                 g_process_start)
                    .count(),
                UnderHarness());
}

// Starts this exe again once this process has exited (same folder, arguments and environment),
// then asks the port to quit the normal way.
void RestartGame() {
#ifdef _WIN32
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t cwd[MAX_PATH] = {};
    GetCurrentDirectoryW(MAX_PATH, cwd);
    // Arguments = the command line after the program token.
    std::wstring args = GetCommandLineW();
    if (!args.empty() && args[0] == L'"') {
        const auto close = args.find(L'"', 1);
        args = close == std::wstring::npos ? L"" : args.substr(close + 1);
    } else {
        const auto space = args.find(L' ');
        args = space == std::wstring::npos ? L"" : args.substr(space + 1);
    }
    while (!args.empty() && args.front() == L' ') {
        args.erase(args.begin());
    }
    const auto quote = [](std::wstring v) {
        std::wstring out = L"'";
        for (const wchar_t c : v) {
            out += c;
            if (c == L'\'') {
                out += L'\'';
            }
        }
        return out + L"'";
    };
    // After this process exits, its logs move to log\before-restart-<time>\ so the new
    // process (which truncates shad_log.txt and friends) cannot overwrite them.
    const std::wstring log_dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir).wstring();
    std::wstring ps = L"Wait-Process -Id " + std::to_wstring(GetCurrentProcessId()) +
                      L" -ErrorAction SilentlyContinue; $d = Join-Path " + quote(log_dir) +
                      L" ('before-restart-' + (Get-Date -Format 'yyyyMMdd-HHmmss')); "
                      L"New-Item -ItemType Directory $d | Out-Null; Get-ChildItem " +
                      quote(log_dir) +
                      L" -File | Where-Object { $_.Extension -in '.txt','.log','.csv' } | "
                      L"Move-Item -Destination $d; Start-Process -FilePath " + quote(exe) +
                      L" -WorkingDirectory " + quote(cwd);
    if (!args.empty()) {
        ps += L" -ArgumentList " + quote(args);
    }
    // -EncodedCommand (base64 of UTF-16LE) avoids any quoting trouble with paths or arguments.
    std::string utf16;
    for (const wchar_t c : ps) {
        utf16.push_back(static_cast<char>(c & 0xFF));
        utf16.push_back(static_cast<char>((c >> 8) & 0xFF));
    }
    const std::string encoded = Base64Encode(utf16);
    std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden "
                       L"-EncodedCommand " +
                       std::wstring(encoded.begin(), encoded.end());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        cwd, &si, &pi)) {
        SetMessage("Could not restart the game by itself; please close it and start it again.",
                   true);
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    LOG_INFO(Lib_NpManager, "account: restarting the game to go online with the account");
    SDL_Event event;
    SDL_memset(&event, 0, sizeof(event));
    event.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&event);
#endif
}

// One server setting: the game's own traffic goes to the machine the account service is on.
void FollowAccountServer() {
    std::string host;
    u16 port = 0;
    {
        std::scoped_lock lock{g.m};
        if (!SplitAddress(g.server, host, port)) {
            return;
        }
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo* found = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0 || found == nullptr) {
        LOG_WARNING(Lib_NpManager, "account: cannot resolve {}; game traffic stays on this PC",
                    host);
        return;
    }
    const u32 address = reinterpret_cast<const sockaddr_in*>(found->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(found);
    Libraries::Net::Trace::SetServerAddress(address);
    LOG_INFO(Lib_NpManager, "account: game traffic goes to {}",
             Libraries::Net::Trace::ServerHost());
}

bool ApplyBundle(const json& b, bool remember) {
    Session s;
    s.username = JsonString(b, "username");
    s.account_id = JsonU64(b, "account_id");
    s.blaze_id = JsonU64(b, "blaze_id");
    s.psn_account_id = JsonU64(b, "psn_account_id");
    s.refresh_token = JsonString(b, "refresh_token");
    s.refresh_expires = JsonTime(b, "refresh_expires");
    s.session_token = JsonString(b, "session_token");
    s.session_expires = JsonTime(b, "session_expires");
    if (s.username.empty() || s.psn_account_id == 0 || s.refresh_token.empty() ||
        s.session_token.empty()) {
        SetMessage("The server's answer was missing account details; not signed in.", true);
        return false;
    }
    {
        std::scoped_lock lock{g.m};
        LOG_INFO(Lib_NpManager, "account: signed in as {} (account {}, psn id {:#x}, blaze id {})",
                 s.username, s.account_id, s.psn_account_id, s.blaze_id);
        g.session = std::move(s);
        g.play_without_account = false;
        g.message.clear();
        g.message_is_error = false;
        RememberLocked(remember);
    }
    FollowAccountServer();
    ReleaseHold("signed in");
    return true;
}

void ClearSessionLocked(bool forget_saved) {
    g.session.reset();
    if (forget_saved) {
        g.remembered_blob.clear();
        g.remembered_user.clear();
        g.remember = false;
        SaveLocked();
    }
}

// Exchanges a refresh token for a new bundle. silent = background renewal / start-up.
void DoRefresh(std::string refresh_token, bool remember, bool silent) {
    const Reply r = Post("refresh", {{"refresh_token", refresh_token}, {"device", [] {
                                         std::scoped_lock lock{g.m};
                                         return g.device;
                                     }()}});
    if (ReplyOk(r)) {
        ApplyBundle(r.body, remember);
        return;
    }
    const std::string code = r.reached ? JsonString(r.body, "error") : std::string{};
    std::scoped_lock lock{g.m};
    if (code == "session_expired" || code == "account_disabled") {
        // The saved sign-in is dead: forget it.
        ClearSessionLocked(true);
        g.message = ErrorMessage(code, r.status);
        g.message_is_error = true;
    } else if (!silent || !g.session || code == "update_required") {
        g.message = ReplyError(r);
        g.message_is_error = true;
    }
    // Network trouble while a session is still valid: keep it and retry later.
    g.next_upkeep_try = NowUnix() + 60;
}

void RunBusy(std::function<void()> work) {
    {
        std::scoped_lock lock{g.m};
        if (g.busy) {
            return;
        }
        g.busy = true;
    }
    std::thread([work = std::move(work)] {
        try {
            work();
        } catch (const std::exception& e) {
            SetMessage(std::string{"Unexpected error: "} + e.what(), true);
        }
        std::scoped_lock lock{g.m};
        g.busy = false;
        g.start_check_done = true;
    }).detach();
}

// Keeps the session token fresh while the port runs.
void UpkeepLoop() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(30));
        std::string token;
        bool remember = false;
        {
            std::scoped_lock lock{g.m};
            if (g.busy || !g.session || NowUnix() < g.next_upkeep_try) {
                continue;
            }
            const s64 exp = g.session->session_expires;
            if (exp == 0 || NowUnix() < exp - RefreshAheadSeconds) {
                continue;
            }
            token = g.session->refresh_token;
            remember = g.remember;
        }
        RunBusy([token, remember] { DoRefresh(token, remember, true); });
    }
}

// ---- Ping table ----------------------------------------------------------------------------

struct PingTableState {
    std::mutex m;
    std::chrono::steady_clock::time_point wanted_until{};
    std::optional<std::vector<ServerPing>> table;
    bool unsupported_logged = false;
};
PingTableState g_ping;

std::optional<std::vector<ServerPing>> ParsePingTable(const json& body) {
    if (!body.contains("players") || !body["players"].is_array()) {
        return std::nullopt;
    }
    std::vector<ServerPing> players;
    for (const auto& p : body["players"]) {
        if (!p.is_object()) {
            continue;
        }
        ServerPing row;
        row.name = p.value("name", std::string{});
        if (p.contains("ms") && p["ms"].is_number()) {
            row.ms = static_cast<u32>(std::max(0.0, p["ms"].get<double>()));
        }
        row.you = p.value("you", false);
        players.push_back(std::move(row));
    }
    return players;
}

// Asks the account server for the round trips of everyone in this player's current game, every
// 2 s while the overlay wants them. Servers without the endpoint are asked again after a minute.
void PingTableLoop() {
    using namespace std::chrono_literals;
    for (;;) {
        std::this_thread::sleep_for(2s);
        {
            std::scoped_lock lock{g_ping.m};
            if (std::chrono::steady_clock::now() >= g_ping.wanted_until) {
                g_ping.table.reset();
                continue;
            }
        }
        std::string token;
        {
            std::scoped_lock lock{g.m};
            if (g.session) {
                token = g.session->session_token;
            }
        }
        if (token.empty()) {
            std::scoped_lock lock{g_ping.m};
            g_ping.table.reset();
            continue;
        }
        const Reply r = Post("ping-table", {{"session_token", token}});
        std::optional<std::vector<ServerPing>> table;
        bool unsupported = false;
        if (r.reached && r.status == 200) {
            table = ParsePingTable(r.body);
        } else if (r.reached && r.status == 404) {
            unsupported = true;
        }
        bool log_unsupported = false;
        {
            std::scoped_lock lock{g_ping.m};
            g_ping.table = std::move(table);
            if (unsupported && !g_ping.unsupported_logged) {
                g_ping.unsupported_logged = log_unsupported = true;
            }
        }
        if (log_unsupported) {
            LOG_INFO(Lib_NpManager, "account: the server has no ping table; the ping web shows "
                                    "only direct (P2P) links");
        }
        if (unsupported) {
            std::this_thread::sleep_for(60s);
        }
    }
}

} // namespace

// ---- Public API ----------------------------------------------------------------------------

void Start() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::string blob;
        {
            std::scoped_lock lock{g.m};
            LoadLocked();
            blob = g.remembered_blob;
            if (g.server.empty() || blob.empty()) {
                g.start_check_done = true;
            }
        }
        std::thread(UpkeepLoop).detach();
        std::string server;
        {
            std::scoped_lock lock{g.m};
            server = g.server;
        }
        if (server.empty() || blob.empty()) {
            return;
        }
        const auto token = Unprotect(blob);
        if (!token) {
            std::scoped_lock lock{g.m};
            ClearSessionLocked(true);
            g.message = "The saved sign-in could not be decrypted (another Windows user or PC?). "
                        "Please sign in again.";
            g.message_is_error = true;
            g.start_check_done = true;
            return;
        }
        {
            std::scoped_lock lock{g.m};
            g.remember = true;
        }
        RunBusy([t = *token] { DoRefresh(t, true, true); });
    });
}

std::optional<std::vector<ServerPing>> ServerPingTable() {
    static std::once_flag once;
    std::call_once(once, [] {
        Start();
        std::thread(PingTableLoop).detach();
    });
    std::scoped_lock lock{g_ping.m};
    g_ping.wanted_until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    return g_ping.table;
}

namespace {
std::optional<GameIdentity> GameView();
} // namespace

bool ServerConfigured() {
    std::scoped_lock lock{g.m};
    LoadLocked();
    return !g.server.empty();
}

SignedReply PostSigned(const std::string& endpoint, const std::string& body) {
    SignedReply out;
    std::string token;
    if (const auto id = GameView(); id && !id->session_token.empty()) {
        token = id->session_token;
    }
    if (token.empty()) {
        out.text = "not signed in to an account";
        return out;
    }
    json request = json::parse(body, nullptr, false);
    if (!request.is_object()) {
        out.text = "body is not a JSON object";
        return out;
    }
    out.signed_in = true;
    request["session_token"] = token;
    const Reply r = Post(endpoint, request);
    out.reached = r.reached;
    out.status = r.status;
    out.text = r.reached ? r.body.dump() : r.failure;
    return out;
}

std::optional<GameIdentity> Current() {
    Start();
    std::scoped_lock lock{g.m};
    if (!g.session) {
        return std::nullopt;
    }
    return GameIdentity{g.session->username, g.session->psn_account_id, g.session->session_token};
}

// Called when the game asks for its PSN auth code (= it is going online).
std::optional<std::string> AuthCodeForGame() {
    Start();
    std::scoped_lock lock{g.m};
    ++g.auth_requests;
    if (!g.game_latched) {
        g.game_latched = true;
        g.first_auth_at = NowUnix();
        if (g.session) {
            g.game_identity = GameIdentity{g.session->username, g.session->psn_account_id,
                                           g.session->session_token};
        }
        LOG_INFO(Lib_NpManager, "account: game goes online as {}",
                 g.game_identity ? g.game_identity->username : std::string{"the trace placeholder"});
    }
    if (!g.game_identity) {
        return std::nullopt;
    }
    // A later re-login of the game uses the newest token of the same account.
    if (g.session && g.session->psn_account_id == g.game_identity->psn_account_id) {
        g.game_identity->session_token = g.session->session_token;
    }
    // Player N > 1 on a shared PC (NHLPORT_TRACE_PLAYER) says "AUTHEN<N>:" so the server knows
    // which (N-1)*100-shifted game ports it uses; player 1 sends plain "AUTHEN:".
    const int player = Libraries::Net::Trace::PlayerIndex();
    return "AUTHEN" + (player > 1 ? std::to_string(player) : std::string{}) + ":" +
           g.game_identity->session_token;
}

namespace {
// The identity the game sees: latched once it went online, else the live session.
std::optional<GameIdentity> GameView() {
    Start();
    std::scoped_lock lock{g.m};
    if (g.game_latched) {
        return g.game_identity;
    }
    if (!g.session) {
        return std::nullopt;
    }
    return GameIdentity{g.session->username, g.session->psn_account_id, g.session->session_token};
}

bool IsPrimaryUser(s32 user_id) {
    const auto* u = UserManagement.GetUserByPlayerIndex(1);
    return u ? u->user_id == user_id : true;
}
} // namespace

std::optional<std::string> OnlineIdFor(s32 user_id) {
    if (!IsPrimaryUser(user_id)) {
        return std::nullopt;
    }
    const auto id = GameView();
    return id ? std::optional<std::string>{id->username} : std::nullopt;
}

std::optional<std::string> UserNameFor(s32 user_id) {
    if (auto name = OnlineIdFor(user_id)) {
        return name;
    }
    if (!IsPrimaryUser(user_id)) {
        return std::nullopt;
    }
    std::scoped_lock lock{g.m};
    if (!g.start_check_done && !g.game_latched && !g.remembered_user.empty() &&
        !g.remembered_blob.empty()) {
        return g.remembered_user;
    }
    return std::nullopt;
}

std::optional<u64> AccountIdFor(s32 user_id) {
    if (!IsPrimaryUser(user_id)) {
        return std::nullopt;
    }
    const auto id = GameView();
    return id ? std::optional<u64>{id->psn_account_id} : std::nullopt;
}

std::optional<s32> UserIdFor(u64 account_id) {
    const auto id = GameView();
    if (!id || id->psn_account_id != account_id) {
        return std::nullopt;
    }
    const auto* u = UserManagement.GetUserByPlayerIndex(1);
    return u ? std::optional<s32>{u->user_id} : std::nullopt;
}

std::string StatusLine() {
    Start();
    std::scoped_lock lock{g.m};
    if (g.server.empty()) {
        return "Online account: not set up";
    }
    if (g.session) {
        return "Online account: signed in as " + g.session->username;
    }
    return g.busy ? "Online account: signing in..." : "Online account: not signed in";
}

bool ShouldOpenAtStart() {
    Start();
    std::scoped_lock lock{g.m};
    if (g.open_at_start_used || !g.start_check_done) {
        return false;
    }
    g.open_at_start_used = true;
    // Open whenever the game may go online without an account (trace mode) and the player has
    // not opted out; never for unattended runs (NHLPORT_AUTOPILOT), which never hold either.
    return g.hold && !g.session;
}

void NoteUserNameGiven(const std::string& name) {
    std::scoped_lock lock{g.m};
    if (g.user_name_given != name) {
        LOG_INFO(Lib_NpManager, "account: game reads its user name: '{}' (was '{}')", name,
                 g.user_name_given);
        g.user_name_given = name;
        Core::Net::P2P::SetLocalLinkName(name);
    }
}

bool HoldingSignIn() {
    Start();
    std::scoped_lock lock{g.m};
    return g.hold;
}

void SetSignInReleasedHandler(std::function<void()> handler) {
    std::scoped_lock lock{g.m};
    g.on_release = std::move(handler);
}

// ---- ImGui page ----------------------------------------------------------------------------

void DrawWindow(bool* open) {
    using namespace ImGui;
    Start();
    // Text fields keep their contents between frames; passwords are wiped after each use.
    static char server_buf[256];
    static char device_buf[64];
    static bool server_init = false;
    static char user_buf[32];
    static char pass_buf[160];
    static char pass2_buf[160];
    static char code_buf[32];
    static char old_pass_buf[160];
    static bool remember = true;
    static bool show_change_password = false;
    static bool show_new_recovery = false;
    const auto wipe = [](char* buf, size_t size) { std::memset(buf, 0, size); };

    State& s = g;
    std::unique_lock lock{s.m};
    if (!server_init) {
        server_init = true;
        std::snprintf(server_buf, sizeof(server_buf), "%s", s.server.c_str());
        std::snprintf(device_buf, sizeof(device_buf), "%s", s.device.c_str());
        std::snprintf(user_buf, sizeof(user_buf), "%s", s.remembered_user.c_str());
    }

    SetNextWindowSize(ImVec2(480.0f, 0.0f), ImGuiCond_FirstUseEver);
    SetNextWindowPos(GetMainViewport()->GetCenter(), ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    if (!Begin("Online account", open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking) ||
        !*open) {
        End();
        if (!*open && s.hold) {
            // Closed without deciding: go on without an account this time, ask again next start.
            lock.unlock();
            ReleaseHold("account page closed");
        }
        return;
    }
    if (s.hold && !s.session) {
        TextWrapped("Sign in to play online with your account. The game waits for you here "
                    "before it goes online.");
        if (Button("Play without an account")) {
            s.play_without_account = true;
            SaveLocked();
            *open = false;
            End();
            lock.unlock();
            ReleaseHold("player chose to play without an account");
            return;
        }
        SameLine();
        TextDisabled("(remembered; sign in later from Home > Online account)");
        Separator();
    }
    const bool busy = s.busy;

    if (!s.cert_warning.empty()) {
        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.35f, 1.0f));
        TextWrapped("%s", s.cert_warning.c_str());
        PopStyleColor();
        if (Button("Forget saved certificate")) {
            s.pins.erase(s.cert_warning_address);
            s.cert_warning.clear();
            SaveLocked();
        }
        SameLine();
        if (Button("Dismiss")) {
            s.cert_warning.clear();
        }
        Separator();
    }

    if (!s.recovery_code.empty()) {
        SeparatorText("Your recovery code");
        TextWrapped("%s", s.recovery_reason.c_str());
        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.3f, 1.0f));
        SetWindowFontScale(1.6f);
        TextUnformatted(s.recovery_code.c_str());
        SetWindowFontScale(1.0f);
        PopStyleColor();
        TextWrapped("Write this down and keep it safe. There is no email: this code is the only "
                    "way to get back into your account without asking the server owner. Use it "
                    "with \"I have a reset code\". It is shown only now.");
        if (Button("Copy")) {
            SetClipboardText(s.recovery_code.c_str());
        }
        SameLine();
        if (Button("I have written it down")) {
            s.recovery_code.clear();
            s.recovery_reason.clear();
        }
        Separator();
    }

    // Server address ("online server address" setting): sign-in and, once signed in, all game
    // traffic (FollowAccountServer).
    SeparatorText("Server");
    BeginDisabled(busy || s.session.has_value());
    SetNextItemWidth(-120.0f);
    InputTextWithHint("Server address", "host or host:port (port 10443 if left out)", server_buf,
                      sizeof(server_buf));
    SetNextItemWidth(-120.0f);
    InputText("This PC's name", device_buf, sizeof(device_buf));
    if (s.server != server_buf || s.device != device_buf) {
        if (Button("Save server")) {
            s.server = server_buf;
            s.device = device_buf;
            SaveLocked();
        }
        SameLine();
        TextDisabled("not saved yet");
    }
    EndDisabled();
    if (s.session) {
        TextDisabled("Sign out to change the server.");
    }

    const auto validate_new = [&](bool need_user) -> bool {
        if (need_user && !ValidUsername(user_buf)) {
            s.message = ErrorMessage("invalid_username", 400);
        } else if (!ValidPassword(pass_buf)) {
            s.message = ErrorMessage("weak_password", 400);
        } else if (std::strcmp(pass_buf, pass2_buf) != 0) {
            s.message = "The two passwords do not match.";
        } else {
            return true;
        }
        s.message_is_error = true;
        return false;
    };
    const bool server_ready = !s.server.empty();
    // Offers a restart (logs why, once per reason). Under the test harness the game must not
    // relaunch itself: the harness only tracks the process it started (saves, stand-in).
    const auto restart_offer = [&](const char* why) {
        static std::string logged;
        if (logged != why) {
            logged = why;
            LogRestartState(why, "offered");
        }
        if (UnderHarness()) {
            TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f),
                        "Restart needed: close the game and start it again.");
            return;
        }
        if (Button("Restart the game now")) {
            LogRestartState(why, "pressed");
            lock.unlock();
            RestartGame();
            lock.lock();
        }
    };

    if (s.session) {
        SeparatorText("Signed in");
        Text("Signed in as %s", s.session->username.c_str());
        if (!s.game_latched && s.released_at != 0) {
            // A late sign-in does bring NHL 24 online (run acctui2), but it can take a while
            // when the game is still loading: wait until 90 s after the sign-in AND 60 s after
            // the game's front end first showed before suggesting a restart.
            const s64 front_end_ms = Libraries::Pad::GameFrontEndShownAtMs();
            const s64 now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
            if (NowUnix() - s.released_at < 90 || front_end_ms == 0 ||
                now_ms - front_end_ms < 60'000) {
                TextDisabled("The game is going online with this account...");
            } else {
                TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f),
                            "The game has not gone online yet. If it stays offline, restart it "
                            "to go online as %s.",
                            s.session->username.c_str());
                restart_offer("signed in, but the game did not go online");
            }
        }
        if (s.game_latched) {
            if (!s.game_identity || s.game_identity->psn_account_id != s.session->psn_account_id) {
                TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f),
                            "The game already went online as %s. Restart it to go online as %s.",
                            s.game_identity ? s.game_identity->username.c_str()
                                            : "the test placeholder",
                            s.session->username.c_str());
                restart_offer("the game already went online as another identity");
            } else {
                TextDisabled("The game is online with this account.");
            }
        }
        if (!s.user_name_given.empty() && s.user_name_given != s.session->username) {
            TextDisabled("The game's menu corner still shows \"%s\". It changes when the game "
                         "reads the name again, at the latest after a restart.",
                         s.user_name_given.c_str());
        }
        TextDisabled(s.remember ? "Remembered on this PC (Windows-encrypted)."
                                : "Not remembered: you will sign in again next start.");
        BeginDisabled(busy);
        if (Button("Sign out")) {
            const std::string token = s.session->refresh_token;
            lock.unlock();
            RunBusy([token] {
                const Reply r = Post("logout", {{"refresh_token", token}});
                std::scoped_lock l{g.m};
                ClearSessionLocked(true);
                g.message = ReplyOk(r) ? "Signed out."
                                       : "Signed out on this PC (the server could not be told: " +
                                             ReplyError(r) + ")";
                g.message_is_error = !ReplyOk(r);
            });
            lock.lock();
        }
        SameLine();
        if (Button(show_change_password ? "Cancel password change" : "Change password")) {
            show_change_password = !show_change_password;
            show_new_recovery = false;
        }
        SameLine();
        if (Button(show_new_recovery ? "Cancel new recovery code" : "New recovery code")) {
            show_new_recovery = !show_new_recovery;
            show_change_password = false;
        }
        if (show_new_recovery && s.session) {
            TextWrapped("Makes a new recovery code; the old one stops working.");
            InputText("Password", old_pass_buf, sizeof(old_pass_buf),
                      ImGuiInputTextFlags_Password);
            if (Button("Make new recovery code") && std::strlen(old_pass_buf) > 0) {
                const json req = {{"refresh_token", s.session->refresh_token},
                                  {"password", old_pass_buf}};
                wipe(old_pass_buf, sizeof(old_pass_buf));
                show_new_recovery = false;
                lock.unlock();
                RunBusy([req] {
                    const Reply r = Post("recovery", req);
                    if (ReplyOk(r)) {
                        ShowRecoveryCode(JsonString(r.body, "recovery_code"),
                                         "Your old recovery code no longer works.");
                    } else {
                        SetMessage(ReplyError(r), true);
                    }
                });
                lock.lock();
            }
        }
        if (show_change_password && s.session) {
            InputText("Current password", old_pass_buf, sizeof(old_pass_buf),
                      ImGuiInputTextFlags_Password);
            InputText("New password", pass_buf, sizeof(pass_buf), ImGuiInputTextFlags_Password);
            InputText("New password again", pass2_buf, sizeof(pass2_buf),
                      ImGuiInputTextFlags_Password);
            if (Button("Change password") && validate_new(false)) {
                const json req = {{"refresh_token", s.session->refresh_token},
                                  {"password", old_pass_buf},
                                  {"new_password", pass_buf}};
                wipe(old_pass_buf, sizeof(old_pass_buf));
                wipe(pass_buf, sizeof(pass_buf));
                wipe(pass2_buf, sizeof(pass2_buf));
                show_change_password = false;
                lock.unlock();
                RunBusy([req] {
                    const Reply r = Post("password", req);
                    SetMessage(ReplyOk(r) ? "Password changed. Other PCs signed in to this "
                                            "account were signed out."
                                          : ReplyError(r),
                               !ReplyOk(r));
                });
                lock.lock();
            }
        }
        EndDisabled();
    } else {
        BeginDisabled(busy || !server_ready);
        if (s.page == Page::SignIn) {
            SeparatorText("Sign in");
            InputText("Username", user_buf, sizeof(user_buf));
            InputText("Password", pass_buf, sizeof(pass_buf), ImGuiInputTextFlags_Password);
            Checkbox("Remember me on this PC", &remember);
            if (Button("Sign in")) {
                if (!ValidUsername(user_buf) || std::strlen(pass_buf) == 0) {
                    s.message = "Enter your username and password.";
                    s.message_is_error = true;
                } else {
                    const json req = {{"username", user_buf},
                                      {"password", pass_buf},
                                      {"device", s.device}};
                    wipe(pass_buf, sizeof(pass_buf));
                    const bool rem = remember;
                    s.message = "Signing in...";
                    s.message_is_error = false;
                    lock.unlock();
                    RunBusy([req, rem] {
                        const Reply r = Post("login", req);
                        if (ReplyOk(r)) {
                            ApplyBundle(r.body, rem);
                        } else {
                            SetMessage(ReplyError(r), true);
                        }
                    });
                    lock.lock();
                }
            }
            SameLine();
            if (Button("Create account")) {
                s.page = Page::Create;
                s.message.clear();
                wipe(pass_buf, sizeof(pass_buf));
            }
            SameLine();
            if (Button("I have a reset code")) {
                s.page = Page::Reset;
                s.message.clear();
                wipe(pass_buf, sizeof(pass_buf));
            }
        } else {
            const bool create = s.page == Page::Create;
            SeparatorText(create ? "Create account" : "Reset password");
            if (create) {
                InputTextWithHint("Invite code", "from the server owner", code_buf,
                                  sizeof(code_buf));
                InputText("Username", user_buf, sizeof(user_buf));
                InputText("Password", pass_buf, sizeof(pass_buf), ImGuiInputTextFlags_Password);
                InputText("Password again", pass2_buf, sizeof(pass2_buf),
                          ImGuiInputTextFlags_Password);
                Checkbox("Remember me on this PC", &remember);
                TextDisabled("3-16 letters, digits, - or _. Password: 8 or more characters.");
            } else {
                InputText("Username", user_buf, sizeof(user_buf));
                InputTextWithHint("Reset code", "your recovery code, or one from the owner",
                                  code_buf, sizeof(code_buf));
                InputText("New password", pass_buf, sizeof(pass_buf),
                          ImGuiInputTextFlags_Password);
                InputText("New password again", pass2_buf, sizeof(pass2_buf),
                          ImGuiInputTextFlags_Password);
            }
            if (Button(create ? "Create account" : "Set new password")) {
                if (std::strlen(code_buf) == 0) {
                    s.message = create ? "Enter the invite code." : "Enter the reset code.";
                    s.message_is_error = true;
                } else if (validate_new(true)) {
                    json req;
                    if (create) {
                        req = {{"invite", code_buf},
                               {"username", user_buf},
                               {"password", pass_buf},
                               {"device", s.device}};
                    } else {
                        req = {{"username", user_buf},
                               {"reset_code", code_buf},
                               {"new_password", pass_buf}};
                    }
                    wipe(pass_buf, sizeof(pass_buf));
                    wipe(pass2_buf, sizeof(pass2_buf));
                    wipe(code_buf, sizeof(code_buf));
                    const bool rem = remember;
                    s.message = create ? "Creating the account..." : "Setting the new password...";
                    s.message_is_error = false;
                    lock.unlock();
                    RunBusy([req, rem, create] {
                        const Reply r = Post(create ? "register" : "reset", req);
                        if (!ReplyOk(r)) {
                            SetMessage(ReplyError(r), true);
                        } else if (create) {
                            if (ApplyBundle(r.body, rem)) {
                                ShowRecoveryCode(JsonString(r.body, "recovery_code"),
                                                 "Your account was created.");
                            }
                        } else {
                            ShowRecoveryCode(JsonString(r.body, "recovery_code"),
                                             "Your password was changed, so your old recovery "
                                             "code no longer works.");
                            std::scoped_lock l{g.m};
                            g.page = Page::SignIn;
                            g.message = "Password changed. Sign in with the new password.";
                            g.message_is_error = false;
                        }
                    });
                    lock.lock();
                }
            }
            SameLine();
            if (Button("Back")) {
                s.page = Page::SignIn;
                s.message.clear();
                wipe(pass_buf, sizeof(pass_buf));
                wipe(pass2_buf, sizeof(pass2_buf));
            }
        }
        EndDisabled();
        if (!server_ready) {
            TextDisabled("Enter and save the server address first.");
        }
        if (s.game_latched) {
            TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f),
                        "The game already went online without an account; after signing in, "
                        "it offers to restart the game so it goes online with your account.");
        }
    }

    if (busy) {
        TextDisabled("Working...");
    }
    if (!s.message.empty()) {
        if (s.message_is_error) {
            PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.35f, 1.0f));
        }
        TextWrapped("%s", s.message.c_str());
        if (s.message_is_error) {
            PopStyleColor();
        }
    }
    End();
}

} // namespace PortAccount
