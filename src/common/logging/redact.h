// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// nhlport: hides sign-in secrets (tokens, auth codes, passwords) in text that goes to a log. The
// game prints its own tokens to stdout, so this runs where lines are written, not where they are
// made. Errs towards hiding too much. Header only, so it can be tested alone.
namespace Common::Log {

/// What one source of lines (a call site) needs remembered between lines.
struct RedactState {
    bool open = false;       // the last line ended inside a secret
    bool block = false;      // inside "accessToken: {" ... "}"
    std::string tail;        // end of the last line, for a secret that starts across the break
};

namespace RedactDetail {

constexpr std::string_view Hidden = "(hidden)";
constexpr size_t TailSize = 64;

constexpr bool IsAlnum(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
constexpr char Lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}
// Characters of a name such as access_token.
constexpr bool IsName(char c) {
    return IsAlnum(c) || c == '_' || c == '-';
}
// Characters of a token, also Base64 or percent-encoded.
constexpr bool IsToken(char c) {
    return IsAlnum(c) || c == '_' || c == '-' || c == '.' || c == '+' || c == '/' || c == '=' ||
           c == '%' || c == '~';
}
constexpr bool EndsValue(char c) {
    return c == '"' || c == '\'' || c == '&' || c == ',' || c == ';' || c == ')' || c == ']' ||
           c == '}' || c == '<' || c == '>' || c == '\\' || static_cast<unsigned char>(c) <= ' ';
}

inline std::string Plain(std::string_view name) {
    std::string out;
    for (const char c : name) {
        if (c != '_' && c != '-') {
            out += Lower(c);
        }
    }
    return out;
}

// Is a field of this (plain) name a secret?
inline bool SecretName(std::string_view n) {
    static constexpr std::array<std::string_view, 18> endings = {
        "accesstoken", "refreshtoken", "idtoken",      "sessiontoken", "authtoken", "bearertoken",
        "securitytoken", "usertoken",  "authcode",     "authorizationcode", "clientsecret",
        "password",    "passwd",       "sessionkey",   "sessionticket", "npticket", "ps4ticket",
        "authorization"};
    static constexpr std::array<std::string_view, 5> names = {"token", "ticket", "secret", "tokn",
                                                              "recoverycode"};
    return std::ranges::any_of(endings, [n](std::string_view e) { return n.ends_with(e); }) ||
           std::ranges::find(names, n) != names.end();
}

inline int Base64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

inline std::string Base64Decode(std::string_view in) {
    std::string out;
    unsigned bits = 0;
    int have = 0;
    for (const char c : in) {
        const int v = Base64Value(c);
        if (v < 0) {
            continue;
        }
        bits = (bits << 6 | static_cast<unsigned>(v)) & 0xFFFFFF;
        have += 6;
        if (have >= 8) {
            have -= 8;
            out += static_cast<char>(bits >> have & 0xFF);
        }
    }
    return out;
}

inline bool HasSecretMark(std::string_view s) {
    if (s.find("eyJ") != s.npos || s.find("AUTHEN") != s.npos) {
        return true;
    }
    std::string low;
    low.reserve(s.size());
    for (const char c : s) {
        low += Lower(c);
    }
    for (const std::string_view m : {"token", "ticket", "authcode", "auth_code", "passw", "secret",
                                     "zxlk" /* Base64 of eyJ */, "authorization"}) {
        if (low.find(m) != low.npos) {
            return true;
        }
    }
    return false;
}

// A Base64 or hex run that decodes to something secret.
inline bool EncodesSecret(std::string_view run, int depth = 0) {
    for (size_t skip = 0; skip < 4 && skip < run.size(); ++skip) {
        const std::string text = Base64Decode(run.substr(skip));
        if (HasSecretMark(text)) {
            return true;
        }
        if (depth == 0 && text.size() >= 24 && std::ranges::all_of(text, IsToken) &&
            EncodesSecret(text, 1)) {
            return true; // encoded twice
        }
    }
    if (std::ranges::all_of(run, [](char c) {
            return (c >= '0' && c <= '9') || (Lower(c) >= 'a' && Lower(c) <= 'f');
        })) {
        std::string low;
        for (const char c : run) {
            low += Lower(c);
        }
        return low.find("65794a") != low.npos || low.find("41555448454e") != low.npos;
    }
    return false;
}

using Spans = std::vector<std::pair<size_t, size_t>>;

inline size_t RunEnd(std::string_view s, size_t at) {
    while (at < s.size() && IsToken(s[at])) {
        ++at;
    }
    return at;
}

// Secrets in s, possibly overlapping.
inline void FindSecrets(std::string_view s, Spans& out) {
    // Runs of token characters: JWTs (also inside something longer) and encoded copies.
    for (size_t i = 0; i < s.size();) {
        if (!IsToken(s[i])) {
            ++i;
            continue;
        }
        const size_t end = RunEnd(s, i);
        const std::string_view run = s.substr(i, end - i);
        if (const auto jwt = run.find("eyJ"); jwt != run.npos) {
            const bool starts = jwt == 0 || !IsAlnum(run[jwt - 1]);
            const size_t len = run.size() - jwt;
            if ((starts && (len >= 10 || end == s.size())) || run.size() >= 40) {
                out.emplace_back(starts ? i + jwt : i, end);
            }
        }
        if (run.size() >= 24 && EncodesSecret(run)) {
            out.emplace_back(i, end);
        }
        i = end;
    }
    // The game's dump of a message body.
    for (size_t at = s.find("Base64["); at != s.npos; at = s.find("Base64[", at + 1)) {
        const size_t from = at + 7;
        const size_t to = std::min(s.find(']', from), s.size());
        if (to > from) {
            out.emplace_back(from, to);
        }
    }
    // PSN auth codes: AUTHEN:..., AUTHEN2:...
    for (size_t at = s.find("AUTHEN"); at != s.npos; at = s.find("AUTHEN", at + 1)) {
        size_t from = at + 6;
        while (from < s.size() && s[from] >= '0' && s[from] <= '9') {
            ++from;
        }
        if (from < s.size() && s[from] == ':') {
            ++from;
        } else if (s.substr(from, 2) == "%3") {
            from = std::min(from + 3, s.size());
        } else {
            continue;
        }
        size_t to = from;
        while (to < s.size() && !EndsValue(s[to])) {
            ++to;
        }
        if (to > from && s[from] != '(') {
            out.emplace_back(from, to);
        }
    }
    for (size_t at = s.find("Bearer "); at != s.npos; at = s.find("Bearer ", at + 1)) {
        const size_t to = RunEnd(s, at + 7);
        if (to - at - 7 >= 12 || (to == s.size() && to > at + 7)) {
            out.emplace_back(at + 7, to);
        }
    }
    // name=value, "name":"value", name: value.
    for (size_t i = 0; i < s.size();) {
        if (!IsName(s[i])) {
            ++i;
            continue;
        }
        const size_t begin = i;
        while (i < s.size() && IsName(s[i])) {
            ++i;
        }
        const std::string name = Plain(s.substr(begin, i - begin));
        const bool query = begin > 0 && (s[begin - 1] == '?' || s[begin - 1] == '&');
        if (!SecretName(name) && !(query && name == "code")) {
            continue;
        }
        size_t v = i;
        const auto skip = [&](std::string_view chars) {
            while (v < s.size() && chars.find(s[v]) != chars.npos) {
                ++v;
            }
        };
        skip("\"'\\ ");
        if (v < s.size() && (s[v] == '=' || s[v] == ':')) {
            ++v;
        } else if (s.substr(v, 3) == "%3D" || s.substr(v, 3) == "%3d" || s.substr(v, 3) == "%3A" ||
                   s.substr(v, 3) == "%3a") {
            v += 3;
        } else {
            continue;
        }
        skip("\"'\\ ");
        if (const auto value = s.substr(v);
            v > 0 && std::string_view{"Bearer "}.starts_with(value)) {
            continue; // cut off; the next line has the rest
        } else if (value.starts_with("Bearer ")) {
            v += 7;
        } else if (value.starts_with("Basic ")) {
            v += 6;
        }
        size_t to = v;
        while (to < s.size() && !EndsValue(s[to])) {
            ++to;
        }
        const auto value = s.substr(v, to - v);
        if (value.starts_with("(hidden") || value.starts_with("{") || value == "null" ||
            value == "true" || value == "false") {
            continue;
        }
        const bool word = name.find("password") != name.npos || name == "passwd";
        if (value.size() >= 6 || (word && !value.empty()) || (to == s.size() && !value.empty())) {
            out.emplace_back(v, to);
        }
        i = std::max(i, v);
    }
}

// "accessToken:     {" - the value follows on its own line.
inline bool OpensSecretBlock(std::string_view s) {
    while (!s.empty() && static_cast<unsigned char>(s.back()) <= ' ') {
        s.remove_suffix(1);
    }
    if (!s.ends_with('{')) {
        return false;
    }
    s.remove_suffix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == ':' || s.back() == '"')) {
        s.remove_suffix(1);
    }
    size_t from = s.size();
    while (from > 0 && IsName(s[from - 1])) {
        --from;
    }
    const std::string name = Plain(s.substr(from));
    return name == "code" || SecretName(name);
}

} // namespace RedactDetail

/// The line with its secrets replaced by "(hidden)". state = this source's, null for text that
/// stands alone.
inline std::string Redact(std::string_view line, RedactState* state = nullptr) {
    using namespace RedactDetail;
    RedactState none;
    RedactState& st = state ? *state : none;
    if (line.empty()) {
        return {};
    }
    const size_t base = st.tail.size();
    const std::string text = st.tail + std::string(line);
    Spans spans;
    FindSecrets(text, spans);
    if (st.open) {
        // The rest of a secret: a long run, or a line that is nothing else.
        const size_t start = base;
        const size_t end = RunEnd(text, start);
        if (end > start && (end - start >= 6 || end == text.size() || text[end] == '"' ||
                            text[end] == ']' || text[end] == '\'')) {
            spans.emplace_back(start, end);
        }
    }
    if (st.block) {
        if (const auto v = line.find("value:"); v != line.npos) {
            size_t from = base + v + 6;
            while (from < text.size() && (text[from] == ' ' || text[from] == '"')) {
                ++from;
            }
            size_t to = from;
            while (to < text.size() && text[to] != '"') {
                ++to;
            }
            if (to > from) {
                spans.emplace_back(from, to);
            }
        }
        if (line.find('}') != line.npos) {
            st.block = false;
        }
    }
    if (OpensSecretBlock(line)) {
        st.block = true;
    }
    std::ranges::sort(spans);

    std::string out;
    size_t done = base; // in text
    for (auto [from, to] : spans) {
        from = std::max(from, done);
        if (to <= from) {
            continue;
        }
        out.append(text, done, from - done);
        if (!out.ends_with(Hidden)) {
            out += Hidden;
        }
        done = to;
    }
    out.append(text, done, text.size() - done);
    st.open = !spans.empty() && done == text.size();
    st.tail = st.open ? std::string{}
                      : text.substr(std::max(done, text.size() - std::min(text.size(), TailSize)));
    return out;
}

/// The same for lines from many call sites; safe from any thread.
inline std::string RedactFrom(size_t source, std::string_view line) {
    static std::mutex mutex;
    static std::array<RedactState, 1024> states;
    std::scoped_lock lock{mutex};
    return Redact(line, &states[source % states.size()]);
}

} // namespace Common::Log
