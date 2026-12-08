// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <magic_enum/magic_enum.hpp>
#include <xxhash.h>

#include "common/diag_log.h"
#include "common/alignment.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/mem_trace.h"
#include "video_core/perf_counters.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

namespace VideoCore {

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      transfer_semaphore{instance}, memory_semaphore{instance} {
    // nhlport: readback copies on a second queue (NHLPORT_READBACK_DRAIN=1 restores Finish()).
    {
        const char* env = std::getenv("NHLPORT_READBACK_DRAIN");
        transfer_readbacks = !(env && env[0] == '1');
        if (transfer_readbacks) {
            const vk::CommandPoolCreateInfo pool_ci = {
                .flags = vk::CommandPoolCreateFlagBits::eTransient |
                         vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                .queueFamilyIndex = instance.GetTransferQueueFamilyIndex(),
            };
            auto [pool_result, pool] = instance.GetDevice().createCommandPoolUnique(pool_ci);
            ASSERT_MSG(pool_result == vk::Result::eSuccess, "Failed to create transfer pool: {}",
                       vk::to_string(pool_result));
            transfer_pool = std::move(pool);
            const vk::CommandBufferAllocateInfo alloc_info = {
                .commandPool = *transfer_pool,
                .level = vk::CommandBufferLevel::ePrimary,
                .commandBufferCount = 1,
            };
            const auto alloc_result =
                instance.GetDevice().allocateCommandBuffers(&alloc_info, &transfer_cmdbuf);
            ASSERT_MSG(alloc_result == vk::Result::eSuccess, "Failed to allocate transfer cmdbuf");
            LOG_INFO(
                Render, "Readbacks use {} (per-range submission waits)",
                instance.GetTransferQueueFamilyIndex() != instance.GetGraphicsQueueFamilyIndex()
                    ? "a separate copy/compute engine"
                    : (instance.HasTransferQueue() ? "the transfer queue" : "the graphics queue"));
        }
    }
    // NHLPORT_STREAM_REUSE: 1 = reuse repeated copies, 2 = copy and verify; default always copy.
    if (const char* env = std::getenv("NHLPORT_STREAM_REUSE")) {
        stream_reuse_mode = env[0] == '1' ? 1 : (env[0] == '2' ? 2 : 0);
    }
    const auto queue_families = instance.GetBufferQueueFamilies();
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = ARENA_PAGE_SIZE,
        .usage = ARENA_USAGE,
        .sharingMode =
            queue_families.size() > 1 ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = static_cast<u32>(queue_families.size()),
        .pQueueFamilyIndices = queue_families.data(),
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = ARENA_PAGE_SIZE / block_size;
    blocks_per_arena_page_shift = ARENA_PAGE_BITS - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * NUM_ARENA_PAGES) * sizeof(vk::DeviceAddress);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * NUM_ARENA_PAGES);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
}

BufferCache::~BufferCache() = default;

void BufferCache::TickFrame() {
    if (std::exchange(fault_process_pending, false)) {
        fault_manager->ProcessFaultBuffer();
    }
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format(
            "buf-inval f{} addr {:#x} size {:#x} gpumod {} thread {}",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), device_addr, size,
            IsRegionGpuModified(device_addr, size) ? 1 : 0, Common::GetCurrentThreadName()));
    }
    const u8 before = MemTrace::State(device_addr, size);
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, assume_locks);
    });
    if (MemTrace::Enabled()) {
        MemTrace::Add({MemTrace::Kind::CpuMark, device_addr, size, 0, "cpu write fault",
                       before != MemTrace::NoState && (before & 1) != 0, 0, before});
    }
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    // nhlport: which guest regions force GPU->CPU readbacks (first 40, then every 1000th)
    {
        static std::atomic<u64> count{0};
        const u64 n = count.fetch_add(1, std::memory_order_relaxed);
        if (n < 40 || n % 1000 == 0) {
            LOG_INFO(Render, "readback #{}: addr {:#x} size {:#x} {} thread {} pm4 {:#x}", n, device_addr,
                     size, is_write ? "cpu-write" : "cpu-read", Common::GetCurrentThreadName(),
                     VideoCore::Perf::current_pm4);
        }
    }
    (is_write ? Diag::C::readback_cpu_write : Diag::C::readback_cpu_read)
        .fetch_add(1, std::memory_order_relaxed);
    const auto flush_request = [this, device_addr, size, is_write] {
        const u32 first_block = device_addr >> block_shift;
        const u32 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);

        // GPU-modified ranges come as many small scattered islands,
        // so the download is widened to a window around the request
        constexpr u64 WindowSize = 512_KB;
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
        const VAddr window_start =
            std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena->cpu_addr);
        const VAddr window_end = std::min<VAddr>(
            std::max<VAddr>(window_start + WindowSize, device_addr + size), arena_end);
        DownloadMemory(arena, window_start, window_end - window_start);
        if (is_write) {
            const u8 before = MemTrace::State(device_addr, size);
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
            if (MemTrace::Enabled()) {
                MemTrace::Add({MemTrace::Kind::CpuMark, device_addr, size, 0, "after write readback",
                               false, 0, before});
            }
        }
    };
    if (assume_locks) {
        flush_request();
    } else {
        liverpool->SendCommand<true>(std::move(flush_request));
    }
}

bool BufferCache::InlineData(VAddr address, const void* data, u32 num_bytes) {
    if (address % 4 != 0 || num_bytes % 4 != 0 || num_bytes == 0 || num_bytes > 65536) {
        return false;
    }
    // Labels outside the guest mappings (e.g. emulator-side addresses above the GPU range) keep
    // the plain store; TryWriteBacking asserts on them.
    if (!memory->IsValidGpuMapping(address, num_bytes) || !memory->IsValidMapping(address, num_bytes)) {
        return false;
    }
    if (!memory->TryWriteBacking(std::bit_cast<void*>(address), data, num_bytes)) {
        return false;
    }
    if (IsRegionGpuModified(address, num_bytes)) {
        // The GPU copy is authoritative; patch it so shaders and later readbacks see the write.
        const auto [buffer, offset] = ObtainBuffer(address, num_bytes, true);
        runtime.InlineData(buffer, offset, data, num_bytes);
        return true;
    }
    // nhlport: a resident GPU copy gets the value as well instead of marking the page
    // CPU-modified. The next upload of a CPU-modified page copies the whole host page over
    // GPU-written ranges that share it, and unlike a guest write this path has no readback first:
    // NHL 24 keeps its fence labels next to the tile counters and indirect dispatch arguments of
    // the deferred lighting, which lost tile columns (black rectangles) in cutscenes whenever the
    // dynamic resolution changed between frames.
    const u64 first_block = address >> block_shift;
    const u64 last_block = (address + num_bytes - 1) >> block_shift;
    bool resident = true;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64, u64) { resident = false; });
    if (!resident) {
        const u8 before = MemTrace::State(address, num_bytes);
        memory_tracker->MarkRegionAsCpuModified(address, num_bytes);
        if (MemTrace::Enabled()) {
            MemTrace::Add({MemTrace::Kind::CpuMark, address, num_bytes, 0, "write-data not resident",
                           false, 0, before});
        }
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format(
                "inline f{} addr {:#x} size {} not-resident cpu-marked",
                VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), address, num_bytes));
        }
        return true;
    }
    const auto* arena = GetArena(first_block, last_block);
    runtime.InlineData(arena, arena->Offset(address), data, num_bytes);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("inline f{} addr {:#x} size {} gpu-patched",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address, num_bytes));
    }
    return true;
}

void BufferCache::NoteGpuWrite(VAddr device_addr, u64 size) {
    const u64 tick = scheduler.CurrentTick();
    const u64 first = device_addr >> WRITE_TICK_WINDOW_BITS;
    const u64 last = (device_addr + size - 1) >> WRITE_TICK_WINDOW_BITS;
    for (u64 w = first; w <= last; ++w) {
        gpu_write_ticks[w] = tick;
    }
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size) {
    VideoCore::Perf::gpu_signals.fetch_add(1, std::memory_order_relaxed);
    boost::container::small_vector<vk::BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    const u8 window_before = MemTrace::State(device_addr, size);
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
    });
    // nhlport: the submission that has to be complete before the copy may read the data.
    u64 max_tick = 0;
    bool ticks_known = true;
    for (const auto& copy : copies) {
        const VAddr start = arena_base + copy.srcOffset;
        const u64 first = start >> WRITE_TICK_WINDOW_BITS;
        const u64 last = (start + copy.size - 1) >> WRITE_TICK_WINDOW_BITS;
        for (u64 w = first; w <= last; ++w) {
            const auto it = gpu_write_ticks.find(w);
            if (it == gpu_write_ticks.end()) {
                ticks_known = false;
            } else {
                max_tick = std::max(max_tick, it->second);
            }
        }
    }
    if (ticks_known) {
        VideoCore::Perf::readback_tick_known.fetch_add(1, std::memory_order_relaxed);
        if (max_tick < scheduler.CurrentTick()) {
            VideoCore::Perf::readback_tick_old.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (total_size_bytes == 0) {
        if (MemTrace::Enabled()) {
            MemTrace::Add({MemTrace::Kind::GpuUnmark, device_addr, size, 0,
                           "nothing to copy, bits left as they were", false, 0, window_before});
        }
        return;
    }
    const auto download = staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    VideoCore::Perf::readback_calls.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::readback_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        std::string ranges;
        for (size_t i = 0; i < copies.size() && i < 8; ++i) {
            ranges += fmt::format(" [{:#x}+{:#x}]", arena_base + copies[i].srcOffset, copies[i].size);
        }
        VideoCore::Perf::DrawLog(fmt::format(
            "readback f{} window {:#x}+{:#x} ranges {} bytes {} max_tick {} known {} current {} thread {}:{}",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), device_addr, size,
            copies.size(), total_size_bytes, max_tick, ticks_known ? 1 : 0, scheduler.CurrentTick(),
            Common::GetCurrentThreadName(), ranges));
    }
    // nhlport: which GPU-written ranges a readback actually downloads (first 40, then every 500th)
    {
        static std::atomic<u64> count{0};
        const u64 n = count.fetch_add(1, std::memory_order_relaxed);
        if (n < 40 || n % 500 == 0) {
            std::string ranges;
            for (size_t i = 0; i < copies.size() && i < 6; ++i) {
                ranges += fmt::format(" [{:#x}+{:#x}]", arena_base + copies[i].srcOffset, copies[i].size);
            }
            LOG_INFO(Render, "readback ranges #{}: window {:#x}+{:#x} -> {} ranges, {} bytes:{}{}", n, device_addr,
                     size, copies.size(), total_size_bytes, ranges, copies.size() > 6 ? " ..." : "");
        }
    }
    if (transfer_readbacks) {
        // Writes still sitting in the open command buffer must be submitted first; their
        // submission signals CurrentTick(). Anything older is already in flight or done.
        if (!ticks_known || max_tick >= scheduler.CurrentTick()) {
            max_tick = scheduler.CurrentTick();
            Vulkan::SubmitInfo info{};
            scheduler.Flush(info);
        }
        const auto reset_result = transfer_cmdbuf.reset();
        ASSERT(reset_result == vk::Result::eSuccess);
        const vk::CommandBufferBeginInfo begin_info = {
            .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
        };
        const auto begin_result = transfer_cmdbuf.begin(begin_info);
        ASSERT(begin_result == vk::Result::eSuccess);
        transfer_cmdbuf.copyBuffer(arena->Handle(), download.buffer->Handle(), copies);
        const auto end_result = transfer_cmdbuf.end();
        ASSERT(end_result == vk::Result::eSuccess);

        const u64 signal_value = transfer_semaphore.NextTick();
        const vk::Semaphore wait_sem = scheduler.GetWorkSemaphore()->Handle();
        const vk::Semaphore signal_sem = transfer_semaphore.Handle();
        const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
        const vk::TimelineSemaphoreSubmitInfo timeline_si = {
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = &max_tick,
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &signal_value,
        };
        const vk::SubmitInfo submit_info = {
            .pNext = &timeline_si,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &wait_sem,
            .pWaitDstStageMask = &wait_stage,
            .commandBufferCount = 1,
            .pCommandBuffers = &transfer_cmdbuf,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &signal_sem,
        };
        {
            std::scoped_lock lk{Vulkan::Scheduler::submit_mutex};
            const auto submit_result = instance.GetTransferQueue().submit(submit_info);
            if (submit_result != vk::Result::eSuccess) {
                Vulkan::ReportGpuFailure("readback submit", submit_result);
            }
            ASSERT_MSG(submit_result == vk::Result::eSuccess, "Readback submit failed: {}",
                       vk::to_string(submit_result));
        }
        VideoCore::Perf::gpu_waits.fetch_add(1, std::memory_order_relaxed);
        const auto wait_start = std::chrono::steady_clock::now();
        transfer_semaphore.Wait(signal_value);
        const auto waited_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - wait_start)
                                   .count();
        VideoCore::Perf::gpu_stall_ns.fetch_add(waited_ns, std::memory_order_relaxed);
        Diag::C::readback_wait_ns.fetch_add(static_cast<u64>(waited_ns), std::memory_order_relaxed);
        if (waited_ns > 1000000000LL) {
            // nhlport: a wait this long means the GPU stopped; record what it was doing while
            // the checkpoints are still there (the next call usually dies on an assertion).
            if (waited_ns > 3000000000LL) {
                Vulkan::ReportGpuFailure("readback wait", vk::Result::eErrorDeviceLost);
            }
            LOG_WARNING(Render, "readback waited {} ms: graphics tick {} (current {}, known {}), "
                                "transfer value {} (known {}), {} ranges {} bytes, window {:#x}",
                        waited_ns / 1000000, max_tick, scheduler.CurrentTick(),
                        scheduler.GetWorkSemaphore()->KnownGpuTick(), signal_value,
                        transfer_semaphore.KnownGpuTick(), copies.size(), total_size_bytes,
                        device_addr);
        }
    } else {
        runtime.CopyBuffer(arena, download.buffer, copies);
        const auto finish_start = std::chrono::steady_clock::now();
        scheduler.Finish();
        Diag::C::readback_wait_ns.fetch_add(
            static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - finish_start)
                                 .count()),
            std::memory_order_relaxed);
    }

    download.buffer->Invalidate(download.offset, download.size);
    for (const auto& copy : copies) {
        auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
        memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                copy.size);
        if (MemTrace::Enabled()) {
            // extra: the graphics tick the copy waited for
            MemTrace::Add({MemTrace::Kind::Readback, arena_base + copy.srcOffset, copy.size, 0,
                           transfer_readbacks ? "transfer queue" : "graphics queue drain", true,
                           transfer_readbacks ? max_tick : scheduler.CurrentTick()},
                          download.mapped + (copy.dstOffset - download.offset));
        }
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, false);
    if (MemTrace::Enabled()) {
        MemTrace::Add({MemTrace::Kind::GpuUnmark, device_addr, size, 0, "readback window", false, 0,
                       window_before});
    }
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer) {
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    if (!is_written && size <= STREAM_THRESHOLD && !IsRegionGpuModified(device_addr, size)) {
        // nhlport: draws bind the same small constant buffers over and over (about 6 binds per
        // draw, 14 MB per frame). A copy made earlier is reused while nothing could have changed
        // the guest bytes legitimately: same host submission, no label/fence write or interrupt
        // from this thread since (the only way the game learns its buffers were consumed), no
        // GPU write, and the stream buffer has not wrapped.
        StreamCopy* slot = nullptr;
        bool same = false;
        const u32 signals = VideoCore::Perf::gpu_signals.load(std::memory_order_relaxed);
        const u32 tick = static_cast<u32>(scheduler.CurrentTick());
        if (stream_reuse_mode != 0) {
            slot = &stream_copies[((device_addr * 0x9E3779B97F4A7C15ull) ^ size) >> 51];
            same = slot->addr == device_addr && slot->size == size &&
                   slot->wraps == stream_buffer.Wraps() && slot->signals == signals &&
                   slot->tick == tick;
            if (same && stream_reuse_mode == 1) {
                return {&stream_buffer, slot->offset};
            }
        }
        const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        if (slot) {
            u64 hash = 0;
            if (stream_reuse_mode == 2) {
                // Check mode: copy as usual and count reuses that would have been wrong. The
                // guest bytes are hashed (the stream memory is write-combined, never read it).
                std::array<u8, STREAM_THRESHOLD> tmp;
                memory->CopySparseMemory(device_addr, tmp.data(), size);
                hash = XXH3_64bits(tmp.data(), size);
                ++stream_stats.copies;
                stream_stats.hits += same;
                stream_stats.stale += same && slot->hash != hash;
                if ((stream_stats.copies & 0x3FFFFF) == 0) {
                    LOG_WARNING(Render, "[stream-reuse] {} copies, {} reusable, {} would be stale",
                                stream_stats.copies, stream_stats.hits, stream_stats.stale);
                }
            }
            *slot = {device_addr, offset, hash, size, stream_buffer.Wraps(), signals, tick};
        }
        return {&stream_buffer, offset};
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    const u8 before = is_written ? MemTrace::State(device_addr, size) : MemTrace::NoState;
    SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    if (is_written) {
        gpu_modified_ranges.Add(device_addr, size);
        NoteGpuWrite(device_addr, size);
        if (MemTrace::Enabled()) {
            MemTrace::Add({MemTrace::Kind::GpuWrite, device_addr, size, 0, "", true, 0, before});
        }
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size, false);
    }
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionGpuModified(addr, size);
}

void BufferCache::SynchronizeDmaBuffers() {
    fault_process_pending = true;
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (ARENA_PAGE_BITS - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    ASSERT_MSG(last_page - first_page <= 1,
               "Buffer request cannot span more than two VA arena pages");

    const auto* first_arena = address_space[first_page];
    const auto* last_arena = address_space[last_page];
    if (first_arena == last_arena) {
        if (!first_arena) {
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            const auto* new_arena =
                &arenas.emplace_back(instance, base_block << block_shift,
                                     num_pages << ARENA_PAGE_BITS, MemoryType::Sparse);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
        }
        return address_space[first_page];
    }

    LOG_WARNING(Render, "Migrating arena");

    const u64 first_addr = first_arena ? first_arena->cpu_addr : (first_page << ARENA_PAGE_BITS);
    const u64 first_size = first_arena ? first_arena->size_bytes : ARENA_PAGE_SIZE;
    const u64 last_size = last_arena ? last_arena->size_bytes : ARENA_PAGE_SIZE;

    const u64 base_block = first_addr >> block_shift;
    const u64 total_size = first_size + last_size;
    const u64 end_block = (first_addr + total_size) >> block_shift;
    auto* new_arena = &arenas.emplace_back(instance, first_addr, total_size, MemoryType::Sparse);
    resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
        const u64 start = std::max(base_block, backing.start);
        const u64 end = std::min(end_block, backing.end);
        QueueArenaBind(new_arena, vk::SparseMemoryBind{
            .resourceOffset = (start - base_block) << block_shift,
            .size = (end - start) << block_shift,
            .memory = backing.memory,
            .memoryOffset = (backing.offset + start - backing.start) << block_shift,
        });
    });

    u64 base_page = first_addr >> ARENA_PAGE_BITS;
    for (u32 page = 0; page < (first_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    base_page = last_page;
    for (u32 page = 0; page < (last_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    return new_arena;
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    // nhlport: note the use, so idle allocations can be released under memory pressure.
    resident_ranges.ForEachInRange(first_block, last_block + 1, [&](const Backing& backing) {
        if (const auto it = arena_allocations.find(AllocationKey(backing.memory));
            it != arena_allocations.end()) {
            it->second.last_use = frame_tick;
        }
    });

    if (bind_ranges.Empty()) {
        return;
    }

    const vk::MemoryAllocateFlagsInfo alloc_flags = {
        .flags = vk::MemoryAllocateFlagBits::eDeviceAddress,
    };
    const vk::MemoryAllocateInfo alloc_info = {
        .pNext = &alloc_flags,
        .allocationSize = resident_blocks << block_shift,
        .memoryTypeIndex = arena_memory_type_index,
    };
    const auto device_memory = Vulkan::Check(instance.GetDevice().allocateMemory(alloc_info));
    arena_memory_bytes += alloc_info.allocationSize;
    arena_allocations[AllocationKey(device_memory)] = {alloc_info.allocationSize, frame_tick};

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    u64 memory_offset{};
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = memory_offset >> block_shift;
        resident_ranges.Add(backing);

        LOG_DEBUG(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const vk::SparseMemoryBind bind = {
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        };
        QueueArenaBind(arena, bind);
        memory_offset += bind.size;

        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    boost::container::small_vector<u8, 4> states_before;
    memory_tracker->ForEachUploadRange(device_addr, size, is_written, [&](u64 addr, u64 size) {
        copies.emplace_back(total_size_bytes, addr, size);
        states_before.push_back(MemTrace::State(addr, size));
        total_size_bytes += size;
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            // nhlport trace: a host page copied over ranges the GPU wrote ("clobber")
            gpu_modified_ranges.ForEachInRange(addr, size, [&](VAddr start, VAddr end) {
                VideoCore::Perf::DrawLog(fmt::format(
                    "clobber f{} req {:#x}+{:#x} {} upload {:#x}+{:#x} over gpu {:#x}+{:#x} thread {}",
                    VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), device_addr, size,
                    is_written ? "w" : "r", addr, size, start, end - start,
                    Common::GetCurrentThreadName()));
            });
        }
    });
    if (!copies.empty()) {
        const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
        size_t index = 0;
        for (auto& copy : copies) {
            const u8 before = states_before[index++];
            if (MemTrace::Enabled()) {
                bool over_gpu = false;
                gpu_modified_ranges.ForEachInRange(copy.dstOffset, copy.size,
                                                   [&](VAddr, VAddr) { over_gpu = true; });
                // source: the range whose binding asked for the upload
                MemTrace::Push({MemTrace::Kind::Upload, copy.dstOffset, copy.size, device_addr,
                                is_written ? "for a write" : "for a read", over_gpu,
                                u64(VkBuffer(arena->Handle())), before},
                               copy.size <= MemTrace::MaxPayload ? copy.size : 0,
                               [&](u8* dst, u64 offset, u64 bytes) {
                                   memory->CopySparseMemory(copy.dstOffset + offset, dst, bytes);
                               });
            }
            memory->CopySparseMemory(copy.dstOffset, staging.mapped + copy.srcOffset, copy.size);
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        staging.Flush();
        runtime.CopyBuffer(staging.buffer, arena, copies);
    }
    if (is_texel_buffer && !is_written) {
        const bool from_image = SynchronizeMemoryFromImage(arena, device_addr, size);
        if (from_image && MemTrace::Enabled()) {
            MemTrace::Add({MemTrace::Kind::FromImage, device_addr, size});
        }
        return from_image;
    }
    return false;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    if (auto type = texture_cache.IsMeta(device_addr)) {
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else if (*type == TextureCache::MetaType::CMask) {
            // nhlport: NHL 24 (Frostbite) reads colour-buffer CMASK surfaces from compute
            // shaders. The emulator applies fast clears to the image itself, so the metadata it
            // hands out mirrors the tracked state: while the surface is fast-cleared every 4-bit
            // tile entry reads 0x0 ("cleared"), otherwise 0xF ("fully expanded"), the counterpart
            // of the HTile case above.
            const bool cleared = texture_cache.IsMetaCleared(device_addr, 0);
            const u32 cmask_fill = cleared ? 0u : 0xffffffffu;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, cmask_fill);
            // The game then treats every 4x4 block of the target as drawn (NHL 24 UI coverage
            // mask); remembered for the diagnostic log.
            if (!texture_cache.IsMetaShaderRead(device_addr)) {
                texture_cache.MarkMetaShaderRead(device_addr);
                LOG_INFO(Render_Vulkan, "CMASK {:#x} ({}) is read by a shader", device_addr,
                         texture_cache.DescribeMeta(device_addr));
            }
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        return false;
    }
    Image& image = texture_cache.GetImage(image_id);
    const VAddr image_addr = image.info.guest_address;
    const VAddr image_end = image_addr + image.info.guest_size;
    // The image lookup works in 256-byte buckets, so a neighbouring texel buffer can hit an
    // image it does not touch. A view starting inside the image tiles the whole image in place.
    if (device_addr < image_addr || device_addr >= image_end) {
        return false;
    }
    if (device_addr != image_addr) {
        if (!arena->IsInBounds(image_addr, image.info.guest_size)) {
            return false;
        }
        EnsureResident(arena, image_addr >> block_shift, (image_end - 1) >> block_shift);
    }
    const u64 arena_offset = arena->Offset(image_addr);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    return true;
}

u64 BufferCache::GetIdleArenaBytes(u64 min_idle_frames) const {
    u64 bytes = 0;
    for (const auto& [key, allocation] : arena_allocations) {
        if (frame_tick - allocation.last_use >= min_idle_frames) {
            bytes += allocation.size;
        }
    }
    return bytes;
}

u64 BufferCache::ReleaseIdleMemory(u64 min_idle_frames, bool wait) {
    // NHLPORT_BUFFER_RELEASE=0 keeps all arena memory, as before.
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_BUFFER_RELEASE");
        return !(v && *v == '0');
    }();
    if (!enabled) {
        return 0;
    }
    absl::flat_hash_map<u64, vk::DeviceMemory> idle;
    for (const auto& [key, allocation] : arena_allocations) {
        if (frame_tick - allocation.last_use >= min_idle_frames) {
            idle.emplace(key, vk::DeviceMemory{});
        }
    }
    if (idle.empty()) {
        return 0;
    }
    struct Range {
        u64 start;
        u64 end;
        u64 key;
    };
    std::vector<Range> ranges;
    for (const Backing& backing : resident_ranges) {
        const u64 key = AllocationKey(backing.memory);
        const auto it = idle.find(key);
        if (it == idle.end()) {
            continue;
        }
        it->second = backing.memory;
        ranges.push_back({backing.start, backing.end, key});
    }
    // Memory holding anything the GPU wrote stays: that data exists nowhere else.
    for (const Range& range : ranges) {
        if (IsRegionGpuModified(range.start << block_shift,
                                (range.end - range.start) << block_shift)) {
            idle.erase(range.key);
        }
    }
    u64 freed = 0;
    u64 unbound = 0;
    for (const Range& range : ranges) {
        if (!idle.contains(range.key)) {
            continue;
        }
        const VAddr addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        // A migrated arena leaves its predecessors bound to the same memory.
        for (const Buffer& arena : arenas) {
            const u64 begin = std::max<u64>(addr, arena.cpu_addr);
            const u64 end = std::min<u64>(addr + size, arena.cpu_addr + arena.size_bytes);
            if (begin >= end) {
                continue;
            }
            QueueArenaBind(&arena, vk::SparseMemoryBind{
                .resourceOffset = begin - arena.cpu_addr,
                .size = end - begin,
            });
        }
        runtime.FillBuffer(bda_pagetable_buffer.get(), range.start * sizeof(vk::DeviceAddress),
                           (range.end - range.start) * sizeof(vk::DeviceAddress), 0u);
        const u8 before = MemTrace::State(addr, size);
        memory_tracker->MarkRegionAsCpuModified(addr, size);
        if (MemTrace::Enabled()) {
            MemTrace::Add({MemTrace::Kind::CpuMark, addr, size, 0, "idle memory released", false, 0,
                           before});
        }
        resident_ranges.Remove(range.start, range.end);
        ++unbound;
    }
    if (unbound == 0) {
        return 0;
    }
    // The next submission carries the unbind and waits for it; once the GPU has passed that
    // submission nothing refers to the memory.
    if (wait) {
        scheduler.Finish();
    }
    const auto device = instance.GetDevice();
    u64 count = 0;
    std::vector<vk::DeviceMemory> to_free;
    for (const auto& [key, memory] : idle) {
        const auto it = arena_allocations.find(key);
        if (it == arena_allocations.end() || !memory) {
            continue;
        }
        if (wait) {
            device.freeMemory(memory);
        } else {
            to_free.push_back(memory);
        }
        freed += it->second.size;
        arena_memory_bytes -= it->second.size;
        arena_allocations.erase(it);
        ++count;
    }
    if (!to_free.empty()) {
        scheduler.DeferOperation([device, to_free = std::move(to_free)] {
            for (const auto memory : to_free) {
                device.freeMemory(memory);
            }
        });
    }
    if (wait || freed >= 16_MB) {
        LOG_WARNING(Render, "[vram] released {} idle buffer allocations ({} MB, {} ranges){}",
                    count, freed >> 20, unbound, wait ? "" : " in the background");
    }
    return freed;
}

void BufferCache::QueueArenaBind(const Buffer* arena, const vk::SparseMemoryBind& bind) {
    auto& binds = BindsForArena(arena)->binds;
    const u64 begin = bind.resourceOffset;
    const u64 end = begin + bind.size;
    const auto overlaps = [begin, end](const vk::SparseMemoryBind& other) {
        return other.resourceOffset < end && begin < other.resourceOffset + other.size;
    };
    if (std::ranges::none_of(binds, overlaps)) {
        binds.push_back(bind);
        return;
    }
    boost::container::small_vector<vk::SparseMemoryBind, 32> kept;
    for (const vk::SparseMemoryBind& old : binds) {
        if (!overlaps(old)) {
            kept.push_back(old);
            continue;
        }
        const u64 old_begin = old.resourceOffset;
        const u64 old_end = old_begin + old.size;
        const u64 from = std::max<u64>(begin, old_begin);
        LOG_WARNING(Render, "[sparse-overlap] #{}: {:#x}+{:#x} pending {} replaced by {} tick {}",
                    ++replaced_binds, arena->cpu_addr + from, std::min<u64>(end, old_end) - from,
                    old.memory ? "bind" : "unbind", bind.memory ? "bind" : "unbind",
                    scheduler.CurrentTick());
        if (old_begin < begin) {
            vk::SparseMemoryBind head = old;
            head.size = begin - old_begin;
            kept.push_back(head);
        }
        if (old_end > end) {
            vk::SparseMemoryBind tail = old;
            tail.resourceOffset = end;
            tail.size = old_end - end;
            if (tail.memory) {
                tail.memoryOffset += end - old_begin;
            }
            kept.push_back(tail);
        }
    }
    kept.push_back(bind);
    binds = std::move(kept);
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    // Bind batches are unordered without this, and a range can be unbound by one and bound again
    // by the next.
    const u64 previous_tick = signal_tick - 1;
    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = 1u,
        .pWaitSemaphoreValues = &previous_tick,
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = 1u,
        .pWaitSemaphores = &signal_sema,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    auto submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
    if (submit_result == vk::Result::eErrorDeviceLost) {
        Vulkan::ReportGpuFailure("sparse bind", submit_result);
    }
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    pending_binds.clear();
}

} // namespace VideoCore
