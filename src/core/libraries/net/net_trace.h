// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "common/types.h"

namespace Libraries::Net::Trace {

/// nhlport: NHLPORT_NET_TRACE=1. The game is told the network cable is in, every host name it
/// looks up is answered with this PC's own address, connections and datagrams to anywhere but
/// this PC are refused, and all of it is written to <user>/log/nhl24_net_trace.log. Nothing
/// leaves the machine: the point is to learn which servers and services the game asks for.
bool Enabled();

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

/// Appends one timestamped line to the trace file (no-op unless enabled).
void Note(const std::string& line);

/// Same, but a given line is written only the first time and then counted.
void NoteOnce(const std::string& line);

/// Port of the local stand-in for EA's Blaze server while tracing.
inline constexpr u16 BlazeSinkPort = 10041;

/// Plain-HTTP port of the stand-in. In trace mode every web request (the game's own and the
/// PlayStation web API's) goes there, with the original host in an "X-Standin-Host" header.
inline constexpr u16 WebSinkPort = 10080;

/// The reply to EA's "which server do I use" request (redirector/getServerInstance): this PC,
/// BlazeSinkPort, not encrypted. Starts the listener on that port the first time.
std::string RedirectorReply();

/// True for 127.0.0.0/8 (address in network byte order).
bool IsLoopback(u32 addr_be);

/// True for loopback and for this PC's own IPv4 addresses (network byte order): a second copy of
/// the game on this PC is reached through them.
bool IsThisPC(u32 addr_be);

} // namespace Libraries::Net::Trace
