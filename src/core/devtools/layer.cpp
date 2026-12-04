// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "layer.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_events.h>
#include <imgui.h>

#include "SDL3/SDL_log.h"
#include "common/singleton.h"
#include "common/types.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/libraries/audio/audioout_backend.h"
#include "core/libraries/np/port_account.h"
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

#include <array>
#include <chrono>
#include <cstdlib>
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
            auto& pp_settings = presenter->GetPPSettingsRef();
            if (BeginMenu("Brightness")) {
                SliderFloat("Gamma", &pp_settings.gamma, 0.1f, 2.0f);
                ImGui::EndMenu();
            }
            if (BeginMenu("FSR")) {
                auto& fsr = presenter->GetFsrSettingsRef();
                Checkbox("FSR Enabled", &fsr.enable);
                BeginDisabled(!fsr.enable);
                {
                    Checkbox("RCAS", &fsr.use_rcas);
                    BeginDisabled(!fsr.use_rcas);
                    {
                        SliderFloat("RCAS Attenuation", &fsr.rcas_attenuation, 0.0, 3.0);
                    }
                    EndDisabled();
                }
                EndDisabled();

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

void DrawRestartNote(bool changed) {
    if (changed) {
        TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "Save, then restart the game to use it.");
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
    Checkbox("FSR upscaling", &fsr.enable);
    BeginDisabled(!fsr.enable);
    Checkbox("FSR sharpening (RCAS)", &fsr.use_rcas);
    BeginDisabled(!fsr.use_rcas);
    SliderFloat("Sharpening attenuation", &fsr.rcas_attenuation, 0.0f, 3.0f, "%.2f");
    EndDisabled();
    EndDisabled();

    auto& pp = presenter->GetPPSettingsRef();
    SliderFloat("Gamma", &pp.gamma, 0.1f, 2.0f, "%.2f");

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
    static int res_index = -1;
    static u32 start_w = cur_w;
    static u32 start_h = cur_h;
    if (res_index < 0) {
        res_index = 0;
        for (int i = 0; i < int(resolution_choices.size()); ++i) {
            if (resolution_choices[i].width == cur_w && resolution_choices[i].height == cur_h) {
                res_index = i;
            }
        }
    }
    if (BeginCombo("Internal resolution", resolution_choices[res_index].label)) {
        for (int i = 0; i < int(resolution_choices.size()); ++i) {
            if (Selectable(resolution_choices[i].label, i == res_index)) {
                res_index = i;
                EmulatorSettings.SetInternalScreenWidth(resolution_choices[i].width);
                EmulatorSettings.SetInternalScreenHeight(resolution_choices[i].height);
            }
        }
        EndCombo();
    }
    Text("Running at %u x %u.", start_w, start_h);
    DrawRestartNote(cur_w != start_w || cur_h != start_h);

    // GPU (Vulkan physical device). The list and the running one are read once.
    static std::vector<std::string> gpu_names;
    static int running_gpu = -1;
    static const s32 start_gpu_id = EmulatorSettings.GetGpuId();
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
    TextDisabled("Switches at once. Save as default to keep it after a restart.");
}

void DrawAccountTab() {
    SeparatorText("Online account");
    TextUnformatted(PortAccount::StatusLine().c_str());
    if (Button("Open account page")) {
        show_account_window = true;
    }
    TextDisabled("Sign in, create an account or sign out there.");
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
        if (BeginTabItem("Autopilot")) {
            DrawAutopilotTab();
            EndTabItem();
        }
        EndTabBar();
    }

    // ---- Save (all tabs) ----
    Separator();
    static float saved_at = -10.0f;
    static bool save_ok = true;
    if (Button("Save as default")) {
        auto& fsr = presenter->GetFsrSettingsRef();
        EmulatorSettings.SetFsrEnabled(fsr.enable);
        EmulatorSettings.SetRcasEnabled(fsr.use_rcas);
        EmulatorSettings.SetRcasAttenuation(static_cast<int>(fsr.rcas_attenuation * 1000));
        save_ok = EmulatorSettings.Save();
        saved_at = static_cast<float>(GetTime());
    }
    SameLine();
    if (GetTime() - saved_at < 3.0f) {
        TextUnformatted(save_ok ? "Saved." : "Could not save the settings file.");
    } else {
        TextDisabled("Changes last until you quit unless saved.");
    }
    End();
}
} // namespace

static bool PerfPanelOpen() {
    return show_perf_panel;
}

void L::Draw() {
    const auto io = GetIO();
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

    if (IsKeyPressed(ImGuiKey_Home, false)) {
        show_perf_panel ^= true;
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
