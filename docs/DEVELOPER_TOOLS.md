# Developer tools

**Not for players.** You don't need anything on this page to play. These tools are for finding bugs, and they're all off unless you
turn them on with an environment variable before starting the game.

Some comments call the online server "the stand-in", because it stands in for EA's.

## Testing online play

| Variable | What it does |
|---|---|
| `NHLPORT_NET_TRACE=1` | Plays online using a server on this PC, whatever the Network tab says, and logs network traffic. `0` forces offline. |
| `NHLPORT_SERVER=<IPv4>` | Uses the game server at this address. |
| `NHLPORT_ACCOUNT_SERVER=<host:port>` | Uses the account server at this address. |
| `NHLPORT_TRACE_PLAYER=<n>` | Runs as test player *n*, so two copies can run on one PC. |
| `NHLPORT_USER_DIR=<folder>` | Keeps saves and settings in this folder. |
| `NHLPORT_REPORT_SCORE=1` | Reports the final score even without an account, over unencrypted HTTP. `NHLPORT_REPORT_URL` sets where. |
| `NHLPORT_HARNESS=1` | Marks an automated test run, so the player's own online and settings choices aren't used. |
| `NHLPORT_AUTOPILOT` and `NHLPORT_AUTOPILOT_*` | Press controller buttons automatically, to play test matches unattended. |

## Finding graphics and performance problems

| Variable | What it does |
|---|---|
| `NHLPORT_DIAG=1` | Writes a detailed log, `nhl24_diag.log`. |
| `NHLPORT_SAMPLER=1` | Measures where the graphics thread spends its time. |
| `NHLPORT_MEM_TRACE`, `NHLPORT_PROBE_CS`, `NHLPORT_PROBE_INDIRECT`, `NHLPORT_WATCH_SHADER`, `NHLPORT_LOG_SKIPS`, `NHLPORT_DRAWPROF` | Log more about graphics memory, shaders and draws. |

## Turning off a fix

Each of these fixes is ours and on by default. Setting its variable to `0` turns it off, to check whether it's the cause
of a problem.

| Variable | The fix |
|---|---|
| `NHLPORT_INDIRECT_BARRIER` | Waits for the graphics card to finish writing draw commands before using them. |
| `NHLPORT_SKIP_TARGET_UPLOAD` | Skips filling new images that the game is about to draw over. |
| `NHLPORT_BUFFER_RELEASE` | Gives unused graphics memory back. |

`NHLPORT_STALE_FRAMES` (3) and `NHLPORT_VRAM_BRAKE_PCT` (88) change when graphics memory is freed.
`NHLPORT_VRAM_EVICT_LOCKED=1` lets more of it be freed, and is off by default. `NHLPORT_STREAM_REUSE=1` reuses
repeated copies instead of making them again (`2` checks them), and is also off.

## Comparing with how it worked before

These came with HajDEO's port. Each one changes a default, to compare or to rule it out as a cause.

| Variable | What it does |
|---|---|
| `NHLPORT_GPU_CLOCK=real`, `stall` or `flat` | Sets the graphics clock the game sees. The default, `flat`, keeps the game's resolution from changing. |
| `NHLPORT_GPU_IDLE_US`, `NHLPORT_PENDING_POLL_US` | Set how many microseconds to wait between checks for graphics work (1000 and 500). |
| `NHLPORT_GPU_INVAL_SMALL=1` | Stops skipping small graphics memory updates. |
| `NHLPORT_META_ERASE=1` | Goes back to clearing surfaces the way shadPS4 does. |
| `NHLPORT_MIP_MEMO=0` | Stops remembering matches between textures. |
| `NHLPORT_STREAMED=0` | Turns off the handling of streamed textures. |
| `NHLPORT_VTX_KILL=0` | Stops hiding the interface parts that the game hides. |
| `NHLPORT_WRITEDATA_FAULT=1` | Goes back to slower memory writes. |
| `NHLPORT_READBACK_DRAIN=1` | Waits for all graphics work before reading results back. |
| `NHLPORT_NO_COPY_ENGINE=1` | Doesn't use the graphics card's separate copy engine. |
| `NHLPORT_SAFE_AREA=<0.5 to 1.0>` | Changes the display area the game is told about. |
| `NHLPORT_CLEAR_DEBUG=1` | Paints certain cleared areas so they can be seen. |
| `NHLPORT_PKG_TRACE=1` | Logs how a game package is read. |

## Showing panels and test runs

| Variable | What it does |
|---|---|
| `NHLPORT_PERF_PANEL=1` | Opens the settings panel at the start. |
| `NHLPORT_NET_OVERLAY=1` | Shows the network statistics without changing the saved setting. |
| `NHLPORT_PLAY_ONLINE_SETTING=1`, `NHLPORT_ACCOUNT_SETTINGS=1` | Let an automated test run use the player's online and account settings. |
| `NHLPORT_DIAG_INTERVAL`, `NHLPORT_DIAG_FRAMES`, `NHLPORT_DIAG_F1_CS`, `NHLPORT_SAMPLER_US` | Fine-tune the logs above. |
| `NHLPORT_AUTOPILOT_DELAY` | Seconds before the autopilot starts (45). |
| `NHLPORT_AUTOPILOT_SCRIPT`, `NHLPORT_AUTOPILOT_SCRIPT_GAP` | Buttons to press once in the menus, and the pause between them. |
| `NHLPORT_AUTOPILOT_CMD` | A file that more buttons can be added to while the game runs. |
| `NHLPORT_AUTOPILOT_INTERMISSION=1` | Presses ready at the Threes intermission. |

The game sets `NHLPORT_RESTART_AFTER` itself when it restarts. Don't set it.

## The score reporter

It reads the final score from the game's memory after an online match. [How online play works](ONLINE_PLAY.md#reading-the-score)
explains why. `NHLPORT_REPORT_SNAPSHOT=1` also logs the memory around the score tables, to find where a value is
kept. The code is in `src/core/port_score_report.cpp`, and the places it hooks are in
`src/core/port_score_report.h`.

## Stopping the game at a point in its code

These log what the game is doing at chosen places in its code. Most take a position in the game's program file,
so they only fit one version of the game. Some write parts of the game's memory to the log or a file, so don't
share those. The code is in `src/core/signals.cpp`, with comments on each.

| Variable | What it does |
|---|---|
| `NHLPORT_BREAK` | Logs the game's state when it reaches these places. |
| `NHLPORT_BREAK_REARM`, `NHLPORT_BREAK_SWEEP` | Set how often each place is logged, and try many places. |
| `NHLPORT_BREAK_DUMP`, `NHLPORT_BREAK_SNAPSHOT` | Also save the memory being used there. |
| `NHLPORT_WATCH`, `NHLPORT_WATCH_AT` | Log what writes to a place in memory. |
| `NHLPORT_LOG_ENTRY`, `NHLPORT_LOG_REQUIRED`, `NHLPORT_LOG_LEADER`, `NHLPORT_LOG_OBJECTS` | Log particular game objects. |
| `NHLPORT_CLEANUP_WALK`, `NHLPORT_CLEANUP_SNAPSHOT` | Look into what the game waits for when it cleans up after a match. |
| `NHLPORT_EVENT_BREAK`, `NHLPORT_ISSUE_*` | Look into settings events and the game's own online error reports. |
| `NHLPORT_AUTOPILOT_PAUSE_BREAK`, `NHLPORT_AUTOPILOT_JOB_BREAK` | Tell the autopilot where the game's pause and job code is. |

## Checking a log before sharing it

Logs hide sign-in tokens. They can still show player names, the server's address and folder names.
`tools/count_log_tokens.py` counts any tokens that got through, without printing them.

## Unit tests

The unit tests are in `tests/`. Turn them on with `-DENABLE_TESTS=ON`. For example, in a Visual Studio x64
developer prompt:

```powershell
cmake -S . -B build-tests -G Ninja -DENABLE_TESTS=ON -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
ninja -C build-tests shadps4_settings_test
build-tests\tests\shadps4_settings_test.exe --gtest_brief=1
```
