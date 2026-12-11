// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "common/types.h"

namespace Libraries::Net::Trace {

/// nhlport: online mode. The game is told the network cable is in, every host name it looks up is
/// answered with the game server's address, and connections and datagrams to anywhere but this PC
/// and that server are refused. Decided once, at start:
///  - the player's own choice: Settings > Network, "Play online" with a server saved
///    (PortAccount::PlayOnlineAtStart());
///  - NHLPORT_NET_TRACE=1 for the test harness and fault finding, which also sends traffic to a
///    stand-in on this PC until a server is known (NHLPORT_SERVER or a sign-in) and turns on
///    Logging(). NHLPORT_NET_TRACE=0 keeps the game offline whatever the setting says.
bool Enabled();

/// NHLPORT_NET_TRACE=1 only: everything the game does on the network is also written to
/// <user>/log/nhl24_net_trace.log, with the contents of what it sends. Never on for players.
bool Logging();

/// False in a player's online mode until a sign-in names the server: name lookups and web requests
/// then fail at once, as with no internet. Always true under NHLPORT_NET_TRACE=1.
bool ServerKnown();

/// nhlport: NHLPORT_TRACE_PLAYER=N (default 1) picks which stand-in identity this copy signs in
/// as, so two copies can be matched against each other. Player 1 keeps the original placeholder
/// identity; player N gets "TracePlayerN", its own account ids and its own sign-in code.
int PlayerIndex();

/// Host port a fixed-port bind uses: player N's ports are shifted by (N-1) * 100 so two copies on
/// one PC do not collide (the stand-in advertises player N's game address with the same shift).
u16 HostPortFor(u16 port);

/// Placeholder PSN account id for a local user in trace mode, and its inverse (-1 if not one).
u64 PlaceholderAccountId(s32 user_id);
s32 PlaceholderUserId(u64 account_id);

/// Appends one timestamped line to the trace file (no-op unless Logging()).
void Note(const std::string& line);

/// Same, but a given line is written only the first time and then counted.
void NoteOnce(const std::string& line);

/// Port of the local stand-in for EA's Blaze server while tracing.
inline constexpr u16 BlazeSinkPort = 10041;

/// Plain-HTTP port of the stand-in. In trace mode every web request (the game's own and the
/// PlayStation web API's) goes there, with the original host in an "X-Standin-Host" header.
inline constexpr u16 WebSinkPort = 10080;

/// The reply to EA's "which server do I use" request (redirector/getServerInstance): the stand-in
/// (ServerHost()), BlazeSinkPort, not encrypted. On this PC, starts the listener the first time.
std::string RedirectorReply();

/// True for 127.0.0.0/8 (address in network byte order).
bool IsLoopback(u32 addr_be);

/// True for loopback and for this PC's own IPv4 addresses (network byte order): a second copy of
/// the game on this PC is reached through them.
bool IsThisPC(u32 addr_be);

/// The machine the stand-in runs on (network byte order), 0 for this PC: the redirector reply,
/// web requests and the port's own services point there, and connections and datagrams to it
/// are allowed. Follows the signed-in account server (SetServerAddress); NHLPORT_SERVER=<IPv4>
/// overrides it for unattended tests.
u32 ServerAddress();

/// Points game traffic at the account server's machine once a sign-in succeeds (ignored while
/// NHLPORT_SERVER is set; this PC's own addresses mean local).
void SetServerAddress(u32 addr_be);

/// The stand-in's address as text: NHLPORT_SERVER, or "127.0.0.1" when unset.
std::string ServerHost();

/// True where trace mode lets traffic go: this PC, or the NHLPORT_SERVER machine.
bool IsStandinHost(u32 addr_be);

} // namespace Libraries::Net::Trace
