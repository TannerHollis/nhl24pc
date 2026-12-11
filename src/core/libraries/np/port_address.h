// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cctype>
#include <string>

// nhlport: checks for the online server address a player types in Settings > Network.
namespace PortAccount {

/// Spaces, an "https://" in front and slashes behind are dropped, as people paste them.
inline std::string CleanAddress(std::string a) {
    const auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    const auto trim = [&] {
        while (!a.empty() && space(a.front())) {
            a.erase(a.begin());
        }
        while (!a.empty() && (space(a.back()) || a.back() == '/')) {
            a.pop_back();
        }
    };
    trim();
    if (a.rfind("https://", 0) == 0) {
        a.erase(0, 8);
        trim();
    }
    return a;
}

/// What is wrong with a (cleaned) address, for the player; empty when it is usable.
inline std::string AddressProblem(const std::string& a) {
    if (a.empty()) {
        return "Enter the server's address first.";
    }
    if (a.find("://") != std::string::npos) {
        return "Leave out the part before ://. Enter only a name or IP address.";
    }
    if (a.find_first_of("/\\?#@") != std::string::npos) {
        return "Enter only a name or IP address, with nothing after it but an optional :port.";
    }
    std::string host = a;
    if (const auto colon = a.find(':'); colon != std::string::npos) {
        if (a.find(':', colon + 1) != std::string::npos) {
            return "IPv6 addresses do not work. Use an IPv4 address (four numbers with dots) or "
                   "a name.";
        }
        host = a.substr(0, colon);
        const std::string port = a.substr(colon + 1);
        bool digits = !port.empty() && port.size() <= 5;
        for (const char c : port) {
            digits = digits && c >= '0' && c <= '9';
        }
        const int number = digits ? std::stoi(port) : 0;
        if (number < 1 || number > 65535) {
            return "The port (after the colon) must be a number from 1 to 65535.";
        }
    }
    if (host.empty()) {
        return "Enter a name or IP address before the colon.";
    }
    bool numeric = true; // digits and dots only: must be a whole IPv4 address
    for (const char c : host) {
        const bool digit = c >= '0' && c <= '9';
        if (!digit && c != '.') {
            numeric = false;
        }
        if (!digit && c != '.' && c != '-' && c != '_' && !(c >= 'a' && c <= 'z') &&
            !(c >= 'A' && c <= 'Z')) {
            return std::isspace(static_cast<unsigned char>(c))
                       ? "The address has a space in it."
                       : "The address can only have letters, digits, dots and dashes.";
        }
    }
    if (host.size() > 253 || host.front() == '.' || host.front() == '-' || host.back() == '-' ||
        host.find("..") != std::string::npos || (!numeric && host.back() == '.')) {
        return "That is not a valid name or IP address.";
    }
    if (numeric) {
        int parts = 0;
        size_t at = 0;
        bool ok = true;
        while (at <= host.size()) {
            const auto dot = host.find('.', at);
            const std::string part =
                host.substr(at, dot == std::string::npos ? std::string::npos : dot - at);
            ok = ok && !part.empty() && part.size() <= 3 && std::stoi(part) <= 255 &&
                 (part.size() == 1 || part.front() != '0');
            ++parts;
            if (dot == std::string::npos) {
                break;
            }
            at = dot + 1;
        }
        if (!ok || parts != 4) {
            return "That IP address is not complete. It needs four numbers from 0 to 255 with "
                   "dots between them.";
        }
    }
    return {};
}

/// The same server? Compares host (ignoring case) and port; `default_port` fills a missing one.
inline bool SameAddress(const std::string& a, const std::string& b, int default_port) {
    const auto key = [&](std::string s) {
        s = CleanAddress(s);
        for (char& c : s) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return s.find(':') == std::string::npos ? s + ":" + std::to_string(default_port) : s;
    };
    return key(a) == key(b);
}

} // namespace PortAccount
