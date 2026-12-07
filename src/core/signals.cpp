// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <fmt/format.h>
#include "common/arch.h"
#include "common/assert.h"
#include "common/decoder.h"
#include "common/signal_context.h"
#include "core/cpu_patches.h" // Windows static guest red-zone protection
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/threads/exception.h"
#include "core/libraries/pad/pad.h"
#include "core/port_score_report.h"
#include "core/signals.h"
#include "emulator.h"

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>
#include "common/path_util.h"
static constexpr DWORD MS_VC_EXCEPTION = 0x406D1388;
static constexpr DWORD MS_CPP_EXCEPTION = 0xE06D7363;
#else
#include <csignal>
#include <pthread.h>
#ifdef ARCH_X86_64
#include <Zydis/Formatter.h>
#endif
#endif

namespace Core {

#if defined(_WIN32)

// nhlport: write a small minidump (all thread stacks, referenced memory) next to the log.
static void WriteCrashDump(EXCEPTION_POINTERS* pExp) noexcept {
    using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                              PMINIDUMP_EXCEPTION_INFORMATION,
                                              PMINIDUMP_USER_STREAM_INFORMATION,
                                              PMINIDUMP_CALLBACK_INFORMATION);
    static const auto write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(
        GetProcAddress(LoadLibraryA("dbghelp.dll"), "MiniDumpWriteDump"));
    if (!write_dump) {
        return;
    }
    const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                      fmt::format("crash_{}.dmp", stamp);
    const HANDLE file = CreateFileW(path.wstring().c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    MINIDUMP_EXCEPTION_INFORMATION info{};
    info.ThreadId = GetCurrentThreadId();
    info.ExceptionPointers = pExp;
    info.ClientPointers = FALSE;
    const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory |
                                                 MiniDumpWithThreadInfo |
                                                 MiniDumpWithHandleData);
    const BOOL ok = write_dump(GetCurrentProcess(), GetCurrentProcessId(), file, type, &info,
                               nullptr, nullptr);
    CloseHandle(file);
    LOG_CRITICAL(Debug, "crash dump {}: {}", ok ? "written" : "FAILED", path.string());
}

// nhlport: guest stacks are not thread stacks, so the minidump misses them. Save the faulting
// frame plus everything reachable from it by pointer (breadth first, bounded) as raw records:
// u64 address, u32 length, bytes. Registers come first as a record at address 0.
static void WriteGuestMemorySnapshot(const CONTEXT* ctx, const std::vector<u64>& extra_roots = {},
                                     u32 near_depth = 2, size_t max_near_bytes = 48ULL << 20,
                                     size_t max_regions = 250000) noexcept {
    constexpr u32 Chunk = 0x100;
    const size_t MaxRegions = max_regions;
    const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                      fmt::format("crash_{}.mem", stamp);
    const HANDLE file = CreateFileW(path.wstring().c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    const auto put = [&](u64 addr, const void* data, u32 len) {
        DWORD written;
        WriteFile(file, &addr, sizeof(addr), &written, nullptr);
        WriteFile(file, &len, sizeof(len), &written, nullptr);
        WriteFile(file, data, len, &written, nullptr);
    };
    const u64 regs[17] = {ctx->Rax, ctx->Rcx, ctx->Rdx, ctx->Rbx, ctx->Rsp, ctx->Rbp,
                          ctx->Rsi, ctx->Rdi, ctx->R8,  ctx->R9,  ctx->R10, ctx->R11,
                          ctx->R12, ctx->R13, ctx->R14, ctx->R15, ctx->Rip};
    put(0, regs, sizeof(regs));

    // Objects near the frame are read whole (large objects keep members far from their start);
    // deeper ones only by their first Chunk bytes.
    constexpr u32 NearChunk = 0x1000;
    const u32 NearDepth = near_depth;
    const size_t MaxNearBytes = max_near_bytes;
    size_t written_bytes = 0;
    struct Region {
        u64 addr;
        u32 depth;
    };
    std::vector<Region> queue;
    std::unordered_set<u64> seen;
    const auto push = [&](u64 addr, u32 depth) {
        addr &= ~u64{0xF};
        if (addr < 0x10000 || addr >= 0x800000000000ULL || seen.size() >= MaxRegions ||
            !seen.insert(addr).second) {
            return;
        }
        queue.push_back({addr, depth});
    };
    for (const u64 r : extra_roots) {
        push(r, 0);
    }
    for (u64 a = (ctx->Rsp & ~u64{0xF}) - 0x200; a < ctx->Rbp + 0x400; a += Chunk) {
        push(a, 0);
    }
    for (const u64 r : regs) {
        push(r, 0);
    }
    std::vector<u8> buf(NearChunk);
    for (size_t i = 0; i < queue.size(); ++i) {
        const auto [addr, depth] = queue[i];
        u32 len = depth <= NearDepth && written_bytes < MaxNearBytes ? NearChunk : Chunk;
        SIZE_T got = 0;
        while (len >= Chunk && !ReadProcessMemory(GetCurrentProcess(),
                                                  reinterpret_cast<void*>(addr), buf.data(), len,
                                                  &got)) {
            len /= 2;
        }
        if (len < Chunk) {
            continue;
        }
        put(addr, buf.data(), len);
        written_bytes += len;
        for (u32 o = 0; o < len; o += 8) {
            u64 v;
            std::memcpy(&v, buf.data() + o, sizeof(v));
            push(v, depth + 1);
        }
    }
    CloseHandle(file);
    LOG_CRITICAL(Debug, "guest memory snapshot: {} regions, {}", queue.size(), path.string());
}

// nhlport: one-shot guest breakpoints for reverse engineering. NHLPORT_BREAK lists eboot offsets
// (hex, comma separated). Each is patched with int3 once the eboot is relocated; the first hit
// logs registers, writes a guest memory snapshot, restores the byte and resumes.
struct GuestBreakpoint {
    u64 address;
    u8 original;
    u32 hits;
    u64 unpatched_ms;
    u32 lost;
    // A score report hook stays armed; without `diagnostic` it does nothing but report.
    bool report_hook = false;
    bool diagnostic = true;
};
static std::vector<GuestBreakpoint> g_guest_breakpoints;
static std::mutex g_guest_breakpoint_mutex;
// NHLPORT_BREAK_REARM=N keeps each breakpoint for N hits: after a hit the original instruction
// is single-stepped (trap flag) and the int3 is put back.
static u32 g_guest_breakpoint_rearm = 0;
static thread_local u64 t_guest_breakpoint_pending = 0;
static u64 g_guest_eboot_base = 0;

// Return addresses along the frame-pointer chain, as eboot offsets where they fall in the eboot.
static std::string GuestBacktrace(const CONTEXT* c) {
    std::string out;
    const auto read_u64 = [](u64 p, u64* v) {
        SIZE_T got = 0;
        return p && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(p), v,
                                      sizeof(*v), &got) &&
               got == sizeof(*v);
    };
    const auto name = [](u64 ret) {
        const u64 off = ret - g_guest_eboot_base;
        return off < 0x9000000 ? fmt::format(" {:#x}", off) : fmt::format(" ({:#x})", ret);
    };
    u64 ret = 0;
    if (read_u64(c->Rsp, &ret)) {
        out += name(ret);
    }
    u64 frame = c->Rbp;
    for (int depth = 0; depth < 12; ++depth) {
        u64 next = 0;
        if (!read_u64(frame, &next) || !read_u64(frame + 8, &ret)) {
            break;
        }
        out += name(ret);
        frame = next;
    }
    return out;
}

static void PatchGuestByte(u64 address, u8 value) {
    DWORD old;
    auto* p = reinterpret_cast<u8*>(address);
    VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old);
    *p = value;
    VirtualProtect(p, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 1);
}

static u64 SteadyMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// nhlport: hardware write watchpoints. NHLPORT_WATCH_AT=<eboot offset of a guest breakpoint>
// and NHLPORT_WATCH=reg[+-hexoff]:len,... (len 1, 2, 4 or 8; up to four): when that breakpoint
// first hits, the addresses are computed from its registers and put in the debug registers of
// every thread, and each later write there logs the writer, its backtrace and the new value.
struct GuestWatch {
    u64 address;
    u32 len;
};
static std::vector<GuestWatch> g_guest_watches;
static bool g_guest_watch_armed = false;

static u64 GuestRegister(const CONTEXT* c, const std::string& reg) {
    if (reg == "rax") return c->Rax;
    if (reg == "rbx") return c->Rbx;
    if (reg == "rcx") return c->Rcx;
    if (reg == "rdx") return c->Rdx;
    if (reg == "rsi") return c->Rsi;
    if (reg == "rdi") return c->Rdi;
    if (reg == "rbp") return c->Rbp;
    if (reg == "rsp") return c->Rsp;
    if (reg == "r8") return c->R8;
    if (reg == "r9") return c->R9;
    if (reg == "r10") return c->R10;
    if (reg == "r11") return c->R11;
    if (reg == "r12") return c->R12;
    if (reg == "r13") return c->R13;
    if (reg == "r14") return c->R14;
    if (reg == "r15") return c->R15;
    return 0;
}

static void SetWatchRegisters(CONTEXT* c) {
    c->Dr7 &= ~0xFFFF00FFull;
    for (size_t i = 0; i < g_guest_watches.size() && i < 4; ++i) {
        const u64 len_bits = g_guest_watches[i].len == 8   ? 2
                             : g_guest_watches[i].len == 4 ? 3
                             : g_guest_watches[i].len == 2 ? 1
                                                           : 0;
        (&c->Dr0)[i] = g_guest_watches[i].address;
        c->Dr7 |= (1ull << (2 * i)) | (1ull << (16 + 4 * i)) | (len_bits << (18 + 4 * i));
    }
}

static void ArmGuestWatches(CONTEXT* current) {
    const char* list = std::getenv("NHLPORT_WATCH");
    if (!list) {
        return;
    }
    for (const char* p = list; *p && g_guest_watches.size() < 4;) {
        const char* colon = std::strchr(p, ':');
        if (!colon) {
            break;
        }
        std::string reg(p, colon);
        s64 disp = 0;
        if (const auto sign = reg.find_first_of("+-"); sign != std::string::npos) {
            disp = static_cast<s64>(std::strtoull(reg.c_str() + sign + 1, nullptr, 16));
            if (reg[sign] == '-') {
                disp = -disp;
            }
            reg.resize(sign);
        }
        char* end;
        const u32 len = static_cast<u32>(std::strtoul(colon + 1, &end, 0));
        const u64 address = GuestRegister(current, reg) + static_cast<u64>(disp);
        g_guest_watches.push_back({address & ~static_cast<u64>(len - 1), len});
        LOG_CRITICAL(Debug, "guest watch {} on {:#x} ({} bytes)", g_guest_watches.size() - 1,
                     address, len);
        p = *end == ',' ? end + 1 : end;
    }
    SetWatchRegisters(current);
    const DWORD self = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    int threads = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == self) {
            continue;
        }
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                              FALSE, te.th32ThreadID);
        if (!t) {
            continue;
        }
        if (SuspendThread(t) != static_cast<DWORD>(-1)) {
            CONTEXT tc{};
            tc.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &tc)) {
                SetWatchRegisters(&tc);
                tc.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                threads += SetThreadContext(t, &tc) ? 1 : 0;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    LOG_CRITICAL(Debug, "guest watches armed in {} other threads", threads);
}

// A data breakpoint fired (trap after the write): log it and carry on.
static bool HandleGuestWatch(EXCEPTION_POINTERS* pExp) noexcept {
    CONTEXT* c = pExp->ContextRecord;
    const u64 fired = c->Dr6 & 0xF;
    if (!fired) {
        return false;
    }
    for (size_t i = 0; i < g_guest_watches.size() && i < 4; ++i) {
        if (!(fired & (1ull << i))) {
            continue;
        }
        u64 value = 0;
        SIZE_T got = 0;
        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(g_guest_watches[i].address),
                          &value, g_guest_watches[i].len, &got);
        const u64 off = c->Rip - g_guest_eboot_base;
        LOG_CRITICAL(Debug, "guest watch {} write at {:#x}: now {:#x}; rip eboot+{:#x} rax={:#x} "
                     "rbx={:#x} rcx={:#x} rdx={:#x} rsi={:#x} rdi={:#x} r12={:#x} r13={:#x} "
                     "r14={:#x} r15={:#x}; backtrace{}",
                     i, g_guest_watches[i].address, value, off, c->Rax, c->Rbx, c->Rcx, c->Rdx,
                     c->Rsi, c->Rdi, c->R12, c->R13, c->R14, c->R15, GuestBacktrace(c));
    }
    c->Dr6 &= ~0xFull;
    return true;
}

static bool ReadGuestMemory(u64 address, void* out, size_t len) {
    SIZE_T got = 0;
    return address && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address), out, len, &got) &&
           got == len;
}

// nhlport diagnostic (NHLPORT_CLEANUP_WALK = the offset of WaitForServiceRequestToCleanup's action body):
// logs every ServiceRequest::ContextEntry of the object in rdi that still has outstanding response handlers,
// with each node of its hash map (key, raw bytes, and any pointer in them that leads to printable text).
static u32 LogCleanupContexts(u64 object, std::vector<u64>* roots = nullptr) {
    u32 pending = 0;
    u64 begin = 0;
    u64 end = 0;
    if (!ReadGuestMemory(object + 0xd0, &begin, 8) || !ReadGuestMemory(object + 0xd8, &end, 8) || end < begin) {
        return 0;
    }
    const u64 count = (end - begin) / 0x48;
    for (u64 i = 0; i < count && i < 64; ++i) {
        const u64 entry = begin + i * 0x48;
        u64 buckets = 0;
        u32 bucket_count = 0;
        u32 elements = 0;
        ReadGuestMemory(entry + 0x10, &buckets, 8);
        ReadGuestMemory(entry + 0x18, &bucket_count, 4);
        ReadGuestMemory(entry + 0x1c, &elements, 4);
        LOG_CRITICAL(Debug, "cleanup context {} entry={:#x} buckets={} elements={}", i, entry, bucket_count,
                     elements);
        if (!elements || !buckets) {
            continue;
        }
        u64 node = 0;
        for (u32 b = 0; b < bucket_count && b < 4096 && !node; ++b) {
            ReadGuestMemory(buckets + 8ull * b, &node, 8);
        }
        for (u32 n = 0; node && n < elements && n < 64; ++n) {
            u64 raw[8] = {};
            if (!ReadGuestMemory(node, raw, sizeof(raw))) {
                break;
            }
            std::string text;
            for (const u64 value : raw) {
                char buffer[64] = {};
                if (value > 0x10000 && ReadGuestMemory(value, buffer, sizeof(buffer) - 1)) {
                    size_t length = 0;
                    while (length < sizeof(buffer) - 1 && buffer[length] >= 0x20 && buffer[length] < 0x7f) {
                        ++length;
                    }
                    if (length >= 4) {
                        text += fmt::format(" [{:#x}]=\"{}\"", value, std::string_view{buffer, length});
                    }
                }
            }
            LOG_CRITICAL(Debug,
                         "cleanup context {} node {:#x}: key={:#x} words {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}{}", i,
                         node, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7], text);
            ++pending;
            if (roots) {
                roots->push_back(node);
                roots->push_back(entry);
            }
            for (int w = 0; w < 8; ++w) {
                u8 dump[128] = {};
                if (raw[w] <= 0x10000 || !ReadGuestMemory(raw[w], dump, sizeof(dump))) {
                    continue;
                }
                if (roots) {
                    roots->push_back(raw[w]);
                }
                std::string hex;
                std::string ascii;
                for (const u8 byte : dump) {
                    hex += fmt::format("{:02x}", byte);
                    ascii += byte >= 0x20 && byte < 0x7f ? static_cast<char>(byte) : '.';
                }
                LOG_CRITICAL(Debug, "cleanup context {} node {:#x} word{} -> {:#x}: {} | {}", i, node, w, raw[w], hex,
                             ascii);
            }
            node = raw[7];
        }
    }
    return pending;
}

static bool g_issue_snapshot_armed = false;

static void CollectLuaKeyRoots(std::vector<u64>& roots) noexcept {
    static constexpr std::string_view Keys[] = {
        "mMatchMakingSettingsReadyCB", "mShouldRefresh", "mGameStateData",
        "mGameSetupService",           "mAllDataReady",  "mIsSearchingMatch",
    };
    constexpr u64 ScanLow = 0x1000000000ULL;
    constexpr u64 ScanHigh = 0x1400000000ULL;
    constexpr size_t Block = 4 << 20;
    constexpr size_t MaxNodes = 200;
    std::vector<u8> buf(Block + 64);
    const auto scan = [&](auto&& visit) {
        MEMORY_BASIC_INFORMATION mbi;
        for (u64 a = ScanLow; a < ScanHigh &&
                              VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi));
             a = reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize) {
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
                !(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE))) {
                continue;
            }
            const u64 end = std::min<u64>(reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize, ScanHigh);
            for (u64 p = std::max<u64>(a, reinterpret_cast<u64>(mbi.BaseAddress)); p < end; p += Block) {
                SIZE_T got = 0;
                const size_t want = std::min<u64>(Block + 64, end - p);
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(p), buf.data(), want, &got) ||
                    !got) {
                    continue;
                }
                visit(p, std::min<size_t>(got, Block), got);
            }
        }
    };
    std::vector<u64> strings;
    scan([&](u64 base, size_t own, size_t got) {
        const std::string_view view{reinterpret_cast<const char*>(buf.data()), got};
        for (const std::string_view key : Keys) {
            const std::string pattern = std::string{key} + '\0';
            for (size_t at = view.find(pattern); at != std::string_view::npos && at < own;
                 at = view.find(pattern, at + 1)) {
                u8 header[32];
                const u64 ts = base + at - 32;
                if (ReadGuestMemory(ts, header, sizeof(header)) && header[12] == 4 &&
                    header[15] == key.size()) {
                    strings.push_back(ts);
                }
            }
        }
    });
    scan([&](u64 base, size_t own, size_t) {
        for (size_t o = 0; o + 8 <= own && roots.size() < MaxNodes * 3; o += 8) {
            u64 v;
            std::memcpy(&v, buf.data() + o, sizeof(v));
            if (std::find(strings.begin(), strings.end(), v) == strings.end()) {
                continue;
            }
            u64 node[4];
            if (!ReadGuestMemory(base + o - 24, node, sizeof(node)) || static_cast<u32>(node[0]) != 0x44) {
                continue;
            }
            roots.push_back(base + o - 24 - 0x800);
            roots.push_back(base + o - 24);
            roots.push_back(node[1]);
        }
    });
    LOG_CRITICAL(Debug, "lua key roots: {} strings, {} roots", strings.size(), roots.size());
}

struct StructuredFrame {
    u64 return_address;
    u64 hook;
    u64 regs[4];
};
static thread_local std::vector<StructuredFrame> t_structured_frames;

static u64 StructuredHookOffset(const char* variable) {
    const char* value = std::getenv(variable);
    return value ? std::strtoull(value, nullptr, 16) : 0;
}

static std::string HexAt(u64 address, size_t len) {
    std::vector<u8> bytes(len);
    if (!address || !ReadGuestMemory(address, bytes.data(), len)) {
        return "?";
    }
    std::string hex;
    for (const u8 byte : bytes) {
        hex += fmt::format("{:02x}", byte);
    }
    return hex;
}

static std::string ObjectFields(u64 object) {
    std::string out;
    for (const u64 offset : {0x80cULL, 0x7f8ULL, 0x800ULL, 0x818ULL}) {
        u32 value = 0;
        out += ReadGuestMemory(object + offset, &value, 4) ? fmt::format(" [{:#x}]={:#x}", offset, value)
                                                          : fmt::format(" [{:#x}]=?", offset);
    }
    for (const u64 offset : {0x184ULL, 0x181ULL}) {
        u8 value = 0;
        out += ReadGuestMemory(object + offset, &value, 1) ? fmt::format(" [{:#x}]={:#x}", offset, value)
                                                          : fmt::format(" [{:#x}]=?", offset);
    }
    return out;
}

static bool LogStructuredHook(const CONTEXT* c, u64 address, double t, u64* plant_return) {
    const u64 offset = address - g_guest_eboot_base;
    const struct {
        const char* variable;
        const char* name;
        bool capture_return;
    } hooks[] = {
        {"NHLPORT_LOG_ENTRY", "entry", false},
        {"NHLPORT_LOG_REQUIRED", "required-users", true},
        {"NHLPORT_LOG_LEADER", "leader", true},
    };
    for (const auto& hook : hooks) {
        const u64 hook_offset = StructuredHookOffset(hook.variable);
        if (hook_offset && offset == hook_offset) {
            LOG_CRITICAL(Debug,
                         "nhl-struct {} enter t={:.3f} rdi={:#x} rsi={:#x} rdx={:#x} rcx={:#x} r8={:#x} "
                         "| rdi:{} | rsi:{}",
                         hook.name, t, c->Rdi, c->Rsi, c->Rdx, c->Rcx, c->R8, ObjectFields(c->Rdi),
                         ObjectFields(c->Rsi));
            if (hook.capture_return) {
                u64 ret = 0;
                if (ReadGuestMemory(c->Rsp, &ret, sizeof(ret))) {
                    t_structured_frames.push_back({ret, hook_offset, {c->Rdi, c->Rsi, c->Rdx, c->Rcx}});
                    *plant_return = ret;
                }
            }
            return true;
        }
    }
    for (auto frame = t_structured_frames.rbegin(); frame != t_structured_frames.rend(); ++frame) {
        if (frame->return_address != address) {
            continue;
        }
        LOG_CRITICAL(Debug,
                     "nhl-struct return of {:#x} t={:.3f} rax={:#x} (eax={}) rdx={:#x} | at rax: {} | at rdx: {} "
                     "| at entry rdi: {} | at entry rsi: {}",
                     frame->hook, t, c->Rax, static_cast<s32>(c->Rax), c->Rdx, HexAt(c->Rax, 96),
                     HexAt(c->Rdx, 48), HexAt(frame->regs[0], 96), HexAt(frame->regs[1], 48));
        t_structured_frames.erase(std::next(frame).base());
        return true;
    }
    return false;
}

static void LogObjectHook(const CONTEXT* c, u64 address, double t) {
    const char* list = std::getenv("NHLPORT_LOG_OBJECTS");
    if (!list) {
        return;
    }
    const u64 offset = address - g_guest_eboot_base;
    bool listed = false;
    for (const char* p = list; *p;) {
        char* end;
        const u64 value = std::strtoull(p, &end, 16);
        if (end == p) {
            break;
        }
        listed |= value == offset;
        p = *end == ',' ? end + 1 : end;
    }
    if (!listed) {
        return;
    }
    const struct {
        const char* name;
        u64 value;
    } registers[] = {
        {"rdi", c->Rdi}, {"rsi", c->Rsi}, {"rdx", c->Rdx}, {"rbx", c->Rbx},
        {"r12", c->R12}, {"r13", c->R13}, {"r14", c->R14}, {"r15", c->R15},
    };
    for (const auto& reg : registers) {
        u64 vtable = 0;
        u64 slot = 0;
        if (reg.value > 0x10000 && ReadGuestMemory(reg.value, &vtable, sizeof(vtable)) && vtable > 0x10000) {
            ReadGuestMemory(vtable + 0x40, &slot, sizeof(slot));
        }
        LOG_CRITICAL(Debug, "nhl-object {:#x} t={:.3f} {}={:#x} vtable={:#x} vtable+0x40={:#x} |{}",
                     offset, t, reg.name, reg.value, vtable, slot, ObjectFields(reg.value));
    }
}

static void PlantReturnBreakpoint(u64 address) {
    for (const auto& bp : g_guest_breakpoints) {
        if (bp.address == address) {
            return;
        }
    }
    g_guest_breakpoints.push_back({address, *reinterpret_cast<u8*>(address), 0, 0, 0});
    PatchGuestByte(address, 0xCC);
}

static bool HandleGuestBreakpoint(EXCEPTION_POINTERS* pExp) noexcept {
    const u64 rip = pExp->ContextRecord->Rip;
    std::scoped_lock lock{g_guest_breakpoint_mutex};
    for (auto it = g_guest_breakpoints.begin(); it != g_guest_breakpoints.end(); ++it) {
        u64 address = it->address;
        if (rip != address && rip != address + 1) {
            continue;
        }
        const auto* c = pExp->ContextRecord;
        if (it->report_hook) {
            const auto roots =
                ScoreReport::OnHook(g_guest_eboot_base, address - g_guest_eboot_base, c->Rdi);
            if (!roots.empty()) {
                WriteGuestMemorySnapshot(c, roots);
            }
            if (!it->diagnostic) {
                PatchGuestByte(address, it->original);
                it->unpatched_ms = SteadyMilliseconds();
                ++it->hits;
                t_guest_breakpoint_pending = address;
                pExp->ContextRecord->Rip = address;
                pExp->ContextRecord->EFlags |= 0x100;
                return true;
            }
        }
        LOG_CRITICAL(Debug,
                     "guest breakpoint {:#x}: rax={:#x} rbx={:#x} rcx={:#x} rdx={:#x} rsi={:#x} "
                     "rdi={:#x} rbp={:#x} rsp={:#x} r8={:#x} r9={:#x} r12={:#x} r13={:#x} "
                     "r14={:#x} r15={:#x}",
                     address, c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rbp, c->Rsp,
                     c->R8, c->R9, c->R12, c->R13, c->R14, c->R15);
        if (const char* pause = std::getenv("NHLPORT_AUTOPILOT_PAUSE_BREAK");
            pause && address - g_guest_eboot_base == std::strtoull(pause, nullptr, 16)) {
            if (static_cast<u32>(c->Rsi) == 0 && static_cast<u32>(c->Rdx) == 2) {
                Libraries::Pad::AutopilotNoteIntermission(true);
            } else if (static_cast<u32>(c->Rsi) == 2) {
                Libraries::Pad::AutopilotNoteIntermission(false);
            } else if (static_cast<u32>(c->Rsi) == 0 && static_cast<u32>(c->Rcx) == 0x400) {
                Libraries::Pad::AutopilotNoteEndOfGame();
            }
        }
        if (const char* walk = std::getenv("NHLPORT_CLEANUP_WALK");
            walk && address - g_guest_eboot_base == std::strtoull(walk, nullptr, 16)) {
            static bool snapshot_taken = false;
            std::vector<u64> roots;
            const u32 pending = LogCleanupContexts(c->Rdi, &roots);
            if (pending && !snapshot_taken && std::getenv("NHLPORT_CLEANUP_SNAPSHOT")) {
                snapshot_taken = true;
                roots.push_back(c->Rdi);
                WriteGuestMemorySnapshot(c, roots);
            }
        }
        if (const char* event = std::getenv("NHLPORT_EVENT_BREAK");
            event && address - g_guest_eboot_base == std::strtoull(event, nullptr, 16)) {
            static u32 settings_events = 0;
            const char* nth = std::getenv("NHLPORT_ISSUE_AFTER_SETTINGS_EVENT");
            if ((c->Rsi & 0xfff) == 0xbec && nth && ++settings_events == std::strtoul(nth, nullptr, 10)) {
                g_issue_snapshot_armed = true;
            }
        }
        if (const char* issue = std::getenv("NHLPORT_ISSUE_SNAPSHOT");
            issue && address - g_guest_eboot_base == std::strtoull(issue, nullptr, 16)) {
            static bool issue_snapshot_taken = false;
            char descriptor[0x80] = {};
            const char* only_player = std::getenv("NHLPORT_ISSUE_SNAPSHOT_PLAYER");
            const char* this_player = std::getenv("NHLPORT_TRACE_PLAYER");
            if (g_issue_snapshot_armed && !issue_snapshot_taken &&
                (!only_player || (this_player && std::strcmp(only_player, this_player) == 0))) {
                issue_snapshot_taken = true;
                g_issue_snapshot_armed = false;
                std::vector<u64> roots = {c->Rcx, c->Rdx, c->R8, c->Rsi, c->Rdi};
                if (std::getenv("NHLPORT_ISSUE_SNAPSHOT_WIDE")) {
                    CollectLuaKeyRoots(roots);
                    WriteGuestMemorySnapshot(c, roots, 8, 400ULL << 20, 1000000);
                } else {
                    WriteGuestMemorySnapshot(c, roots);
                }
            } else if (!issue_snapshot_taken && !std::getenv("NHLPORT_ISSUE_AFTER_SETTINGS_EVENT") &&
                ReadGuestMemory(c->Rcx, descriptor, sizeof(descriptor)) &&
                std::string_view{descriptor, sizeof(descriptor)}.find("Players") != std::string_view::npos) {
                issue_snapshot_taken = true;
                WriteGuestMemorySnapshot(c, {c->Rcx, c->Rdx, c->R8, c->Rsi, c->Rdi});
            }
        }
        if (const char* job = std::getenv("NHLPORT_AUTOPILOT_JOB_BREAK");
            job && address - g_guest_eboot_base == std::strtoull(job, nullptr, 16)) {
            char urn[96] = {};
            SIZE_T got = 0;
            ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(c->Rsi), urn,
                              sizeof(urn) - 1, &got);
            const std::string_view name{urn};
            if (name.starts_with("nhl-job:three-on-three:team:lines:get:")) {
                Libraries::Pad::AutopilotNoteSelectPlayers();
            } else if (name.starts_with("nhl-data:three-on-three:select-players:ready-flag:set:")) {
                Libraries::Pad::AutopilotNoteSideReadied();
            }
        }
        // Argument strings (eastl string objects: inline text, or heap pointer when byte 15 has
        // its top bit set), for reading what a hooked function was asked.
        const auto arg_text = [](u64 p) -> std::string {
            u8 raw[24];
            SIZE_T got = 0;
            if (!p || !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(p), raw,
                                         sizeof(raw), &got)) {
                return "?";
            }
            u64 text = p;
            if (raw[15] & 0x80) {
                std::memcpy(&text, raw, sizeof(text));
            }
            char buf[64] = {};
            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(text), buf,
                                   sizeof(buf) - 1, &got)) {
                return "?";
            }
            std::string s;
            for (const char ch : buf) {
                if (ch == 0) {
                    break;
                }
                s += (ch >= 32 && ch < 127) ? ch : '.';
            }
            return s;
        };
        static const auto start = std::chrono::steady_clock::now();
        const double t =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        LOG_CRITICAL(Debug, "guest breakpoint {:#x} args: rdi='{}' rsi='{}' rdx='{}' rcx='{}' t={:.3f}",
                     address, arg_text(c->Rdi), arg_text(c->Rsi), arg_text(c->Rdx),
                     arg_text(c->Rcx), t);
        LOG_CRITICAL(Debug, "guest breakpoint {:#x} backtrace (eboot offsets, [rsp] then frames):{}",
                     address, GuestBacktrace(c));
        // NHLPORT_BREAK_DUMP=rcx:64,rsi:16 - hex of the memory registers point at (a message a
        // hooked function was asked to send, say).
        if (const char* dump = std::getenv("NHLPORT_BREAK_DUMP")) {
            for (const char* p = dump; *p;) {
                const char* colon = std::strchr(p, ':');
                if (!colon) {
                    break;
                }
                // A register may carry a hex displacement: rbp-0x80:96 dumps a stack local.
                std::string reg(p, colon);
                std::vector<s64> deref_disps;
                if (const auto star = reg.find('*'); star != std::string::npos) {
                    for (const char* q = reg.c_str() + star; *q == '*';) {
                        char* next;
                        deref_disps.push_back(static_cast<s64>(std::strtoull(q + 1, &next, 16)));
                        q = next;
                    }
                    reg.resize(star);
                }
                s64 disp = 0;
                if (const auto sign = reg.find_first_of("+-"); sign != std::string::npos) {
                    disp = static_cast<s64>(std::strtoull(reg.c_str() + sign + 1, nullptr, 16));
                    if (reg[sign] == '-') {
                        disp = -disp;
                    }
                    reg.resize(sign);
                }
                char* end;
                const u64 len = std::min<u64>(std::strtoull(colon + 1, &end, 10), 1024);
                u64 value = 0;
                if (reg == "rax") value = c->Rax;
                else if (reg == "rbx") value = c->Rbx;
                else if (reg == "rcx") value = c->Rcx;
                else if (reg == "rdx") value = c->Rdx;
                else if (reg == "rsi") value = c->Rsi;
                else if (reg == "rdi") value = c->Rdi;
                else if (reg == "r8") value = c->R8;
                else if (reg == "r9") value = c->R9;
                else if (reg == "r12") value = c->R12;
                else if (reg == "r13") value = c->R13;
                else if (reg == "r14") value = c->R14;
                else if (reg == "r15") value = c->R15;
                else if (reg == "rsp") value = c->Rsp;
                else if (reg == "rbp") value = c->Rbp;
                else if (reg == "eboot") value = g_guest_eboot_base;
                if (value) {
                    value += static_cast<u64>(disp);
                }
                for (const s64 deref_disp : deref_disps) {
                    if (!value) {
                        break;
                    }
                    u64 pointee = 0;
                    SIZE_T pointee_got = 0;
                    value = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(value),
                                              &pointee, sizeof(pointee), &pointee_got) &&
                                    pointee_got == sizeof(pointee) && pointee
                                ? pointee + static_cast<u64>(deref_disp)
                                : 0;
                }
                std::vector<u8> bytes(len);
                SIZE_T got = 0;
                std::string hex;
                if (value && len &&
                    ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(value),
                                      bytes.data(), len, &got)) {
                    for (SIZE_T i = 0; i < got; ++i) {
                        hex += fmt::format("{:02x}", bytes[i]);
                    }
                }
                LOG_CRITICAL(Debug, "guest breakpoint {:#x} dump {}={:#x}: {}", address, reg,
                             value, hex.empty() ? "?" : hex);
                p = *end == ',' ? end + 1 : end;
            }
        }
        u64 plant_return = 0;
        LogStructuredHook(c, address, t, &plant_return);
        LogObjectHook(c, address, t);
        if (const char* at = std::getenv("NHLPORT_WATCH_AT");
            at && !g_guest_watch_armed &&
            address == g_guest_eboot_base + std::strtoull(at, nullptr, 16)) {
            g_guest_watch_armed = true;
            ArmGuestWatches(pExp->ContextRecord);
        }
        PatchGuestByte(address, it->original);
        it->unpatched_ms = SteadyMilliseconds();
        pExp->ContextRecord->Rip = address;
        const bool first_hit = it->hits == 0;
        if (++it->hits < g_guest_breakpoint_rearm || it->report_hook) {
            t_guest_breakpoint_pending = address;
            pExp->ContextRecord->EFlags |= 0x100;
        } else {
            g_guest_breakpoints.erase(it);
        }
        if (const char* snap = std::getenv("NHLPORT_BREAK_SNAPSHOT");
            first_hit && (!snap || *snap != '0')) {
            WriteGuestMemorySnapshot(pExp->ContextRecord);
        }
        if (plant_return) {
            PlantReturnBreakpoint(plant_return);
        }
        return true;
    }
    return false;
}

static void SweepGuestBreakpoints() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        std::scoped_lock lock{g_guest_breakpoint_mutex};
        const u64 now = SteadyMilliseconds();
        for (auto& bp : g_guest_breakpoints) {
            if (*reinterpret_cast<volatile u8*>(bp.address) == 0xCC || now - bp.unpatched_ms < 250) {
                continue;
            }
            PatchGuestByte(bp.address, 0xCC);
            LOG_CRITICAL(Debug, "guest breakpoint {:#x} was lost after {} hits, re-armed ({} times)",
                         bp.address, bp.hits, ++bp.lost);
        }
    }
}

static void ArmScoreReportHooks(u64 eboot_base) {
    static constexpr u8 Prologue[] = {0x55, 0x48, 0x89, 0xe5};
    constexpr u64 Hooks[] = {ScoreReport::ModuleInitHook, ScoreReport::PostGameHook};
    const auto find = [](u64 address) {
        return std::ranges::find(g_guest_breakpoints, address, &GuestBreakpoint::address);
    };
    for (const u64 offset : Hooks) {
        u8 bytes[sizeof(Prologue)] = {};
        if (ReadGuestMemory(eboot_base + offset, bytes, sizeof(bytes))) {
            if (const auto it = find(eboot_base + offset); it != g_guest_breakpoints.end()) {
                bytes[0] = it->original;
            }
        }
        if (std::memcmp(bytes, Prologue, sizeof(Prologue)) != 0) {
            LOG_ERROR(Debug, "score report off: no function at eboot+{:#x} (other game version?)",
                      offset);
            return;
        }
    }
    for (const u64 offset : Hooks) {
        const u64 address = eboot_base + offset;
        if (const auto it = find(address); it != g_guest_breakpoints.end()) {
            it->report_hook = true;
            continue;
        }
        g_guest_breakpoints.push_back({address, *reinterpret_cast<u8*>(address), 0, 0, 0, true, false});
        PatchGuestByte(address, 0xCC);
    }
    LOG_CRITICAL(Debug, "score report on");
}

void ArmGuestBreakpoints(u64 eboot_base) {
    const char* list = std::getenv("NHLPORT_BREAK");
    if (!list && !ScoreReport::Enabled()) {
        return;
    }
    if (const char* rearm = std::getenv("NHLPORT_BREAK_REARM")) {
        g_guest_breakpoint_rearm = static_cast<u32>(std::strtoul(rearm, nullptr, 10));
    }
    std::scoped_lock lock{g_guest_breakpoint_mutex};
    g_guest_eboot_base = eboot_base;
    for (const char* p = list ? list : ""; *p;) {
        char* end;
        const u64 offset = std::strtoull(p, &end, 16);
        if (end == p) {
            break;
        }
        const u64 address = eboot_base + offset;
        g_guest_breakpoints.push_back({address, *reinterpret_cast<u8*>(address), 0, 0, 0});
        PatchGuestByte(address, 0xCC);
        LOG_CRITICAL(Debug, "guest breakpoint armed at eboot+{:#x} ({:#x})", offset, address);
        p = *end == ',' ? end + 1 : end;
    }
    if (ScoreReport::Enabled()) {
        ArmScoreReportHooks(eboot_base);
    }
    const char* sweep = std::getenv("NHLPORT_BREAK_SWEEP");
    if (!sweep || *sweep != '0') {
        std::thread{SweepGuestBreakpoints}.detach();
    }
}

static LONG WINAPI SignalHandler(EXCEPTION_POINTERS* pExp) noexcept {
    using namespace Libraries::Kernel;
    const auto* signals = Signals::Instance();
    if (pExp && pExp->ExceptionRecord &&
        pExp->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT &&
        HandleGuestBreakpoint(pExp)) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (pExp && pExp->ExceptionRecord &&
        pExp->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP && g_guest_watch_armed) {
        const bool watched = HandleGuestWatch(pExp);
        if (!t_guest_breakpoint_pending && watched) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (pExp && pExp->ExceptionRecord &&
        pExp->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP &&
        t_guest_breakpoint_pending) {
        PatchGuestByte(t_guest_breakpoint_pending, 0xCC);
        t_guest_breakpoint_pending = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    const bool use_static_windows_guest_red_zone_protection =
        WindowsGuestRedZoneProtection::IsStaticPatchingEnabled();
    DWORD code = 0;
    PVOID address = nullptr;

    if (pExp != nullptr && pExp->ExceptionRecord != nullptr) {
        code = pExp->ExceptionRecord->ExceptionCode;
        address = pExp->ExceptionRecord->ExceptionAddress;
    }

    Ucontext guest_context{pExp->ContextRecord};
    Siginfo guest_info{
        ._si_signo = 0,
        ._si_errno = 0,
        ._si_code = POSIX_SI_NOINFO,
        ._si_addr = (void*)guest_context.uc_mcontext.mc_rip,
    };

    bool handled = false;
    bool static_protection_exception = false; // Windows static guest red-zone protection
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
        guest_info._si_signo = POSIX_SIGSEGV;
        guest_info._si_code = POSIX_SEGV_MAPERR;
        static_protection_exception = true; // Windows static guest red-zone protection
        handled = signals->DispatchAccessViolation(
            pExp, reinterpret_cast<void*>(pExp->ExceptionRecord->ExceptionInformation[1]));
        break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        guest_info._si_signo = POSIX_SIGILL;
        guest_info._si_code = POSIX_ILL_ILLOPC;
        static_protection_exception = true; // Windows static guest red-zone protection
        handled = signals->DispatchIllegalInstruction(pExp);
        break;
    case EXCEPTION_PRIV_INSTRUCTION: // Windows static guest red-zone protection
        if (use_static_windows_guest_red_zone_protection) {
            static_protection_exception = true;
            handled = signals->DispatchIllegalInstruction(pExp);
        }
        break;
    case EXCEPTION_IN_PAGE_ERROR:
        guest_info._si_signo = POSIX_SIGBUS;
        guest_info._si_code = POSIX_BUS_ADRALN;
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_INTDIV;
        break;
    case EXCEPTION_INT_OVERFLOW:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_INTOVF;
        break;
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTDIV;
        break;
    case EXCEPTION_FLT_INVALID_OPERATION:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTINV;
        break;
    case EXCEPTION_FLT_OVERFLOW:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTOVF;
        break;
    case EXCEPTION_FLT_UNDERFLOW:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTUND;
        break;
    case EXCEPTION_FLT_DENORMAL_OPERAND:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTSUB; // i am not sure about this one
        break;
    case EXCEPTION_FLT_INEXACT_RESULT:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTRES;
        break;
    case EXCEPTION_FLT_STACK_CHECK:
        guest_info._si_signo = POSIX_SIGILL;
        guest_info._si_code = POSIX_ILL_BADSTK; // i am not sure about this one either
        break;
    case EXCEPTION_BREAKPOINT:
    case EXCEPTION_SINGLE_STEP:
        guest_info._si_signo = POSIX_SIGTRAP;
        guest_info._si_code = POSIX_TRAP_BRKPT;
        break;
    case DBG_PRINTEXCEPTION_C:
    case DBG_PRINTEXCEPTION_WIDE_C:
        // Used by OutputDebugString functions.
        return EXCEPTION_CONTINUE_EXECUTION;
    case MS_VC_EXCEPTION:
        LOG_DEBUG(Debug, "Pass MS_VC_EXCEPTION at {} to handler", address);
        return EXCEPTION_EXECUTE_HANDLER;
    case MS_CPP_EXCEPTION:
        return EXCEPTION_CONTINUE_SEARCH;
    default:
        break;
    }

    if (handled) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (guest_info._si_signo != 0) {
        if (g_curthread &&
            g_curthread->DispatchSignal(guest_info._si_signo, &guest_info, &guest_context)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    const bool report_unhandled =
        use_static_windows_guest_red_zone_protection ? static_protection_exception : true;
    if (!report_unhandled && guest_info._si_signo != 0) {
        LOG_CRITICAL(Debug, "Unhandled guest signal {} (exception code {:#x}) at {}, backtrace:{}",
                     guest_info._si_signo, code, address, GuestBacktrace(pExp->ContextRecord));
        Common::Log::Flush();
    }
    if (report_unhandled) {
        LOG_CRITICAL(Debug, "Unhandled Exception code {:#x} at {}", code, address);
        WriteCrashDump(pExp);
        WriteGuestMemorySnapshot(pExp->ContextRecord);
        Common::Singleton<Core::Emulator>::Instance()->Shutdown();
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

#else

void ArmGuestBreakpoints(u64) {}

static std::string DisassembleInstruction(void* code_address) {
    char buffer[256] = "<unable to decode>";

#ifdef ARCH_X86_64
    ZydisDecodedInstruction instruction;
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
    const auto status =
        Common::Decoder::Instance()->decodeInstruction(instruction, operands, code_address);
    if (ZYAN_SUCCESS(status)) {
        ZydisFormatter formatter;
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
        ZydisFormatterFormatInstruction(&formatter, &instruction, operands,
                                        instruction.operand_count_visible, buffer, sizeof(buffer),
                                        reinterpret_cast<u64>(code_address), ZYAN_NULL);
    }
#endif

    return buffer;
}

static s32 NativeSiCodeToGuest(s32 sig, s32 code) {
    using namespace Libraries::Kernel;
    switch (sig) {
    case SIGUSR1:
        return POSIX_SI_LWP;
    case SIGSEGV:
        switch (code) {
        case SEGV_MAPERR:
            return POSIX_SEGV_MAPERR;
        case SEGV_ACCERR:
            return POSIX_SEGV_ACCERR;
        }
    case SIGBUS:
        switch (code) {
        case BUS_ADRALN:
            return POSIX_BUS_ADRALN;
        case BUS_ADRERR:
            return POSIX_BUS_ADRERR;
        case BUS_OBJERR:
            return POSIX_BUS_OBJERR;
        }
    case SIGILL:
        switch (code) {
        case ILL_ILLOPC:
            return POSIX_ILL_ILLOPC;
        case ILL_ILLOPN:
            return POSIX_ILL_ILLOPN;
        case ILL_ILLADR:
            return POSIX_ILL_ILLADR;
        case ILL_ILLTRP:
            return POSIX_ILL_ILLTRP;
        case ILL_PRVOPC:
            return POSIX_ILL_PRVOPC;
        case ILL_PRVREG:
            return POSIX_ILL_PRVREG;
        case ILL_COPROC:
            return POSIX_ILL_COPROC;
        case ILL_BADSTK:
            return POSIX_ILL_BADSTK;
        }
    case SIGFPE:
        switch (code) {
        case FPE_INTOVF:
            return POSIX_FPE_INTOVF;
        case FPE_INTDIV:
            return POSIX_FPE_INTDIV;
        case FPE_FLTDIV:
            return POSIX_FPE_FLTDIV;
        case FPE_FLTOVF:
            return POSIX_FPE_FLTOVF;
        case FPE_FLTUND:
            return POSIX_FPE_FLTUND;
        case FPE_FLTRES:
            return POSIX_FPE_FLTRES;
        case FPE_FLTINV:
            return POSIX_FPE_FLTINV;
        case FPE_FLTSUB:
            return POSIX_FPE_FLTSUB;
        }
    case SIGTRAP:
        switch (code) {
        case TRAP_BRKPT:
            return POSIX_TRAP_BRKPT;
        case TRAP_TRACE:
            return POSIX_TRAP_TRACE;
#ifdef __FreeBSD__
        case TRAP_DTRACE:
            return POSIX_TRAP_DTRACE;
#endif
        }

    default:
        return POSIX_SI_NOINFO;
    }
}

void SignalHandler(int sig, siginfo_t* info, void* raw_context) {
    using namespace Libraries::Kernel;
    auto* thread = g_curthread;
    const auto* signals = Signals::Instance();

    auto* code_address = Common::GetRip(raw_context);

    Ucontext context{info, reinterpret_cast<ucontext_t*>(raw_context)};
    Siginfo guest_info{};
    if (info) {
        guest_info = *reinterpret_cast<Siginfo*>(info);
        guest_info._si_signo = sig == SIGUSR1 ? 0 : NativeToOrbisSignal(info->si_signo);
        guest_info._si_errno = NativeToPosixErrno(info->si_errno);
        guest_info._si_code = NativeSiCodeToGuest(sig, info->si_code);
        guest_info._si_addr = (void*)context.uc_mcontext.mc_rip;
    }
    Siginfo* info_p = info ? &guest_info : nullptr;
    Ucontext* context_p = raw_context ? &context : nullptr;

    switch (sig) {
    case SIGSEGV:
    case SIGBUS: {
        const bool is_write = Common::IsWriteError(raw_context);
        const bool is_exec = Common::IsExecuteError(raw_context);
        if (!signals->DispatchAccessViolation(raw_context, info->si_addr)) {
            if (thread && thread->DispatchSignal(NativeToOrbisSignal(sig), info_p, context_p)) {
                return;
            }
            UNREACHABLE_MSG("Unhandled access violation at code address {}: {} address {}",
                            fmt::ptr(code_address),
                            is_write  ? "Write to"
                            : is_exec ? "Executed from"
                                      : "Read from",
                            fmt::ptr(info->si_addr));
        }
        break;
    }
    case SIGILL:
        if (signals->DispatchIllegalInstruction(raw_context)) {
            return;
        }
    case SIGFPE:
    case SIGTRAP:
    case SIGSYS: {
        if (thread && thread->DispatchSignal(NativeToOrbisSignal(sig), info_p, context_p)) {
            return;
        }

        UNREACHABLE_MSG("Unhandled signal {} at code address {}", sig, fmt::ptr(code_address));
    }
    case SIGSLEEP: {
        // Sleep thread until signal is received again
        sigset_t sigset;
        sigemptyset(&sigset);
        sigaddset(&sigset, SIGSLEEP);
        sigwait(&sigset, &sig);
        break;
    }
    case SIGUSR1:
        if (thread) {
            thread->DispatchPendingSignals(info_p, context_p);
        }
        break;
    default:
        UNREACHABLE_MSG("Unhandled signal {} at code address {}", sig, fmt::ptr(code_address));
    }
}

#endif

SignalDispatch::SignalDispatch() {
#if defined(_WIN32)
    ASSERT_MSG(handle = AddVectoredExceptionHandler(0, SignalHandler),
               "Failed to register exception handler.");
#else
    struct sigaction action{};
    action.sa_sigaction = SignalHandler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);

    ASSERT_MSG(
        sigaction(SIGSEGV, &action, nullptr) == 0 && sigaction(SIGBUS, &action, nullptr) == 0 &&
            sigaction(SIGILL, &action, nullptr) == 0 && sigaction(SIGFPE, &action, nullptr) == 0 &&
            sigaction(SIGTRAP, &action, nullptr) == 0 && sigaction(SIGSYS, &action, nullptr) == 0 &&
            sigaction(SIGUSR1, &action, nullptr) == 0 && sigaction(SIGSLEEP, &action, nullptr) == 0,
        "Failed to register signal handlers.");
#endif
}

void SignalDispatch::RemoveHandlers() {
    // asserting here would get into an infinite loop until too
    // many nested exceptions makes the OS kill the process
#if defined(_WIN32)
    if (!(RemoveVectoredExceptionHandler(handle))) {
        LOG_CRITICAL(Core, "Failed to remove exception handler.");
        std::quick_exit(1);
    }
#else
    struct sigaction action{};
    action.sa_handler = SIG_DFL;
    action.sa_flags = 0;
    sigemptyset(&action.sa_mask);

    if (!(sigaction(SIGSEGV, &action, nullptr) == 0 && sigaction(SIGBUS, &action, nullptr) == 0 &&
          sigaction(SIGILL, &action, nullptr) == 0 && sigaction(SIGFPE, &action, nullptr) == 0 &&
          sigaction(SIGTRAP, &action, nullptr) == 0 && sigaction(SIGSYS, &action, nullptr) == 0 &&
          sigaction(SIGUSR1, &action, nullptr) == 0 &&
          sigaction(SIGSLEEP, &action, nullptr) == 0)) {
        LOG_CRITICAL(Core, "Failed to remove signal handlers.");
        std::quick_exit(1);
    }
#endif
}

SignalDispatch::~SignalDispatch() {
    RemoveHandlers();
}

bool SignalDispatch::DispatchAccessViolation(void* context, void* fault_address) const {
    for (const auto& [handler, _] : access_violation_handlers) {
        if (handler(context, fault_address)) {
            return true;
        }
    }
    return false;
}

bool SignalDispatch::DispatchIllegalInstruction(void* context) const {
    for (const auto& [handler, _] : illegal_instruction_handlers) {
        if (handler(context)) {
            return true;
        }
    }
    return false;
}

} // namespace Core
