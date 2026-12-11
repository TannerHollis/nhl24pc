// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "common/types.h"

// nhlport: player accounts for online play through our own server
// (see docs/ONLINE_PLAY.md).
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

/// Call first in main(), before any log is opened. After a restart from inside the game, waits for
/// the old copy to exit and moves its logs to log/before-restart-<time>/. Does nothing otherwise.
void FinishRestart();

/// Copies the player's saves to <user>/saves-before-online once, before the first run that a player
/// starts online. False if that failed: the game must not start then. Call after the settings load.
bool BackUpSavesBeforeOnline();

/// Loads <user>/account.json and, if a refresh token was remembered, refreshes the session in the
/// background. Safe to call more than once.
void Start();

/// The player's choice in Settings > Network, read once from account.json: "Play online" is on and
/// a usable server address is saved. Decides Libraries::Net::Trace::Enabled(). The test harness
/// (NHLPORT_HARNESS=1) ignores it unless NHLPORT_PLAY_ONLINE_SETTING=1 is set too, so a test run
/// never goes online because of what the player chose.
bool PlayOnlineAtStart();

/// False while a player's online mode has no account signed in: the game must not go online as a
/// placeholder then. Always true under NHLPORT_NET_TRACE=1.
bool MayGoOnline();

/// Settings > Network, "Online server". One stored value (account.json), shown here and on the
/// account page.
struct OnlineSettings {
    std::string server;          // saved address, may be empty
    bool play_online = false;    // saved choice
    bool online_now = false;     // this run is in online mode
    bool from_env = false;       // ... because an environment variable decided it
    std::string env_server;      // server an environment variable sets for this run
    bool signed_in = false;      // the address cannot change while signed in
    bool busy = false;
    bool restart_needed = false; // the saved choice differs from this run
    bool can_restart = false;    // RestartForOnlineSetting may be offered
};
OnlineSettings GetOnlineSettings();
/// Both save at once and return "" or the reason it was not saved, for the player.
std::string SetOnlineServer(const std::string& address);
std::string SetPlayOnline(bool on);
/// Restarts the game so the saved choice takes effect; false if it could not.
bool RestartForOnlineSetting();
/// Whose panel settings to use: the signed-in account, or the remembered one until the player signs
/// out (so they apply from the start, also without a connection). "" = this PC's own, and always
/// under the test harness unless NHLPORT_ACCOUNT_SETTINGS=1. Safe before Start().
std::string SettingsOwner();
/// True once after the account page's "Open Settings > Network" was pressed.
bool TakeNetworkTabRequest();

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
/// True once at start when the page should open by itself: online mode, nothing was
/// remembered (or the silent refresh failed). Returns true only once.
bool ShouldOpenAtStart();

/// True while the game must be told "not signed in to PSN yet": first run in trace mode, until
/// the player signs in, creates an account, picks "Play without an account" or closes the page
/// (also while a remembered sign-in is being refreshed at start). Never set when NHLPORT_AUTOPILOT
/// is set or account.json says play_without_account.
/// In a player's online mode (PlayOnlineAtStart) only signing in ends it: there is no server to
/// go to otherwise, so the game stays offline.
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

/// True in online mode with a server address (account.json or NHLPORT_ACCOUNT_SERVER), signed in
/// or not. Offline play is never touched by the score report.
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
