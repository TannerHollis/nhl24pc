// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "layer.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_events.h>
#include <fmt/format.h>
#include <imgui.h>

#include "SDL3/SDL_log.h"
#include "common/singleton.h"
#include "common/types.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/libraries/audio/audioout_backend.h"
#include "core/libraries/net/net_log.h"
#include "core/libraries/net/net_p2p.h"
#include "core/libraries/np/port_account.h"
#include "core/net/guest_net.h"
#include "core/libraries/pad/pad.h"
#include "imgui/imgui_std.h"
#include "imgui_internal.h"
#include "options.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "widget/frame_dump.h"
#include "widget/frame_graph.h"
#include "widget/gpu_memory.h"
#include "widget/memory_map.h"
#include "widget/module_list.h"
#include "widget/shader_list.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <utility>
#include <map>
#include <optional>
#include "input/input_handler.h"
#include "video_core/perf_counters.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;

using namespace ImGui;
using namespace ::Core::Devtools;
using L = ::Core::Devtools::Layer;

static bool show_simple_fps = false;
static bool visibility_toggled = false;
static float fps_anchor_width = FLT_MAX;
static bool show_quit_window = false;

// What this run started with, for the "restart to use it" notes.
static u32 start_width = 0;
static u32 start_height = 0;
static s32 start_gpu_id = -1;

// FSR and gamma are used by the presenter; the settings keep the choice.
static void KeepFsrChoice() {
    const auto& fsr = presenter->GetFsrSettingsRef();
    EmulatorSettings.SetFsrEnabled(fsr.enable);
    EmulatorSettings.SetRcasEnabled(fsr.use_rcas);
    EmulatorSettings.SetRcasAttenuation(static_cast<int>(std::lround(fsr.rcas_attenuation * 1000)));
}

static void DrawGammaSlider() {
    float gamma = presenter->GetPPSettingsRef().gamma;
    if (SliderFloat("Gamma", &gamma, 0.1f, 2.0f, "%.2f")) {
        EmulatorSettings.SetOverlayGamma(static_cast<int>(std::lround(gamma * 100)));
        presenter->ApplyGamma();
    }
    if (EmulatorSettings.GetOverlayGamma() > 0) {
        SameLine();
        if (SmallButton("Reset##gamma")) {
            EmulatorSettings.SetOverlayGamma(0); // back to what the game asks for
            presenter->ApplyGamma();
        }
    }
}

static bool show_volume = false;
static float volume_start_time;

static float fps_scale = 1.0f;
static int dump_frame_count = 1;

static Widget::FrameGraph frame_graph;
static std::vector<Widget::FrameDumpViewer> frame_viewers;

static float debug_popup_timing = 3.0f;

static bool just_opened_options = false;

static Widget::MemoryMapViewer memory_map;
static Widget::ShaderList shader_list;
static Widget::ModuleList module_list;
static Widget::GpuMemoryViewer gpu_memory;

// clang-format off
static std::string help_text =
#include "help.txt"
    ;
// clang-format on

void L::DrawMenuBar() {
    const auto& ctx = *GImGui;
    const auto& io = ctx.IO;

    auto isSystemPaused = DebugState.IsGuestThreadsPaused();

    bool open_popup_options = false;
    bool open_popup_help = false;

    if (BeginMainMenuBar()) {
        if (BeginMenu("Options")) {
            if (MenuItemEx("Emulator Paused", nullptr, nullptr, isSystemPaused)) {
                if (isSystemPaused) {
                    DebugState.ResumeGuestThreads();
                } else {
                    DebugState.PauseGuestThreads();
                }
            }
            ImGui::EndMenu();
        }
        if (BeginMenu("GPU Tools")) {
            MenuItem("Show frame info", nullptr, &frame_graph.is_open);
            MenuItem("Show loaded shaders", nullptr, &shader_list.open);
            MenuItem("Show GPU memory usage", nullptr, &gpu_memory.open);
            if (BeginMenu("Dump frames")) {
                SliderInt("Count", &dump_frame_count, 1, 5);
                if (MenuItem("Dump", "Ctrl+Alt+F9", nullptr, !DebugState.DumpingCurrentFrame())) {
                    DebugState.RequestFrameDump(dump_frame_count);
                }
                ImGui::EndMenu();
            }
            open_popup_options = MenuItem("Options");
            open_popup_help = MenuItem("Help & Tips");
            ImGui::EndMenu();
        }
        if (BeginMenu("Display")) {
            if (BeginMenu("Brightness")) {
                DrawGammaSlider();
                ImGui::EndMenu();
            }
            if (BeginMenu("FSR")) {
                auto& fsr = presenter->GetFsrSettingsRef();
                bool changed = Checkbox("FSR Enabled", &fsr.enable);
                BeginDisabled(!fsr.enable);
                {
                    changed |= Checkbox("RCAS", &fsr.use_rcas);
                    BeginDisabled(!fsr.use_rcas);
                    {
                        changed |=
                            SliderFloat("RCAS Attenuation", &fsr.rcas_attenuation, 0.0, 3.0);
                    }
                    EndDisabled();
                }
                EndDisabled();
                if (changed) {
                    KeepFsrChoice();
                }

                if (Button("Save")) {
                    EmulatorSettings.SetFsrEnabled(fsr.enable);
                    EmulatorSettings.SetRcasEnabled(fsr.use_rcas);
                    EmulatorSettings.SetRcasAttenuation(
                        static_cast<int>(fsr.rcas_attenuation * 1000));
                    EmulatorSettings.Save();
                    CloseCurrentPopup();
                }

                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
        if (BeginMenu("Debug")) {
            MenuItem("Memory map", nullptr, &memory_map.open);
            MenuItem("Module list", nullptr, &module_list.open);
            ImGui::EndMenu();
        }

        SameLine(ImGui::GetWindowWidth() - 30.0f);
        if (Button("X", ImVec2(25, 25))) {
            DebugState.IsShowingDebugMenuBar() = false;
        }

        EndMainMenuBar();
    }
    if (open_popup_options) {
        OpenPopup("GPU Tools Options");
        just_opened_options = true;
    }
    if (open_popup_help) {
        OpenPopup("HelpTips");
    }
}

void L::DrawAdvanced() {
    DrawMenuBar();

    const auto& ctx = *GImGui;
    const auto& io = ctx.IO;

    frame_graph.Draw();

    if (DebugState.should_show_frame_dump && DebugState.waiting_reg_dumps.empty()) {
        DebugState.should_show_frame_dump = false;
        std::unique_lock lock{DebugState.frame_dump_list_mutex};
        while (!DebugState.frame_dump_list.empty()) {
            const auto& frame_dump = DebugState.frame_dump_list.back();
            frame_viewers.emplace_back(frame_dump);
            DebugState.frame_dump_list.pop_back();
        }
        static bool first_time = true;
        if (first_time) {
            first_time = false;
            DebugState.ShowDebugMessage("Tip: You can shift+click any\n"
                                        "popup to open a new window");
        }
    }

    for (auto it = frame_viewers.begin(); it != frame_viewers.end();) {
        if (it->is_open) {
            it->Draw();
            ++it;
        } else {
            it = frame_viewers.erase(it);
        }
    }

    if (!DebugState.debug_message_popup.empty()) {
        if (debug_popup_timing > 0.0f) {
            debug_popup_timing -= io.DeltaTime;
            if (Begin("##devtools_msg", nullptr,
                      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                          ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove)) {
                BringWindowToDisplayFront(GetCurrentWindow());
                const auto display_size = io.DisplaySize;
                const auto& msg = DebugState.debug_message_popup.front();
                const auto padding = GetStyle().WindowPadding;
                const auto txt_size = CalcTextSize(&msg.front(), &msg.back() + 1, false, 250.0f);
                SetWindowPos({display_size.x - padding.x * 2.0f - txt_size.x, 50.0f});
                SetWindowSize({txt_size.x + padding.x * 2.0f, txt_size.y + padding.y * 2.0f});
                PushTextWrapPos(250.0f);
                TextEx(&msg.front(), &msg.back() + 1);
                PopTextWrapPos();
            }
            End();
        } else {
            DebugState.debug_message_popup.pop();
            debug_popup_timing = 3.0f;
        }
    }

    bool close_popup_options = true;
    if (BeginPopupModal("GPU Tools Options", &close_popup_options,
                        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
        static char disassembler_cli_isa[512];
        static char disassembler_cli_spv[512];
        static bool frame_dump_render_on_collapse;

        if (just_opened_options) {
            just_opened_options = false;
            auto s = Options.disassembler_cli_isa.copy(disassembler_cli_isa,
                                                       sizeof(disassembler_cli_isa) - 1);
            disassembler_cli_isa[s] = '\0';
            s = Options.disassembler_cli_spv.copy(disassembler_cli_spv,
                                                  sizeof(disassembler_cli_spv) - 1);
            disassembler_cli_spv[s] = '\0';
            frame_dump_render_on_collapse = Options.frame_dump_render_on_collapse;
        }

        InputText("Shader isa disassembler: ", disassembler_cli_isa, sizeof(disassembler_cli_isa));
        if (IsItemHovered()) {
            SetTooltip(R"(Command to disassemble shaders. Example: dis.exe --raw "{src}")");
        }
        InputText("Shader SPIRV disassembler: ", disassembler_cli_spv,
                  sizeof(disassembler_cli_spv));
        if (IsItemHovered()) {
            SetTooltip(R"(Command to disassemble shaders. Example: spirv-cross -V "{src}")");
        }
        Checkbox("Show frame dump popups even when collapsed", &frame_dump_render_on_collapse);
        if (IsItemHovered()) {
            SetTooltip("When a frame dump is collapsed, it will keep\n"
                       "showing all opened popups related to it");
        }

        if (Button("Save")) {
            Options.disassembler_cli_isa = disassembler_cli_isa;
            Options.disassembler_cli_spv = disassembler_cli_spv;
            Options.frame_dump_render_on_collapse = frame_dump_render_on_collapse;
            SaveIniSettingsToDisk(io.IniFilename);
            CloseCurrentPopup();
        }
        EndPopup();
    }

    if (BeginPopup("HelpTips", ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove)) {
        CentralizeWindow();

        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{10.0f});
        PushTextWrapPos(600.0f);

        const char* begin = help_text.data();
        TextUnformatted(begin, begin + help_text.size());

        PopTextWrapPos();
        PopStyleVar();

        EndPopup();
    }

    if (memory_map.open) {
        memory_map.Draw();
    }
    if (shader_list.open) {
        shader_list.Draw();
    }
    if (module_list.open) {
        module_list.Draw();
    }
    if (gpu_memory.open) {
        gpu_memory.Draw();
    }
}

void L::DrawSimple() {
    const float frameRate = DebugState.Framerate;
    if (frameRate < 10) {
        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.0f, 0.0f, 1.0f)); // Red
    } else if (frameRate >= 10 && frameRate < 20) {
        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.0f, 1.0f)); // Orange
    } else {
        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f)); // White
    }
    Text("%d FPS (%.1f ms)", static_cast<int>(std::round(frameRate)), 1000.0f / frameRate);
    PopStyleColor();
}

static void LoadSettings(const char* line) {
    int i;
    float f;
    if (sscanf(line, "fps_scale=%f", &f) == 1) {
        fps_scale = f;
        return;
    }
    if (sscanf(line, "show_advanced_debug=%d", &i) == 1) {
        DebugState.IsShowingDebugMenuBar() = i != 0;
        return;
    }
    if (sscanf(line, "show_frame_graph=%d", &i) == 1) {
        frame_graph.is_open = i != 0;
        return;
    }
    if (sscanf(line, "show_shader_list=%d", &i) == 1) {
        shader_list.open = i != 0;
        return;
    }
    if (sscanf(line, "show_memory_map=%d", &i) == 1) {
        memory_map.open = i != 0;
        return;
    }
    if (sscanf(line, "show_module_list=%d", &i) == 1) {
        module_list.open = i != 0;
        return;
    }
    if (sscanf(line, "show_gpu_memory=%d", &i) == 1) {
        gpu_memory.open = i != 0;
        return;
    }
    if (sscanf(line, "dump_frame_count=%d", &i) == 1) {
        dump_frame_count = i;
        return;
    }
}

void L::SetupSettings() {
    frame_graph.is_open = true;
    show_simple_fps = EmulatorSettings.IsShowFpsCounter();
    start_width = EmulatorSettings.GetInternalScreenWidth();
    start_height = EmulatorSettings.GetInternalScreenHeight();
    start_gpu_id = EmulatorSettings.GetGpuId();

    using SettingLoader = void (*)(const char*);

    ImGuiSettingsHandler handler{};
    handler.TypeName = "DevtoolsLayer";
    handler.TypeHash = ImHashStr(handler.TypeName);
    handler.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char* name) {
        if (std::string_view("Data") == name) {
            static_assert(std::is_same_v<decltype(&LoadSettings), SettingLoader>);
            return (void*)&LoadSettings;
        }
        if (std::string_view("CmdList") == name) {
            static_assert(
                std::is_same_v<decltype(&Widget::CmdListViewer::LoadConfig), SettingLoader>);
            return (void*)&Widget::CmdListViewer::LoadConfig;
        }
        if (std::string_view("Options") == name) {
            static_assert(std::is_same_v<decltype(&LoadOptionsConfig), SettingLoader>);
            return (void*)&LoadOptionsConfig;
        }
        return (void*)nullptr;
    };
    handler.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler*, void* handle, const char* line) {
        if (handle != nullptr) {
            reinterpret_cast<SettingLoader>(handle)(line);
        }
    };
    handler.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf) {
        buf->appendf("[%s][Data]\n", handler->TypeName);
        buf->appendf("fps_scale=%f\n", fps_scale);
        buf->appendf("show_advanced_debug=%d\n", DebugState.IsShowingDebugMenuBar());
        buf->appendf("show_frame_graph=%d\n", frame_graph.is_open);
        buf->appendf("show_shader_list=%d\n", shader_list.open);
        buf->appendf("show_memory_map=%d\n", memory_map.open);
        buf->appendf("show_module_list=%d\n", module_list.open);
        buf->appendf("show_gpu_memory=%d\n", gpu_memory.open);
        buf->appendf("dump_frame_count=%d\n", dump_frame_count);
        buf->append("\n");
        buf->appendf("[%s][CmdList]\n", handler->TypeName);
        Widget::CmdListViewer::SerializeConfig(buf);
        buf->append("\n");
        buf->appendf("[%s][Options]\n", handler->TypeName);
        SerializeOptionsConfig(buf);
        buf->append("\n");
    };
    AddSettingsHandler(&handler);

    const ImGuiID dock_id = ImHashStr("FrameDumpDock");
    DockBuilderAddNode(dock_id, 0);
    DockBuilderSetNodePos(dock_id, ImVec2{450.0, 150.0});
    DockBuilderSetNodeSize(dock_id, ImVec2{400.0, 500.0});
    DockBuilderFinish(dock_id);
}

static bool PerfPanelOpen();
// nhlport: "Online account" window (port_account.h), opened from the Performance panel, or by
// itself at start when an account server is set up and nobody is signed in.
static bool show_account_window = false;

bool L::ShouldKeepDrawing() {
    return DebugState.IsShowingDebugMenuBar() || PerfPanelOpen() || show_account_window;
}

// nhlport: in-game Performance panel (Home key). Live readout next to the settings that affect
// it, so the effect of a change is visible straight away.
namespace {
// NHLPORT_PERF_PANEL=1 opens it at start (used by the unattended tests).
bool show_perf_panel = [] {
    const char* v = std::getenv("NHLPORT_PERF_PANEL");
    return v && *v == '1';
}();

bool select_network_tab = false; // the account page asked for the Network tab

struct PerfReadout {
    using Clock = std::chrono::steady_clock;
    static constexpr int Window = 300; // game frames, about five seconds at 60 fps

    std::array<float, Window> frame_ms{};
    int next = 0;
    int filled = 0;
    s32 last_flip = 0;
    Clock::time_point last_flip_time = Clock::now();

    // Refreshed once a second.
    Clock::time_point last_refresh = Clock::now();
    s32 refresh_flip = 0;
    u64 refresh_draws = 0;
    float game_fps = 0.0f;
    float draws_per_frame = 0.0f;
    u64 vram_used = 0;
    u64 vram_budget = 0;

    void Update() {
        const auto now = Clock::now();
        const s32 flip = static_cast<s32>(DebugState.GetFrameNum());
        if (flip != last_flip) {
            // Several game frames can arrive between two overlay draws; spread the time.
            const int frames = std::max(1, flip - last_flip);
            const float ms =
                std::chrono::duration<float, std::milli>(now - last_flip_time).count() / frames;
            for (int i = 0; i < std::min(frames, Window); ++i) {
                frame_ms[next] = ms;
                next = (next + 1) % Window;
                filled = std::min(filled + 1, Window);
            }
            last_flip = flip;
            last_flip_time = now;
        }
        const float since = std::chrono::duration<float>(now - last_refresh).count();
        if (since >= 1.0f) {
            const u64 draws = VideoCore::Perf::draws.load(std::memory_order_relaxed);
            const int frames = flip - refresh_flip;
            game_fps = frames / since;
            draws_per_frame = frames > 0 ? float(draws - refresh_draws) / frames : 0.0f;
            refresh_flip = flip;
            refresh_draws = draws;
            last_refresh = now;
            vram_used = presenter->GetVramUsed();
            vram_budget = presenter->GetVramBudget();
        }
    }
};
PerfReadout perf_readout;

struct ResolutionChoice {
    const char* label;
    u32 width;
    u32 height;
};
constexpr std::array<ResolutionChoice, 5> resolution_choices = {{
    {"1280 x 720", 1280, 720},
    {"1600 x 900", 1600, 900},
    {"1920 x 1080", 1920, 1080},
    {"2560 x 1440", 2560, 1440},
    {"3840 x 2160", 3840, 2160},
}};
constexpr std::array<const char*, 3> present_modes = {"Mailbox", "Fifo", "Immediate"};
constexpr std::array<const char*, 3> present_mode_labels = {
    "Mailbox (no tearing, lowest latency)", "Fifo (classic v-sync)", "Immediate (may tear)"};

// ---- Tabs of the Performance / settings panel (Home) ----

bool settings_save_failed = false;

void DrawRestartNote(bool changed) {
    if (changed) {
        TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "Saved. Restart the game to use it.");
    }
}

void DrawGraphicsTab() {
    auto& r = perf_readout;

    // ---- Readout ----
    float worst = 0.0f;
    float sum = 0.0f;
    int slow = 0;
    for (int i = 0; i < r.filled; ++i) {
        worst = std::max(worst, r.frame_ms[i]);
        sum += r.frame_ms[i];
        slow += r.frame_ms[i] > 20.0f;
    }
    const float avg = r.filled ? sum / r.filled : 0.0f;
    SeparatorText("Now");
    Text("Game frames: %.0f fps   (average %.1f ms, worst %.1f ms)", r.game_fps, avg, worst);
    Text("Slow frames (over 20 ms) in the last %d: %d", r.filled, slow);
    Text("Draw calls per frame: %.0f", r.draws_per_frame);
    if (r.vram_budget) {
        Text("Video memory: %.1f of %.1f GB", double(r.vram_used) / (1024.0 * 1024.0 * 1024.0),
             double(r.vram_budget) / (1024.0 * 1024.0 * 1024.0));
    }
    // Plot in arrival order.
    static std::array<float, PerfReadout::Window> ordered;
    for (int i = 0; i < r.filled; ++i) {
        ordered[i] = r.frame_ms[(r.next - r.filled + i + 2 * PerfReadout::Window) %
                                PerfReadout::Window];
    }
    PlotLines("##frametimes", ordered.data(), r.filled, 0, "frame time, 0-50 ms", 0.0f, 50.0f,
              ImVec2(-1.0f, 60.0f));

    // ---- Picture (applies immediately) ----
    SeparatorText("Picture (applies immediately)");
    bool follow_rate = !EmulatorSettings.IsFlipRateIgnored();
    if (Checkbox("Let the game choose 30 fps for replays and cutscenes", &follow_rate)) {
        EmulatorSettings.SetFlipRateIgnored(!follow_rate);
    }
    TextDisabled("On: even 30 fps there, like the console. Off: 60 fps with occasional hitches.");

    auto& fsr = presenter->GetFsrSettingsRef();
    bool fsr_changed = Checkbox("FSR upscaling", &fsr.enable);
    BeginDisabled(!fsr.enable);
    fsr_changed |= Checkbox("FSR sharpening (RCAS)", &fsr.use_rcas);
    BeginDisabled(!fsr.use_rcas);
    fsr_changed |= SliderFloat("Sharpening attenuation", &fsr.rcas_attenuation, 0.0f, 3.0f, "%.2f");
    EndDisabled();
    EndDisabled();
    if (fsr_changed) {
        KeepFsrChoice();
    }

    DrawGammaSlider();

    const std::string current_mode = EmulatorSettings.GetPresentMode();
    int mode_index = 0;
    for (int i = 0; i < int(present_modes.size()); ++i) {
        if (current_mode == present_modes[i]) {
            mode_index = i;
        }
    }
    if (Combo("Present mode", &mode_index, present_mode_labels.data(),
              int(present_mode_labels.size()))) {
        EmulatorSettings.SetPresentMode(present_modes[mode_index]);
        presenter->RequestPresentModeReload();
    }

    // ---- Display ----
    SeparatorText("Display");
    if (Button("Toggle fullscreen (F11)")) {
        SDL_Event event;
        SDL_memset(&event, 0, sizeof(event));
        event.type = SDL_EVENT_TOGGLE_FULLSCREEN;
        SDL_PushEvent(&event);
    }
    static std::vector<Frontend::DisplayChoice> displays;
    static bool displays_stale = true;
    const std::string chosen_display = EmulatorSettings.GetFullScreenDisplay();
    const std::string display_preview =
        chosen_display.empty() ? std::string("Automatic (the monitor the window is on)")
                               : chosen_display;
    if (BeginCombo("Fullscreen monitor", display_preview.c_str())) {
        if (displays_stale) {
            displays = Frontend::ListDisplays(); // refreshed each time the list opens
            displays_stale = false;
        }
        if (Selectable("Automatic (the monitor the window is on)", chosen_display.empty())) {
            EmulatorSettings.SetFullScreenDisplay("");
        }
        for (const auto& d : displays) {
            const std::string label = d.name + "  (" + std::to_string(d.width) + " x " +
                                      std::to_string(d.height) + (d.primary ? ", main)" : ")");
            if (Selectable(label.c_str(), d.name == chosen_display)) {
                EmulatorSettings.SetFullScreenDisplay(d.name);
                SDL_Event event;
                SDL_memset(&event, 0, sizeof(event));
                event.type = SDL_EVENT_APPLY_FULLSCREEN_DISPLAY;
                SDL_PushEvent(&event);
            }
        }
        EndCombo();
    } else {
        displays_stale = true;
    }
    TextDisabled("Moves the game there at once while in fullscreen.");

    // ---- Needs a restart ----
    SeparatorText("Applies after restarting the game");
    const u32 cur_w = EmulatorSettings.GetInternalScreenWidth();
    const u32 cur_h = EmulatorSettings.GetInternalScreenHeight();
    int res_index = 0;
    for (int i = 0; i < int(resolution_choices.size()); ++i) {
        if (resolution_choices[i].width == cur_w && resolution_choices[i].height == cur_h) {
            res_index = i;
        }
    }
    if (BeginCombo("Internal resolution", resolution_choices[res_index].label)) {
        for (int i = 0; i < int(resolution_choices.size()); ++i) {
            if (Selectable(resolution_choices[i].label, i == res_index)) {
                EmulatorSettings.SetInternalScreenWidth(resolution_choices[i].width);
                EmulatorSettings.SetInternalScreenHeight(resolution_choices[i].height);
            }
        }
        EndCombo();
    }
    Text("Running at %u x %u.", start_width, start_height);
    DrawRestartNote(cur_w != start_width || cur_h != start_height);

    // GPU (Vulkan physical device). The list and the running one are read once.
    static std::vector<std::string> gpu_names;
    static int running_gpu = -1;
    if (gpu_names.empty()) {
        const auto& instance = presenter->GetInstance();
        const auto devices = instance.GetPhysicalDevices();
        for (size_t i = 0; i < devices.size(); ++i) {
            gpu_names.emplace_back(devices[i].getProperties().deviceName.data());
            if (devices[i] == instance.GetPhysicalDevice()) {
                running_gpu = static_cast<int>(i);
            }
        }
    }
    const s32 gpu_id = EmulatorSettings.GetGpuId();
    const std::string gpu_preview =
        gpu_id >= 0 && gpu_id < s32(gpu_names.size())
            ? gpu_names[gpu_id]
            : std::string("Automatic (fastest GPU)");
    if (BeginCombo("Graphics card", gpu_preview.c_str())) {
        if (Selectable("Automatic (fastest GPU)", gpu_id < 0)) {
            EmulatorSettings.SetGpuId(-1);
        }
        for (int i = 0; i < int(gpu_names.size()); ++i) {
            PushID(i);
            if (Selectable(gpu_names[i].c_str(), gpu_id == i)) {
                EmulatorSettings.SetGpuId(i);
            }
            PopID();
        }
        EndCombo();
    }
    if (running_gpu >= 0) {
        Text("Running on %s.", gpu_names[running_gpu].c_str());
    }
    DrawRestartNote(gpu_id != start_gpu_id);
}

void DrawAudioTab() {
    SeparatorText("Applies immediately");
    bool muted = EmulatorSettings.IsAudioMuted();
    if (Checkbox("Mute the game", &muted)) {
        EmulatorSettings.SetAudioMuted(muted);
    }
    BeginDisabled(muted);
    int volume = EmulatorSettings.GetVolumeSlider();
    if (SliderInt("Volume", &volume, 0, 200, "%d %%")) {
        EmulatorSettings.SetVolumeSlider(volume);
    }
    EndDisabled();

    SeparatorText("Output device");
    if (EmulatorSettings.GetAudioBackend() != AudioBackend::SDL) {
        TextDisabled("Choosing a device here needs the SDL audio backend (config.json).");
        return;
    }
    static std::vector<std::string> devices;
    static bool devices_stale = true;
    const std::string current = EmulatorSettings.GetSDLMainOutputDevice();
    const bool is_default = current.empty() || current == "Default Device";
    const char* default_label = "Windows default (follows Windows)";
    if (BeginCombo("Speakers / headphones", is_default ? default_label : current.c_str())) {
        if (devices_stale) { // refreshed each time the list opens
            devices.clear();
            int count = 0;
            if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&count)) {
                for (int i = 0; i < count; ++i) {
                    if (const char* name = SDL_GetAudioDeviceName(ids[i])) {
                        devices.emplace_back(name);
                    }
                }
                SDL_free(ids);
            }
            devices_stale = false;
        }
        std::string picked;
        if (Selectable(default_label, is_default)) {
            picked = "Default Device";
        }
        for (int i = 0; i < int(devices.size()); ++i) {
            PushID(i);
            if (Selectable(devices[i].c_str(), !is_default && devices[i] == current)) {
                picked = devices[i];
            }
            PopID();
        }
        if (!picked.empty() && picked != current) {
            EmulatorSettings.SetSDLMainOutputDevice(picked);
            Libraries::AudioOut::ReopenSdlOutputDevices();
        }
        EndCombo();
    } else {
        devices_stale = true;
    }
    TextDisabled("Switches at once.");
}

void DrawAccountTab() {
    SeparatorText("Online account");
    TextUnformatted(PortAccount::StatusLine().c_str());
    if (Button("Open account page")) {
        show_account_window = true;
    }
    TextDisabled("Sign in, create an account or sign out there.");
}

// Matches through a game server: the account server's table of everyone's round trip to it.
// Traffic between two players passes the server, so their line is the sum of both.
std::optional<::Core::Net::P2P::LinkView> ViewThroughServer(
    const std::vector<PortAccount::ServerPing>& players) {
    const auto you = std::ranges::find_if(players, [](const auto& p) { return p.you; });
    if (you == players.end()) {
        return std::nullopt;
    }
    const auto sum = [](std::optional<u32> a, std::optional<u32> b) -> std::optional<u32> {
        return a && b ? std::optional<u32>{*a + *b} : std::nullopt;
    };
    ::Core::Net::P2P::LinkView view;
    view.self_id = 1;
    view.self_name = you->name;
    view.self_server_rtt_ms = you->ms;
    std::vector<const PortAccount::ServerPing*> others;
    for (const auto& p : players) {
        if (!p.you) {
            others.push_back(&p);
        }
    }
    for (size_t i = 0; i < others.size(); ++i) {
        ::Core::Net::P2P::LinkPeer peer;
        peer.id = i + 2;
        peer.name = others[i]->name;
        peer.server_rtt_ms = others[i]->ms;
        if (const auto ms = sum(you->ms, others[i]->ms)) {
            peer.rtt_ms = static_cast<float>(*ms);
        }
        for (size_t j = 0; j < others.size(); ++j) {
            if (const auto ms = sum(others[i]->ms, others[j]->ms); ms && j != i) {
                peer.rtt_to.emplace_back(j + 2, *ms);
            }
        }
        view.peers.push_back(std::move(peer));
    }
    return view;
}

// nhlport: network statistics overlay, from the per-socket counters in net_log.
struct NetReadout {
    using Clock = std::chrono::steady_clock;

    struct Row {
        Libraries::Net::OrbisNetId id = 0;
        std::string kind;
        std::string peer;
        float sent_kbps = 0.0f;
        float received_kbps = 0.0f;
        float sent_pps = 0.0f;
        float received_pps = 0.0f;
        Clock::time_point last_active{};
    };

    // A socket stays listed this long after its last packet, so rows do not blink in and out.
    static constexpr auto RowHold = std::chrono::seconds(30);
    static constexpr size_t MaxRows = 6;

    Clock::time_point last_refresh{};
    Libraries::Net::TrafficCounts last_totals{};
    std::map<Libraries::Net::OrbisNetId, Libraries::Net::TrafficCounts> last_by_socket;
    Libraries::Net::TrafficCounts totals{};
    std::optional<::Core::Net::P2P::LinkView> links;
    bool links_through_server = false;
    float sent_kbps = 0.0f;
    float received_kbps = 0.0f;
    float sent_pps = 0.0f;
    float received_pps = 0.0f;
    std::vector<Row> rows;

    // "TCP"/"UDP" (with " P2P"), or "" once the socket is closed.
    static std::string KindOf(Libraries::Net::OrbisNetId id) {
        ::Core::Net::SocketInfo info{};
        if (::Core::Net::SocketGetInfo(id, &info).error != ::Core::Net::Host::Error::Ok) {
            return {};
        }
        std::string kind = info.type == Libraries::Net::ORBIS_NET_SOCK_STREAM ? "TCP"
                           : info.type == Libraries::Net::ORBIS_NET_SOCK_DGRAM
                               ? "UDP"
                               : std::string{Libraries::Net::SocketTypeName(info.type)};
        if (info.p2p) {
            kind += " P2P";
        }
        return kind;
    }

    // What the socket talks to: the name the game gave it, else its connected address.
    static std::string PeerOf(Libraries::Net::OrbisNetId id) {
        ::Core::Net::SocketAttributes attributes{};
        if (::Core::Net::SocketGetAttributes(id, &attributes).error ==
                ::Core::Net::Host::Error::Ok &&
            attributes.name[0] != '\0') {
            return std::string{attributes.name.data(),
                               strnlen(attributes.name.data(), attributes.name.size())};
        }
        sockaddr_storage address{};
        socklen_t length = sizeof(address);
        if (::Core::Net::SocketGetPeerName(id, reinterpret_cast<sockaddr*>(&address), &length)
                    .error != ::Core::Net::Host::Error::Ok ||
            address.ss_family != AF_INET) {
            return {};
        }
        const auto* in = reinterpret_cast<const sockaddr_in*>(&address);
        const auto* ip = reinterpret_cast<const u8*>(&in->sin_addr);
        const auto* port = reinterpret_cast<const u8*>(&in->sin_port);
        return fmt::format("{}.{}.{}.{}:{}", ip[0], ip[1], ip[2], ip[3], port[0] << 8 | port[1]);
    }

    void Update() {
        const auto now = Clock::now();
        const float since = std::chrono::duration<float>(now - last_refresh).count();
        if (since < 1.0f) {
            return;
        }
        const bool first = last_refresh == Clock::time_point{};
        last_refresh = now;
        totals = Libraries::Net::TrafficTotals();
        // Direct links when players are connected to each other, otherwise via the game server.
        links = Libraries::Net::GetP2PLinks();
        links_through_server = false;
        if (EmulatorSettings.IsShowPingWeb() && (!links || links->peers.empty())) {
            if (const auto table = PortAccount::ServerPingTable()) {
                if (auto view = ViewThroughServer(*table)) {
                    links = std::move(view);
                    links_through_server = true;
                }
            }
        }
        const auto per_second = [since](u64 now_value, u64 before) {
            return now_value >= before ? float(now_value - before) / since : 0.0f;
        };
        if (!first) {
            sent_kbps = per_second(totals.sent_bytes, last_totals.sent_bytes) * 8.0f / 1000.0f;
            received_kbps =
                per_second(totals.received_bytes, last_totals.received_bytes) * 8.0f / 1000.0f;
            sent_pps = per_second(totals.sent_calls, last_totals.sent_calls);
            received_pps = per_second(totals.received_calls, last_totals.received_calls);
        }
        last_totals = totals;

        std::map<Libraries::Net::OrbisNetId, Libraries::Net::TrafficCounts> by_socket;
        for (const auto& s : Libraries::Net::TrafficBySocket()) {
            by_socket[s.id] = s.counts;
            const auto before = last_by_socket.find(s.id);
            const auto& b = before != last_by_socket.end() ? before->second : s.counts;
            const float sent_pps = per_second(s.counts.sent_calls, b.sent_calls);
            const float received_pps = per_second(s.counts.received_calls, b.received_calls);
            auto it = std::ranges::find(rows, s.id, &Row::id);
            if (it == rows.end()) {
                if (sent_pps <= 0.0f && received_pps <= 0.0f) {
                    continue;
                }
                rows.push_back(Row{.id = s.id});
                it = std::prev(rows.end());
            }
            it->sent_kbps = per_second(s.counts.sent_bytes, b.sent_bytes) * 8.0f / 1000.0f;
            it->received_kbps =
                per_second(s.counts.received_bytes, b.received_bytes) * 8.0f / 1000.0f;
            it->sent_pps = sent_pps;
            it->received_pps = received_pps;
            if (sent_pps > 0.0f || received_pps > 0.0f) {
                it->last_active = now;
                it->kind = KindOf(s.id);
                it->peer = !s.peers.empty() ? s.peers.front().substr(2) : PeerOf(s.id);
            }
        }
        last_by_socket = std::move(by_socket);
        std::erase_if(rows, [&](const Row& row) {
            return now - row.last_active > RowHold || KindOf(row.id).empty();
        });
        // Keep the busiest when there are too many; list in socket order so rows stay in place.
        if (rows.size() > MaxRows) {
            std::ranges::sort(
                rows, [](const Row& a, const Row& b) { return a.last_active > b.last_active; });
            rows.resize(MaxRows);
        }
        std::ranges::sort(rows, {}, &Row::id);
    }
};
NetReadout net_readout;

// NHLPORT_NET_OVERLAY=1 shows it without touching the saved setting (used by the unattended tests).
const bool net_overlay_from_env = [] {
    const char* v = std::getenv("NHLPORT_NET_OVERLAY");
    return v && *v == '1';
}();

// Players on a ring (this player at the top), the game server in the middle. Lines between
// players show their round trip; spokes show each player's round trip to the server.
void DrawPingWeb(const ::Core::Net::P2P::LinkView& view, bool through_server) {
    struct Node {
        u64 id;
        std::string label;
        std::optional<u32> server_ms;
    };
    std::vector<Node> nodes{{view.self_id,
                             view.self_name.empty() ? "You" : "You (" + view.self_name + ")",
                             view.self_server_rtt_ms}};
    for (const auto& peer : view.peers) {
        nodes.push_back({peer.id, peer.name.empty() ? "Player" : peer.name, peer.server_rtt_ms});
    }
    if (nodes.size() < 2) {
        TextDisabled("Ping web: waiting for other players.");
        return;
    }

    // Round trip between two players: the mean of what either side reports.
    const auto rtt_between = [&](size_t a, size_t b) -> std::optional<float> {
        float sum = 0.0f;
        int count = 0;
        const auto add_from = [&](const ::Core::Net::P2P::LinkPeer& reporter, u64 other) {
            for (const auto& [id, ms] : reporter.rtt_to) {
                if (id == other) {
                    sum += float(ms);
                    ++count;
                }
            }
        };
        for (size_t side = 0; side < 2; ++side) {
            const size_t from = side == 0 ? a : b;
            const size_t to = side == 0 ? b : a;
            if (from == 0) {
                if (const auto& rtt = view.peers[to - 1].rtt_ms) {
                    sum += *rtt;
                    ++count;
                }
            } else {
                add_from(view.peers[from - 1], nodes[to].id);
            }
        }
        return count ? std::optional<float>{sum / float(count)} : std::nullopt;
    };

    const float warn = float(::Core::Net::P2P::SlowLinkThresholdMs());
    const auto color_for = [warn](std::optional<float> ms) {
        if (!ms) {
            return IM_COL32(130, 130, 130, 220);
        }
        if (*ms < warn * 0.5f) {
            return IM_COL32(110, 195, 135, 255);
        }
        return *ms < warn ? IM_COL32(225, 185, 95, 255) : IM_COL32(230, 100, 90, 255);
    };
    const auto ms_text = [](std::optional<float> ms) {
        return ms ? fmt::format("{:.0f}", *ms) : std::string{"-"};
    };
    const auto short_name = [](const std::string& name) {
        constexpr size_t MaxName = 12;
        return name.size() <= MaxName ? name : name.substr(0, MaxName - 2) + "..";
    };
    std::vector<std::optional<float>> server_ms(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].server_ms) {
            server_ms[i] = float(*nodes[i].server_ms);
        }
    }
    // Through the server a player-to-player figure is just the sum of two spokes, so the web
    // draws the spokes and lists the sums underneath. Direct play draws the player links.
    const bool draw_server = through_server || std::ranges::any_of(server_ms, [](const auto& ms) {
                                 return ms.has_value();
                             });
    // Others' numbers only while the web stays readable; this player's always.
    const bool label_all = nodes.size() <= 4;

    ImDrawList* draw = GetWindowDrawList();
    const float text_h = GetTextLineHeight();
    const bool pair = nodes.size() == 2;
    constexpr float Width = 220.0f;
    const float height = pair ? text_h * 3.0f + 14.0f : 190.0f;
    const ImVec2 origin = GetCursorScreenPos();
    Dummy(ImVec2(Width, height));
    std::vector<ImVec2> at(nodes.size());
    ImVec2 center;
    if (pair) {
        // One row: you on the left, the other player on the right, the server between.
        const float y = origin.y + text_h + 8.0f;
        center = ImVec2(origin.x + Width * 0.5f, y);
        at[0] = ImVec2(origin.x + 24.0f, y);
        at[1] = ImVec2(origin.x + Width - 24.0f, y);
    } else {
        center = ImVec2(origin.x + Width * 0.5f, origin.y + height * 0.5f);
        const float radius = height * 0.5f - text_h - 8.0f;
        for (size_t i = 0; i < nodes.size(); ++i) {
            const float angle = -IM_PI * 0.5f + 2.0f * IM_PI * float(i) / float(nodes.size());
            at[i] =
                ImVec2(center.x + radius * std::cos(angle), center.y + radius * std::sin(angle));
        }
    }
    const auto text_at = [&](ImVec2 p, const std::string& text, ImU32 color) {
        const ImVec2 size = CalcTextSize(text.c_str());
        draw->AddText(ImVec2(std::round(p.x - size.x * 0.5f), std::round(p.y - size.y * 0.5f)),
                      color, text.c_str());
    };
    // A number beside the middle of a line, never on it: above for the row, outward on the ring.
    const auto number_on = [&](ImVec2 p, ImVec2 q, std::optional<float> ms) {
        const ImVec2 mid((p.x + q.x) * 0.5f, (p.y + q.y) * 0.5f);
        const float dx = q.x - p.x, dy = q.y - p.y;
        const float length = std::sqrt(dx * dx + dy * dy);
        if (length < 1.0f) {
            return;
        }
        ImVec2 normal(-dy / length, dx / length);
        const ImVec2 away = pair ? ImVec2(0.0f, -1.0f) : ImVec2(mid.x - center.x, mid.y - center.y);
        if (normal.x * away.x + normal.y * away.y < 0.0f) {
            normal = ImVec2(-normal.x, -normal.y);
        }
        const float gap = text_h * 0.5f + 3.0f;
        text_at(ImVec2(mid.x + normal.x * gap, mid.y + normal.y * gap), ms_text(ms), color_for(ms));
    };

    if (draw_server) {
        for (size_t i = 0; i < nodes.size(); ++i) {
            draw->AddLine(at[i], center, color_for(server_ms[i]), i == 0 ? 2.0f : 1.25f);
            if (i == 0 || label_all) {
                number_on(at[i], center, server_ms[i]);
            }
        }
    }
    if (!through_server) {
        for (size_t a = 0; a < nodes.size(); ++a) {
            for (size_t b = a + 1; b < nodes.size(); ++b) {
                const auto ms = rtt_between(a, b);
                draw->AddLine(at[a], at[b], color_for(ms), a == 0 ? 2.0f : 1.25f);
                if (a == 0 || label_all) {
                    number_on(at[a], at[b], ms);
                }
            }
        }
    }
    const ImU32 background = GetColorU32(ImGuiCol_WindowBg, 1.0f);
    const ImU32 dim = IM_COL32(150, 150, 150, 255);
    if (draw_server) {
        constexpr float Half = 4.5f;
        draw->AddQuadFilled(ImVec2(center.x, center.y - Half), ImVec2(center.x + Half, center.y),
                            ImVec2(center.x, center.y + Half), ImVec2(center.x - Half, center.y),
                            IM_COL32(150, 165, 200, 255));
        text_at(ImVec2(center.x, center.y + text_h * 0.5f + 6.0f), "server", dim);
    }
    for (size_t i = 0; i < nodes.size(); ++i) {
        draw->AddCircleFilled(at[i], 5.0f, background);
        draw->AddCircle(at[i], 5.0f, i == 0 ? IM_COL32(245, 245, 245, 255) : dim, 0, 1.5f);
        const float side = pair || at[i].y >= center.y ? 1.0f : -1.0f;
        text_at(ImVec2(at[i].x, at[i].y + side * (text_h * 0.5f + 7.0f)),
                i == 0 ? std::string{"You"} : short_name(nodes[i].label),
                i == 0 ? IM_COL32(245, 245, 245, 255) : IM_COL32(200, 200, 200, 255));
    }
    if (through_server) {
        for (size_t j = 1; j < nodes.size(); ++j) {
            const auto ms = rtt_between(0, j);
            TextDisabled("You to %s", short_name(nodes[j].label).c_str());
            SameLine(150.0f);
            TextColored(ColorConvertU32ToFloat4(color_for(ms)), "%s ms", ms_text(ms).c_str());
        }
    }
    TextDisabled(through_server ? "Round trip in ms, through the server"
                                : "Round trip in ms, direct");
}

void DrawNetworkOverlay() {
    auto& n = net_readout;
    n.Update();
    const bool web = EmulatorSettings.IsShowPingWeb();
    const bool compact = web && EmulatorSettings.IsNetworkOverlayCompact();
    // The window only grows (per layout), so rows coming and going never make it jump.
    static ImVec2 grown{};
    static bool grown_compact = false;
    if (grown_compact != compact) {
        grown = {};
        grown_compact = compact;
    }
    SetNextWindowPos(ImVec2(10.0f, 40.0f), ImGuiCond_FirstUseEver);
    SetNextWindowBgAlpha(0.6f);
    SetNextWindowSizeConstraints(grown, ImVec2(FLT_MAX, FLT_MAX));
    if (Begin("Network", nullptr,
              ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration |
                  ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking |
                  ImGuiWindowFlags_NoFocusOnAppearing)) {
        KeepWindowInside();
        if (!compact) {
            Text("Up   %6.1f kbit/s %4.0f pkt/s", n.sent_kbps, n.sent_pps);
            Text("Down %6.1f kbit/s %4.0f pkt/s", n.received_kbps, n.received_pps);
            TextDisabled("Total %.2f MB up, %.2f MB down", double(n.totals.sent_bytes) / 1e6,
                         double(n.totals.received_bytes) / 1e6);
        }
        // The web sits above the socket list, so the list changing never moves it.
        if (web) {
            if (!compact) {
                Separator();
            }
            if (n.links) {
                DrawPingWeb(*n.links, n.links_through_server);
            } else {
                // Needs players connected directly, or a sign-in to a server with a ping table.
                TextDisabled("Ping web: waiting for players");
            }
        }
        if (!compact && !n.rows.empty()) {
            Separator();
            constexpr ImGuiTableFlags Flags = ImGuiTableFlags_SizingFixedFit;
            if (BeginTable("sockets", 3, Flags)) {
                TableSetupColumn("Socket", ImGuiTableColumnFlags_WidthFixed, 170.0f);
                TableSetupColumn("Up", ImGuiTableColumnFlags_WidthFixed, 44.0f);
                TableSetupColumn("Down", ImGuiTableColumnFlags_WidthFixed, 44.0f);
                TableNextRow();
                TableNextColumn();
                TextDisabled("Socket (kbit/s)");
                TableNextColumn();
                TextDisabled("up");
                TableNextColumn();
                TextDisabled("down");
                for (const auto& row : n.rows) {
                    // Rows that were quiet this second stay listed, greyed out.
                    const bool quiet = row.sent_pps <= 0.0f && row.received_pps <= 0.0f;
                    const ImVec4 color =
                        GetStyleColorVec4(quiet ? ImGuiCol_TextDisabled : ImGuiCol_Text);
                    TableNextRow();
                    TableNextColumn();
                    TextColored(color, "%s %s", row.kind.c_str(),
                                row.peer.empty() ? fmt::format("#{}", row.id).c_str()
                                                 : row.peer.c_str());
                    TableNextColumn();
                    TextColored(color, "%5.1f", row.sent_kbps);
                    TableNextColumn();
                    TextColored(color, "%5.1f", row.received_kbps);
                }
                EndTable();
            }
        }
        const ImVec2 size = GetWindowSize();
        grown = ImVec2(std::max(grown.x, size.x), std::max(grown.y, size.y));
    }
    End();
}

// Where online play goes and whether it is on (PortAccount, saved in account.json at once).
void DrawOnlineServer() {
    static char address[256];
    static std::string shown; // the saved address the field was last filled from
    static std::string problem;
    static bool first = true;
    const ImVec4 amber(1.0f, 0.8f, 0.2f, 1.0f);
    const ImVec4 red(1.0f, 0.45f, 0.35f, 1.0f);

    auto o = PortAccount::GetOnlineSettings();
    const auto fill = [&] {
        shown = o.server;
        std::snprintf(address, sizeof(address), "%s", o.server.c_str());
    };
    if (first || (o.server != shown && shown == address)) {
        first = false;
        fill();
    }
    const auto save_address = [&] {
        problem = PortAccount::SetOnlineServer(address);
        if (problem.empty()) {
            o = PortAccount::GetOnlineSettings();
            fill();
        }
    };

    SeparatorText("Online server");
    BeginDisabled(o.signed_in || o.busy);
    SetNextItemWidth(260.0f);
    if (InputTextWithHint("##server_address", "IP address or name from the server's owner",
                          address, sizeof(address), ImGuiInputTextFlags_EnterReturnsTrue)) {
        save_address();
    }
    if (IsItemEdited()) {
        problem.clear();
    }
    const bool unsaved = o.server != address;
    SameLine();
    BeginDisabled(!unsaved);
    if (Button("Save address")) {
        save_address();
    }
    EndDisabled();
    EndDisabled();
    if (o.signed_in) {
        TextDisabled("Sign out on the account page to change the server.");
    } else if (!problem.empty()) {
        PushStyleColor(ImGuiCol_Text, red);
        TextWrapped("%s", problem.c_str());
        PopStyleColor();
    } else if (unsaved) {
        TextDisabled("Not saved yet. Press Enter or Save address.");
    } else if (o.server.empty()) {
        TextDisabled("No server. Add :port only if the owner gave you one.");
    } else {
        TextDisabled("Saved.");
    }

    bool online = o.play_online;
    if (Checkbox("Play online", &online)) {
        // Ticked with an address typed but not saved yet: save it first.
        if (online && o.server != address && !o.signed_in && !o.busy) {
            save_address();
        } else {
            problem.clear();
        }
        if (problem.empty()) {
            problem = PortAccount::SetPlayOnline(online);
        }
        o = PortAccount::GetOnlineSettings();
    }
    if (o.from_env) {
        TextDisabled("This run is %s because NHLPORT_NET_TRACE is set.",
                     o.online_now ? "online" : "offline");
    }
    if (!o.env_server.empty()) {
        TextDisabled("This run uses %s, set by an environment variable.", o.env_server.c_str());
    }
    static bool restart_failed = false;
    if (o.restart_needed) {
        PushStyleColor(ImGuiCol_Text, amber);
        TextWrapped("%s", o.online_now
                              ? "The game is online until you restart it."
                              : "Restart the game to go online. A sign-in page opens then.");
        PopStyleColor();
        if (o.can_restart) {
            if (Button("Restart the game now")) {
                restart_failed = !PortAccount::RestartForOnlineSetting();
            }
            SameLine();
            TextDisabled("Finish and save what you are playing first.");
        } else {
            TextDisabled("Close the game and start it again.");
        }
        if (restart_failed) {
            TextColored(red, "It could not restart by itself. Close it and start it again.");
        }
    } else if (!o.from_env) {
        TextDisabled(o.online_now ? "The game is in online mode. Sign in on the Account tab."
                                  : "Off: the game plays offline and contacts no server.");
    }
}

void DrawNetworkTab() {
    DrawOnlineServer();

    SeparatorText("Overlay (applies immediately)");
    bool show = EmulatorSettings.IsShowNetworkOverlay();
    if (Checkbox("Show network statistics during games", &show)) {
        EmulatorSettings.SetShowNetworkOverlay(show);
    }
    TextDisabled("Upload and download rate, packets per second, and the active sockets.");
    TextDisabled("Each socket shows what it talks to; one quiet for 30 s drops off the list.");

    SeparatorText("Ping web");
    BeginDisabled(!show);
    bool web = EmulatorSettings.IsShowPingWeb();
    if (Checkbox("Show the ping web", &web)) {
        EmulatorSettings.SetShowPingWeb(web);
    }
    BeginDisabled(!web);
    bool compact = EmulatorSettings.IsNetworkOverlayCompact();
    if (Checkbox("Compact: ping web only", &compact)) {
        EmulatorSettings.SetNetworkOverlayCompact(compact);
    }
    EndDisabled();
    EndDisabled();
    int slow_ms = EmulatorSettings.GetSlowLinkMs();
    if (SliderInt("Slow link (ms)", &slow_ms, 40, 400)) {
        EmulatorSettings.SetSlowLinkMs(slow_ms);
    }
    TextDisabled("Round trips between all players and to the game server.");
    TextDisabled("At or above the slow mark a line turns red and dashed, and the log notes it.");
}

void DrawAutopilotTab() {
    // Test autopilot (NHLPORT_AUTOPILOT sets the start values).
    SeparatorText("Test autopilot");
    bool autopilot = Libraries::Pad::AutopilotEnabled();
    if (Checkbox("Autopilot", &autopilot)) {
        Libraries::Pad::SetAutopilotEnabled(autopilot);
    }
    BeginDisabled(!autopilot);
    static constexpr std::array<const char*, 3> autopilot_modes = {"Menus only", "In-game only",
                                                                   "Menus and in-game"};
    int autopilot_mode = static_cast<int>(Libraries::Pad::GetAutopilotMode());
    if (Combo("Autopilot acts in", &autopilot_mode, autopilot_modes.data(),
              int(autopilot_modes.size()))) {
        Libraries::Pad::SetAutopilotMode(static_cast<Libraries::Pad::AutopilotMode>(autopilot_mode));
    }
    EndDisabled();
    TextDisabled("Menus: taps Cross. In a match: skates toward the net and shoots.");
    TextDisabled("The game is now %s.",
                 Libraries::Pad::AutopilotInMatch() ? "in a match" : "in menus");
    if (const int left = Libraries::Pad::AutopilotYieldSecondsLeft(); autopilot && left > 0) {
        TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f),
                    "Paused: your controller is in use (resumes %d s after you stop).", left);
    } else {
        TextDisabled("Using your controller pauses it for 30 s.");
    }
}

void DrawPerformancePanel() {
    auto& r = perf_readout;
    r.Update();

    SetNextWindowPos(ImVec2(20.0f, 20.0f), ImGuiCond_FirstUseEver);
    SetNextWindowSize(ImVec2(470.0f, 0.0f), ImGuiCond_FirstUseEver);
    if (!Begin("Settings  (Home to close)", &show_perf_panel,
               ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking |
                   ImGuiWindowFlags_NoNav)) {
        End();
        return;
    }

    if (BeginTabBar("##settings_tabs")) {
        if (BeginTabItem("Graphics")) {
            DrawGraphicsTab();
            EndTabItem();
        }
        if (BeginTabItem("Audio")) {
            DrawAudioTab();
            EndTabItem();
        }
        if (BeginTabItem("Account")) {
            DrawAccountTab();
            EndTabItem();
        }
        if (BeginTabItem("Network", nullptr,
                         std::exchange(select_network_tab, false) ? ImGuiTabItemFlags_SetSelected
                                                                  : ImGuiTabItemFlags_None)) {
            DrawNetworkTab();
            EndTabItem();
        }
        if (BeginTabItem("Autopilot")) {
            DrawAutopilotTab();
            EndTabItem();
        }
        EndTabBar();
    }

    // ---- Saving (all tabs) ----
    Separator();
    if (settings_save_failed) {
        TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "Could not save the settings file; retrying.");
    } else if (const auto owner = EmulatorSettings.PanelSettingsAccount(); owner.empty()) {
        TextDisabled("Changes save as you make them, for this PC. Autopilot is never saved.");
    } else {
        TextDisabled("Changes save as you make them, for %s. Autopilot is never saved.",
                     owner.c_str());
    }
    End();
}

// Puts the settings an account switch brought into effect. Mute, volume and the 30 fps choice are
// read all the time; resolution and graphics card wait for the next start.
void ApplySwitchedSettings(const nlohmann::json& before, const nlohmann::json& now) {
    const auto changed = [&](const char* key) { return before[key] != now[key]; };
    presenter->ApplyFsrSettings();
    presenter->ApplyGamma();
    if (changed("show_fps_counter")) {
        show_simple_fps = EmulatorSettings.IsShowFpsCounter();
        visibility_toggled = true;
    }
    if (changed("present_mode")) {
        presenter->RequestPresentModeReload();
    }
    if (changed("sdl_main_output_device") &&
        EmulatorSettings.GetAudioBackend() == AudioBackend::SDL) {
        Libraries::AudioOut::ReopenSdlOutputDevices();
    }
    const auto push = [](u32 type) {
        SDL_Event event;
        SDL_memset(&event, 0, sizeof(event));
        event.type = type;
        SDL_PushEvent(&event);
    };
    if (changed("full_screen")) {
        push(SDL_EVENT_TOGGLE_FULLSCREEN);
    }
    if (changed("full_screen_display")) {
        push(SDL_EVENT_APPLY_FULLSCREEN_DISPLAY);
    }
}

// Once per frame, panel open or not: hotkeys change settings too.
void KeepSettings() {
    static double next_owner_check = 0.0;
    static double next_save_try = 0.0;
    const double now = GetTime();
    const bool dragging = IsAnyItemActive(); // a slider saves when it is let go
    if (now >= next_save_try && !dragging && EmulatorSettings.PanelSettingsChanged()) {
        settings_save_failed = !EmulatorSettings.SavePanelSettings();
        next_save_try = settings_save_failed ? now + 2.0 : 0.0;
    }
    if (now >= next_owner_check && !dragging) {
        next_owner_check = now + 0.25;
        if (const auto owner = PortAccount::SettingsOwner();
            owner != EmulatorSettings.PanelSettingsAccount()) {
            const auto before = EmulatorSettings.PanelSettings();
            EmulatorSettings.UsePanelSettingsOf(owner);
            ApplySwitchedSettings(before, EmulatorSettings.PanelSettings());
        }
    }
}
} // namespace

static bool PerfPanelOpen() {
    return show_perf_panel;
}

void L::Draw() {
    const auto io = GetIO();
    KeepSettings();
    PushID("DevtoolsLayer");

    if (!DebugState.IsGuestThreadsPaused()) {
        const auto fn = DebugState.flip_frame_count.load();
        frame_graph.AddFrame(fn, DebugState.FrameDeltaTime);
    }

    if (IsKeyPressed(ImGuiKey_F10, false)) {
        if (io.KeyCtrl) {
            DebugState.IsShowingDebugMenuBar() ^= true;
        }
        visibility_toggled = true;
    }

    if (IsKeyPressed(ImGuiKey_F9, false)) {
        if (io.KeyCtrl && io.KeyAlt) {
            if (!DebugState.ShouldPauseInSubmit()) {
                DebugState.RequestFrameDump(dump_frame_count);
            }
        }
    }

    if (DebugState.IsGuestThreadsPaused()) {
        ImVec2 pos = ImVec2(10, 10);
        ImU32 color = IM_COL32(255, 255, 255, 255);
        ImGui::GetForegroundDrawList()->AddText(pos, color, "Emulation Paused");
    }

    if (show_simple_fps) {
        if (Begin("Video Info", nullptr,
                  ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration |
                      ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking)) {
            if (const float width = GetIO().DisplaySize.x; width != fps_anchor_width) {
                visibility_toggled |= GetWindowPos().x + GetCurrentWindowRead()->SizeFull.x >=
                                      fps_anchor_width - 1.0f;
                fps_anchor_width = width;
            }
            // Set window position to top left if it was toggled on
            if (visibility_toggled) {
                SetWindowPos("Video Info", {999999.0f, 0.0f}, ImGuiCond_Always);
                visibility_toggled = false;
            }
            if (BeginPopupContextWindow()) {
#define M(label, value)                                                                            \
    if (MenuItem(label, nullptr, fps_scale == value))                                              \
    fps_scale = value
                M("0.5x", 0.5f);
                M("1.0x", 1.0f);
                M("1.5x", 1.5f);
                M("2.0x", 2.0f);
                M("2.5x", 2.5f);
                EndPopup();
#undef M
            }
            KeepWindowInside();
            SetWindowFontScale(fps_scale);
            DrawSimple();
        }
        End();
    }

    ::Core::Net::P2P::SetSlowLinkThresholdMs(
        static_cast<u32>(std::max(EmulatorSettings.GetSlowLinkMs(), 1)));
    if (net_overlay_from_env || EmulatorSettings.IsShowNetworkOverlay()) {
        DrawNetworkOverlay();
    }

    // Home also moves to the start of a text field: not a close key while typing in one.
    if (IsKeyPressed(ImGuiKey_Home, false) && !io.WantTextInput) {
        show_perf_panel ^= true;
    }
    if (PortAccount::TakeNetworkTabRequest()) {
        show_perf_panel = true;
        select_network_tab = true;
    }
    if (show_perf_panel) {
        DrawPerformancePanel();
    }
    if (PortAccount::ShouldOpenAtStart()) {
        show_account_window = true;
    }
    if (show_account_window) {
        PortAccount::DrawWindow(&show_account_window);
    }

    if (DebugState.IsShowingDebugMenuBar()) {
        PushFont(io.Fonts->Fonts[IMGUI_FONT_MONO]);
        PushID("DevtoolsLayer");
        DrawAdvanced();
        PopID();
        PopFont();
    }

    if (show_quit_window) {
        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

        if (Begin("Quit Notification", nullptr,
                  ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration |
                      ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking)) {
            SetWindowFontScale(1.5f);
            Overlay::TextCentered("Are you sure you want to quit?");
            NewLine();
            Text("Press Escape or Circle/B button to cancel");
            Text("Press Enter or Cross/A button to quit");

            if (IsKeyPressed(ImGuiKey_Escape, false) ||
                (IsKeyPressed(ImGuiKey_GamepadFaceRight, false))) {
                show_quit_window = false;
            }

            if (IsKeyPressed(ImGuiKey_Enter, false) ||
                (IsKeyPressed(ImGuiKey_GamepadFaceDown, false))) {
                SDL_Event event;
                SDL_memset(&event, 0, sizeof(event));
                event.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&event);
            }
        }
        End();
    }

    if (show_volume) {
        float current_time = ImGui::GetTime();

        // Show volume for 3 seconds
        if (current_time - volume_start_time >= 3.0) {
            show_volume = false;
        } else {
            SetNextWindowPos(ImVec2(ImGui::GetMainViewport()->WorkPos.x +
                                        ImGui::GetMainViewport()->WorkSize.x - 10,
                                    ImGui::GetMainViewport()->WorkPos.y + 10),
                             ImGuiCond_Always, ImVec2(1.0f, 0.0f));

            if (ImGui::Begin("Volume Window", &show_volume,
                             ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration |
                                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking)) {
                Text("Volume: %d", EmulatorSettings.GetVolumeSlider());
            }
            End();
        }
    }

    PopID();
}

namespace Overlay {

void TextCentered(const std::string& text) {
    float window_width = GetContentRegionAvail().x;
    float text_width = CalcTextSize(text.c_str()).x;
    float text_indentation = (window_width - text_width) * 0.5f;

    SetCursorPosX(text_indentation);
    Text("%s", text.c_str());
}

void ToggleSimpleFps() {
    show_simple_fps = !show_simple_fps;
    EmulatorSettings.SetShowFpsCounter(show_simple_fps);
    visibility_toggled = true;
}

void SetSimpleFps(bool enabled) {
    show_simple_fps = enabled;
    visibility_toggled = true;
}

void ToggleQuitWindow() {
    show_quit_window = !show_quit_window;
}

void ShowVolume() {
    volume_start_time = ImGui::GetTime();
    show_volume = true;
}

} // namespace Overlay
