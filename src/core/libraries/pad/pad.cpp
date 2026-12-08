// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/diag_log.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/libraries/libs.h"
#include "core/libraries/pad/pad_errors.h"
#include "core/user_settings.h"
#include "imgui/renderer/imgui_core.h"
#include "input/controller.h"
#include "pad.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Libraries::Pad {

using Input::GameController;
using Input::GameControllers;
using namespace Libraries::UserService;

struct HandleKey {
    OrbisUserServiceUserId id;
    s32 device_class;
    s32 index;

    bool operator==(const HandleKey&) const = default;
};
struct HandleKeyHash {
    std::size_t operator()(const HandleKey& k) const {
        std::size_t h1 = std::hash<OrbisUserServiceUserId>{}(k.id);
        std::size_t h2 = std::hash<s32>{}(k.device_class);
        std::size_t h3 = std::hash<s32>{}(k.index);
        return h1 ^ (h2 << 1) ^ (h3 << 2);
    }
};

static bool g_initialized = false;
static u64 pad_handle_counter = 1;
static std::unordered_map<HandleKey, s32, HandleKeyHash> pad_handle_map{};
static std::unordered_map<s32, GameController*> handle_to_controller_map{};

int PS4_SYSV_ABI scePadClose(s32 handle) {
    LOG_WARNING(Lib_Pad, "called, handle: {}", handle);
    if (handle_to_controller_map.erase(handle) == 0) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    for (auto& it : pad_handle_map) {
        if (it.second == handle) {
            pad_handle_map.erase(it.first);
            break;
        }
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadConnectPort() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDeviceClassGetExtendedInformation(
    s32 handle, OrbisPadDeviceClassExtendedInformation* pExtInfo) {
    auto it = handle_to_controller_map.find(handle);
    if (it == handle_to_controller_map.end()) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    std::memset(pExtInfo, 0, sizeof(OrbisPadDeviceClassExtendedInformation));
    if (EmulatorSettings.IsUsingSpecialPad()) {
        pExtInfo->deviceClass = (OrbisPadDeviceClass)EmulatorSettings.GetSpecialPadClass();
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDeviceClassParseData(s32 handle, const OrbisPadData* pData,
                                            OrbisPadDeviceClassData* pDeviceClassData) {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDeviceOpen() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDisableVibration() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDisconnectDevice() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDisconnectPort() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadEnableAutoDetect() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadEnableExtensionPort() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadEnableSpecificDeviceClass() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadEnableUsbConnection() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetBluetoothAddress() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetCapability() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetControllerInformation(s32 handle, OrbisPadControllerInformation* pInfo) {
    LOG_DEBUG(Lib_Pad, "called handle = {}", handle);
    auto it = handle_to_controller_map.find(handle);
    if (it == handle_to_controller_map.end()) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    const Input::State state = it->second->ReadState();

    std::memset(pInfo, 0, sizeof(OrbisPadControllerInformation));
    pInfo->touchPadInfo.pixelDensity = 1;
    pInfo->touchPadInfo.resolution.x = 1920;
    pInfo->touchPadInfo.resolution.y = 950;
    pInfo->stickInfo.deadZoneLeft = 1;
    pInfo->stickInfo.deadZoneRight = 1;
    pInfo->connectionType = ORBIS_PAD_CONNECTION_TYPE_LOCAL;
    pInfo->connectedCount = state.connected_count;
    pInfo->deviceClass = OrbisPadDeviceClass::Standard;
    pInfo->connected = state.connected;
    if (state.connected) {
        pInfo->deviceClass = EmulatorSettings.IsUsingSpecialPad()
                                 ? (OrbisPadDeviceClass)EmulatorSettings.GetSpecialPadClass()
                                 : OrbisPadDeviceClass::Standard;
    }
    LOG_DEBUG(Lib_Pad, "c: {} cc: {}, ct: {}, dc: {}", pInfo->connected, pInfo->connectedCount,
              pInfo->connectionType, std::to_underlying(pInfo->deviceClass));
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetDataInternal() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetDeviceId() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetDeviceInfo() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetExtControllerInformation(s32 handle,
                                                   OrbisPadExtendedControllerInformation* pInfo) {
    LOG_INFO(Lib_Pad, "called handle = {}", handle);
    std::memset(pInfo, 0, sizeof(OrbisPadExtendedControllerInformation));
    return scePadGetControllerInformation(handle, &pInfo->base);
}

int PS4_SYSV_ABI scePadGetExtensionUnitInfo() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetFeatureReport() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetHandle(Libraries::UserService::OrbisUserServiceUserId userId, s32 type,
                                 s32 index) {
    if (!g_initialized) {
        return ORBIS_PAD_ERROR_NOT_INITIALIZED;
    }
    if (userId == -1) {
        return ORBIS_PAD_ERROR_DEVICE_NO_HANDLE;
    }
    auto it = pad_handle_map.find({userId, type, index});
    if (it == pad_handle_map.end()) {
        return ORBIS_PAD_ERROR_DEVICE_NO_HANDLE;
    }
    s32 pad_handle = it->second;
    LOG_DEBUG(Lib_Pad, "called, userid: {}, out pad handle: {}", userId, pad_handle);
    return pad_handle;
}

int PS4_SYSV_ABI scePadGetIdleCount() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetInfo(OrbisPadInfo* data) {
    LOG_WARNING(Lib_Pad, "(DUMMY) called");
    if (!data) {
        return ORBIS_PAD_ERROR_INVALID_ARG;
    }
    auto& controllers = *Common::Singleton<GameControllers>::Instance();
    auto col = controllers[0]->GetLightBarRGB();
    std::memset(data, 0, sizeof(OrbisPadInfo));
    data->unk1 = 0x1;
    data->pad_handle = 1;
    data->unk3 = 0x00000101;
    data->colour = col.r + (col.g << 8) + (col.b << 16);
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetInfoByPortType() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetLicenseControllerInformation() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetMotionSensorPosition() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetMotionTimerUnit() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetSphereRadius() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetVersionInfo() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadInit() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    g_initialized = true;
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsBlasterConnected() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsDS4Connected() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsLightBarBaseBrightnessControllable() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsMoveConnected() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsMoveReproductionModel() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsValidHandle() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadMbusInit() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadMbusTerm() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadOpen(Libraries::UserService::OrbisUserServiceUserId userId, s32 type,
                            s32 index, const OrbisPadOpenParam* pParam) {
    if (!g_initialized) {
        return ORBIS_PAD_ERROR_NOT_INITIALIZED;
    }
    if (userId < 0) {
        return ORBIS_DEVICE_SERVICE_ERROR_INVALID_USER;
    }
    if (pad_handle_map.find({userId, type, index}) != pad_handle_map.end()) {
        return ORBIS_PAD_ERROR_ALREADY_OPENED;
    }
    auto& controllers = *Common::Singleton<GameControllers>::Instance();
    if (userId == ORBIS_USER_SERVICE_USER_ID_SYSTEM) {
        if (type == ORBIS_PAD_PORT_TYPE_REMOTE_CONTROL) {
            s32 new_handle = pad_handle_counter++;
            pad_handle_map[{userId, type, index}] = new_handle;
            handle_to_controller_map[new_handle] = controllers[4];
            LOG_INFO(Lib_Pad, "Opened a TV remote device, out handle: {}", new_handle);
            return new_handle;
        }
        return ORBIS_DEVICE_SERVICE_ERROR_INVALID_USER;
    }
    if (type == ORBIS_PAD_PORT_TYPE_REMOTE_CONTROL) {
        return ORBIS_PAD_ERROR_INVALID_ARG;
    }
    auto u = UserManagement.GetUserByID(userId);
    if (!u) {
        return ORBIS_DEVICE_SERVICE_ERROR_USER_NOT_LOGIN;
    }
    s32 new_handle = pad_handle_counter++;
    pad_handle_map[{userId, type, index}] = new_handle;

    handle_to_controller_map[new_handle] =
        controllers[type == (EmulatorSettings.IsUsingSpecialPad() ? 2 : 0)
                        ? UserManagement.GetUserByID(userId)->player_index - 1
                        : 4];
    LOG_INFO(Lib_Pad,
             "called user_id = {}, type = {}, index = {}, player index = {}, out handle = {}",
             userId, type, index, u->player_index, new_handle);
    scePadResetLightBar(new_handle);
    scePadResetOrientation(new_handle);
    return new_handle;
}

int PS4_SYSV_ABI scePadOpenExt(Libraries::UserService::OrbisUserServiceUserId userId, s32 type,
                               s32 index, const OrbisPadOpenExtParam* pParam) {
    LOG_WARNING(Lib_Pad, "Redirect to scePadOpen");
    return scePadOpen(userId, type, index, nullptr);
}

int PS4_SYSV_ABI scePadOpenExt2() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadOutputReport() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

// nhlport: NHLPORT_AUTOPILOT=<period ms> (1 = 1500) taps Cross for 120 ms once per period,
// starting NHLPORT_AUTOPILOT_DELAY seconds (default 45) after the first pad read, for unattended
// test runs. Real input still works alongside it.
// Every 8th tap is Circle, which backs out of a pause sub-menu that Cross cannot leave.
// The Performance panel (Home) turns it on/off and picks where it acts: menus only, matches
// only, or both. Context = the flip rate the game asks for: 30 Hz in its front end (menus,
// lobby, matchmaking), 60 Hz in a match (and during the boot screens before the front end,
// which count as menus). Short 30 Hz stretches inside a match (replays) count as menus.
static const s64 autopilot_env_period_ms = [] {
    const char* v = std::getenv("NHLPORT_AUTOPILOT");
    const s64 n = v ? std::atoll(v) : 0;
    return n <= 0 ? s64{0} : n < 300 ? s64{1500} : n;
}();
static std::atomic<bool> autopilot_enabled{autopilot_env_period_ms != 0};
static std::atomic<int> autopilot_mode{static_cast<int>(AutopilotMode::Both)};
static std::atomic<s32> autopilot_flip_rate{0};
static std::atomic<bool> autopilot_seen_front_end{false};
static std::atomic<s64> front_end_shown_at_ms{0};

bool AutopilotEnabled() {
    return autopilot_enabled.load(std::memory_order_relaxed);
}
void SetAutopilotEnabled(bool enabled) {
    autopilot_enabled.store(enabled, std::memory_order_relaxed);
}
AutopilotMode GetAutopilotMode() {
    return static_cast<AutopilotMode>(autopilot_mode.load(std::memory_order_relaxed));
}
void SetAutopilotMode(AutopilotMode mode) {
    autopilot_mode.store(static_cast<int>(mode), std::memory_order_relaxed);
}
s64 GameFrontEndShownAtMs() {
    return front_end_shown_at_ms.load(std::memory_order_relaxed);
}

bool AutopilotInMatch() {
    return autopilot_seen_front_end.load(std::memory_order_relaxed) &&
           autopilot_flip_rate.load(std::memory_order_relaxed) == 0;
}
void AutopilotNoteFlipRate(s32 rate) {
    if (rate != 0) {
        autopilot_seen_front_end.store(true, std::memory_order_relaxed);
        s64 expected = 0;
        front_end_shown_at_ms.compare_exchange_strong(
            expected,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count(),
            std::memory_order_relaxed);
    }
    autopilot_flip_rate.store(rate, std::memory_order_relaxed);
}

// Real controller input pauses the autopilot for this long (steady_clock ms of the last input).
static constexpr s64 autopilot_yield_ms = 30'000;
static std::atomic<s64> autopilot_last_real_input_ms{-autopilot_yield_ms};

static s64 AutopilotNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int AutopilotYieldSecondsLeft() {
    const s64 left = autopilot_last_real_input_ms.load(std::memory_order_relaxed) +
                     autopilot_yield_ms - AutopilotNowMs();
    return left > 0 ? static_cast<int>((left + 999) / 1000) : 0;
}

// Buttons, a stick pushed well off centre, or a trigger pulled: the player is using the pad.
static void AutopilotNoteRealInput(const Input::State& s) {
    const auto off_centre = [&](Input::Axis a) {
        const int v = s.axes[static_cast<int>(a)];
        return v < 128 - 48 || v > 128 + 48;
    };
    const bool used = s.buttonsState != OrbisPadButtonDataOffset::None ||
                      off_centre(Input::Axis::LeftX) || off_centre(Input::Axis::LeftY) ||
                      off_centre(Input::Axis::RightX) || off_centre(Input::Axis::RightY) ||
                      s.axes[static_cast<int>(Input::Axis::TriggerLeft)] > 48 ||
                      s.axes[static_cast<int>(Input::Axis::TriggerRight)] > 48;
    if (used) {
        if (AutopilotYieldSecondsLeft() == 0) {
            LOG_WARNING(Lib_Pad,
                        "[autopilot] real input: buttons {:#x} LX {} LY {} RX {} RY {} L2 {} R2 {}",
                        static_cast<u32>(s.buttonsState), s.axes[static_cast<int>(Input::Axis::LeftX)],
                        s.axes[static_cast<int>(Input::Axis::LeftY)],
                        s.axes[static_cast<int>(Input::Axis::RightX)],
                        s.axes[static_cast<int>(Input::Axis::RightY)],
                        s.axes[static_cast<int>(Input::Axis::TriggerLeft)],
                        s.axes[static_cast<int>(Input::Axis::TriggerRight)]);
        }
        autopilot_last_real_input_ms.store(AutopilotNowMs(), std::memory_order_relaxed);
    }
}

// nhlport: with NHLPORT_AUTOPILOT_INTERMISSION=1 the autopilot readies its side on the Threes
// intermission Select Players screen, and only there. The action map (ui_a): Down = go_to_advance
// (focus moves from the line tiles to the ADVANCE button), Cross = lines_advance (on the ADVANCE button
// it readies the side; on a tile it would open the player list, hence Down first).
// Signals from guest breakpoints (signals.cpp): a pause open/close (the pause-state handler), the job
// "three-on-three:team:lines:get" (the Select Players screen loads its sides, only counted while a pause
// is open), the job "...lines:ready-flag:set" (a side was readied; one issued after our first Cross
// ends the presses), and the end-of-game pause (code 0x400). Inside a pause with no Select Players
// signal nothing is pressed. After the end-of-game pause: Cross (FINISH GAME is the default item), then
// Up and Cross to answer the YES/NO quit prompt it opens (NO is the default); never a Circle.
static const bool autopilot_intermission_enabled = [] {
    const char* v = std::getenv("NHLPORT_AUTOPILOT_INTERMISSION");
    return v && *v == '1';
}();
static constexpr s64 autopilot_intermission_max_ms = 150'000;
static constexpr s64 autopilot_select_delay_ms = 3000;
static std::atomic<s64> autopilot_pause_since_ms{0};
static std::atomic<s64> autopilot_select_since_ms{0};
static std::atomic<s64> autopilot_first_cross_ms{0};
static std::atomic<bool> autopilot_side_readied{false};
static std::atomic<s64> autopilot_end_of_game_ms{0};

void AutopilotNoteIntermission(bool open) {
    autopilot_pause_since_ms.store(open ? AutopilotNowMs() : 0, std::memory_order_relaxed);
    autopilot_select_since_ms.store(0, std::memory_order_relaxed);
    autopilot_first_cross_ms.store(0, std::memory_order_relaxed);
    autopilot_side_readied.store(false, std::memory_order_relaxed);
    LOG_WARNING(Lib_Pad, "[autopilot] pause {}", open ? "opened" : "closed");
}

void AutopilotNoteSelectPlayers() {
    if (autopilot_pause_since_ms.load(std::memory_order_relaxed) != 0 &&
        autopilot_select_since_ms.load(std::memory_order_relaxed) == 0) {
        autopilot_select_since_ms.store(AutopilotNowMs(), std::memory_order_relaxed);
        LOG_WARNING(Lib_Pad, "[autopilot] Select Players screen loading inside a pause");
    }
}

void AutopilotNoteSideReadied() {
    const s64 first = autopilot_first_cross_ms.load(std::memory_order_relaxed);
    if (first != 0 && AutopilotNowMs() > first) {
        autopilot_side_readied.store(true, std::memory_order_relaxed);
        LOG_WARNING(Lib_Pad, "[autopilot] side readied after our Cross; presses stop");
    }
}

void AutopilotNoteEndOfGame() {
    autopilot_end_of_game_ms.store(AutopilotNowMs(), std::memory_order_relaxed);
    LOG_WARNING(Lib_Pad, "[autopilot] end-of-game pause");
}

static bool AutopilotPauseWindow() {
    const s64 since = autopilot_pause_since_ms.load(std::memory_order_relaxed);
    return autopilot_intermission_enabled && since != 0 &&
           AutopilotNowMs() - since < autopilot_intermission_max_ms;
}

static bool AutopilotEndOfGameWindow() {
    return autopilot_intermission_enabled &&
           autopilot_end_of_game_ms.load(std::memory_order_relaxed) != 0;
}

// Buttons for the pause / end-of-game windows (nullopt: not in one, the normal autopilot runs).
static std::optional<OrbisPadButtonDataOffset> AutopilotWindowButtons() {
    using Button = OrbisPadButtonDataOffset;
    const s64 now = AutopilotNowMs();
    if (AutopilotEndOfGameWindow()) {
        const s64 t = now - autopilot_end_of_game_ms.load(std::memory_order_relaxed);
        if ((t >= 8000 && t < 8120) || (t >= 18000 && t < 18120)) {
            return Button::Cross;
        }
        return t >= 16000 && t < 16120 ? Button::Up : Button::None;
    }
    if (!AutopilotPauseWindow()) {
        return std::nullopt;
    }
    const s64 select = autopilot_select_since_ms.load(std::memory_order_relaxed);
    if (select == 0 || autopilot_side_readied.load(std::memory_order_relaxed)) {
        return Button::None;
    }
    const s64 t = now - select - autopilot_select_delay_ms;
    if (t < 0) {
        return Button::None;
    }
    if (t % 3000 < 120) {
        return Button::Down;
    }
    if (t % 3000 >= 1500 && t % 3000 < 1620) {
        s64 expected = 0;
        autopilot_first_cross_ms.compare_exchange_strong(expected, now);
        return Button::Cross;
    }
    return Button::None;
}

// What the autopilot adds to the pad this read. Sticks are only set in a match.
struct AutopilotOutput {
    OrbisPadButtonDataOffset buttons = OrbisPadButtonDataOffset::None;
    bool sticks = false;
    u8 lx = 128, ly = 128, rx = 128, ry = 128;
};

// nhlport: NHLPORT_AUTOPILOT_SCRIPT runs once in the menus before the plain Cross tapping, so one
// copy can take its own route through the menus (two copies on one PC cannot share keyboard
// focus). Comma-separated steps, run in order:
//   tap:<ms>      tap Cross on the autopilot period for <ms>
//   signin:<n>    tap Cross until the game has asked for its sign-in code <n> times (the second
//                 request is the Blaze login, a few seconds before the main menu)
//   idle:<ms>     press nothing for <ms>
//   <button>      press it once (120 ms), then nothing for NHLPORT_AUTOPILOT_SCRIPT_GAP ms
//                 (default 1500); buttons: cross circle square triangle up down left right
//                 l1 r1 l2 r2 options; "<button>*<n>" repeats it n times
// Example (main menu -> NHL Threes Online): "signin:2,idle:9000,r1,down*4,cross"
// NHLPORT_AUTOPILOT_CMD=<file>: lines appended to the file while the game runs are more script
// steps, for steering by hand from screenshots. The autopilot then presses nothing but the script,
// in menus and matches alike.
struct AutopilotScriptStep {
    enum class Kind { Press, Tap, Idle, SignIn } kind = Kind::Idle;
    OrbisPadButtonDataOffset button = OrbisPadButtonDataOffset::None;
    s64 value = 0;
};

static std::atomic<int> autopilot_sign_in_codes{0};

void AutopilotNoteSignInCode() {
    const int n = autopilot_sign_in_codes.fetch_add(1, std::memory_order_relaxed) + 1;
    LOG_WARNING(Lib_Pad, "[autopilot] sign-in code request {}", n);
}

static void AppendAutopilotSteps(std::string_view rest, std::vector<AutopilotScriptStep>& steps) {
    using Kind = AutopilotScriptStep::Kind;
    static constexpr std::pair<std::string_view, OrbisPadButtonDataOffset> names[] = {
        {"cross", OrbisPadButtonDataOffset::Cross},       {"circle", OrbisPadButtonDataOffset::Circle},
        {"square", OrbisPadButtonDataOffset::Square},     {"triangle", OrbisPadButtonDataOffset::Triangle},
        {"up", OrbisPadButtonDataOffset::Up},             {"down", OrbisPadButtonDataOffset::Down},
        {"left", OrbisPadButtonDataOffset::Left},         {"right", OrbisPadButtonDataOffset::Right},
        {"l1", OrbisPadButtonDataOffset::L1},             {"r1", OrbisPadButtonDataOffset::R1},
        {"l2", OrbisPadButtonDataOffset::L2},             {"r2", OrbisPadButtonDataOffset::R2},
        {"options", OrbisPadButtonDataOffset::Options},
    };
    while (!rest.empty()) {
        const size_t comma = rest.find(',');
        std::string_view item = rest.substr(0, comma);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        while (!item.empty() && item.front() == ' ') {
            item.remove_prefix(1);
        }
        while (!item.empty() && item.back() == ' ') {
            item.remove_suffix(1);
        }
        if (item.empty()) {
            continue;
        }
        if (const size_t colon = item.find(':'); colon != std::string_view::npos) {
            const std::string_view kind = item.substr(0, colon);
            const s64 n = std::atoll(std::string(item.substr(colon + 1)).c_str());
            if (n > 0 && (kind == "tap" || kind == "idle" || kind == "signin")) {
                steps.push_back({kind == "tap"    ? Kind::Tap
                                 : kind == "idle" ? Kind::Idle
                                                  : Kind::SignIn,
                                 OrbisPadButtonDataOffset::None, n});
            } else {
                LOG_ERROR(Lib_Pad, "[autopilot] script: bad step '{}' ignored", item);
            }
            continue;
        }
        int repeat = 1;
        if (const size_t star = item.find('*'); star != std::string_view::npos) {
            repeat = std::clamp(std::atoi(std::string(item.substr(star + 1)).c_str()), 1, 50);
            item = item.substr(0, star);
        }
        const auto it = std::find_if(std::begin(names), std::end(names),
                                     [&](const auto& n) { return n.first == item; });
        if (it == std::end(names)) {
            LOG_ERROR(Lib_Pad, "[autopilot] script: unknown button '{}' ignored", item);
            continue;
        }
        for (int i = 0; i < repeat; ++i) {
            steps.push_back({Kind::Press, it->second, 0});
        }
    }
}

static std::vector<AutopilotScriptStep> ParseAutopilotScript() {
    std::vector<AutopilotScriptStep> steps;
    const char* v = std::getenv("NHLPORT_AUTOPILOT_SCRIPT");
    if (!v || !*v) {
        return steps;
    }
    AppendAutopilotSteps(v, steps);
    LOG_WARNING(Lib_Pad, "[autopilot] script of {} step(s): {}", steps.size(), v);
    return steps;
}

static std::vector<AutopilotScriptStep> autopilot_script = ParseAutopilotScript();

static const char* const autopilot_command_file = [] {
    const char* v = std::getenv("NHLPORT_AUTOPILOT_CMD");
    return v && *v ? v : nullptr;
}();

// Appends the complete lines added to the command file since the last look (at most 5 a second).
static void ReadAutopilotCommands(s64 ms) {
    static s64 next_look_ms = 0;
    static size_t consumed = 0;
    if (!autopilot_command_file || ms < next_look_ms) {
        return;
    }
    next_look_ms = ms + 200;
    std::ifstream file{autopilot_command_file, std::ios::binary};
    if (!file || !file.seekg(static_cast<std::streamoff>(consumed))) {
        return;
    }
    std::string line;
    while (std::getline(file, line) && !file.eof()) {
        consumed += line.size() + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        LOG_WARNING(Lib_Pad, "[autopilot] command: {}", line);
        AppendAutopilotSteps(line, autopilot_script);
    }
}

// What the script presses at <ms> after the autopilot started; nullopt once it is over.
static std::optional<OrbisPadButtonDataOffset> AutopilotScriptButtons(s64 ms, s64 period_ms) {
    using Kind = AutopilotScriptStep::Kind;
    static const s64 gap_ms = [] {
        const char* g = std::getenv("NHLPORT_AUTOPILOT_SCRIPT_GAP");
        return g && *g ? std::max<s64>(std::atoll(g), 200) : s64{1500};
    }();
    static size_t index = 0;
    static s64 step_start = -1;
    static std::mutex mutex;
    std::scoped_lock lock{mutex};
    ReadAutopilotCommands(ms);
    while (index < autopilot_script.size()) {
        const auto& step = autopilot_script[index];
        if (step_start < 0) {
            step_start = ms;
            LOG_WARNING(Lib_Pad, "[autopilot] script step {}/{} at {} ms", index + 1,
                        autopilot_script.size(), ms);
        }
        const s64 t = ms - step_start;
        bool done = false;
        switch (step.kind) {
        case Kind::Press:
            done = t >= 120 + gap_ms;
            break;
        case Kind::Tap:
        case Kind::Idle:
            done = t >= step.value;
            break;
        case Kind::SignIn:
            done = autopilot_sign_in_codes.load(std::memory_order_relaxed) >= step.value;
            break;
        }
        if (done) {
            ++index;
            step_start = -1;
            continue;
        }
        switch (step.kind) {
        case Kind::Press:
            return t < 120 ? step.button : OrbisPadButtonDataOffset::None;
        case Kind::Tap:
        case Kind::SignIn:
            return t % period_ms < 120 ? OrbisPadButtonDataOffset::Cross
                                       : OrbisPadButtonDataOffset::None;
        case Kind::Idle:
            return OrbisPadButtonDataOffset::None;
        }
    }
    if (!autopilot_script.empty() && step_start != -2) {
        LOG_WARNING(Lib_Pad, "[autopilot] script done at {} ms; plain tapping from here", ms);
        step_start = -2;
    }
    if (autopilot_command_file) {
        return OrbisPadButtonDataOffset::None;
    }
    return std::nullopt;
}

// In a match (60 Hz) it plays a simple 6 s cycle instead of tapping on the period:
//   0.0-4.6 s  skate: left stick forward (up the screen, 3 cycles in 4; down in the 4th) with a
//              little sideways sway, so the carrier drives toward a net;
//   2.0 s      Cross tap on every other cycle (skips stoppage scenes, passes/switches player);
//   4.6-4.8 s  right stick down, 4.8-5.0 s right stick up = slap shot in NHL 24's default
//              "Total Control" scheme (RS down then up; RS up alone = snap shot) and also a shot
//              with Skill Stick, so a shootout attempt is skate forward, then shoot;
//   3.0 s      Circle on every 8th cycle, which backs out of a pause sub-menu.
// Menus (30 Hz) keep the plain Cross tap every period; Circle is never pressed there (it opens
// the global EXIT GAME prompt).
static AutopilotOutput AutopilotProduce() {
    // The delay counts from the first pad read, also when the panel switches it on later.
    static const auto start = std::chrono::steady_clock::now();
    AutopilotOutput out;
    {
        // nhlport diagnostic: log every change of what the autopilot is doing and why.
        static int last_state = -1;
        const int state = !AutopilotEnabled()               ? 0
                          : AutopilotYieldSecondsLeft() > 0 ? 1
                          : AutopilotPauseWindow() || AutopilotEndOfGameWindow() ? 4
                          : AutopilotInMatch()              ? 2
                                                            : 3;
        if (state != last_state) {
            static constexpr const char* names[] = {"off", "paused by real controller input",
                                                    "match mode", "menu mode",
                                                    "pause window"};
            LOG_WARNING(Lib_Pad, "[autopilot] now {} (flip rate {})", names[state],
                        autopilot_flip_rate.load(std::memory_order_relaxed));
            last_state = state;
        }
    }
    if (!AutopilotEnabled() || AutopilotYieldSecondsLeft() > 0) {
        return out;
    }
    const AutopilotMode mode = GetAutopilotMode();
    const bool in_match = AutopilotInMatch();
    if ((mode == AutopilotMode::MenusOnly && in_match) ||
        (mode == AutopilotMode::InGameOnly && !in_match)) {
        return out;
    }
    const s64 period_ms = autopilot_env_period_ms ? autopilot_env_period_ms : s64{1500};
    static const s64 delay_ms = [] {
        const char* v = std::getenv("NHLPORT_AUTOPILOT_DELAY");
        return (v && *v ? std::atoll(v) : 45) * 1000;
    }();
    const s64 ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count() -
                   delay_ms;
    if (ms < 0) {
        return out;
    }
    if (const auto window = AutopilotWindowButtons()) {
        out.buttons = *window;
        return out;
    }
    if (!in_match || autopilot_command_file) {
        if (const auto scripted = AutopilotScriptButtons(ms, period_ms)) {
            out.buttons = *scripted;
            return out;
        }
        if (ms % period_ms < 120) {
            out.buttons = OrbisPadButtonDataOffset::Cross;
        }
        return out;
    }
    constexpr s64 cycle_ms = 6000;
    const s64 t = ms % cycle_ms;
    const s64 k = ms / cycle_ms;
    out.sticks = true;
    if (t < 4600) {
        const bool forward_up = k % 4 != 3;
        out.ly = forward_up ? 0 : 255;
        static constexpr u8 sway[3] = {88, 168, 128};
        out.lx = sway[k % 3];
    } else if (t < 4800) {
        out.ly = k % 4 != 3 ? 0 : 255;
        out.ry = 255;
    } else if (t < 5000) {
        out.ly = k % 4 != 3 ? 0 : 255;
        out.ry = 0;
    }
    if (k % 2 == 0 && t >= 2000 && t < 2120) {
        out.buttons = OrbisPadButtonDataOffset::Cross;
    } else if (k % 8 == 7 && t >= 3000 && t < 3120) {
        out.buttons = OrbisPadButtonDataOffset::Circle;
    }
    return out;
}

int ProcessStates(OrbisPadData* pData, const Input::State* states, s32 num) {
    if (num > 0 && !states[0].connected) {
        pData[0] = {};
        pData[0].orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        pData[0].connected = false;
        return 1;
    }

    const bool gamepad_input_intercepted = ImGui::Core::IsGamepadInputCaptured();
    {
        static bool last_intercepted = false;
        if (gamepad_input_intercepted != last_intercepted) {
            LOG_WARNING(Lib_Pad, "[autopilot] gamepad {} by the overlay",
                        gamepad_input_intercepted ? "captured" : "released");
            last_intercepted = gamepad_input_intercepted;
        }
    }
    for (int i = 0; i < num; i++) {
        pData[i] = {};
        if (gamepad_input_intercepted) {
            pData[i].buttons = OrbisPadButtonDataOffset::Intercepted;
            pData[i].leftStick = {128, 128};
            pData[i].rightStick = {128, 128};
            pData[i].orientation = {0.0f, 0.0f, 0.0f, 1.0f};
            pData[i].connected = states[i].connected;
            pData[i].timestamp = states[i].time;
            pData[i].connectedCount = states[i].connected_count;
            pData[i].deviceUniqueDataLen = 0;
            continue;
        }

        pData[i].buttons = states[i].buttonsState;
        AutopilotNoteRealInput(states[i]);
        const AutopilotOutput autopilot = AutopilotProduce();
        {
            // nhlport diagnostic: one diag-log line per change of the autopilot's button press
            // (press and release), with the mode it was in, to match presses against screenshots.
            static u32 last_autopilot_buttons = 0;
            const u32 now_buttons = static_cast<u32>(autopilot.buttons);
            if (now_buttons != last_autopilot_buttons) {
                Diag::Eventf("autopilot", "buttons {:#x} -> {:#x} ({} mode)", last_autopilot_buttons,
                             now_buttons, AutopilotInMatch() ? "match" : "menu");
                last_autopilot_buttons = now_buttons;
            }
        }
        pData[i].buttons |= autopilot.buttons;
        pData[i].leftStick.x = states[i].axes[static_cast<int>(Input::Axis::LeftX)];
        pData[i].leftStick.y = states[i].axes[static_cast<int>(Input::Axis::LeftY)];
        pData[i].rightStick.x = states[i].axes[static_cast<int>(Input::Axis::RightX)];
        pData[i].rightStick.y = states[i].axes[static_cast<int>(Input::Axis::RightY)];
        if (autopilot.sticks) {
            // Only reached while the real pad is idle (auto-yield).
            pData[i].leftStick = {autopilot.lx, autopilot.ly};
            pData[i].rightStick = {autopilot.rx, autopilot.ry};
        }
        pData[i].analogButtons.l2 = states[i].axes[static_cast<int>(Input::Axis::TriggerLeft)];
        pData[i].analogButtons.r2 = states[i].axes[static_cast<int>(Input::Axis::TriggerRight)];
        pData[i].acceleration.x = states[i].acceleration.x * 0.098;
        pData[i].acceleration.y = states[i].acceleration.y * 0.098;
        pData[i].acceleration.z = states[i].acceleration.z * 0.098;
        pData[i].angularVelocity.x = states[i].angularVelocity.x;
        pData[i].angularVelocity.y = states[i].angularVelocity.y;
        pData[i].angularVelocity.z = states[i].angularVelocity.z;
        pData[i].orientation = states[i].orientation;
        pData[i].touchData.touchNum =
            (states[i].touchpad[0].state ? 1 : 0) + (states[i].touchpad[1].state ? 1 : 0);

        if (!states[i].touchpad[0].state && states[i].touchpad[1].state) {
            pData[i].touchData.touch[0].x = states[i].touchpad[1].x;
            pData[i].touchData.touch[0].y = states[i].touchpad[1].y;
            pData[i].touchData.touch[0].id = states[i].touchpad[1].ID;
        } else {
            pData[i].touchData.touch[0].x = states[i].touchpad[0].x;
            pData[i].touchData.touch[0].y = states[i].touchpad[0].y;
            pData[i].touchData.touch[0].id = states[i].touchpad[0].ID;
            pData[i].touchData.touch[1].x = states[i].touchpad[1].x;
            pData[i].touchData.touch[1].y = states[i].touchpad[1].y;
            pData[i].touchData.touch[1].id = states[i].touchpad[1].ID;
        }
        if (Common::ElfInfo::Instance().FirmwareVer() > Common::ElfInfo::FW_350) {
            pData[i].touchData.time_since_touch_held_down = states[i].touch_time_since_held_down;
        }
        pData[i].connected = states[i].connected;
        pData[i].timestamp = states[i].time;
        pData[i].connectedCount = states[i].connected_count;
        pData[i].deviceUniqueDataLen = 0;
    }

    return num;
}

int PS4_SYSV_ABI scePadRead(s32 handle, OrbisPadData* pData, s32 num) {
    LOG_TRACE(Lib_Pad, "called");
    if (pData == nullptr || num < 1 || num > ORBIS_PAD_MAX_DATA_NUM) {
        return ORBIS_PAD_ERROR_INVALID_ARG;
    }
    auto it = handle_to_controller_map.find(handle);
    if (it == handle_to_controller_map.end()) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    auto& controller = *it->second;
    std::array<Input::State, ORBIS_PAD_MAX_DATA_NUM> states;
    const int ret_num = controller.ReadStates(states.data(), num);
    return ProcessStates(pData, states.data(), ret_num);
}

int PS4_SYSV_ABI scePadReadBlasterForTracker() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadReadExt() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadReadForTracker() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadReadHistory() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadReadState(s32 handle, OrbisPadData* pData) {
    LOG_TRACE(Lib_Pad, "handle: {}", handle);
    const int result = scePadRead(handle, pData, 1);
    return result < 0 ? result : ORBIS_OK;
}

int PS4_SYSV_ABI scePadReadStateExt() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadResetLightBar(s32 handle) {
    LOG_DEBUG(Lib_Pad, "called, handle: {}", handle);
    auto it = handle_to_controller_map.find(handle);
    if (it == handle_to_controller_map.end()) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    auto& controller = *it->second;
    auto u = UserManagement.GetUserByPlayerIndex(controller.user_id);
    s32 colour_index = u ? u->user_color - 1 : 0;
    Input::Colour colour{255, 0, 0};
    if (colour_index >= 0 && colour_index <= 3) {
        colour = Input::g_user_colours[colour_index];
    } else {
        LOG_ERROR(Lib_Pad, "Invalid user colour value {} for controller {}, falling back to blue",
                  colour_index, handle);
    }
    controller.SetLightBarRGB(colour);
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadResetLightBarAll() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadResetLightBarAllByPortType() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadResetOrientation(s32 handle) {
    LOG_INFO(Lib_Pad, "scePadResetOrientation called handle = {}", handle);

    auto it = handle_to_controller_map.find(handle);
    if (it == handle_to_controller_map.end()) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    auto& controller = *it->second;
    controller.ResetOrientation();

    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadResetOrientationForTracker() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetAngularVelocityBiasCorrectionState() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetAngularVelocityDeadbandState(s32 handle, bool bEnable) {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetAutoPowerOffCount() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetButtonRemappingInfo() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetConnection() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetExtensionReport() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetFeatureReport() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetForceIntercepted() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetLightBar(s32 handle, const OrbisPadLightBarParam* pParam) {
    auto it = handle_to_controller_map.find(handle);
    if (it == handle_to_controller_map.end()) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    auto& controller = *it->second;
    if (pParam != nullptr) {
        LOG_DEBUG(Lib_Pad, "called handle = {} rgb = {} {} {}", handle, pParam->r, pParam->g,
                  pParam->b);

        if (pParam->r < 0xD && pParam->g < 0xD && pParam->b < 0xD) {
            LOG_INFO(Lib_Pad, "Invalid lightbar setting");
            return ORBIS_PAD_ERROR_INVALID_LIGHTBAR_SETTING;
        }

        auto& controllers = *Common::Singleton<GameControllers>::Instance();
        controller.SetLightBarRGB(pParam->r, pParam->g, pParam->b);
        return ORBIS_OK;
    }
    return ORBIS_PAD_ERROR_INVALID_ARG;
}

int PS4_SYSV_ABI scePadSetLightBarBaseBrightness() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetLightBarBlinking() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetLightBarForTracker(s32 handle, const OrbisPadLightBarParam* pParam) {
    LOG_INFO(Lib_Pad, "called, r: {} g: {} b: {}", pParam->r, pParam->g, pParam->b);
    auto it = handle_to_controller_map.find(handle);
    if (it == handle_to_controller_map.end()) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    auto& controller = *it->second;
    controller.SetLightBarRGB(pParam->r, pParam->g, pParam->b);
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetLoginUserNumber() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetMotionSensorState(s32 handle, bool bEnable) {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
    // it's already handled by the SDL backend and will be on no matter what
    // (assuming the controller supports it)
}

int PS4_SYSV_ABI scePadSetProcessFocus() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetProcessPrivilege() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetProcessPrivilegeOfButtonRemapping() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetShareButtonMaskForRemotePlay() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetTiltCorrectionState(s32 handle, bool bEnable) {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetUserColor() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetVibration(s32 handle, const OrbisPadVibrationParam* pParam) {
    auto it = handle_to_controller_map.find(handle);
    if (it == handle_to_controller_map.end()) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    auto& controller = *it->second;
    if (pParam != nullptr) {
        LOG_DEBUG(Lib_Pad, "scePadSetVibration called handle = {} data = {} , {}", handle,
                  pParam->smallMotor, pParam->largeMotor);
        controller.SetVibration(pParam->smallMotor, pParam->largeMotor);
        return ORBIS_OK;
    }
    return ORBIS_PAD_ERROR_INVALID_ARG;
}

int PS4_SYSV_ABI scePadSetVibrationForce() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetVrTrackingMode() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadShareOutputData() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadStartRecording() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadStopRecording() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSwitchConnection() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVertualDeviceAddDevice() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceAddDevice() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceDeleteDevice() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceDisableButtonRemapping() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceGetRemoteSetting() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceInsertData() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_298D21481F94C9FA() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_51E514BCD3A05CA5() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_89C9237E393DA243() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_EF103E845B6F0420() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    Common::Singleton<GameControllers>::Instance()->TryOpenSDLControllers();

    LIB_FUNCTION("6ncge5+l5Qs", "libScePad", 1, "libScePad", scePadClose);
    LIB_FUNCTION("kazv1NzSB8c", "libScePad", 1, "libScePad", scePadConnectPort);
    LIB_FUNCTION("AcslpN1jHR8", "libScePad", 1, "libScePad",
                 scePadDeviceClassGetExtendedInformation);
    LIB_FUNCTION("IHPqcbc0zCA", "libScePad", 1, "libScePad", scePadDeviceClassParseData);
    LIB_FUNCTION("d7bXuEBycDI", "libScePad", 1, "libScePad", scePadDeviceOpen);
    LIB_FUNCTION("0aziJjRZxqQ", "libScePad", 1, "libScePad", scePadDisableVibration);
    LIB_FUNCTION("pnZXireDoeI", "libScePad", 1, "libScePad", scePadDisconnectDevice);
    LIB_FUNCTION("9ez71nWSvD0", "libScePad", 1, "libScePad", scePadDisconnectPort);
    LIB_FUNCTION("77ooWxGOIVs", "libScePad", 1, "libScePad", scePadEnableAutoDetect);
    LIB_FUNCTION("+cE4Jx431wc", "libScePad", 1, "libScePad", scePadEnableExtensionPort);
    LIB_FUNCTION("E1KEw5XMGQQ", "libScePad", 1, "libScePad", scePadEnableSpecificDeviceClass);
    LIB_FUNCTION("DD-KiRLBqkQ", "libScePad", 1, "libScePad", scePadEnableUsbConnection);
    LIB_FUNCTION("Q66U8FdrMaw", "libScePad", 1, "libScePad", scePadGetBluetoothAddress);
    LIB_FUNCTION("qtasqbvwgV4", "libScePad", 1, "libScePad", scePadGetCapability);
    LIB_FUNCTION("gjP9-KQzoUk", "libScePad", 1, "libScePad", scePadGetControllerInformation);
    LIB_FUNCTION("Uq6LgTJEmQs", "libScePad", 1, "libScePad", scePadGetDataInternal);
    LIB_FUNCTION("hDgisSGkOgw", "libScePad", 1, "libScePad", scePadGetDeviceId);
    LIB_FUNCTION("4rS5zG7RFaM", "libScePad", 1, "libScePad", scePadGetDeviceInfo);
    LIB_FUNCTION("hGbf2QTBmqc", "libScePad", 1, "libScePad", scePadGetExtControllerInformation);
    LIB_FUNCTION("1DmZjZAuzEM", "libScePad", 1, "libScePad", scePadGetExtensionUnitInfo);
    LIB_FUNCTION("PZSoY8j0Pko", "libScePad", 1, "libScePad", scePadGetFeatureReport);
    LIB_FUNCTION("u1GRHp+oWoY", "libScePad", 1, "libScePad", scePadGetHandle);
    LIB_FUNCTION("kiA9bZhbnAg", "libScePad", 1, "libScePad", scePadGetIdleCount);
    LIB_FUNCTION("1Odcw19nADw", "libScePad", 1, "libScePad", scePadGetInfo);
    LIB_FUNCTION("4x5Im8pr0-4", "libScePad", 1, "libScePad", scePadGetInfoByPortType);
    LIB_FUNCTION("vegw8qax5MI", "libScePad", 1, "libScePad", scePadGetLicenseControllerInformation);
    LIB_FUNCTION("WPIB7zBWxVE", "libScePad", 1, "libScePad", scePadGetMotionSensorPosition);
    LIB_FUNCTION("k4+nDV9vbT0", "libScePad", 1, "libScePad", scePadGetMotionTimerUnit);
    LIB_FUNCTION("do-JDWX+zRs", "libScePad", 1, "libScePad", scePadGetSphereRadius);
    LIB_FUNCTION("QuOaoOcSOw0", "libScePad", 1, "libScePad", scePadGetVersionInfo);
    LIB_FUNCTION("hv1luiJrqQM", "libScePad", 1, "libScePad", scePadInit);
    LIB_FUNCTION("bi0WNvZ1nug", "libScePad", 1, "libScePad", scePadIsBlasterConnected);
    LIB_FUNCTION("mEC+xJKyIjQ", "libScePad", 1, "libScePad", scePadIsDS4Connected);
    LIB_FUNCTION("d2Qk-i8wGak", "libScePad", 1, "libScePad",
                 scePadIsLightBarBaseBrightnessControllable);
    LIB_FUNCTION("4y9RNPSBsqg", "libScePad", 1, "libScePad", scePadIsMoveConnected);
    LIB_FUNCTION("9e56uLgk5y0", "libScePad", 1, "libScePad", scePadIsMoveReproductionModel);
    LIB_FUNCTION("pFTi-yOrVeQ", "libScePad", 1, "libScePad", scePadIsValidHandle);
    LIB_FUNCTION("CfwUlQtCFi4", "libScePad", 1, "libScePad", scePadMbusInit);
    LIB_FUNCTION("s7CvzS+9ZIs", "libScePad", 1, "libScePad", scePadMbusTerm);
    LIB_FUNCTION("xk0AcarP3V4", "libScePad", 1, "libScePad", scePadOpen);
    LIB_FUNCTION("WFIiSfXGUq8", "libScePad", 1, "libScePad", scePadOpenExt);
    LIB_FUNCTION("71E9e6n+2R8", "libScePad", 1, "libScePad", scePadOpenExt2);
    LIB_FUNCTION("DrUu8cPrje8", "libScePad", 1, "libScePad", scePadOutputReport);
    LIB_FUNCTION("q1cHNfGycLI", "libScePad", 1, "libScePad", scePadRead);
    LIB_FUNCTION("fm1r2vv5+OU", "libScePad", 1, "libScePad", scePadReadBlasterForTracker);
    LIB_FUNCTION("QjwkT2Ycmew", "libScePad", 1, "libScePad", scePadReadExt);
    LIB_FUNCTION("2NhkFTRnXHk", "libScePad", 1, "libScePad", scePadReadForTracker);
    LIB_FUNCTION("3u4M8ck9vJM", "libScePad", 1, "libScePad", scePadReadHistory);
    LIB_FUNCTION("YndgXqQVV7c", "libScePad", 1, "libScePad", scePadReadState);
    LIB_FUNCTION("5Wf4q349s+Q", "libScePad", 1, "libScePad", scePadReadStateExt);
    LIB_FUNCTION("DscD1i9HX1w", "libScePad", 1, "libScePad", scePadResetLightBar);
    LIB_FUNCTION("+4c9xRLmiXQ", "libScePad", 1, "libScePad", scePadResetLightBarAll);
    LIB_FUNCTION("+Yp6+orqf1M", "libScePad", 1, "libScePad", scePadResetLightBarAllByPortType);
    LIB_FUNCTION("rIZnR6eSpvk", "libScePad", 1, "libScePad", scePadResetOrientation);
    LIB_FUNCTION("jbAqAvLEP4A", "libScePad", 1, "libScePad", scePadResetOrientationForTracker);
    LIB_FUNCTION("KLmYx9ij2h0", "libScePad", 1, "libScePad",
                 scePadSetAngularVelocityBiasCorrectionState);
    LIB_FUNCTION("r44mAxdSG+U", "libScePad", 1, "libScePad", scePadSetAngularVelocityDeadbandState);
    LIB_FUNCTION("ew647HuKi2Y", "libScePad", 1, "libScePad", scePadSetAutoPowerOffCount);
    LIB_FUNCTION("MbTt1EHYCTg", "libScePad", 1, "libScePad", scePadSetButtonRemappingInfo);
    LIB_FUNCTION("MLA06oNfF+4", "libScePad", 1, "libScePad", scePadSetConnection);
    LIB_FUNCTION("bsbHFI0bl5s", "libScePad", 1, "libScePad", scePadSetExtensionReport);
    LIB_FUNCTION("xqgVCEflEDY", "libScePad", 1, "libScePad", scePadSetFeatureReport);
    LIB_FUNCTION("lrjFx4xWnY8", "libScePad", 1, "libScePad", scePadSetForceIntercepted);
    LIB_FUNCTION("RR4novUEENY", "libScePad", 1, "libScePad", scePadSetLightBar);
    LIB_FUNCTION("dhQXEvmrVNQ", "libScePad", 1, "libScePad", scePadSetLightBarBaseBrightness);
    LIB_FUNCTION("etaQhgPHDRY", "libScePad", 1, "libScePad", scePadSetLightBarBlinking);
    LIB_FUNCTION("iHuOWdvQVpg", "libScePad", 1, "libScePad", scePadSetLightBarForTracker);
    LIB_FUNCTION("o-6Y99a8dKU", "libScePad", 1, "libScePad", scePadSetLoginUserNumber);
    LIB_FUNCTION("clVvL4ZDntw", "libScePad", 1, "libScePad", scePadSetMotionSensorState);
    LIB_FUNCTION("flYYxek1wy8", "libScePad", 1, "libScePad", scePadSetProcessFocus);
    LIB_FUNCTION("DmBx8K+jDWw", "libScePad", 1, "libScePad", scePadSetProcessPrivilege);
    LIB_FUNCTION("FbxEpTRDou8", "libScePad", 1, "libScePad",
                 scePadSetProcessPrivilegeOfButtonRemapping);
    LIB_FUNCTION("yah8Bk4TcYY", "libScePad", 1, "libScePad", scePadSetShareButtonMaskForRemotePlay);
    LIB_FUNCTION("vDLMoJLde8I", "libScePad", 1, "libScePad", scePadSetTiltCorrectionState);
    LIB_FUNCTION("z+GEemoTxOo", "libScePad", 1, "libScePad", scePadSetUserColor);
    LIB_FUNCTION("yFVnOdGxvZY", "libScePad", 1, "libScePad", scePadSetVibration);
    LIB_FUNCTION("8BOObG94-tc", "libScePad", 1, "libScePad", scePadSetVibrationForce);
    LIB_FUNCTION("--jrY4SHfm8", "libScePad", 1, "libScePad", scePadSetVrTrackingMode);
    LIB_FUNCTION("zFJ35q3RVnY", "libScePad", 1, "libScePad", scePadShareOutputData);
    LIB_FUNCTION("80XdmVYsNPA", "libScePad", 1, "libScePad", scePadStartRecording);
    LIB_FUNCTION("gAHvg6JPIic", "libScePad", 1, "libScePad", scePadStopRecording);
    LIB_FUNCTION("Oi7FzRWFr0Y", "libScePad", 1, "libScePad", scePadSwitchConnection);
    LIB_FUNCTION("0MB5x-ieRGI", "libScePad", 1, "libScePad", scePadVertualDeviceAddDevice);
    LIB_FUNCTION("N7tpsjWQ87s", "libScePad", 1, "libScePad", scePadVirtualDeviceAddDevice);
    LIB_FUNCTION("PFec14-UhEQ", "libScePad", 1, "libScePad", scePadVirtualDeviceDeleteDevice);
    LIB_FUNCTION("pjPCronWdxI", "libScePad", 1, "libScePad",
                 scePadVirtualDeviceDisableButtonRemapping);
    LIB_FUNCTION("LKXfw7VJYqg", "libScePad", 1, "libScePad", scePadVirtualDeviceGetRemoteSetting);
    LIB_FUNCTION("IWOyO5jKuZg", "libScePad", 1, "libScePad", scePadVirtualDeviceInsertData);
    LIB_FUNCTION("KY0hSB+Uyfo", "libScePad", 1, "libScePad", Func_298D21481F94C9FA);
    LIB_FUNCTION("UeUUvNOgXKU", "libScePad", 1, "libScePad", Func_51E514BCD3A05CA5);
    LIB_FUNCTION("ickjfjk9okM", "libScePad", 1, "libScePad", Func_89C9237E393DA243);
    LIB_FUNCTION("7xA+hFtvBCA", "libScePad", 1, "libScePad", Func_EF103E845B6F0420);
};

} // namespace Libraries::Pad
