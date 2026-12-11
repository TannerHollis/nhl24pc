// SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// NHL port diagnostics: a sampling profiler for one thread (the GPU command processor).
// Opt-in with NHLPORT_SAMPLER=1 (optional NHLPORT_SAMPLER_US=<period in microseconds>).
// Every period the target thread is suspended, its call stack is unwound, and the sample
// is counted. Every 10 seconds the totals are written to <user>/log/nhl24_samples.txt as
//   <count>;<module>+<rva of the innermost frame>;<rva of each emulator frame, innermost first>
// so a script can add them up per function and per module.

#include "video_core/amdgpu/gpu_sampler.h"

#ifdef _WIN32

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <windows.h>
#include "common/path_util.h"

namespace NhlSampler {
namespace {

constexpr int MaxFrames = 10; // innermost frame + up to 9 emulator frames
using Stack = std::array<DWORD64, MaxFrames>;

DWORD64 exe_lo = 0;
DWORD64 exe_hi = 0;

// Runs while the target is suspended: no allocation, no locks the target could hold.
int Unwind(CONTEXT ctx, Stack& out) {
    int n = 0;
    __try {
        for (int depth = 0; depth < 96 && n < MaxFrames; ++depth) {
            const DWORD64 pc = ctx.Rip;
            if (pc < 0x10000) {
                break;
            }
            if (depth == 0 || (pc >= exe_lo && pc < exe_hi)) {
                out[n++] = pc;
            }
            DWORD64 base = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(pc, &base, nullptr);
            if (!fn) {
                ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
                ctx.Rsp += 8;
            } else {
                PVOID handler_data = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, pc, fn, &ctx, &handler_data,
                                 &establisher, nullptr);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

std::string ModuleOf(DWORD64 pc, DWORD64& rva) {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(pc), &mod) ||
        !mod) {
        rva = pc;
        return "?";
    }
    rva = pc - reinterpret_cast<DWORD64>(mod);
    char path[MAX_PATH] = {};
    GetModuleFileNameA(mod, path, MAX_PATH);
    const char* name = std::strrchr(path, '\\');
    return name ? name + 1 : path;
}

void Run(HANDLE thread, int period_us) {
    const HMODULE exe = GetModuleHandleW(nullptr);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const char*>(exe) + dos->e_lfanew);
    exe_lo = reinterpret_cast<DWORD64>(exe);
    exe_hi = exe_lo + nt->OptionalHeader.SizeOfImage;

    const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "nhl24_samples.txt";
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*HIGH_RESOLUTION*/,
                                          TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    due.QuadPart = -10LL * period_us;

    std::map<Stack, unsigned> counts;
    unsigned long long total = 0;
    ULONGLONG last_dump = GetTickCount64();
    for (;;) {
        if (timer) {
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, INFINITE);
        } else {
            Sleep(1);
        }
        Stack stack{};
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
            break;
        }
        int n = 0;
        if (GetThreadContext(thread, &ctx)) {
            n = Unwind(ctx, stack);
        }
        ResumeThread(thread);
        if (n > 0) {
            ++counts[stack];
            ++total;
        }
        const ULONGLONG now = GetTickCount64();
        if (now - last_dump >= 10000) {
            last_dump = now;
            if (FILE* f = _wfopen(path.c_str(), L"w")) {
                std::fprintf(f, "# samples %llu period_us %d exe_size %llu\n", total, period_us,
                             static_cast<unsigned long long>(exe_hi - exe_lo));
                for (const auto& [st, count] : counts) {
                    DWORD64 rva = 0;
                    const std::string mod = ModuleOf(st[0], rva);
                    std::fprintf(f, "%u;%s+%llx", count, mod.c_str(),
                                 static_cast<unsigned long long>(rva));
                    for (int i = 1; i < MaxFrames; ++i) {
                        if (!st[i]) {
                            break;
                        }
                        std::fprintf(f, ";%llx", static_cast<unsigned long long>(st[i] - exe_lo));
                    }
                    std::fputc('\n', f);
                }
                std::fclose(f);
            }
        }
    }
}

} // namespace

void StartForCurrentThread() {
    const char* on = std::getenv("NHLPORT_SAMPLER");
    if (!on || on[0] != '1') {
        return;
    }
    int period_us = 1000;
    if (const char* p = std::getenv("NHLPORT_SAMPLER_US")) {
        const int v = std::atoi(p);
        period_us = v < 100 ? 100 : v;
    }
    HANDLE thread = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                         FALSE, 0)) {
        return;
    }
    std::thread{Run, thread, period_us}.detach();
}

} // namespace NhlSampler

#else

namespace NhlSampler {
void StartForCurrentThread() {}
} // namespace NhlSampler

#endif
