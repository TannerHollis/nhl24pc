// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/loading_screen.h"

#ifdef _WIN32
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>
#include <fmt/format.h>

#include "common/logging/log.h"

#include <windows.h>
#endif

namespace Core::LoadingScreen {

#ifdef _WIN32

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto FrameTime = std::chrono::milliseconds(16);
constexpr auto LongWait = std::chrono::seconds(10);
constexpr u32 BarBack = 0x00273243;
constexpr u32 BarFill = 0x00FF7A1A;

struct Screen {
    std::thread::id thread;
    HWND window = nullptr;
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ old_bitmap = nullptr;
    HFONT title_font = nullptr;
    HFONT text_font = nullptr;
    HFONT hint_font = nullptr;
    u32* pixels = nullptr;
    std::vector<u32> background;
    int width = 0;
    int height = 0;

    std::string text = "Starting...";
    u32 done = 0;
    u32 total = 0;
    bool show_count = false;
    Clock::time_point started;
    Clock::time_point part_started;
    Clock::time_point last_frame;
};

Screen screen;

bool IsOpen() {
    return screen.window != nullptr && std::this_thread::get_id() == screen.thread;
}

void FreeBitmap() {
    if (screen.dc == nullptr) {
        return;
    }
    SelectObject(screen.dc, screen.old_bitmap);
    SelectObject(screen.dc, GetStockObject(SYSTEM_FONT));
    DeleteObject(screen.bitmap);
    DeleteObject(screen.title_font);
    DeleteObject(screen.text_font);
    DeleteObject(screen.hint_font);
    DeleteDC(screen.dc);
    screen.dc = nullptr;
    screen.pixels = nullptr;
    screen.width = screen.height = 0;
}

HFONT MakeFont(int height, int weight) {
    return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                       DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

void FillBackground() {
    screen.background.resize(size_t(screen.width) * screen.height);
    for (int y = 0; y < screen.height; ++y) {
        const float t = float(y) / screen.height;
        const u32 r = u32(10 + 12 * t);
        const u32 g = u32(16 + 20 * t);
        const u32 b = u32(26 + 34 * t);
        std::fill_n(screen.background.begin() + size_t(y) * screen.width, screen.width,
                    r << 16 | g << 8 | b);
    }
}

bool PrepareBitmap() {
    RECT area{};
    if (!GetClientRect(screen.window, &area) || area.right <= 0 || area.bottom <= 0) {
        return false;
    }
    if (screen.pixels != nullptr && area.right == screen.width && area.bottom == screen.height) {
        return true;
    }
    FreeBitmap();
    BITMAPINFO info{};
    info.bmiHeader = {.biSize = sizeof(BITMAPINFOHEADER),
                      .biWidth = area.right,
                      .biHeight = -area.bottom,
                      .biPlanes = 1,
                      .biBitCount = 32,
                      .biCompression = BI_RGB};
    void* bits = nullptr;
    const HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr) {
        return false;
    }
    const HDC dc = CreateCompatibleDC(nullptr);
    if (dc == nullptr) {
        DeleteObject(bitmap);
        return false;
    }
    screen.dc = dc;
    screen.bitmap = bitmap;
    screen.old_bitmap = SelectObject(dc, bitmap);
    screen.pixels = static_cast<u32*>(bits);
    screen.width = area.right;
    screen.height = area.bottom;
    screen.title_font = MakeFont(std::max(screen.height / 12, 24), FW_SEMIBOLD);
    screen.text_font = MakeFont(std::max(screen.height / 30, 14), FW_NORMAL);
    screen.hint_font = MakeFont(std::max(screen.height / 42, 12), FW_NORMAL);
    SetBkMode(dc, TRANSPARENT);
    FillBackground();
    return true;
}

void DrawBox(int left, int top, int right, int bottom, u32 color) {
    left = std::clamp(left, 0, screen.width);
    right = std::clamp(right, 0, screen.width);
    top = std::clamp(top, 0, screen.height);
    bottom = std::clamp(bottom, 0, screen.height);
    for (int y = top; y < bottom && left < right; ++y) {
        std::fill_n(screen.pixels + size_t(y) * screen.width + left, right - left, color);
    }
}

void DrawLine(HFONT font, float center_y, COLORREF color, std::string_view text) {
    const std::wstring wide(text.begin(), text.end());
    const int middle = int(screen.height * center_y);
    RECT box{0, middle - screen.height / 8, screen.width, middle + screen.height / 8};
    SelectObject(screen.dc, font);
    SetTextColor(screen.dc, color);
    DrawTextW(screen.dc, wide.c_str(), int(wide.size()), &box,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

void DrawBar(Clock::time_point now) {
    const int width = screen.width * 2 / 5;
    const int left = (screen.width - width) / 2;
    const int top = screen.height * 62 / 100;
    const int bottom = top + std::max(screen.height / 120, 4);
    DrawBox(left, top, left + width, bottom, BarBack);
    const float seconds = std::chrono::duration<float>(now - screen.started).count();
    if (screen.total > 0) {
        const int filled = int(u64(width) * std::min(screen.done, screen.total) / screen.total);
        DrawBox(left, top, left + filled, bottom, BarFill);
    }
    const int glow = width / 6;
    const int glow_left = left - glow + int((width + glow) * std::fmod(seconds / 1.6f, 1.0f));
    DrawBox(std::max(glow_left, left), top, std::min(glow_left + glow, left + width), bottom,
            screen.total > 0 ? 0x00FFB07A : BarFill);
}

void Draw(Clock::time_point now) {
    if (!PrepareBitmap()) {
        return;
    }
    GdiFlush();
    std::copy(screen.background.begin(), screen.background.end(), screen.pixels);
    DrawBar(now);
    DrawLine(screen.title_font, 0.42f, RGB(255, 255, 255), "NHL24 PC");
    DrawLine(screen.text_font, 0.56f, RGB(225, 230, 240),
             screen.show_count ? fmt::format("{}: {} of {}", screen.text, screen.done, screen.total)
                               : screen.text);
    if (screen.show_count && now - screen.part_started > LongWait) {
        DrawLine(screen.hint_font, 0.69f, RGB(150, 162, 180),
                 "This can take a few minutes after an update.");
    }
    GdiFlush();
    if (const HDC target = GetDC(screen.window)) {
        BitBlt(target, 0, 0, screen.width, screen.height, screen.dc, 0, 0, SRCCOPY);
        ReleaseDC(screen.window, target);
    }
}

void Update(bool force) {
    const auto now = Clock::now();
    if (!force && now - screen.last_frame < FrameTime) {
        return;
    }
    SDL_PumpEvents();
    if (SDL_HasEvent(SDL_EVENT_QUIT)) {
        LOG_INFO(Frontend, "Closed while loading");
        Common::Log::Flush();
        // Not quick_exit: its handlers save the play time, which has not started yet.
        std::_Exit(0);
    }
    Draw(now);
    screen.last_frame = Clock::now();
}

} // namespace

void Open(SDL_Window* window) {
    screen.window = static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    screen.thread = std::this_thread::get_id();
    screen.started = Clock::now();
    if (IsOpen()) {
        Update(true);
    }
}

void Begin(std::string_view text, u32 total, bool show_count) {
    if (!IsOpen()) {
        return;
    }
    screen.text = text;
    screen.done = 0;
    screen.total = total;
    screen.show_count = show_count && total > 0;
    screen.part_started = Clock::now();
    LOG_INFO(Frontend, "Loading screen: {} ({} steps) at {:.1f} s", text, total,
             std::chrono::duration<float>(screen.part_started - screen.started).count());
    Update(true);
}

void Step(u32 done) {
    if (IsOpen()) {
        screen.done = done;
        Update(false);
    }
}

void Close() {
    if (!IsOpen()) {
        return;
    }
    LOG_INFO(Frontend, "Loading screen: closed at {:.1f} s",
             std::chrono::duration<float>(Clock::now() - screen.started).count());
    screen.text = "Starting NHL 24...";
    screen.done = screen.total = 0;
    screen.show_count = false;
    Update(true);
    FreeBitmap();
    screen.background = {};
    screen.window = nullptr;
}

#else

void Open(SDL_Window*) {}
void Begin(std::string_view, u32, bool) {}
void Step(u32) {}
void Close() {}

#endif

} // namespace Core::LoadingScreen
