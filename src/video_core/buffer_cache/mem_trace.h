// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "common/logging/log.h"
#include "common/types.h"

// nhlport diagnostic, NHLPORT_MEM_TRACE=1: a ring of everything that writes guest memory or its GPU
// copy (command processor writes, GPU write bindings, page uploads, readbacks, CPU-dirty marks),
// with the written bytes where the CPU has them. Dumped for single addresses after a GPU failure.
namespace VideoCore::MemTrace {

enum class Kind : u8 {
    WriteData,
    EventWrite,
    Fill,
    CopyHost,
    CopyGpu,
    GdsToMem,
    GpuWrite,
    FromImage,
    Upload,
    Readback,
    CpuMark,
    InputBind,
    GpuUnmark,
    BackingWrite,
};

constexpr std::array KindNames = {"write-data", "event-write", "fill",       "copy-cpu",
                                  "copy-gpu",   "gds-to-mem",  "gpu-write",  "from-image",
                                  "upload",     "readback",    "cpu-marked",
                                  "input-bind", "gpu-unmark", "backing-write"};

struct Entry {
    u64 seq;
    u64 marker;
    u64 tick;
    VAddr address;
    u64 size;
    VAddr source;
    u64 shader;
    u64 extra;
    u64 payload_pos;
    u64 payload_size;
    const char* note;
    Kind kind;
    bool gpu_modified;
    u8 before;
    u8 after;
};

// Page tracker state of a range, any page of it: bit 0 GPU-modified, bit 1 CPU-dirty.
constexpr u8 NoState = 0xff;

constexpr u64 EntryCount = 1ULL << 20;
constexpr u64 PayloadBytes = 256ULL << 20;
constexpr u64 MaxPayload = 16ULL << 20;

inline bool Enabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_MEM_TRACE");
        return env && *env == '1';
    }();
    return enabled;
}

struct Ring {
    std::vector<Entry> entries = std::vector<Entry>(EntryCount);
    std::vector<u8> payload = std::vector<u8>(PayloadBytes);
    std::atomic<u64> next{0};
    std::atomic<u64> payload_next{0};
};

inline Ring& Get() {
    static Ring ring;
    return ring;
}

// Next crash marker and current submission tick; set by the rasterizer.
inline std::function<void(u64&, u64&)> clock;
// Set by the rasterizer; NoState for addresses the tracker does not cover.
inline std::function<u8(VAddr, u64)> page_state;

inline u8 State(VAddr address, u64 size) {
    return Enabled() && page_state ? page_state(address, size) : NoState;
}

inline std::string StateText(u8 state) {
    if (state == NoState) {
        return "-";
    }
    return fmt::format("gpu{} cpu{}", state & 1, (state >> 1) & 1);
}

// Hash of the shader whose buffers are being bound, 0 otherwise.
inline thread_local u64 current_shader = 0;

struct Record {
    Kind kind;
    VAddr address;
    u64 size;
    VAddr source = 0;
    const char* note = "";
    bool gpu_modified = false;
    u64 extra = 0;
    u8 before = NoState;
};

// read(dst, offset, bytes) supplies the written bytes; bytes is 0 when the CPU does not have them.
template <typename Read>
void Push(const Record& record, u64 bytes, Read&& read) {
    Ring& ring = Get();
    const u64 seq = ring.next.fetch_add(1, std::memory_order_relaxed);
    u64 marker = 0;
    u64 tick = 0;
    if (clock) {
        clock(marker, tick);
    }
    const u64 pos = ring.payload_next.fetch_add(bytes, std::memory_order_relaxed);
    ring.entries[seq % EntryCount] = {seq,           marker,         tick,         record.address,
                                      record.size,   record.source,  current_shader, record.extra,
                                      pos,           bytes,          record.note,  record.kind,
                                      record.gpu_modified, record.before,
                                      State(record.address, record.size)};
    if (bytes != 0) {
        const u64 start = pos % PayloadBytes;
        const u64 first = std::min(bytes, PayloadBytes - start);
        read(ring.payload.data() + start, u64{0}, first);
        if (first != bytes) {
            read(ring.payload.data(), first, bytes - first);
        }
    }
}

// data holds record.size bytes, or is null.
inline void Add(const Record& record, const void* data = nullptr) {
    Push(record, data && record.size <= MaxPayload ? record.size : 0,
         [data](u8* dst, u64 offset, u64 bytes) {
             std::memcpy(dst, static_cast<const u8*>(data) + offset, bytes);
         });
}
// The four words of [at, at+16) as this entry wrote them, "--------" where it did not.
inline std::string Words(const Entry& entry, VAddr at) {
    Ring& ring = Get();
    if (entry.payload_size == 0 || ring.payload_next.load() - entry.payload_pos > PayloadBytes) {
        return "bytes not held";
    }
    std::string text;
    for (u32 word = 0; word < 4; ++word) {
        const VAddr address = at + word * 4;
        if (address < entry.address || address + 4 > entry.address + entry.size) {
            text += "-------- ";
            continue;
        }
        std::array<u8, 4> bytes;
        for (u32 i = 0; i < 4; ++i) {
            bytes[i] = ring.payload[(entry.payload_pos + (address - entry.address) + i) %
                                    PayloadBytes];
        }
        u32 value;
        std::memcpy(&value, bytes.data(), 4);
        text += fmt::format("{:08x} ", value);
    }
    text.pop_back();
    return text;
}

// Windows page protection of a guest address as it is right now (0x2 read-only, 0x4 read-write),
// 0 elsewhere. Defined next to the page manager.
u32 HostProtection(VAddr address);

// Guest map, unmap and protect calls: rare, so kept apart from the ring where they cannot age out.
struct MapEvent {
    u64 seq;
    u64 marker;
    u64 tick;
    const char* op;
    VAddr address;
    u64 size;
    u64 phys;
    u32 new_prot;
    std::string old;
    u8 pages;
};

constexpr size_t MaxMapEvents = 200000;
constexpr u64 NoPhys = ~u64{0};

struct MapLog {
    std::mutex mutex;
    std::deque<MapEvent> events;
};

inline MapLog& GetMapLog() {
    static MapLog log;
    return log;
}

inline void AddMapping(const char* op, VAddr address, u64 size, u64 phys, u32 new_prot,
                       std::string old) {
    u64 marker = 0;
    u64 tick = 0;
    if (clock) {
        clock(marker, tick);
    }
    const u8 pages = State(address, size);
    MapLog& log = GetMapLog();
    std::scoped_lock lk{log.mutex};
    log.events.push_back({Get().next.load(std::memory_order_relaxed), marker, tick, op, address,
                          size, phys, new_prot, std::move(old), pages});
    if (log.events.size() > MaxMapEvents) {
        log.events.pop_front();
    }
}

// Every held entry overlapping [address, address+16), oldest first, newest 24 of each kind.
inline void Dump(const char* label, VAddr address) {
    constexpr u32 PerKind = 24;
    Ring& ring = Get();
    const u64 next = ring.next.load();
    const u64 held = std::min(next, EntryCount);
    std::array<u32, KindNames.size()> found{};
    std::vector<Entry> picked;
    for (u64 age = 0; age < held; ++age) {
        const Entry& entry = ring.entries[(next - 1 - age) % EntryCount];
        if (entry.address < address + 16 && address < entry.address + entry.size) {
            if (found[u32(entry.kind)]++ < PerKind) {
                picked.push_back(entry);
            }
        }
    }
    std::string counts;
    for (u32 kind = 0; kind < KindNames.size(); ++kind) {
        if (found[kind] != 0) {
            counts += fmt::format(" {} {}", KindNames[kind], found[kind]);
        }
    }
    const Entry& oldest = ring.entries[(next - held) % EntryCount];
    LOG_CRITICAL(Render,
                 "[mem-trace] {} slot {:#x}: ring holds {} of {} records, back to marker {} tick {}; "
                 "overlapping:{}",
                 label, address, held, next, held ? oldest.marker : 0, held ? oldest.tick : 0,
                 counts.empty() ? std::string(" none") : counts);
    for (auto it = picked.rbegin(); it != picked.rend(); ++it) {
        const Entry& entry = *it;
        LOG_CRITICAL(Render,
                     "[mem-trace] {} #{} marker {} tick {} {} {:#x}+{:#x} src {:#x} shader {:#x} "
                     "gpu-modified {} pages {} -> {} extra {:#x} {} | slot: {} | start: {}",
                     label, entry.seq, entry.marker, entry.tick, KindNames[u32(entry.kind)],
                     entry.address, entry.size, entry.source, entry.shader, entry.gpu_modified,
                     StateText(entry.before), StateText(entry.after), entry.extra, entry.note, Words(entry, address), Words(entry, entry.address));
    }
}

// Every held entry touching the 4 KB pages of these addresses, oldest first (newest 6000 per page),
// with the words at each of the addresses in that page.
inline void DumpPages(std::vector<VAddr> addresses) {
    constexpr u64 PageSize = 0x1000;
    constexpr size_t MaxLines = 6000;
    Ring& ring = Get();
    const u64 next = ring.next.load();
    const u64 held = std::min(next, EntryCount);
    std::sort(addresses.begin(), addresses.end());
    addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
    for (size_t first = 0; first < addresses.size();) {
        const VAddr page = addresses[first] & ~(PageSize - 1);
        size_t last = first + 1;
        while (last < addresses.size() && addresses[last] < page + PageSize) {
            ++last;
        }
        std::vector<Entry> picked;
        u64 total = 0;
        for (u64 age = 0; age < held; ++age) {
            const Entry& entry = ring.entries[(next - 1 - age) % EntryCount];
            if (entry.address < page + PageSize && page < entry.address + entry.size &&
                total++ < MaxLines) {
                picked.push_back(entry);
            }
        }
        const Entry& oldest = ring.entries[(next - held) % EntryCount];
        LOG_CRITICAL(Render,
                     "[mem-page] {:#x}: {} entries, {} printed; ring holds {} of {} records, back to "
                     "marker {} tick {}",
                     page, total, picked.size(), held, next, held ? oldest.marker : 0,
                     held ? oldest.tick : 0);
        for (auto it = picked.rbegin(); it != picked.rend(); ++it) {
            const Entry& entry = *it;
            std::string words;
            for (size_t i = first; i < last; ++i) {
                words += fmt::format(" | {:#x}: {}", addresses[i], Words(entry, addresses[i]));
            }
            LOG_CRITICAL(Render,
                         "[mem-page] #{} marker {} tick {} {} {:#x}+{:#x} src {:#x} shader {:#x} "
                         "pages {} -> {} over-gpu {} extra {:#x} {}{}",
                         entry.seq, entry.marker, entry.tick, KindNames[u32(entry.kind)],
                         entry.address, entry.size, entry.source, entry.shader,
                         StateText(entry.before), StateText(entry.after), entry.gpu_modified,
                         entry.extra, entry.note, words);
        }
        first = last;
    }
}

} // namespace VideoCore::MemTrace
