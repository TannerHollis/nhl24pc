// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "common/types.h"

// nhlport: player accounts for online play through our own server
// (design: work/standin-rs/docs/ACCOUNTS.md, port side = sections 1, 3 and 4).
//
// The player signs in on an ImGui page with a username and password. The account service on the
// server (HTTPS, POST JSON under /account/v1/) answers with a session bundle. While signed in, the
// port gives the game the account's identity instead of the trace-mode placeholders:
//   PSN account id -> bundle psn_account_id, online id -> username,
//   PSN auth code (gRPC GetAuthForPs4Client ticket) -> "AUTHEN:" + session token.
// Signed out, everything stays exactly as before (trace placeholders), so the test harness and
// the player-2 copy keep working unchanged.
//
// Stored in <user>/account.json (never the password): server address, device label,
// certificate pins per address, and with "Remember me" the refresh token encrypted with Windows
// DPAPI (current user).
namespace PortAccount {

/// Loads <user>/account.json and, if a refresh token was remembered, refreshes the session in the
/// background. Safe to call more than once.
void Start();

/// The identity the game should see, while signed in.
struct GameIdentity {
    std::string username;
    u64 psn_account_id = 0;
    std::string session_token;
};
std::optional<GameIdentity> Current();

/// PSN account id for a local user while signed in (the account belongs to player 1's user).
std::optional<u64> AccountIdFor(s32 user_id);
/// Inverse of AccountIdFor: the local user that owns this account id while signed in.
std::optional<s32> UserIdFor(u64 account_id);
/// Online id (shown name) for a local user while signed in: the username.
std::optional<std::string> OnlineIdFor(s32 user_id);
/// Local user name (sceUserServiceGetUserName) for a local user: the online id while signed in,
/// and the remembered username while the remembered sign-in is still being refreshed at start
/// (so the game's menus do not show the users.json name first).
std::optional<std::string> UserNameFor(s32 user_id);
/// PSN auth code for the game: "AUTHEN:" + session token while signed in ("AUTHEN<N>:" for trace
/// player N > 1, whose game ports are shifted by (N-1)*100), nullopt for the trace
/// placeholder. The first call marks the game as online and latches the account it uses, so a
/// later sign-in/out cannot change the ids under a running online game (takes effect after a
/// restart).
std::optional<std::string> AuthCodeForGame();

/// Draws the "Online account" window while *open is true.
void DrawWindow(bool* open);
/// One-line status for other panels, e.g. "Signed in as Name" or "Not signed in".
std::string StatusLine();
/// True once at start when the page should open by itself: a server is configured, nothing was
/// remembered (or the silent refresh failed). Returns true only once.
bool ShouldOpenAtStart();

/// True while the game must be told "not signed in to PSN yet": first run in trace mode, until
/// the player signs in, creates an account, picks "Play without an account" or closes the page
/// (also while a remembered sign-in is being refreshed at start). Never set when NHLPORT_AUTOPILOT
/// is set or account.json says play_without_account.
bool HoldingSignIn();
/// sceUserServiceGetUserName reports each name it hands to the game (logged when it changes), so
/// the page can tell when the game still shows an older name.
void NoteUserNameGiven(const std::string& name);
/// One player of the current game, as the account server measures them.
struct ServerPing {
    std::string name;
    std::optional<u32> ms; // round trip to the server
    bool you = false;
};
/// Round trips of everyone in this player's current game, from the account server (empty when
/// not in a game; nullopt when not signed in or the server has no ping table). Calling it keeps a
/// background poll running for a few seconds, so call it while the numbers are shown.
std::optional<std::vector<ServerPing>> ServerPingTable();

/// True when an account server address is configured (account.json or NHLPORT_ACCOUNT_SERVER),
/// signed in or not. Offline play with no server is never touched by the score report.
bool ServerConfigured();

/// What PostSigned got back.
struct SignedReply {
    bool signed_in = false; // false: there is no session, nothing was sent
    bool reached = false;   // the server answered
    int status = 0;
    std::string text;       // the answer's JSON text, or the failure
};
/// POSTs `body` (JSON text, an object) to /account/v1/<endpoint> over the pinned TLS connection
/// with the game's session token added as "session_token". The token never goes in a log line.
SignedReply PostSigned(const std::string& endpoint, const std::string& body);

/// Called once when the hold ends; np_manager uses it to report the SignedIn state change.
void SetSignInReleasedHandler(std::function<void()> handler);

} // namespace PortAccount
