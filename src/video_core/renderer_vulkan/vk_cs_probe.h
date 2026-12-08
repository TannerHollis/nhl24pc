// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <vector>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/logging/log.h"
#include "common/types.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

// nhlport diagnostic, NHLPORT_PROBE_CS=<compute shader hash, hex>: for every dispatch of that shader,
// the head of each bound buffer as the GPU sees it right before the dispatch (and as guest memory
// holds it while recording), and the head of each written buffer right after it. Dumped for single
// destination addresses after a GPU failure.
namespace Vulkan {

class CsProbe {
public:
    static constexpr u32 MaxBindings = 4;
    static constexpr u32 HeadBytes = 256;
    static constexpr u32 AfterBytes = 32;
    static constexpr u32 SlotCount = 8192;
    static constexpr u32 SlotBytes = MaxBindings * (HeadBytes + AfterBytes);
    static constexpr u32 NotCopied = 0xdeadbeef;

    struct Binding {
        VAddr address{};
        u32 size{};
        bool written{};
        bool gpu_modified{};
        const VideoCore::Buffer* buffer{};
        u64 offset{};
    };

    static u64 Watched() {
        static const u64 hash = [] {
            const char* env = std::getenv("NHLPORT_PROBE_CS");
            return env ? std::strtoull(env, nullptr, 16) : 0ull;
        }();
        return hash;
    }

    // Filled while the watched shader's buffers are bound, in binding order.
    void Bound(const Binding& binding) {
        if (pending.size() < MaxBindings) {
            pending.push_back(binding);
        }
    }

    // After the barriers of the dispatch, before it.
    void Before(const Instance& instance, Scheduler& scheduler, std::array<u32, 3> dims,
                VAddr indirect, s32 queue, std::span<const u32> srt, std::span<const u32> user_data) {
        if (!ring) {
            ring = std::make_unique<VideoCore::Buffer>(instance, 0, u64{SlotBytes} * SlotCount,
                                                       VideoCore::MemoryType::HostCached,
                                                       "compute probe");
            entries.resize(SlotCount);
            LOG_CRITICAL(Render, "[cs-probe] first dispatch of shader {:#x}: {} bindings, queue {}",
                         Watched(), pending.size(), queue);
        }
        const u32 slot = next % SlotCount;
        const u64 base = u64{slot} * SlotBytes;
        for (u32 i = 0; i < SlotBytes; i += 4) {
            std::memcpy(ring->mapped_data.data() + base + i, &NotCopied, 4);
        }
        ring->Flush(base, SlotBytes);
        Entry& entry = entries[slot];
        entry = {};
        entry.number = next;
        entry.marker = instance.NextCrashMarker();
        entry.tick = scheduler.CurrentTick();
        entry.queue = queue;
        entry.dims = dims;
        entry.indirect = indirect;
        entry.num_bindings = u32(pending.size());
        std::copy_n(srt.begin(), std::min(srt.size(), entry.srt.size()), entry.srt.begin());
        std::copy_n(user_data.begin(), std::min(user_data.size(), entry.user_data.size()),
                    entry.user_data.begin());
        const auto cmdbuf = scheduler.CommandBuffer();
        Barrier(cmdbuf, vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryWrite,
                vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferRead);
        for (u32 i = 0; i < entry.num_bindings; ++i) {
            const Binding& binding = pending[i];
            entry.bindings[i] = binding;
            const u32 bytes = std::min(binding.size, HeadBytes) & ~3u;
            if (!binding.buffer || bytes == 0) {
                continue;
            }
            Core::Memory::Instance()->CopySparseMemory(
                binding.address, reinterpret_cast<u8*>(entry.cpu[i].data()), bytes);
            cmdbuf.copyBuffer(binding.buffer->Handle(), ring->Handle(),
                              vk::BufferCopy{.srcOffset = binding.offset,
                                             .dstOffset = base + i * HeadBytes,
                                             .size = bytes});
        }
    }

    // Right after the dispatch.
    void After(Scheduler& scheduler) {
        const u32 slot = next++ % SlotCount;
        const u64 base = u64{slot} * SlotBytes;
        const auto cmdbuf = scheduler.CommandBuffer();
        Barrier(cmdbuf, vk::PipelineStageFlagBits2::eComputeShader,
                vk::AccessFlagBits2::eShaderWrite, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
        for (u32 i = 0; i < pending.size(); ++i) {
            const Binding& binding = pending[i];
            const u32 bytes = std::min(binding.size, AfterBytes) & ~3u;
            if (!binding.written || !binding.buffer || bytes == 0) {
                continue;
            }
            cmdbuf.copyBuffer(
                binding.buffer->Handle(), ring->Handle(),
                vk::BufferCopy{.srcOffset = binding.offset,
                               .dstOffset = base + MaxBindings * HeadBytes + i * AfterBytes,
                               .size = bytes});
        }
        Barrier(cmdbuf, vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
        pending.clear();
    }

    // Every held dispatch that wrote into [address, address+16). The read buffers of the newest one
    // are added to inputs.
    void Dump(const char* label, VAddr address, std::vector<VAddr>& inputs) {
        if (!ring) {
            LOG_CRITICAL(Render, "[cs-probe] no dispatch of shader {:#x} was recorded", Watched());
            return;
        }
        ring->Invalidate(0, u64{SlotBytes} * SlotCount);
        const u32 held = std::min(next, SlotCount);
        std::vector<u32> picked;
        for (u32 age = 0; age < held && picked.size() < 4; ++age) {
            const u32 slot = (next - 1 - age) % SlotCount;
            const Entry& entry = entries[slot];
            for (u32 i = 0; i < entry.num_bindings; ++i) {
                const Binding& binding = entry.bindings[i];
                if (binding.written && binding.address < address + 16 &&
                    address < binding.address + binding.size) {
                    picked.push_back(slot);
                    break;
                }
            }
        }
        LOG_CRITICAL(Render,
                     "[cs-probe] {} slot {:#x}: {} dispatches recorded, {} held, oldest marker {}, {} "
                     "wrote here",
                     label, address, next, held,
                     held ? entries[(next - held) % SlotCount].marker : 0, picked.size());
        if (!picked.empty()) {
            const Entry& newest = entries[picked.front()];
            for (u32 i = 0; i < newest.num_bindings; ++i) {
                if (!newest.bindings[i].written) {
                    inputs.push_back(newest.bindings[i].address);
                }
            }
        }
        for (auto it = picked.rbegin(); it != picked.rend(); ++it) {
            const Entry& entry = entries[*it];
            LOG_CRITICAL(Render,
                         "[cs-probe] {} #{} marker {} tick {} queue {} dims {} {} {} indirect {:#x} "
                         "srt {:08x} user-data {:08x}",
                         label, entry.number, entry.marker, entry.tick, entry.queue, entry.dims[0],
                         entry.dims[1], entry.dims[2], entry.indirect, fmt::join(entry.srt, " "),
                         fmt::join(entry.user_data, " "));
            const u8* data = ring->mapped_data.data() + u64{*it} * SlotBytes;
            // Binding 0's third dword, if small, indexes into the other buffers (a copy's source).
            const u32 index = entry.cpu[0][2];
            for (u32 i = 0; i < entry.num_bindings; ++i) {
                const Binding& binding = entry.bindings[i];
                const u32 words = std::min(binding.size, HeadBytes) / 4;
                if (words == 0) {
                    continue;
                }
                std::array<u32, HeadBytes / 4> gpu{};
                std::array<u32, HeadBytes / 4> now{};
                std::memcpy(gpu.data(), data + i * HeadBytes, words * 4);
                Core::Memory::Instance()->CopySparseMemory(
                    binding.address, reinterpret_cast<u8*>(now.data()), words * 4);
                const u32 shown = std::min(words, 8u);
                LOG_CRITICAL(Render,
                             "[cs-probe] {} #{} binding {} {:#x}+{:#x}{} gpu-modified {} | gpu before "
                             "{:08x} | cpu at record {:08x} | cpu now {:08x}",
                             label, entry.number, i, binding.address, binding.size,
                             binding.written ? " written" : "", binding.gpu_modified,
                             fmt::join(gpu.begin(), gpu.begin() + shown, " "),
                             fmt::join(entry.cpu[i].begin(), entry.cpu[i].begin() + shown, " "),
                             fmt::join(now.begin(), now.begin() + shown, " "));
                if (i != 0 && index >= shown && index + 4 <= words) {
                    LOG_CRITICAL(Render,
                                 "[cs-probe] {} #{} binding {} at dword {}: gpu before {:08x} | cpu at "
                                 "record {:08x}",
                                 label, entry.number, i, index,
                                 fmt::join(gpu.begin() + index, gpu.begin() + index + 4, " "),
                                 fmt::join(entry.cpu[i].begin() + index,
                                           entry.cpu[i].begin() + index + 4, " "));
                }
                if (binding.written) {
                    std::array<u32, AfterBytes / 4> after{};
                    const u32 count = std::min(binding.size, AfterBytes) / 4;
                    std::memcpy(after.data(),
                                data + MaxBindings * HeadBytes + i * AfterBytes, count * 4);
                    LOG_CRITICAL(Render, "[cs-probe] {} #{} binding {} gpu after {:08x}", label,
                                 entry.number, i,
                                 fmt::join(after.begin(), after.begin() + count, " "));
                }
            }
        }
    }

private:
    struct Entry {
        u32 number;
        u64 marker;
        u64 tick;
        s32 queue;
        std::array<u32, 3> dims;
        VAddr indirect;
        std::array<u32, 8> srt;
        std::array<u32, 16> user_data;
        u32 num_bindings;
        std::array<Binding, MaxBindings> bindings;
        std::array<std::array<u32, HeadBytes / 4>, MaxBindings> cpu;
    };

    static void Barrier(vk::CommandBuffer cmdbuf, vk::PipelineStageFlags2 src_stage,
                        vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
                        vk::AccessFlags2 dst_access) {
        const vk::MemoryBarrier2 barrier = {
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
        };
        cmdbuf.pipelineBarrier2(
            vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    }

    std::vector<Binding> pending;
    std::vector<Entry> entries;
    std::unique_ptr<VideoCore::Buffer> ring;
    u32 next = 0;
};

} // namespace Vulkan
