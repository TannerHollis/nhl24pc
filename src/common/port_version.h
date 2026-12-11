// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Our version: the only place to change it. CMake, the launcher build, CI and the Linux scripts
// read this line. A release is "0.10.0" or "0.10.0a"; a test build is "0.10.0-playtest.1".
#define NHLPORT_VERSION "0.10.0-playtest.1"
#define NHLPORT_TITLE "NHL24 PC v" NHLPORT_VERSION

// What this build is based on: HajDEO/nhl24pc. Update both when merging (docs/MAINTAINING.md).
#define NHLPORT_UPSTREAM_VERSION "0.9.5"
#define NHLPORT_UPSTREAM_COMMIT "54946a56"
