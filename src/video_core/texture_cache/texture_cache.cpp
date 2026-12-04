// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <array>
#include <bit>
#include <span>
#include "common/diag_log.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include <map>
#include <set>
#include <tuple>
#include <vector>
#include <limits>
#include <xxhash.h>

#include "common/assert.h"
#include "common/thread.h"
#include "video_core/perf_counters.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include <vulkan/vulkan_format_traits.hpp>
#include "video_core/texture_cache/tile_manager.h"

namespace VideoCore {

static constexpr u32 MAX_IMAGES = std::numeric_limits<u16>::max();
static constexpr u32 MAX_IMAGE_VIEWS = std::numeric_limits<u16>::max();
static constexpr u32 MAX_SAMPLERS = std::numeric_limits<u16>::max();

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, slot_images{MAX_IMAGES},
      slot_image_views{MAX_IMAGE_VIEWS}, slot_samplers{MAX_SAMPLERS},
      blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()} {

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // Set up garbage collection parameters.
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    const s64 min_pressure_floor =
        std::clamp<s64>(device_local_memory / 4, 256_MB, DEFAULT_PRESSURE_GC_MEMORY);
    const s64 min_critical_floor =
        std::clamp<s64>(device_local_memory / 2, 512_MB, DEFAULT_CRITICAL_GC_MEMORY);
    pressure_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      min_pressure_floor));
    critical_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      min_critical_floor));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
}

TextureCache::~TextureCache() = default;

void TextureCache::ProcessDownloadImages() {
    std::unique_lock lk{download_images_mutex};
    for (const ImageId image_id : download_images) {
        DownloadImageMemory(image_id, true);
    }
    download_images.clear();
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    const u32 download_size = image.info.pitch * image.info.size.height * image.info.size.depth *
                              image.info.resources.layers * (image.info.num_bits / 8);
    ASSERT(download_size <= image.info.guest_size);
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, !sync);
    const vk::BufferImageCopy image_download = {
        .bufferOffset = download.offset,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&image_download, 1});
    if (sync) {
        scheduler.Finish();
        download.Invalidate();
        (VideoCore::Perf::gpu_signals.fetch_add(1, std::memory_order_relaxed), Core::Memory::Instance())->TryWriteBacking(std::bit_cast<u8*>(image.info.guest_address),
                                                  download.mapped, download_size);
    } else {
        scheduler.DeferPriorityOperation(
            [this, device_addr = image.info.guest_address, download, download_size] {
                download.Invalidate();
                (VideoCore::Perf::gpu_signals.fetch_add(1, std::memory_order_relaxed), Core::Memory::Instance())->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                          download.mapped, download_size);
                runtime.GetStagingPool().FreeDeferred(download);
            });
    }
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0) {
        // Initialize hash
        const u8* addr = std::bit_cast<u8*>(image.info.guest_address);
        image.hash = XXH3_64bits(addr, image.info.guest_size);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

static bool StreamedTexturesEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_STREAMED");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

static bool SkipSmallGpuInvalidations() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_GPU_INVAL_SMALL");
        return !(env && env[0] == '1');
    }();
    return enabled;
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size, bool from_cp) {
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);

    SmallVector<ImageId, 8> image_ids;
    ForEachImageInRegion(pages_start, pages_end - pages_start,
                         [&](ImageId image_id, Image&) { image_ids.push_back(image_id); });

    for (const auto image_id : image_ids) {
        Image& image = slot_images[image_id];
        std::scoped_lock lk{image.mutex};

        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
                VideoCore::Perf::DrawLog(fmt::format(
                    "cpu-inval f{} d{} addr {:#x} size {} -> id {} {}x{} {} @ {:#x} rt {} gpumod {} thread {}",
                    VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                    VideoCore::Perf::draw_index.load(std::memory_order_relaxed), addr, size, image_id.index,
                    image.info.size.width, image.info.size.height, vk::to_string(image.info.pixel_format),
                    image.info.guest_address, u32(image.usage.render_target),
                    u32(True(image.flags & ImageFlagBits::GpuModified)), Common::GetCurrentThreadName()));
            }
            (from_cp ? Diag::C::tc_cp_inval : Diag::C::tc_cpu_inval)
                .fetch_add(1, std::memory_order_relaxed);
            if (from_cp) {
                // Render targets and GPU-written images keep their GPU copy; the inline write
                // is patched into the buffer cache. Sampled textures (glyph pages) re-upload.
                if (image.usage.render_target || image.usage.depth_target ||
                    True(image.flags & ImageFlagBits::GpuModified)) {
                    continue;
                }
                image.cp_written = true;
                image.streamed = false;
                image.flags |= ImageFlagBits::CpuDirty;
                continue;
            }
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
            ++image.cpu_fault_count;
            {
                const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
                if (image.last_fault_frame != frame) {
                    image.last_fault_frame = frame;
                    ++image.fault_frames;
                }
            }
            if (image.fault_frames >= 8 && !image.streamed && !image.cp_written && StreamedTexturesEnabled() &&
                !image.info.props.is_block && image.info.guest_size <= (8u << 20) &&
                image.info.guest_size >= (256u << 10)) {
                image.streamed = true;
                VideoCore::Perf::streamed_images.fetch_add(1, std::memory_order_relaxed);
                LOG_INFO(Render, "streamed texture: id {} {}x{} {} @ {:#x} (uploaded once per frame)",
                         image_id.index, image.info.size.width, image.info.size.height,
                         vk::to_string(image.info.pixel_format), image.info.guest_address);
            }
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    }
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size) {
    ForEachImageInRegion(address, max_size, [&](ImageId image_id, Image& image) {
        // Only consider images that match base address.
        // TODO: Maybe also consider subresources
        if (image.info.guest_address != address) {
            return;
        }
        // nhlport: NHL 24's compute metadata clears (16 KB CMASK-sized writes) land on the base
        // address of live 1080p render / depth targets every frame; reloading the whole 8 MB
        // target from the buffer cache for that is wasted work (the target is cleared or fully
        // redrawn before use anyway). Writes smaller than 1/8 of a GPU-rendered target are ignored
        // (NHLPORT_GPU_INVAL_SMALL=1 restores the upstream behaviour).
        if (SkipSmallGpuInvalidations() && (image.usage.render_target || image.usage.depth_target) &&
            True(image.flags & ImageFlagBits::GpuModified) && max_size * 8 < image.info.guest_size) {
            VideoCore::Perf::gpu_inval_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Ensure image is reuploaded when accessed again.
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format(
                "gpu-inval f{} d{} src {} addr {:#x} size {:#x} -> id {} {}x{} {} @ {:#x} rt {} gpumod {}",
                VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                VideoCore::Perf::draw_index.load(std::memory_order_relaxed), VideoCore::Perf::inval_source,
                address, max_size, image_id.index, image.info.size.width, image.info.size.height,
                vk::to_string(image.info.pixel_format), image.info.guest_address,
                u32(image.usage.render_target), u32(True(image.flags & ImageFlagBits::GpuModified))));
        }
        Diag::C::tc_gpu_inval.fetch_add(1, std::memory_order_relaxed);
        image.flags |= ImageFlagBits::GpuDirty;
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    SmallVector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeUnmap);
        FreeImage(id);
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = cache_image.info.resources < requested_info.resources;

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        VideoCore::Perf::tc_depth_recreate.fetch_add(1, std::memory_order_relaxed);
        {
            static std::atomic<u64> n{0};
            const u64 k = n.fetch_add(1, std::memory_order_relaxed);
            if (k < 60 || k % 2000 == 0) {
                LOG_INFO(Render, "depth-recreate #{} binding {}: cache {}x{} {} mips {} layers {} depth {} -> req {}x{} {} mips {} layers {} depth {} @ {:#x}",
                         k, static_cast<u32>(binding), cache_image.info.size.width, cache_image.info.size.height,
                         vk::to_string(cache_image.info.pixel_format), cache_image.info.resources.levels,
                         cache_image.info.resources.layers, u32(cache_image.info.props.is_depth),
                         requested_info.size.width, requested_info.size.height,
                         vk::to_string(requested_info.pixel_format), requested_info.resources.levels,
                         requested_info.resources.layers, u32(requested_info.props.is_depth),
                         requested_info.guest_address);
            }
        }
        auto new_info = requested_info;
        new_info.resources = std::max(requested_info.resources, cache_image.info.resources);
        new_info.UpdateSize();
        const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, new_info);
        RegisterImage(new_image_id);

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = cache_image.usage;
        if (new_info.num_samples == 1 &&
            (new_info.resources.layers > cache_image.info.resources.layers ||
             new_info.resources.levels > cache_image.info.resources.levels)) {
            RefreshImage(new_image);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        // nhlport: NHL 24 aliases its depth buffer memory with a colour render target of the same
        // size and switches between the two every frame. Reinterpreting the old bits is only
        // meaningful when the new image is going to be *read* (texture / storage); for a render or
        // depth target the game overwrites the surface and the copied bits (depth shown as colour)
        // only cost a full-size copy per frame and leak garbage into untouched regions.
        const bool contents_matter =
            binding == BindingType::Texture || binding == BindingType::Storage;
        if (contents_matter) {
            runtime.CopyColorAndDepth(&cache_image, &new_image);
        } else {
            VideoCore::Perf::tc_depth_skip.fetch_add(1, std::memory_order_relaxed);
        }

        // Free the cache image.
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeDepthRecreate);
        FreeImage(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    VideoCore::Perf::tc_overlap.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::current_request = &image_info;
    VideoCore::Perf::current_binding = static_cast<u32>(binding);

    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NUM_FRAMES_BEFORE_REMOVAL;
    // nhlport: the lookup works in 256-byte buckets; this is the exact test.
    const bool shares_memory =
        cache_image.info.guest_address < image_info.guest_address + image_info.guest_size &&
        image_info.guest_address < cache_image.info.guest_address + cache_image.info.guest_size;
    if (shares_memory && cache_image.info.IsTiled() && cache_image.SafeToDownload()) {
        // Rendered content that was never written back to guest memory covers this part.
        const VAddr begin = std::max(cache_image.info.guest_address, image_info.guest_address);
        const VAddr end =
            std::min(cache_image.info.guest_address + cache_image.info.guest_size,
                     image_info.guest_address + image_info.guest_size);
        find_gpu_owned_bytes += end - begin;
    }

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                VideoCore::Perf::NoteFree(VideoCore::Perf::FreePoolAlias);
                FreeImage(cache_image_id);
            } else {
                NoteStaleAlias(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // nhlport: dynamic resolution re-describes the same surface with a new width, height and
        // pitch every few frames. A view of a smaller or larger host image clips draws and shifts
        // normalized sampling, so the image is recreated at the requested size with the common
        // region carried over.
        if (image_info.size != cache_image.info.size &&
            image_info.type == AmdGpu::ImageType::Color2D &&
            cache_image.info.type == AmdGpu::ImageType::Color2D &&
            image_info.pixel_format == cache_image.info.pixel_format &&
            image_info.num_samples == cache_image.info.num_samples &&
            image_info.resources.layers == 1 && cache_image.info.resources.layers == 1 &&
            !image_info.props.is_block && !cache_image.info.props.is_block) {
            ImageInfo resized_info = image_info;
            resized_info.resources.levels = std::min<u32>(
                std::max(image_info.resources.levels, cache_image.info.resources.levels),
                std::bit_width(std::max(image_info.size.width, image_info.size.height)));
            resized_info.UpdateSize();
            return {ExpandImage(resized_info, cache_image_id), -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool pow2_padding_only =
            image_info.props.is_pow2 != cache_image.info.props.is_pow2 &&
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || pow2_padding_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            if (!is_compatible) {
                static std::atomic<u64> n{0};
                const u64 k = n.fetch_add(1, std::memory_order_relaxed);
                if (k < 60 || k % 2000 == 0) {
                    LOG_INFO(Render, "incompatible view #{}: binding {} wants {}x{} {} but cache has {}x{} {} mips {} depth {} @ {:#x}",
                             k, static_cast<u32>(binding), image_info.size.width, image_info.size.height,
                             vk::to_string(image_info.pixel_format), result_image.info.size.width,
                             result_image.info.size.height, vk::to_string(result_image.info.pixel_format),
                             result_image.info.resources.levels, u32(result_image.info.props.is_depth),
                             image_info.guest_address);
                }
                VideoCore::Perf::tc_incompatible.fetch_add(1, std::memory_order_relaxed);
                NoteStaleAlias(cache_image_id);
            }
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            image_info.resources > cache_image.info.resources) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                VideoCore::Perf::NoteFree(VideoCore::Perf::FreeTileMode);
                FreeImage(cache_image_id);
            } else {
                NoteStaleAlias(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Same format and tiling, larger guest size but fewer resources: the address was reused
        // for a different image. Log the first few and recover instead of aborting.
        static std::atomic<u64> unresolved_overlaps{0};
        if (unresolved_overlaps.fetch_add(1, std::memory_order_relaxed) < 3) {
            // Enhanced debug logging for unreachable case
            // Calculate expected size based on format and dimensions
            u64 expected_size =
                (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
                 static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
            LOG_ERROR(Render_Vulkan,
                      "Unresolvable image overlap with equal memory address:\n"
                      "=== OLD IMAGE (cached) ===\n"
                      "  Address:        {:#x}\n"
                      "  Size:           {:#x} bytes\n"
                      "  Format:         {}\n"
                      "  Type:           {}\n"
                      "  Width:          {}\n"
                      "  Height:         {}\n"
                      "  Depth:          {}\n"
                      "  Pitch:          {}\n"
                      "  Mip levels:     {}\n"
                      "  Array layers:   {}\n"
                      "  Samples:        {}\n"
                      "  Tile mode:      {:#x}\n"
                      "  Block size:     {} bits\n"
                      "  Is block-comp:  {}\n"
                      "  Guest size:     {:#x}\n"
                      "  Last accessed:  tick {}\n"
                      "  Safe to delete: {}\n"
                      "  isPow2:         {}\n"
                      "  Alt tile:       {}\n"
                      "\n"
                      "=== NEW IMAGE (requested) ===\n"
                      "  Address:        {:#x}\n"
                      "  Size:           {:#x} bytes\n"
                      "  Format:         {}\n"
                      "  Type:           {}\n"
                      "  Width:          {}\n"
                      "  Height:         {}\n"
                      "  Depth:          {}\n"
                      "  Pitch:          {}\n"
                      "  Mip levels:     {}\n"
                      "  Array layers:   {}\n"
                      "  Samples:        {}\n"
                      "  Tile mode:      {:#x}\n"
                      "  Block size:     {} bits\n"
                      "  Is block-comp:  {}\n"
                      "  Guest size:     {:#x}\n"
                      "  isPow2:         {}\n"
                      "  Alt tile:       {}\n"
                      "\n"
                      "=== COMPARISON ===\n"
                      "  Same format:           {}\n"
                      "  Same type:             {}\n"
                      "  Same tile mode:        {}\n"
                      "  Same block size:       {}\n"
                      "  Same BlockDim:         {}\n"
                      "  Same pitch:            {}\n"
                      "  Same pow2:             {}\n"
                      "  Same alt tile:         {}\n"
                      "  Old resources <= new:  {} (old: {}, new: {})\n"
                      "  Old size <= new size:  {}\n"
                      "  Expected size (calc):  {} bytes\n"
                      "  Size ratio (new/expected): {:.2f}x\n"
                      "  Size ratio (new/old):  {:.2f}x\n"
                      "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                      "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                      "  Merged image ID:       {}\n"
                      "  Binding type:          {}\n"
                      "  Current tick:          {}\n"
                      "  Age (ticks since last access): {}",

                      // Old image details
                      cache_image.info.guest_address, cache_image.info.guest_size,
                      vk::to_string(cache_image.info.pixel_format),
                      static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                      cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                      cache_image.info.resources.levels, cache_image.info.resources.layers,
                      cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                      cache_image.info.num_bits, +cache_image.info.props.is_block,
                      cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                      bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                      // New image details
                      image_info.guest_address, image_info.guest_size,
                      vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                      image_info.size.width, image_info.size.height, image_info.size.depth,
                      image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                      image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                      image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                      bool(image_info.props.is_pow2), image_info.alt_tile,

                      // Comparison
                      (image_info.pixel_format == cache_image.info.pixel_format),
                      (image_info.type == cache_image.info.type),
                      (image_info.tile_mode == cache_image.info.tile_mode),
                      (image_info.num_bits == cache_image.info.num_bits),
                      (image_info.BlockDim() == cache_image.info.BlockDim()),
                      (image_info.pitch == cache_image.info.pitch),
                      (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                      (image_info.alt_tile == cache_image.info.alt_tile),
                      (cache_image.info.resources <= image_info.resources),
                      cache_image.info.resources.levels, image_info.resources.levels,
                      (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                      // Size ratios
                      static_cast<double>(image_info.guest_size) / expected_size,
                      static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                      // Difference between actual and expected sizes with percentages
                      static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                      (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                      static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                      (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                      merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                      scheduler.CurrentTick() - cache_image.tick_accessed_last);
        }

        if (safe_to_delete) {
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreePoolAlias);
            FreeImage(cache_image_id);
        } else {
            NoteStaleAlias(cache_image_id);
        }
        return {merged_image_id, -1, -1};
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                {
                    static std::atomic<u64> n{0};
                    const u64 k = n.fetch_add(1, std::memory_order_relaxed);
                    if (k < 60 || k % 5000 == 0) {
                        LOG_INFO(Render, "right-overlap view #{}: binding {} {}x{} {} @ {:#x} = mip {} slice {} of {}x{} {} mips {} layers {} @ {:#x} (idle {} ticks)",
                                 k, static_cast<u32>(binding), image_info.size.width, image_info.size.height,
                                 vk::to_string(image_info.pixel_format), image_info.guest_address, mip, slice,
                                 cache_image.info.size.width, cache_image.info.size.height,
                                 vk::to_string(cache_image.info.pixel_format), cache_image.info.resources.levels,
                                 cache_image.info.resources.layers, cache_image.info.guest_address,
                                 scheduler.CurrentTick() - cache_image.tick_accessed_last);
                    }
                }
                VideoCore::Perf::tc_right_view.fetch_add(1, std::memory_order_relaxed);
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreeRightChance);
            FreeImage(cache_image_id);
        } else if (shares_memory) {
            // nhlport: the game reused this memory for something else (NHL 24's transient target
            // pool shifts with every dynamic resolution step). Upstream forgot the old image
            // here, and it lived on until another overlap happened to find it idle; whole sets of
            // render targets piled up, gigabytes within seconds. Free it once it goes unused.
            NoteStaleAlias(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        bool subresource = false;
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                subresource = true;
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    cache_image.binding.needs_rebind = 1u;
                    if (merged_image_id) {
                        auto& merged_image = GetImage(merged_image_id);
                        merged_image.binding.is_target = 1u;
                        // nhlport: the subresource may already hold rendered data (an earlier
                        // draw into this mip); on real hardware it is the same memory, so carry
                        // it over instead of leaving the merged mip with stale guest bytes.
                        if (True(cache_image.flags & ImageFlagBits::GpuModified)) {
                            VideoCore::Perf::tc_target_copy.fetch_add(1, std::memory_order_relaxed);
                            runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                        }
                    }

                    VideoCore::Perf::NoteFree(VideoCore::Perf::FreeLeftTarget);
                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // We need to have a larger, already allocated image to copy this one into
                if (merged_image_id) {
                    auto& merged_image = slot_images[merged_image_id];
                    {
                        static std::atomic<u64> n{0};
                        const u64 k = n.fetch_add(1, std::memory_order_relaxed);
                        if (k < 60 || k % 2000 == 0) {
                            LOG_INFO(Render, "left-overlap copy #{}: binding {} {}x{} {} @ {:#x} (idle {} ticks) -> mip {} slice {} of {}x{} {} @ {:#x}",
                                     k, static_cast<u32>(binding), cache_image.info.size.width,
                                     cache_image.info.size.height, vk::to_string(cache_image.info.pixel_format),
                                     cache_image.info.guest_address,
                                     scheduler.CurrentTick() - cache_image.tick_accessed_last, mip, slice,
                                     merged_image.info.size.width, merged_image.info.size.height,
                                     vk::to_string(merged_image.info.pixel_format), merged_image.info.guest_address);
                        }
                    }
                    VideoCore::Perf::tc_left_copy.fetch_add(1, std::memory_order_relaxed);
                    runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                    VideoCore::Perf::NoteFree(VideoCore::Perf::FreeLeftCopy);
                    FreeImage(cache_image_id);
                }
            }
        }
        if (!subresource && shares_memory) {
            // nhlport: a chance overlap from the other side, see above.
            NoteStaleAlias(cache_image_id);
        }
    }

    return {merged_image_id, -1, -1};
}

static bool MipMemoEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_MIP_MEMO");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

void TextureCache::RememberMips(const ImageInfo& info) {
    if (!MipMemoEnabled() || info.resources.levels <= 1 || info.resources.layers != 1 ||
        info.type != AmdGpu::ImageType::Color2D) {
        return;
    }
    auto& levels = mip_memo[MipMemoKey{info.guest_address, info.size.width, info.size.height,
                                       info.pixel_format}];
    levels = std::max(levels, static_cast<u32>(info.resources.levels));
}

void TextureCache::ApplyRememberedMips(ImageInfo& info) const {
    if (!MipMemoEnabled() || info.resources.layers != 1 || info.type != AmdGpu::ImageType::Color2D) {
        return;
    }
    const auto it = mip_memo.find(
        MipMemoKey{info.guest_address, info.size.width, info.size.height, info.pixel_format});
    if (it == mip_memo.end() || it->second <= info.resources.levels) {
        return;
    }
    info.resources.levels = it->second;
    info.UpdateSize();
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    VideoCore::Perf::tc_expand.fetch_add(1, std::memory_order_relaxed);
    {
        static std::atomic<u64> n{0};
        const u64 k = n.fetch_add(1, std::memory_order_relaxed);
        const auto& old = slot_images[image_id].info;
        if (k < 60 || k % 5000 == 0) {
            LOG_INFO(Render, "expand #{}: {}x{} {} mips {} layers {} -> {}x{} {} mips {} layers {} @ {:#x}", k,
                     old.size.width, old.size.height, vk::to_string(old.pixel_format), old.resources.levels,
                     old.resources.layers, info.size.width, info.size.height, vk::to_string(info.pixel_format),
                     info.resources.levels, info.resources.layers, info.guest_address);
        }
    }
    RememberMips(info);
    ImageInfo expanded_info = info;
    if (slot_images[image_id].info.resources.levels < info.resources.levels &&
        slot_images[image_id].info.resources.layers == info.resources.layers) {
        ApplyRememberedMips(expanded_info);
    }
    const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, expanded_info);
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    // nhlport: a resized render target takes its content from the old image, not from memory.
    if (!(True(src_image.flags & ImageFlagBits::GpuModified) &&
          (src_image.usage.render_target || src_image.usage.depth_target) &&
          SkipFreshTargetUpload(new_image))) {
        RefreshImage(new_image);
    }
    runtime.CopyImage(&src_image, &new_image);

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    VideoCore::Perf::NoteFree(VideoCore::Perf::FreeExpand);
    FreeImage(image_id);
    TrackImage(new_image_id);
    return new_image_id;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.info;
    ASSERT(info.guest_address != 0);

    SmallVector<ImageId, 8> image_ids;
    ForEachImageInRegion(info.guest_address, info.guest_size,
                         [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });

    ImageId image_id{};

    // Check for a perfect match first
    for (const auto& cache_id : image_ids) {
        auto& cache_image = slot_images[cache_id];
        if (cache_image.info.guest_address != info.guest_address) {
            continue;
        }
        if (cache_image.info.guest_size != info.guest_size) {
            continue;
        }
        if (cache_image.info.size != info.size) {
            continue;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            continue;
        }
        if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
            continue;
        }
        if (image_id) {
            // nhlport: two cached images match the same address and size (aliases that were
            // never freed); the last one wins. Count and sample these ambiguous picks.
            VideoCore::Perf::tc_alias_pick.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<u64> n{0};
            const u64 k = n.fetch_add(1, std::memory_order_relaxed);
            if (k < 60 || k % 2000 == 0) {
                const auto& a = slot_images[image_id].info;
                LOG_INFO(Render,
                         "alias pick #{}: binding {} {}x{} {} @ {:#x}: candidates {} (mips {} idle {}) and {} "
                         "(mips {} idle {}), using the latter",
                         k, static_cast<u32>(desc.type), info.size.width, info.size.height,
                         vk::to_string(info.pixel_format), info.guest_address,
                         vk::to_string(a.pixel_format), a.resources.levels,
                         scheduler.CurrentTick() - slot_images[image_id].tick_accessed_last,
                         vk::to_string(cache_image.info.pixel_format), cache_image.info.resources.levels,
                         scheduler.CurrentTick() - cache_image.tick_accessed_last);
            }
            NoteStaleAlias(image_id);
        }
        image_id = cache_id;
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    find_gpu_owned_bytes = 0;
    if (!image_id) {
        for (const auto& cache_id : image_ids) {
            view_mip = -1;
            view_slice = -1;

            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (image_resolved.info.resources < info.resources) {
            // The image was clearly picked up wrong.
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreeResolveFailed);
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    if (!image_id) {
        RememberMips(info);
        ImageInfo new_info = info;
        if (desc.type == BindingType::Texture || desc.type == BindingType::Storage) {
            ApplyRememberedMips(new_info);
        }
        image_id = slot_images.Insert(instance, runtime, slot_image_views, new_info);
        RegisterImage(image_id);
        // nhlport: most of this memory belongs to images the GPU rendered and the game is now
        // reusing (its transient target pool). Guest memory has none of that content.
        slot_images[image_id].skip_initial_upload = find_gpu_owned_bytes * 2 >= info.guest_size;
    }

    VideoCore::Perf::current_request = nullptr;
    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    SmallVector<ImageId, 4> image_ids;
    ForEachImageWithAddress(address, [&](ImageId image_id, Image& image) {
        if (ensure_valid && !image.SafeToDownload()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

bool TextureCache::SkipFreshTargetUpload(Image& image) {
    // NHLPORT_SKIP_TARGET_UPLOAD=0 restores the upstream behaviour: every new image is filled
    // from guest memory first, render targets included. For a tiled target that memory holds
    // nothing the emulator ever wrote back (tiled images are never downloaded), so the copy,
    // detile and upload (8-16 MB per 1080p target, dozens of targets on every dynamic resolution
    // step) only produced stutter.
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_SKIP_TARGET_UPLOAD");
        return !(v && *v == '0');
    }();
    const auto& info = image.info;
    // Only an image that was never filled still carries all three dirty bits.
    if (!enabled || (image.flags & ImageFlagBits::Dirty) != ImageFlagBits::Dirty ||
        !info.IsTiled() || info.num_samples > 1 || info.props.is_block ||
        info.pixel_format == vk::Format::eUndefined) {
        return false;
    }
    // Data the GPU wrote into this memory as a buffer is real content. Depth is exempt: the game
    // never authors a depth buffer, and its metadata clears mark the range every frame.
    if (!info.props.is_depth &&
        buffer_cache.IsRegionGpuModified(info.guest_address, info.guest_size)) {
        return false;
    }
    if (info.props.is_depth) {
        image.flags &= ~ImageFlagBits::Dirty;
    } else {
        runtime.ClearImage(&image, SubresourceRange{{}, info.resources},
                           vk::ClearValue{vk::ClearColorValue{std::array{0.f, 0.f, 0.f, 0.f}}});
    }
    static std::atomic<u64> n{0};
    static std::atomic<u64> bytes{0};
    const u64 total = bytes.fetch_add(info.guest_size, std::memory_order_relaxed) + info.guest_size;
    const u64 k = n.fetch_add(1, std::memory_order_relaxed) + 1;
    if (k <= 20 || k % 5000 == 0) {
        LOG_INFO(Render, "target upload skipped #{}: {}x{} {} @ {:#x} ({} MB skipped so far)", k,
                 info.size.width, info.size.height, vk::to_string(info.pixel_format),
                 info.guest_address, total >> 20);
    }
    return true;
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        }
    }
    UpdateImage(image_id);
    return image.FindView(desc.view_info);
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    SkipFreshTargetUpload(image);
    UpdateImage(image_id);

    // Register meta data for this color buffer
    if (desc.info.meta_info.cmask_addr) {
        LinkMeta(image, MetaType::CMask, desc.info.meta_info.cmask_addr);
    }

    if (desc.info.meta_info.fmask_addr) {
        LinkMeta(image, MetaType::FMask, desc.info.meta_info.fmask_addr);
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    SkipFreshTargetUpload(image);
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    if (desc.info.meta_info.htile_addr) {
        LinkMeta(image, MetaType::HTile, desc.info.meta_info.htile_addr,
                 image.info.meta_info.htile_clear_mask);
    }

    // If there is a stencil attachment, link depth and stencil.
    if (desc.info.stencil_addr != 0) {
        ImageId stencil_id{};
        ForEachImageInRegion(
            desc.info.stencil_addr, desc.info.stencil_size, [&](ImageId image_id, Image& image) {
                if (image.info.guest_address != desc.info.stencil_addr) {
                    return;
                }
                if (image.info.pixel_format == vk::Format::eUndefined ||
                    Vulkan::LiverpoolToVK::IsFormatStencilCompatible(image.info.pixel_format)) {
                    stencil_id = image_id;
                }
            });
        if (!stencil_id) {
            ImageInfo info{};
            info.guest_address = desc.info.stencil_addr;
            info.guest_size = desc.info.stencil_size;
            info.size = desc.info.size;
            stencil_id = slot_images.Insert(instance, runtime, slot_image_views, info);
            RegisterImage(stencil_id);
        }
        Image& stencil_image = slot_images[stencil_id];
        TouchImage(stencil_image);
        stencil_image.AssociateDepth(image_id, image.image_uid);
    }

    return image.FindView(desc.view_info, false);
}

void TextureCache::DumpImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto& info = image.info;
    const bool is_depth = !(image.aspect_mask & vk::ImageAspectFlagBits::eColor);
    const u32 width = info.size.width;
    const u32 height = info.size.height;
    const auto block = vk::blockExtent(info.pixel_format);
    const u32 bytes = is_depth ? width * height * 4
                               : (width / block[0]) * (height / block[1]) *
                                     vk::blockSize(info.pixel_format);
    auto& staging_pool = runtime.GetStagingPool();
    const auto staging =
        staging_pool.Request(bytes, VideoCore::MemoryType::HostCached, instance.StorageMinAlignment());
    const vk::BufferImageCopy copy = {
        .bufferOffset = staging.offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource =
            {
                .aspectMask = is_depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {width, height, 1},
    };
    const std::array copies{copy};
    runtime.DownloadImage(&image, staging.buffer, copies);
    scheduler.Finish();
    staging.buffer->Invalidate(staging.offset, bytes);
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                      fmt::format("img_{:#x}_{}x{}_{}_f{}.raw", info.guest_address, width, height,
                                  is_depth ? std::string("Depth32") : vk::to_string(info.pixel_format),
                                  VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed));
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create};
    file.WriteSpan(std::span<const u8>{staging.mapped, bytes});
    LOG_WARNING(Render, "image dump: id {} {}x{} {} @ {:#x} -> {} ({} bytes)", image_id.index, width,
                height, vk::to_string(info.pixel_format), info.guest_address,
                path.string(), bytes);
}

// nhlport diagnostics: which images are filled from guest memory, by shape and state.
struct RefreshStat {
    u64 count = 0;
    u64 bytes = 0;
};
static std::map<std::tuple<u32, u32, u32, u32, u32>, RefreshStat> refresh_stats;

static void DumpRefreshStats() {
    std::vector<std::pair<std::tuple<u32, u32, u32, u32, u32>, RefreshStat>> order(
        refresh_stats.begin(), refresh_stats.end());
    std::ranges::sort(order, [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
    u64 total = 0;
    for (const auto& entry : order) {
        total += entry.second.bytes;
    }
    for (size_t i = 0; i < order.size() && i < 16; ++i) {
        const auto& [w, h, format, levels, state] = order[i].first;
        LOG_WARNING(Render, "[refresh] {}x{} {} mips {} |{}{}{}{}{}{}| {} uploads = {} MB (all: {} MB)",
                    w, h, vk::to_string(static_cast<vk::Format>(format)), levels,
                    state & 1 ? " fresh" : " reupload", state & 2 ? " tiled" : " linear",
                    state & 4 ? " target" : "", state & 8 ? " gpu-written" : "",
                    state & 16 ? " from-gpu-buffer" : "", state & 32 ? " depth" : "",
                    order[i].second.count, order[i].second.bytes >> 20, total >> 20);
    }
    refresh_stats.clear();
}

void TextureCache::RefreshImage(Image& image) {
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }
    if (std::exchange(image.skip_initial_upload, false) && SkipFreshTargetUpload(image)) {
        return;
    }

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        // The image size should be less than page size to be considered MaybeCpuDirty
        // So this calculation should be very uncommon and reasonably fast
        // For now we'll just check up to 64 first pixels
        const auto addr = std::bit_cast<u8*>(image.info.guest_address);
        const u32 w = std::min(image.info.size.width, u32(8));
        const u32 h = std::min(image.info.size.height, u32(8));

        const u32 s_w = image.info.props.is_block ? Common::DivCeil(w, 4u) : w;
        const u32 s_h = image.info.props.is_block ? Common::DivCeil(h, 4u) : h;
        const u32 size = s_w * s_h * (image.info.num_bits / 8);
        const u64 hash = XXH3_64bits(addr, size);
        if (image.hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash;
    }

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);
    if ((is_gpu_modified || image.usage.render_target) &&
        VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format(
            "refresh f{} d{} id {} {}x{} {} @ {:#x} rt {} gpumod {} gpudirty {} cpudirty {} maybe {} src {}",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
            VideoCore::Perf::draw_index.load(std::memory_order_relaxed), slot_images.GetSlotId(image).index,
            image.info.size.width, image.info.size.height, vk::to_string(image.info.pixel_format),
            image.info.guest_address, u32(image.usage.render_target), u32(is_gpu_modified), u32(is_gpu_dirty),
            u32(True(image.flags & ImageFlagBits::CpuDirty)),
            u32(True(image.flags & ImageFlagBits::MaybeCpuDirty)),
            buffer_cache.IsRegionGpuModified(image.info.guest_address, image.info.guest_size) ? "gpu-buffer"
                                                                                              : "guest-mem"));
    }

    SmallVector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];
        const u32 extent_width = mip_pitch ? std::min<u32>(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min<u32>(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    scheduler.EndRendering();

    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    {
        const u32 state =
            ((image.flags & ImageFlagBits::Dirty) == ImageFlagBits::Dirty ? 1u : 0u) |
            (image.info.IsTiled() ? 2u : 0u) |
            (image.usage.render_target || image.usage.depth_target ? 4u : 0u) |
            (is_gpu_modified ? 8u : 0u) |
            (buffer_cache.IsRegionGpuModified(image.info.guest_address, image.info.guest_size)
                 ? 16u
                 : 0u) |
            (image.info.props.is_depth ? 32u : 0u);
        auto& stat = refresh_stats[{image.info.size.width, image.info.size.height,
                                    static_cast<u32>(image.info.pixel_format),
                                    image.info.resources.levels, state}];
        ++stat.count;
        stat.bytes += image.info.guest_size;
    }
    Diag::C::tc_refresh.fetch_add(1, std::memory_order_relaxed);
    Diag::C::tc_refresh_bytes.fetch_add(image.info.guest_size, std::memory_order_relaxed);
    runtime.UploadImage(&image, buffer, image_copies);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sharp,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth) {
    // Compare and plain uses of one S# need separate samplers.
    const u64 hash = HashCombine(XXH3_64bits(&sharp, sizeof(sharp)), is_depth);
    const auto [it, new_sampler] = samplers.try_emplace(hash);
    if (new_sampler) {
        it->second = slot_samplers.Insert(instance, sharp, border_color_base, is_depth);
        Sampler& sampler = slot_samplers[it->second];
        sampler.hash = hash;
        sampler_lru_cache.Insert(sampler, gc_tick);
    }

    Sampler& sampler = slot_samplers[it->second];
    sampler_lru_cache.Touch(sampler, gc_tick);
    return sampler.Handle();
}

void TextureCache::RegisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    VideoCore::Perf::tc_images.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::tc_created.fetch_add(1, std::memory_order_relaxed);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        const auto& i = image.info;
        VideoCore::Perf::DrawLog(fmt::format("tc+ f{} id {} {}x{}x{} {} mips {} layers {} depth {} @ {:#x} size {:#x} tile {:#x}",
                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), image_id.index,
                 i.size.width, i.size.height, i.size.depth, vk::to_string(i.pixel_format),
                 i.resources.levels, i.resources.layers, u32(i.props.is_depth), i.guest_address,
                 i.guest_size, static_cast<u32>(i.tile_mode)));
    }
    total_used_memory += Common::AlignUp(image.info.guest_size, 1024);
    image_lru_cache.Insert(image, gc_tick);
    const auto& info = image.info;
    ASSERT_MSG((info.guest_address & 0xff) == 0, "Trying to register an unaligned image");
    ForEachPage(info.guest_address, info.guest_size, [this, image_id, info](u64 page) {
        page_table[page].entries.emplace_back(BucketEntry{
            .key = u32(info.guest_address >> 8),
            .size = info.guest_size,
            .id = image_id,
        });
    });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    VideoCore::Perf::tc_images.fetch_sub(1, std::memory_order_relaxed);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        const auto& i = image.info;
        const auto* req = static_cast<const ImageInfo*>(VideoCore::Perf::current_request);
        const std::string req_str =
            req ? fmt::format(" req {}x{} {} mips {} @ {:#x} size {:#x} tile {:#x} bind {}", req->size.width,
                              req->size.height, vk::to_string(req->pixel_format),
                              req->resources.levels, req->guest_address, req->guest_size,
                              static_cast<u32>(req->tile_mode), VideoCore::Perf::current_binding)
                : std::string{};
        VideoCore::Perf::DrawLog(fmt::format("tc- f{} id {} reason {} {}x{} {} mips {} layers {} depth {} @ {:#x} size {:#x} tile {:#x} gpumod {} idle {}{}",
                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), image_id.index,
                 VideoCore::Perf::last_free_reason, i.size.width, i.size.height,
                 vk::to_string(i.pixel_format), i.resources.levels, i.resources.layers,
                 u32(i.props.is_depth), i.guest_address, i.guest_size, static_cast<u32>(i.tile_mode),
                 u32(True(image.flags & ImageFlagBits::GpuModified)),
                 scheduler.CurrentTick() - image.tick_accessed_last, req_str));
        VideoCore::Perf::last_free_reason = 0xffffffffu;
    }
    {
        std::scoped_lock lk{stale_aliases_mutex};
        stale_aliases.erase(image_id);
    }
    image_lru_cache.Free(image);
    total_used_memory -= Common::AlignUp(image.info.guest_size, 1024);
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        ASSERT_MSG(page_it, "Unregistering unregistered page={:#x}", page << Traits::PAGE_BITS);
        auto& entries = page_it->entries;
        const auto vector_it = std::ranges::find(entries, image_id, &BucketEntry::id);
        ASSERT_MSG(vector_it != entries.end(), "Unregistering unregistered image in page={:#x}",
                   page << Traits::PAGE_BITS);
        entries.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered) || image.streamed) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    std::scoped_lock lk{image.mutex};
    if (image.IsUntracked()) {
        tracker.UpdatePageWatchers(image_begin, image.info.guest_size, PageOp::Track);
    } else {
        if (image_begin < image.track_addr) {
            tracker.UpdatePageWatchers(image_begin, image.track_addr - image_begin, PageOp::Track);
        }
        if (image.track_addr_end < image_end) {
            tracker.UpdatePageWatchers(image.track_addr_end, image_end - image.track_addr_end,
                                       PageOp::Track);
        }
    }
    image.track_addr = image_begin;
    image.track_addr_end = image_end;
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (image.IsUntracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    if (size != 0) {
        tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
    }
    image.track_addr = 0;
    image.track_addr_end = 0;
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (image.IsUntracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    tracker.UpdatePageWatchers(image_begin, size, PageOp::Untrack);

    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image.IsUntracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
}

void TextureCache::GarbageCollectImages() {
    if (instance.CanReportMemoryUsage()) {
        total_used_memory = instance.GetDeviceMemoryUsage();
    }
    if (total_used_memory < trigger_gc_memory) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_memory >= pressure_gc_memory;
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory;
        // nhlport: the higher the pressure, the younger an image may be when evicted
        // (was 160 / 80 / 16 ticks, which freed the least when memory was shortest).
        // One tick is one frame: 1 s / 4 s / 10 s at 60 fps.
        ticks_to_destroy = aggresive ? 60 : pressured ? 240 : 600;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 80 : pressured ? 30 : 10;
    };
    const auto clean_up = [&](Image& image) {
        if (num_deletions == 0) {
            return true;
        }
        const bool download = image.SafeToDownload();
        const bool tiled = image.info.IsTiled();
        if (tiled && download) {
            // This is a workaround for now. We can't handle non-linear image downloads.
            return false;
        }
        if (download && !pressured) {
            return false;
        }
        --num_deletions;
        const auto image_id = slot_images.GetSlotId(image);
        if (download) {
            DownloadImageMemory(image_id);
        }
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeGc);
        FreeImage(image_id);
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::NoteStaleAlias(ImageId image_id) {
    std::scoped_lock lk{stale_aliases_mutex};
    stale_aliases.insert(image_id);
}

void TextureCache::CollectStaleAliases() {
    SmallVector<ImageId, 16> superseded;
    {
        std::scoped_lock lk{stale_aliases_mutex};
        // nhlport: idle is counted in guest frames (was scheduler ticks, of which a frame has a
        // varying number), and any image that took over part of the memory supersedes this one,
        // not only one at the same base address. NHLPORT_STALE_FRAMES sets the idle frames.
        static const u64 stale_frames = [] {
            const char* v = std::getenv("NHLPORT_STALE_FRAMES");
            return v && *v ? static_cast<u64>(std::max(1, std::atoi(v))) : u64{3};
        }();
        for (const ImageId image_id : stale_aliases) {
            const Image& image = slot_images[image_id];
            if (gc_tick - image.tick < stale_frames) {
                continue;
            }
            bool newer = false;
            ForEachImageInRegion(image.info.guest_address, image.info.guest_size,
                                 [&](ImageId other_id, Image& other) {
                                     newer |=
                                         other_id != image_id &&
                                         other.tick_accessed_last > image.tick_accessed_last &&
                                         other.info.guest_address <
                                             image.info.guest_address + image.info.guest_size &&
                                         image.info.guest_address <
                                             other.info.guest_address + other.info.guest_size;
                                 });
            if (newer) {
                superseded.push_back(image_id);
            }
        }
    }
    for (const ImageId image_id : superseded) {
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreePoolAlias);
        FreeImage(image_id);
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Sampler& sampler) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        sampler_lru_cache.Free(sampler);
        samplers.erase(sampler.hash);
        const auto sampler_id = slot_samplers.GetSlotId(sampler);
        slot_samplers.Erase(sampler_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

static u64 ImageHostBytes(const Image& image) {
    u64 bytes = 0;
    for (const auto& backing : image.backing_images) {
        bytes += backing.image.size_bytes;
    }
    return bytes;
}

/// nhlport: arena memory not requested for this many frames is released by the brake.
static constexpr u64 IdleBufferFrames = 600;
/// nhlport: GPU-written tiled images idle this long may be dropped by the brake.
static constexpr u64 IdleLockedTicks = 30;

void TextureCache::LogMemoryBreakdown(const char* why, u64 used, u64 budget) {
    // Age is measured in garbage collector runs (one per guest frame).
    constexpr u64 RecentTicks = 4;
    struct Group {
        u64 count = 0;
        u64 bytes = 0;
        void Add(u64 size) {
            ++count;
            bytes += size;
        }
    } total, recent, clean, copy_back, locked;
    // nhlport: what the GPU-written tiled images are, grouped by shape.
    struct Shape {
        u64 count = 0;
        u64 bytes = 0;
        u64 min_age = ~0ULL;
        u64 max_age = 0;
        u64 old = 0; // idle for more than 60 frames
        u64 old_bytes = 0;
        std::set<VAddr> addrs;
    };
    std::map<std::tuple<u32, u32, u32, u32, u32, u32, bool>, Shape> shapes;
    image_lru_cache.ForEachItemBelow(gc_tick, [&](Image& image) {
        const u64 size = ImageHostBytes(image);
        const bool download = image.SafeToDownload();
        total.Add(size);
        if (download && image.info.IsTiled()) {
            locked.Add(size);
            const auto& info = image.info;
            auto& shape = shapes[{info.size.width, info.size.height, info.size.depth,
                                  static_cast<u32>(info.pixel_format), info.resources.levels,
                                  info.resources.layers, info.props.is_depth != 0}];
            const u64 age = gc_tick - image.tick;
            ++shape.count;
            shape.bytes += size;
            shape.min_age = std::min(shape.min_age, age);
            shape.max_age = std::max(shape.max_age, age);
            if (age > 60) {
                ++shape.old;
                shape.old_bytes += size;
            }
            shape.addrs.insert(info.guest_address);
        } else if (gc_tick - image.tick < RecentTicks) {
            recent.Add(size);
        } else if (download) {
            copy_back.Add(size);
        } else {
            clean.Add(size);
        }
    });
    const auto [allocated, reserved] = instance.QueryAllocatorBytes();
    const u64 arenas = buffer_cache.GetArenaMemoryBytes();
    const u64 arenas_idle = buffer_cache.GetIdleArenaBytes(IdleBufferFrames);
    const s64 other = static_cast<s64>(used) - static_cast<s64>(reserved + arenas);
    LOG_WARNING(Render_Vulkan,
                "[vram] {}: used {} / budget {} MB | game buffers {} MB ({} MB idle) | allocator {} MB in use, "
                "{} MB reserved | other {} MB",
                why, used >> 20, budget >> 20, arenas >> 20, arenas_idle >> 20, allocated >> 20,
                reserved >> 20,
                other / (1024 * 1024));
    LOG_WARNING(Render_Vulkan,
                "[vram] {}: images {} = {} MB | locked (GPU-written, tiled) {} = {} MB | used "
                "recently {} = {} MB | idle {} = {} MB | idle needing copy-back {} = {} MB",
                why, total.count, total.bytes >> 20, locked.count, locked.bytes >> 20,
                recent.count, recent.bytes >> 20, clean.count, clean.bytes >> 20, copy_back.count,
                copy_back.bytes >> 20);
    if (locked.bytes >= 1024_MB) {
        std::vector<std::pair<const std::tuple<u32, u32, u32, u32, u32, u32, bool>*, const Shape*>>
            order;
        for (const auto& [key, shape] : shapes) {
            order.emplace_back(&key, &shape);
        }
        std::ranges::sort(order, [](const auto& a, const auto& b) {
            return a.second->bytes > b.second->bytes;
        });
        for (size_t i = 0; i < order.size() && i < 14; ++i) {
            const auto& [w, h, d, format, levels, layers, depth] = *order[i].first;
            const Shape& s = *order[i].second;
            LOG_WARNING(Render_Vulkan,
                        "[vram] {}: locked {}x{}x{} {} mips {} layers {}{}: {} images at {} "
                        "addresses = {} MB | idle >60 frames: {} = {} MB | age {}..{} frames",
                        why, w, h, d, vk::to_string(static_cast<vk::Format>(format)), levels,
                        layers, depth ? " depth" : "", s.count, s.addrs.size(), s.bytes >> 20,
                        s.old, s.old_bytes >> 20, s.min_age, s.max_age);
        }
    }
}

void TextureCache::RelieveMemoryPressure() {
    // NHLPORT_VRAM_BRAKE_PCT: percent of the budget that triggers the brake, 0 disables it.
    static const u64 brake_pct = [] {
        if (const char* v = std::getenv("NHLPORT_VRAM_BRAKE_PCT"); v && *v) {
            return static_cast<u64>(std::clamp(std::atoi(v), 0, 100));
        }
        return u64{88};
    }();
    if (!instance.CanReportMemoryUsage()) {
        return;
    }
    const auto [used, budget] = instance.QueryMemoryUsage();
    if (used > budget / 100 * 75 &&
        (gc_tick >= next_report_tick || used > last_report_used + 512_MB)) {
        LogMemoryBreakdown("watch", used, budget);
        next_report_tick = gc_tick + 600;
        last_report_used = used;
    }
    if (brake_pct == 0 || used <= budget / 100 * brake_pct || gc_tick < next_brake_tick) {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    LogMemoryBreakdown("brake, before", used, budget);

    const u64 wanted = used - std::min<u64>(used, budget / 100 * std::min<u64>(75, brake_pct * 86 / 100));
    // NHLPORT_VRAM_EVICT_LOCKED=1: as a last resort also drop GPU-written tiled images. Their
    // content cannot be copied back (it cost the pause menu its glyphs), so this is off unless
    // asked for; stale render targets are freed at the source now (CollectStaleAliases).
    static const bool evict_locked = [] {
        const char* v = std::getenv("NHLPORT_VRAM_EVICT_LOCKED");
        return v && *v == '1';
    }();
    u64 freed_bytes = 0;
    u64 freed_count = 0;
    u64 locked_count = 0;
    u64 locked_bytes = 0;

    // Buffer memory first: releasing it loses nothing.
    scheduler.Finish();
    scheduler.PopPendingOperations();
    const u64 buffer_bytes = buffer_cache.ReleaseIdleMemory(IdleBufferFrames, true);
    freed_bytes += buffer_bytes;

    const auto evict = [&](u64 min_age, bool locked) {
        image_lru_cache.ForEachItemBelow(gc_tick - std::min(min_age, gc_tick), [&](Image& image) {
            if (freed_bytes >= wanted) {
                return true;
            }
            const bool download = image.SafeToDownload();
            if (download && image.info.IsTiled()) {
                if (!locked) {
                    return false;
                }
                const u64 size = ImageHostBytes(image);
                freed_bytes += size;
                locked_bytes += size;
                ++freed_count;
                ++locked_count;
                VideoCore::Perf::NoteFree(VideoCore::Perf::FreeGc);
                FreeImage(slot_images.GetSlotId(image));
                return false;
            }
            const auto image_id = slot_images.GetSlotId(image);
            freed_bytes += ImageHostBytes(image);
            ++freed_count;
            if (download) {
                DownloadImageMemory(image_id);
            }
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreeGc);
            FreeImage(image_id);
            return false;
        });
    };
    evict(4, false);
    if (freed_bytes < wanted) {
        evict(1, false);
    }
    if (freed_bytes < wanted && evict_locked) {
        evict(IdleLockedTicks, true);
    }

    // Images are destroyed only once the GPU is done with them.
    scheduler.Finish();
    scheduler.PopPendingOperations();

    const auto [after, after_budget] = instance.QueryMemoryUsage();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    LOG_WARNING(Render_Vulkan,
                "[vram] brake: released {} images ({} MB; of those {} GPU-written = {} MB) and "
                "{} MB of buffers, used {} -> {} MB, took {} ms",
                freed_count, (freed_bytes - buffer_bytes) >> 20, locked_count, locked_bytes >> 20,
                buffer_bytes >> 20, used >> 20, after >> 20, ms);
    LogMemoryBreakdown("brake, after", after, after_budget);
    // Back off when it could not get below the line, to avoid stalling every frame.
    next_brake_tick = gc_tick + (after > after_budget / 100 * brake_pct ? 120 : 30);
    last_report_used = after;
}

void TextureCache::RunGarbageCollector() {
    CollectStaleAliases();
    GarbageCollectImages();
    RelieveMemoryPressure();
    buffer_cache.AdvanceFrame();
    // nhlport: buffer memory the game stopped using goes back without waiting for the GPU.
    if (gc_tick % 120 == 60 && buffer_cache.GetIdleArenaBytes(IdleBufferFrames) >= 64_MB) {
        buffer_cache.ReleaseIdleMemory(IdleBufferFrames, false);
    }
    GarbageCollectSamplers();
    if (gc_tick % 3600 == 3599) {
        // nhlport diagnostics (NHLPORT_DIAG only): uploads by kind, and how many render passes
        // the draws really needed.
        static const bool diag = [] {
            const char* v = std::getenv("NHLPORT_DIAG");
            return v && *v == '1';
        }();
        static u64 last_real = 0;
        static u64 last_state = 0;
        const u64 real = Diag::C::real_render_passes.load(std::memory_order_relaxed);
        const u64 state = Diag::C::render_passes.load(std::memory_order_relaxed);
        if (diag) {
            DumpRefreshStats();
            LOG_WARNING(Render, "[passes] last 3600 frames: {} render passes for {} draw states "
                        "({:.1f} passes per frame)", real - last_real, state - last_state,
                        double(real - last_real) / 3600.0);
        } else {
            refresh_stats.clear();
        }
        last_real = real;
        last_state = state;
    }
    ++gc_tick;
}

// nhlport: NHL 24 (Frostbite) hands the same CMASK / HTILE memory to several render targets
// that alias each other in its transient pool (e.g. the 1080p UI target and a scene-sized
// GBuffer target at one base address). Upstream erased the metadata entry whenever ANY image
// naming it was deleted and re-created it as "all slices cleared" on the next bind, so the
// surviving target was wiped by a spurious loadOp CLEAR in the middle of its pass (team-select
// menu: the UI backdrop vanished for one frame and the blurred arena showed through).
// NHLPORT_META_ERASE=1 restores the upstream behaviour for comparison.
static bool MetaEraseLegacy() {
    static const bool legacy = [] {
        const char* env = std::getenv("NHLPORT_META_ERASE");
        return env && env[0] == '1';
    }();
    return legacy;
}

VAddr& TextureCache::MetaLink(Image& image, MetaType type) {
    switch (type) {
    case MetaType::CMask:
        return image.meta_links.cmask;
    case MetaType::FMask:
        return image.meta_links.fmask;
    case MetaType::HTile:
    default:
        return image.meta_links.htile;
    }
}

void TextureCache::LinkMeta(Image& image, MetaType type, VAddr address, s32 initial_clear_mask) {
    VAddr& link = MetaLink(image, type);
    const bool new_link = link != address;
    if (new_link && link != 0) {
        // The image moved to another metadata surface: give the old reference back first.
        UnlinkMeta(image, type);
    }
    auto [it, inserted] =
        surface_metas.try_emplace(address, MetaDataInfo{.type = type, .clear_mask = initial_clear_mask});
    if (new_link) {
        // Counted through image.meta_links rather than info.meta_info: the latter already holds
        // the address for images created from the colour / depth buffer registers, which left
        // their first link uncounted (refs 0) and let the deletion of any one owner erase the
        // entry, exactly the upstream behaviour the refcount was meant to replace.
        link = address;
        ++it->second.refs;
    }
    if (inserted || new_link) {
        const auto& i = image.info;
        it->second.owner = fmt::format("{}x{} {} mips {} layers {} @ {:#x}{}", i.size.width,
                                       i.size.height, vk::to_string(i.pixel_format),
                                       i.resources.levels, i.resources.layers, i.guest_address,
                                       image.usage.depth_target ? " (depth)" : "");
    }
    // Mirror the address into the image info like upstream did (diagnostics only).
    switch (type) {
    case MetaType::CMask:
        image.info.meta_info.cmask_addr = address;
        break;
    case MetaType::FMask:
        image.info.meta_info.fmask_addr = address;
        break;
    case MetaType::HTile:
        image.info.meta_info.htile_addr = address;
        break;
    }
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
        if (inserted) {
            VideoCore::Perf::DrawLog(fmt::format("meta-new f{} @ {:#x} type {} clear_mask {:#x}",
                                                 frame, address, static_cast<u32>(type),
                                                 static_cast<u32>(initial_clear_mask)));
        }
        if (new_link) {
            VideoCore::Perf::DrawLog(fmt::format("meta-link f{} @ {:#x} type {} refs {} image @ {:#x}",
                                                 frame, address, static_cast<u32>(type),
                                                 it->second.refs, image.info.guest_address));
        }
    }
}

void TextureCache::UnlinkMeta(Image& image, MetaType type) {
    VAddr& link = MetaLink(image, type);
    if (link == 0) {
        return;
    }
    const VAddr address = link;
    link = 0;
    UnlinkMeta(address);
}

void TextureCache::UnlinkMeta(VAddr address) {
    auto it = surface_metas.find(address);
    if (it == surface_metas.end()) {
        return;
    }
    if (it->second.refs > 0) {
        --it->second.refs;
    }
    const bool erase = MetaEraseLegacy() || it->second.refs == 0;
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("meta-unlink f{} @ {:#x} refs {} clear_mask {:#x} erase {}",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address, it->second.refs,
                                             static_cast<u32>(it->second.clear_mask), u32(erase)));
    }
    if (erase) {
        surface_metas.erase(it);
    }
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(image.IsUntracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Give back the references this image holds on its metadata surfaces; the entry is erased
    // with the last owner (see LinkMeta). Images that name a metadata address in info.meta_info
    // but were never bound as a target hold no reference and must not touch the entry.
    UnlinkMeta(image, MetaType::CMask);
    UnlinkMeta(image, MetaType::FMask);
    UnlinkMeta(image, MetaType::HTile);

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }

    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.Erase(image_view_id);
            }
        }
        slot_images.Erase(image_id);
    });
}

} // namespace VideoCore
