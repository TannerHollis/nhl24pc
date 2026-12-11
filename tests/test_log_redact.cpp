// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Tokens in logs (common/logging/redact.h). Every secret here is made up.

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "common/logging/redact.h"

using Common::Log::Redact;
using Common::Log::RedactState;

namespace {

const std::string Head = "eyJhbGciOiJub25lIiwidHlwIjoiTUFERS1VUCJ9";
const std::string Body = "eyJtYWRlIjoidXAiLCJmb3IiOiJ0ZXN0cyIsIm5vdCI6InJlYWwiLCJwYWQiOiIxMjM0NTY3ODkwIn0";
const std::string Sig = "c2lnbmF0dXJlLW1hZGUtdXAtZm9yLXRlc3Rz";
const std::string Jwt = Head + "." + Body + "." + Sig;
const std::string Opaque = "Zm9vYmFyQmF6-Made_Up_0123456789ABCDEFghijk0";

std::string Base64(const std::string& in) {
    static const char* abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < in.size(); i += 3) {
        unsigned v = 0;
        for (size_t k = 0; k < 3; ++k) {
            v = v << 8 | (i + k < in.size() ? static_cast<unsigned char>(in[i + k]) : 0);
        }
        for (size_t k = 0; k < 4; ++k) {
            out += i + k > in.size() ? '=' : abc[v >> (18 - 6 * k) & 63];
        }
    }
    return out;
}

// Nothing of the secret longer than 10 characters may remain.
void ExpectGone(const std::string& out, const std::string& secret) {
    for (size_t i = 0; i + 11 <= secret.size(); ++i) {
        ASSERT_EQ(out.find(secret.substr(i, 11)), out.npos) << "piece at " << i << " of the secret";
    }
}

std::string Lines(const std::vector<std::string>& lines) {
    RedactState st;
    std::string out;
    for (const auto& l : lines) {
        out += Redact(l, &st);
    }
    return out;
}

} // namespace

TEST(LogRedact, EveryShapeSeenInTheLogs) {
    for (const std::string& line : {
             "2026-12-11 10:51:43 DEBUG>Identity>Set access token to " + Jwt + " for userIndex 0.",
             "      value: \"" + Jwt + "\",",
             "called connId=59, path=/nv2/auth?accesstoken=" + Jwt + "&locale=en_US, contentLength=0",
             "POST http://h:80/nv2/auth?authtoken%3D" + Jwt + "&locale=en_US",
             "{\"access_token\":\"" + Jwt + "\",\"x\":1}",
             "{\\\"refresh_token\\\":\\\"" + Jwt + "\\\"}",
             "Authorization: Bearer " + Jwt, "TOKN = '" + Jwt + "'"}) {
        const auto out = Redact(line);
        ExpectGone(out, Jwt);
        EXPECT_NE(out.find("(hidden)"), out.npos) << "line " << out;
    }
    for (const std::string& line :
         {"      value: \"AUTHEN2:" + Opaque + "\",", "code = 'AUTHEN:" + Opaque + "', issuer",
          "x?ticket=AUTHEN%3A" + Opaque + "&y=1", "session_token=" + Opaque,
          "\"sessionToken\": \"" + Opaque + "\"", "GET /cb?code=" + Opaque + "&a=b",
          "Authorization: Bearer " + Opaque, "refresh_token: " + Opaque,
          std::string{"password=hunter2-made-up-x"}, "Base64[" + Base64("plain " + Opaque) + "]"}) {
        const auto out = Redact(line);
        ExpectGone(out, Opaque);
        EXPECT_EQ(out.find("hunter2"), out.npos);
        EXPECT_NE(out.find("(hidden)"), out.npos) << "line " << out;
    }
    EXPECT_EQ(Redact("Set access token to " + Jwt + " for userIndex 0."),
              "Set access token to (hidden) for userIndex 0.");
    EXPECT_EQ(Redact("/nv2/auth?accesstoken=" + Jwt + "&locale=en_US"),
              "/nv2/auth?accesstoken=(hidden)&locale=en_US");
}

TEST(LogRedact, EncodedCopies) {
    for (const std::string& pre : {"", "x", "xy", "xyz", "{\"a\":1,\"access_token\":\""}) {
        const auto b = Base64(pre + Jwt + "\"}");
        ExpectGone(Redact("dump " + b + " end"), b);
        ExpectGone(Redact("Base64[" + b + "]"), b);
        ExpectGone(Redact("twice " + Base64(b)), Base64(b));
    }
    std::string hex;
    for (const char c : Jwt) {
        hex += "0123456789abcdef"[c >> 4 & 15];
        hex += "0123456789abcdef"[c & 15];
    }
    ExpectGone(Redact("bytes " + hex), hex);
}

TEST(LogRedact, SplitAnywhereInTwo) {
    for (const std::string& whole :
         {"Set access token to " + Jwt + " for userIndex 0.", "value: \"AUTHEN2:" + Opaque + "\",",
          "a=1&access_token=" + Opaque + "&b=2", "Base64[" + Base64("x" + Jwt) + "]",
          "Authorization: Bearer " + Opaque}) {
        for (size_t cut = 1; cut < whole.size(); ++cut) {
            const auto out = Lines({whole.substr(0, cut), whole.substr(cut)});
            SCOPED_TRACE(cut);
            ExpectGone(out, Jwt);
            ExpectGone(out, Opaque);
            ExpectGone(out, Base64("x" + Jwt));
        }
    }
}

TEST(LogRedact, SplitIntoManyLines) {
    for (const size_t width : {16u, 20u, 64u, 76u}) {
        for (const std::string& whole : {"token: " + Jwt, Base64("x" + Jwt), "Base64[" + Base64(Jwt) + "]"}) {
            std::vector<std::string> lines;
            for (size_t i = 0; i < whole.size(); i += width) {
                lines.push_back(whole.substr(i, width));
            }
            const auto out = Lines(lines);
            SCOPED_TRACE(width);
            ExpectGone(out, Jwt.substr(4)); // the first few characters are only "eyJh"
            ExpectGone(out, Base64("x" + Jwt).substr(16));
            ExpectGone(out, Base64(Jwt).substr(16));
        }
    }
}

TEST(LogRedact, ValueOnItsOwnLine) {
    const auto out = Lines({"    code:     {", "      value: \"shortCode-123456789\",", "    },",
                            "    redirectUri:     {", "      value: \"http://127.0.0.1/ok\",", "    },"});
    EXPECT_EQ(out.find("shortCode"), out.npos);
    EXPECT_NE(out.find("http://127.0.0.1/ok"), out.npos);
}

TEST(LogRedact, OrdinaryLinesAreUntouched) {
    RedactState st;
    for (const std::string& line : std::vector<std::string>{
             "sceKernelStat: error = 2", "tokenType: Bearer", "    tokenFormat:     {",
             "no bearer token for user_id=1000; request to '/v1/x' will be unauthenticated",
             "game goes online as TestP2", "req_id = 0x1, code = 'AUTHEN2:(hidden)', issuer_id = 0x100",
             "C:\\Users\\a\\pc-ports\\nhl24\\NHL24-PC-v0.9.3b\\user\\log\\shad_log.txt",
             "/app0/data/ui/textures/franchise/backgrounds/ice_rink_large_texture.big",
             "ID20LoginJob>Get access token, m_state = 4.", "hasCode.", "code=200 status=ok",
             "Settings saved for this PC: audio_muted=true"}) {
        EXPECT_EQ(Redact(line, &st), line);
    }
}
