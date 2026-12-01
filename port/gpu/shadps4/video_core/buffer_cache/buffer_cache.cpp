// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <array>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <magic_enum/magic_enum.hpp>
#include "tlg_copy.h"
#include "tlg_toggles.h"
#include "tlg_command_diag.h"
#include "tlg_readback_reuse.h"
#include "tlg_dirty_page_diag.h"
#include "tlg_readback_window.h"
#include "common/alignment.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/memory_tracker.h"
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
      memory_semaphore{instance} {
    if (const char* v = std::getenv("TLG_RESIDENCY_GRANULE_MB")) {
        residency_granule_bytes = std::strtoull(v, nullptr, 10) << 20;
    }
    std::printf("GPU: buffer memory made resident in %llu MiB granules%s\n",
                static_cast<unsigned long long>(residency_granule_bytes >> 20),
                residency_granule_bytes ? "" : " (off, per block)");
    // tlg: TLG_MAX_BUFFER_MB lowers the driver's buffer size limit as the arenas see it
    // (diagnostics: reproduces AMD on Windows 2048, RADV 4095 on any GPU).
    u64 max_buffer = instance.GetMaxBufferSize();
    if (const char* forced = std::getenv("TLG_MAX_BUFFER_MB")) {
        if (const u64 mb = std::strtoull(forced, nullptr, 10)) {
            max_buffer = std::min<u64>(max_buffer, mb << 20);
        }
    }
    // tlg: with a limit under two full pages (AMD on Windows 2 GiB, RADV ~4 GiB, Intel), pages
    // are the smallest size and an arena joins as many as the limit allows: one inFAMOUS request
    // of ~2.4 GiB (the cutscene before the graffiti) crossed three 1 GiB pages and stopped the
    // game ("cannot span more than two VA arena pages", iss_pc #18).
    if ((u64{2} << arena_page_bits) > max_buffer) {
        arena_page_bits = MIN_ARENA_PAGE_BITS;
    }
    arena_page_size = u64{1} << arena_page_bits;
    max_arena_pages = std::clamp<u64>(max_buffer >> arena_page_bits, 2, 16);
    num_arena_pages = u64{1} << (ADDRESS_SPACE_BITS - arena_page_bits);
    std::printf("GPU: buffer arenas of %llu MiB, up to %llu pages (driver buffer limit %llu MiB)\n",
                static_cast<unsigned long long>(arena_page_size >> 20),
                static_cast<unsigned long long>(max_arena_pages),
                static_cast<unsigned long long>(max_buffer >> 20));
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = arena_page_size,
        .usage = ARENA_USAGE,
        .sharingMode = vk::SharingMode::eExclusive,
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
    blocks_per_arena_page = arena_page_size / block_size;
    blocks_per_arena_page_shift = arena_page_bits - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();
    // tlg: a memory type outside the device-local heaps for arena blocks once video memory is
    // full (from the SotC port, @AjncSystem, thanks): slower GPU access beats aborting.
    {
        const auto& memory_properties = instance.GetMemoryProperties();
        for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
            const auto& heap =
                memory_properties.memoryHeaps[memory_properties.memoryTypes[i].heapIndex];
            if (((reqs.memoryTypeBits >> i) & 1) != 0 &&
                !(heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal)) {
                arena_fallback_memory_type_index = i;
                break;
            }
        }
    }

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * num_arena_pages) * sizeof(vk::DeviceAddress);
    // Zero-initialized; Windows commits its pages on first touch, so only ranges with written
    // bindings cost real memory.
    exact_write_pages = std::make_unique<std::atomic<u64>[]>(ExactPageWords);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * num_arena_pages);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
}

BufferCache::~BufferCache() = default;

// tlg phase 4, default off: the false-share skip never showed a gain beyond noise (condor,
// pulse, top-5 slowest scenes, 2026-10-29). TLG_RB_FALSESHARE=1 re-enables it for reference.
static bool TlgFalseShareOn() {
    static const bool on = [] {
        const char* env = std::getenv("TLG_RB_FALSESHARE");
        return env && env[0] == '1';
    }();
    return on;
}

void BufferCache::SetExactWritePages(VAddr addr, u64 size) {
    if (size == 0 || !TlgFalseShareOn()) {
        return;
    }
    u64 first = addr >> ExactPageShift;
    const u64 last = (addr + size - 1) >> ExactPageShift;
    while (first <= last) {
        const u64 lo = first & 63;
        const u64 hi = std::min<u64>(63, lo + (last - first));
        const u64 mask = (hi == 63 ? ~u64{0} : ((u64{1} << (hi + 1)) - 1)) & ~((u64{1} << lo) - 1);
        exact_write_pages[(first >> 6) & (ExactPageWords - 1)].fetch_or(mask);
        first += hi - lo + 1;
    }
}

void BufferCache::ClearExactWritePagesInner(VAddr addr, u64 size) {
    // Only pages fully inside the range: an edge page may share bytes with a neighboring
    // island that was not downloaded, and a stale set bit only costs a missed skip.
    u64 first = (addr + (u64{1} << ExactPageShift) - 1) >> ExactPageShift;
    const u64 end = (addr + size) >> ExactPageShift;
    while (first < end) {
        const u64 lo = first & 63;
        const u64 hi = std::min<u64>(63, lo + (end - 1 - first));
        const u64 mask = (hi == 63 ? ~u64{0} : ((u64{1} << (hi + 1)) - 1)) & ~((u64{1} << lo) - 1);
        exact_write_pages[(first >> 6) & (ExactPageWords - 1)].fetch_and(~mask);
        first += hi - lo + 1;
    }
}

bool BufferCache::AnyExactWritePage(VAddr addr, u64 size) const {
    if (size == 0) {
        return false;
    }
    u64 first = addr >> ExactPageShift;
    const u64 last = (addr + size - 1) >> ExactPageShift;
    while (first <= last) {
        const u64 lo = first & 63;
        const u64 hi = std::min<u64>(63, lo + (last - first));
        const u64 mask = (hi == 63 ? ~u64{0} : ((u64{1} << (hi + 1)) - 1)) & ~((u64{1} << lo) - 1);
        if (exact_write_pages[(first >> 6) & (ExactPageWords - 1)].load() & mask) {
            return true;
        }
        first += hi - lo + 1;
    }
    return false;
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    // tlg phase 4 (default off, TLG_RB_FALSESHARE=1 enables): a write fault whose pages hold no
    // not-yet-downloaded GPU bytes (tracker bits left over from page- or window-granular
    // marking) skips the round trip through the GPU thread. The unmark checks the exact-page
    // bitmap under the region lock, so a binding being marked right now is never lost: it
    // sets its bitmap pages before it takes that lock.
    if (TlgFalseShareOn() && !AnyExactWritePage(device_addr, size)) {
        const bool clean = memory_tracker->UnmarkGpuIfClean(
            device_addr, size,
            [this](VAddr sub_addr, u64 sub_size) { return !AnyExactWritePage(sub_addr, sub_size); });
        if (clean) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
            return;
        }
        // A written binding landed on these pages between the check and the lock: the normal
        // path below still sees its tracker bits and flushes.
    }
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, assume_locks);
    });
}

// tlg: the game fills its per-frame buffers (constants, skinning output) sequentially and
// every 4 KiB page cost a protection fault (~110k/s in the test scene, a fifth of each
// render worker's time in the kernel). A fault unprotects the aligned window around it instead;
// pages marked CPU-modified without being written only cost an upload when bound.
// Item: context = BufferCache, source = guest address, destination = host pointer, size,
// extra = the Buffer whose mapping holds the destination (flushed after the copy).
void BufferCache::RunGuestCopy(const TlgCopy::Item& item) {
    auto* cache = static_cast<BufferCache*>(item.context);
    auto* dst = reinterpret_cast<u8*>(item.destination);
    cache->memory->CopySparseMemory(item.source, dst, item.size);
    auto* buffer = reinterpret_cast<Buffer*>(item.extra);
    buffer->Flush(dst - buffer->mapped_data.data(), item.size);
}

// Small guest copies run on the recording thread (it spins for work: no wakeup, and it is
// idle most of the time); PoolSmallCopies (toggle 524288) batches them for the copy threads.
void BufferCache::SmallGuestCopy(const TlgCopy::Item& item) {
    if (scheduler.IsRecordingDeferred() && !TlgToggle::Disabled(TlgToggle::PoolSmallCopies)) {
        scheduler.RecordHostCopy([item] { item.run(item); });
        return;
    }
    TlgCopy::QueueCopy(item);
}

void BufferCache::ExtendWriteFault(VAddr device_addr) {
    static const u64 window = [] {
        const char* env = std::getenv("TLG_FAULT_WINDOW");
        const u64 kib = env ? std::strtoull(env, nullptr, 10) : 256;
        return std::bit_ceil(std::clamp<u64>(kib, 4, 1024)) * 1024;
    }();
    if (window <= TRACKER_BYTES_PER_PAGE || TlgToggle::Disabled(TlgToggle::FaultWindow)) {
        return;
    }
    memory_tracker->ExtendWriteFault(Common::AlignDown(device_addr, window), window);
}

namespace {
constexpr u64 EagerPageSize = 4096;
constexpr u64 EagerBufferSize = 32ull << 20; // 8192 pages
constexpr u32 EagerIdleFences = 2400;        // ~40 s at 60 fences/s
constexpr u8 EagerMaxBackoff = 7;

struct ReadbackStats {
    std::atomic<u64> count{0}, queue_ns{0}, flush_ns{0}, finish_ns{0}, bytes{0};
    std::atomic<u64> deferred{0}, joined{0}, local_joined{0}, applied{0}, stale{0}, deferred_ns{0},
        deferred_bytes{0};
    std::atomic<u64> eager_copied{0}, eager_used{0}, eager_stale{0}, eager_skipped{0};
    std::atomic<u64> guest_waits{0}, guest_wait_ns{0};
    std::atomic<s64> window_start{0};
};
ReadbackStats& Readbacks() {
    static ReadbackStats stats;
    return stats;
}
bool ReadbackStatsEnabled() {
    static const bool enabled = [] {
        const char* e = std::getenv("TLG_READBACK_STATS");
        return e && *e == '1';
    }();
    return enabled;
}
s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void ReportReadbacks() {
    auto& r = Readbacks();
    const s64 now = NowNs();
    s64 start = r.window_start.load();
    if (!start) {
        r.window_start.compare_exchange_strong(start, now);
        return;
    }
    if (now - start < 5'000'000'000 || !r.window_start.compare_exchange_strong(start, now)) {
        return;
    }
    const u64 n = r.count.exchange(0);
    std::printf(
        "Readback stats (5 s): %llu downloads, queue %.1f ms, flush %.1f ms (GPU finish %.1f ms), "
        "%.1f MB\n",
        static_cast<unsigned long long>(n), r.queue_ns.exchange(0) / 1e6,
        r.flush_ns.exchange(0) / 1e6, r.finish_ns.exchange(0) / 1e6, r.bytes.exchange(0) / 1048576.0);
    std::printf(
        "  deferred: %llu recorded, %llu joined (%llu without the GPU thread), %llu applied, "
        "%llu stale (downloaded), guest wait %.1f ms, %.1f MB; eager: %llu pages copied, "
        "%llu used, %llu stale unread, %llu skipped (backoff)\n",
        static_cast<unsigned long long>(r.deferred.exchange(0)),
        static_cast<unsigned long long>(r.joined.exchange(0)),
        static_cast<unsigned long long>(r.local_joined.exchange(0)),
        static_cast<unsigned long long>(r.applied.exchange(0)),
        static_cast<unsigned long long>(r.stale.exchange(0)), r.deferred_ns.exchange(0) / 1e6,
        r.deferred_bytes.exchange(0) / 1048576.0,
        static_cast<unsigned long long>(r.eager_copied.exchange(0)),
        static_cast<unsigned long long>(r.eager_used.exchange(0)),
        static_cast<unsigned long long>(r.eager_stale.exchange(0)),
        static_cast<unsigned long long>(r.eager_skipped.exchange(0)));
    std::printf("  waits for a readback copy: %llu, %.1f ms\n",
                static_cast<unsigned long long>(r.guest_waits.exchange(0)),
                r.guest_wait_ns.exchange(0) / 1e6);
    std::fflush(stdout);
}
} // namespace

void BufferCache::WaitReadbackTick(u64 tick) {
    const s64 started = ReadbackStatsEnabled() ? NowNs() : 0;
    scheduler.GetWorkSemaphore()->Wait(tick);
    if (started) {
        auto& r = Readbacks();
        r.guest_waits.fetch_add(1);
        r.guest_wait_ns.fetch_add(NowNs() - started);
    }
}

std::tuple<const Buffer*, VAddr, VAddr> BufferCache::GetReadbackWindow(VAddr device_addr,
                                                                       u64 size, bool is_write) {
    const u32 first_block = device_addr >> block_shift;
    const u32 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);

    // GPU-modified ranges come as many small scattered islands,
    // so the download is widened to a window around the request.
    static const u64 WindowSize = [] {
        const char* value = std::getenv("TLG_BUFFER_READBACK_WINDOW_KB");
        const u64 bytes = TlgReadback::WindowBytes(value);
        if (value) {
            std::printf("Buffer readback window: %llu KiB\n",
                        static_cast<unsigned long long>(bytes / 1024));
        }
        return bytes;
    }();
    // tlg phase 1 (TLG_RB_EXACTWRITE=0 disables; tabnul PR #160): a write fault downloads only
    // the GPU islands overlapping the written pages, not the whole window. The CPU needs
    // coherence only there, and a narrow gather waits for the producer of those bytes instead of
    // the youngest write anywhere in the window. Read faults keep the prefetch window.
    static const bool exact_write = [] {
        const char* env = std::getenv("TLG_RB_EXACTWRITE");
        return !env || env[0] != '0';
    }();
    const u64 window_size = exact_write && is_write ? TRACKER_BYTES_PER_PAGE : WindowSize;
    const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
    const VAddr window_start =
        std::max<VAddr>(Common::AlignDown(device_addr, window_size), arena->cpu_addr);
    const VAddr window_end = std::min<VAddr>(
        std::max<VAddr>(window_start + window_size,
                        Common::AlignUp(device_addr + size, TRACKER_BYTES_PER_PAGE)),
        arena_end);
    return {arena, window_start, window_end};
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    if (TlgStats::perf_diag_enabled && TlgStats::ReadbackReuseEnabled())
        TlgStats::NoteReadbackReuse(device_addr, size, is_write);
    if (!assume_locks && TryEagerRead(device_addr, size)) {
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModifiedUnlessGpu(device_addr, size);
        }
        return;
    }
    const s64 queued_at = ReadbackStatsEnabled() ? NowNs() : 0;
    const bool inspect_hot_page = TlgStats::perf_diag_enabled && TlgStats::ReadbackReuseEnabled() &&
                                  is_write && tlg_fault_site_get() == 0xeeb6c5;
    const auto hot_target = inspect_hot_page ? tlg_fault_target_get() : 0;
    const auto flush_request = [this, device_addr, size, is_write, inspect_hot_page, hot_target,
                                queued_at] {
        const s64 started_at = queued_at ? NowNs() : 0;
        const auto [arena, window_start, window_end] = GetReadbackWindow(device_addr, size, is_write);

        if (inspect_hot_page) {
            u64 bytes = 0;
            bool outside = false;
            const bool known_target = hot_target == device_addr && (hot_target & 4095) <= 4096 - 160;
            gpu_modified_ranges.ForEachInRange(device_addr & ~u64{4095}, 4096,
                [&](VAddr start, VAddr end) {
                    bytes += end - start;
                    if (known_target && !TlgStats::RangeInsideBlock(start, end, hot_target, hot_target + 160))
                        outside = true;
                });
            auto* coverage = !known_target || !bytes ? &TlgStats::hot_block_unknown
                : outside ? &TlgStats::hot_block_outside : &TlgStats::hot_block_inside;
            coverage->fetch_add(1, std::memory_order_relaxed);
            using enum TlgStats::DirtyPageBucket;
            auto* count = &TlgStats::dirty_page_full;
            switch (TlgStats::ClassifyDirtyPage(bytes)) {
            case Empty: count = &TlgStats::dirty_page_empty; break;
            case AtMost16: count = &TlgStats::dirty_page_small; break;
            case Partial: count = &TlgStats::dirty_page_partial; break;
            case Full: break;
            }
            count->fetch_add(1, std::memory_order_relaxed);
        }

        DownloadMemory(arena, window_start, window_end - window_start);
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
        if (queued_at) {
            auto& r = Readbacks();
            r.count.fetch_add(1);
            r.queue_ns.fetch_add(started_at - queued_at);
            r.flush_ns.fetch_add(NowNs() - started_at);
            ReportReadbacks();
        }
    };
    if (assume_locks) {
        flush_request();
        return;
    }
    NoteReadback(device_addr, size);
    if (DeferredReadbackEnabled()) {
        std::shared_ptr<DeferredReadback> readback;
        if (LocalReadbackJoin()) {
            readback = PendingDeferredReadback(device_addr, size);
            if (readback && queued_at) {
                Readbacks().local_joined.fetch_add(1);
            }
        }
        if (!readback) {
            if (TlgStats::perf_diag_enabled)
                TlgStats::cmd_buffer_readback.fetch_add(1, std::memory_order_relaxed);
            liverpool->SendCommand<true, true>([&] {
                readback = StartDeferredReadback(device_addr, size);
                if (!readback && is_write) {
                    memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                }
            });
        }
        if (readback && !FinishDeferredReadback(*readback, true)) {
            if (queued_at) {
                Readbacks().stale.fetch_add(1);
            }
            liverpool->SendCommand<true, true>(flush_request);
        } else if (readback) {
            if (is_write) {
                memory_tracker->MarkRegionAsCpuModifiedUnlessGpu(device_addr, size);
            }
            if (queued_at) {
                Readbacks().deferred_ns.fetch_add(NowNs() - queued_at);
                Readbacks().applied.fetch_add(1);
                ReportReadbacks();
            }
        }
    } else {
        if (TlgStats::perf_diag_enabled)
            TlgStats::cmd_buffer_readback.fetch_add(1, std::memory_order_relaxed);
        liverpool->SendCommand<true, true>(flush_request);
    }
}

void BufferCache::ReleaseReadProtection(VAddr device_addr, u64 size) {
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
}

u64 BufferCache::CollectDownloads(const Buffer* arena, VAddr device_addr, u64 size,
                                  boost::container::small_vector<vk::BufferCopy, 8>& copies,
                                  u64* stale_out) {
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;

    // tlg: an island with no recorded GPU write since RAM last received its bytes would
    // download what RAM already holds (site g:c4c630: a third of its downloads), so the
    // wait and the copy are skipped. TLG_RB_STALESKIP=0 restores the old behavior.
    static const bool stale_skip = [] {
        const char* env = std::getenv("TLG_RB_STALESKIP");
        return !env || env[0] != '0';
    }();
    u64 stale_bytes = 0;
    const auto add_download = [&](VAddr start, VAddr end) {
        const u64 new_offset = start - arena_base;
        const u64 new_size = end - start;
        if (stale_skip && arena->UnchangedSinceDownload(new_offset, new_size)) {
            stale_bytes += new_size;
            return;
        }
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
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 range) {
        gpu_modified_ranges.ForEachInRange(address, range, add_download);
        gpu_modified_ranges.Subtract(address, range);
    });
    if (stale_out) {
        *stale_out = stale_bytes;
    }
    return total_size_bytes;
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size) {
    SettleDeferredReadbacks(device_addr, device_addr + size);
    if (eager_count.load(std::memory_order_acquire)) {
        std::scoped_lock lock{eager_mutex};
        ApplyEagerSubtractsLocked();
    }
    boost::container::small_vector<vk::BufferCopy, 8> copies;
    u64 stale_bytes = 0;
    const u64 total_size_bytes = CollectDownloads(arena, device_addr, size, copies, &stale_bytes);
    if (total_size_bytes == 0) {
        if (TlgStats::perf_diag_enabled)
            TlgStats::buffer_empty.fetch_add(1, std::memory_order_relaxed);
        // Every island was stale-skipped: RAM is already right, but the pages must still be
        // unprotected or the same fault fires forever.
        if (stale_bytes != 0) {
            memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
            ClearExactWritePagesInner(device_addr, size);
        }
        return;
    }
    if (TlgStats::perf_diag_enabled) {
        TlgStats::buffer_copies.fetch_add(1, std::memory_order_relaxed);
        TlgStats::buffer_ranges.fetch_add(copies.size(), std::memory_order_relaxed);
        TlgStats::buffer_staged_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    }
    const VAddr arena_base = arena->cpu_addr;
    const auto download = staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    const s64 finish_at = ReadbackStatsEnabled() ? NowNs() : 0;
    // tlg: when the last GPU write to this data has finished, the copy runs on the second
    // queue and waits only for itself. The open command buffer and every submission still in
    // flight are left alone; the fallback finishes the whole GPU queue for the readback.
    u64 last_write = 0;
    for (const auto& copy : copies) {
        last_write = std::max(last_write, arena->LastWrite(copy.srcOffset, copy.size));
    }
    bool write_done = last_write != 0 && scheduler.IsFree(last_write);
    // tlg: a last write that is submitted but not finished only needs a wait for its own
    // tick, not a Finish() of the whole queue behind it; after the wait the side-queue copy
    // is as safe as for a finished write. TLG_RB_TICKWAIT=0 restores the old full finish.
    static const bool tick_wait = [] {
        const char* env = std::getenv("TLG_RB_TICKWAIT");
        return !env || env[0] != '0';
    }();
    if (tick_wait && !write_done && last_write != 0 && last_write < scheduler.CurrentTick() &&
        !TlgToggle::Disabled2(TlgToggle::ReadbackSideQueue)) {
        scheduler.Wait(last_write);
        write_done = true;
    }
    const bool side = write_done && !TlgToggle::Disabled2(TlgToggle::ReadbackSideQueue) &&
                      CopyOnReadbackQueue(arena, download.buffer, copies, last_write);
    if (!side) {
        runtime.CopyBuffer(arena, download.buffer, copies);
        scheduler.Finish();
    }
    if (finish_at) {
        Readbacks().finish_ns.fetch_add(NowNs() - finish_at);
        Readbacks().bytes.fetch_add(total_size_bytes);
    }

    download.buffer->Invalidate(download.offset, download.size);
    for (const auto& copy : copies) {
        auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
        memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                copy.size);
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
    ClearExactWritePagesInner(device_addr, size);
    // Every island in the window was written back (or stale-skipped), so its fully covered
    // 64 KiB groups are current at their write ticks.
    arena->NoteDownloaded(device_addr - arena_base, size);
}

bool BufferCache::CopyOnReadbackQueue(const Buffer* arena, const Buffer* dst,
                                      std::span<const vk::BufferCopy> copies, u64 last_write) {
    const vk::Queue queue = instance.GetReadbackQueue();
    if (!queue) {
        return false;
    }
    const vk::Device device = instance.GetDevice();
    if (!readback_pool) {
        auto [pool_result, pool] = device.createCommandPoolUnique({
            .flags = vk::CommandPoolCreateFlagBits::eTransient |
                     vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
            .queueFamilyIndex = instance.GetReadbackQueueFamilyIndex(),
        });
        auto [fence_result, fence] = device.createFenceUnique({});
        if (pool_result != vk::Result::eSuccess || fence_result != vk::Result::eSuccess) {
            return false;
        }
        auto [alloc_result, cmdbufs] = device.allocateCommandBuffers({
            .commandPool = *pool,
            .level = vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = 1,
        });
        if (alloc_result != vk::Result::eSuccess) {
            return false;
        }
        readback_pool = std::move(pool);
        readback_fence = std::move(fence);
        readback_cmdbuf = cmdbufs.front();
        LOG_INFO(Render_Vulkan, "tlg: readback cmdbuf {} on family {}",
                 static_cast<void*>(static_cast<VkCommandBuffer>(readback_cmdbuf)),
                 instance.GetReadbackQueueFamilyIndex());
    }

    const vk::CommandBufferBeginInfo begin_info{
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    if (readback_cmdbuf.begin(begin_info) != vk::Result::eSuccess) {
        return false;
    }
    readback_cmdbuf.copyBuffer(arena->Handle(), dst->Handle(), static_cast<u32>(copies.size()),
                               copies.data());
    const vk::MemoryBarrier2 host_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    readback_cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &host_barrier,
    });
    if (readback_cmdbuf.end() != vk::Result::eSuccess) {
        return false;
    }

    // The wait on the main timeline is already satisfied; it makes the writes visible here.
    const vk::Semaphore timeline = scheduler.GetWorkSemaphore()->Handle();
    const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
    const vk::TimelineSemaphoreSubmitInfo timeline_si{
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &last_write,
    };
    const vk::SubmitInfo submit_info{
        .pNext = &timeline_si,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &timeline,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &readback_cmdbuf,
    };
    const vk::Result submit_result = queue.submit(submit_info, *readback_fence);
    ASSERT_MSG(submit_result == vk::Result::eSuccess, "Readback submit failed: {}",
               vk::to_string(submit_result));
    const vk::Result wait_result =
        device.waitForFences(*readback_fence, true, std::numeric_limits<u64>::max());
    ASSERT_MSG(wait_result == vk::Result::eSuccess, "Readback fence wait failed: {}",
               vk::to_string(wait_result));
    const vk::Result reset_result = device.resetFences(*readback_fence);
    ASSERT_MSG(reset_result == vk::Result::eSuccess, "Readback fence reset failed: {}",
               vk::to_string(reset_result));
    return true;
}

bool BufferCache::EagerEnabled() {
    static const bool env_on = [] {
        const char* e = std::getenv("TLG_EAGER_READBACK");
        return !(e && *e == '0');
    }();
    return env_on && EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
}

void BufferCache::NoteReadback(VAddr addr, u64 size) {
    if (!EagerEnabled()) {
        return;
    }
    std::scoped_lock lock{eager_mutex};
    for (VAddr page = Common::AlignDown(addr, EagerPageSize); page < addr + size;
         page += EagerPageSize) {
        auto [it, inserted] = eager_pages.try_emplace(page);
        if (!inserted) {
            it->second.idle = 0;
            it->second.skip = 0;
            continue;
        }
        u64 offset;
        if (!eager_free_offsets.empty()) {
            offset = eager_free_offsets.back();
            eager_free_offsets.pop_back();
        } else if (eager_next_offset + EagerPageSize <= EagerBufferSize) {
            offset = eager_next_offset;
            eager_next_offset += EagerPageSize;
        } else {
            eager_pages.erase(it);
            break;
        }
        it->second = EagerPage{offset, 0, true, false, 0, 0, 0};
    }
    eager_count.store(static_cast<u32>(eager_pages.size()), std::memory_order_release);
}

void BufferCache::DropEagerPages(VAddr addr, u64 size) {
    if (!eager_count.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{eager_mutex};
    ApplyEagerSubtractsLocked();
    for (auto it = eager_pages.lower_bound(Common::AlignDown(addr, EagerPageSize));
         it != eager_pages.end() && it->first < addr + size;) {
        eager_free_offsets.push_back(it->second.offset);
        it = eager_pages.erase(it);
    }
    eager_count.store(static_cast<u32>(eager_pages.size()), std::memory_order_release);
}

void BufferCache::ApplyEagerSubtractsLocked() {
    for (const VAddr page : eager_subtracts) {
        gpu_modified_ranges.Subtract(page, EagerPageSize);
    }
    eager_subtracts.clear();
}

void BufferCache::MarkEagerStale(VAddr addr, u64 size) {
    if (!eager_count.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{eager_mutex};
    for (auto it = eager_pages.lower_bound(Common::AlignDown(addr, EagerPageSize));
         it != eager_pages.end() && it->first < addr + size; ++it) {
        it->second.dirty = true;
        it->second.valid = false;
    }
}

void BufferCache::NoteGpuWriteForEager(VAddr addr, u64 size) {
    MarkDeferredStale(addr, size, false);
    if (!eager_count.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{eager_mutex};
    ApplyEagerSubtractsLocked();
    for (auto it = eager_pages.lower_bound(Common::AlignDown(addr, EagerPageSize));
         it != eager_pages.end() && it->first < addr + size; ++it) {
        auto& page = it->second;
        if (page.valid) {
            page.backoff = std::min<u8>(static_cast<u8>(page.backoff * 2 + 1), EagerMaxBackoff);
            page.skip = page.backoff;
            if (ReadbackStatsEnabled()) {
                Readbacks().eager_stale.fetch_add(1);
            }
        }
        page.dirty = true;
        page.valid = false;
    }
}

void BufferCache::EagerCopyAtFence() {
    if (deferred_count.load(std::memory_order_acquire)) {
        PruneDeferredReadbacks();
    }
    if (!eager_count.load(std::memory_order_acquire)) {
        return;
    }
    if (!eager_buffer) {
        eager_buffer = std::make_unique<Buffer>(instance, 0, EagerBufferSize, MemoryType::HostCached,
                                                "tlg eager readback");
    }
    std::scoped_lock lock{eager_mutex};
    ApplyEagerSubtractsLocked();
    const Buffer* arena = nullptr;
    boost::container::small_vector<vk::BufferCopy, 64> copies;
    boost::container::small_vector<EagerPage*, 64> copied;
    u64 skipped = 0;
    const auto flush_copies = [&] {
        if (!copies.empty()) {
            runtime.CopyBuffer(arena, eager_buffer.get(), copies);
            copies.clear();
        }
    };
    for (auto it = eager_pages.begin(); it != eager_pages.end();) {
        auto& page = it->second;
        if (++page.idle > EagerIdleFences) {
            eager_free_offsets.push_back(page.offset);
            it = eager_pages.erase(it);
            continue;
        }
        if (page.dirty && page.skip > 0 &&
            memory_tracker->IsRegionGpuModified(it->first, EagerPageSize)) {
            --page.skip;
            ++skipped;
        } else if (page.dirty && memory_tracker->IsRegionGpuModified(it->first, EagerPageSize)) {
            const u64 block = it->first >> block_shift;
            const Buffer* page_arena =
                GetArena(block, (it->first + EagerPageSize - 1) >> block_shift);
            if (page_arena != arena) {
                flush_copies();
                arena = page_arena;
            }
            copies.push_back(vk::BufferCopy{.srcOffset = it->first - arena->cpu_addr,
                                            .dstOffset = page.offset,
                                            .size = EagerPageSize});
            copied.push_back(&page);
        }
        ++it;
    }
    eager_count.store(static_cast<u32>(eager_pages.size()), std::memory_order_release);
    flush_copies();
    if (ReadbackStatsEnabled()) {
        Readbacks().eager_copied.fetch_add(copied.size());
        Readbacks().eager_skipped.fetch_add(skipped);
        ReportReadbacks();
    }
    if (copied.empty()) {
        return;
    }
    const u64 tick = scheduler.CurrentTick();
    Vulkan::SubmitInfo info{};
    scheduler.Flush(info);
    for (EagerPage* page : copied) {
        page->tick = tick;
        page->dirty = false;
        page->valid = true;
    }
}

bool BufferCache::TryEagerRead(VAddr addr, u64 size) {
    if (!eager_count.load(std::memory_order_acquire)) {
        return false;
    }
    const VAddr page_addr = Common::AlignDown(addr, EagerPageSize);
    if (addr + size > page_addr + EagerPageSize || !eager_buffer) {
        return false;
    }
    u64 offset, tick;
    {
        std::scoped_lock lock{eager_mutex};
        const auto it = eager_pages.find(page_addr);
        if (it == eager_pages.end() || !it->second.valid ||
            !memory_tracker->IsRegionGpuModified(page_addr, EagerPageSize)) {
            return false;
        }
        it->second.idle = 0;
        offset = it->second.offset;
        tick = it->second.tick;
    }
    WaitReadbackTick(tick);
    std::scoped_lock lock{eager_mutex};
    const auto it = eager_pages.find(page_addr);
    if (it == eager_pages.end() || !it->second.valid || it->second.tick != tick) {
        return false;
    }
    eager_buffer->Invalidate(offset, EagerPageSize);
    const bool applied = memory_tracker->ApplyGpuCopyIf(
        page_addr, EagerPageSize, [] { return true; },
        [&](VAddr start, VAddr end) {
            memory->TryWriteBacking(
                reinterpret_cast<void*>(start),
                eager_buffer->mapped_data.data() + offset + (start - page_addr), end - start);
        });
    if (!applied) {
        return false;
    }
    eager_subtracts.push_back(page_addr);
    it->second.valid = false;
    it->second.backoff = 0;
    it->second.skip = 0;
    if (ReadbackStatsEnabled()) {
        Readbacks().eager_used.fetch_add(1);
    }
    return true;
}

bool BufferCache::DeferredReadbackEnabled() {
    static const bool env_on = [] {
        const char* e = std::getenv("TLG_BUFFER_DEFERRED_READBACK");
        return !(e && *e == '0');
    }();
    return env_on && EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
}

bool BufferCache::LocalReadbackJoin() {
    static const bool enabled = [] {
        const char* env = std::getenv("TLG_READBACK_LOCAL_JOIN");
        return !(env && *env == '0');
    }();
    return enabled;
}

std::shared_ptr<BufferCache::DeferredReadback> BufferCache::StartDeferredReadback(VAddr device_addr,
                                                                                  u64 size) {
    PruneDeferredReadbacks();
    const auto [arena, window_start, window_end] = GetReadbackWindow(device_addr, size);
    {
        std::scoped_lock lock{deferred_mutex};
        for (const auto& readback : deferred_readbacks) {
            if (!readback->Done() && !readback->stale && readback->start <= window_start &&
                window_end <= readback->end) {
                if (ReadbackStatsEnabled()) {
                    Readbacks().joined.fetch_add(1);
                }
                return readback;
            }
        }
    }
    SettleDeferredReadbacks(window_start, window_end);
    if (eager_count.load(std::memory_order_acquire)) {
        std::scoped_lock lock{eager_mutex};
        ApplyEagerSubtractsLocked();
    }

    auto readback = std::make_shared<DeferredReadback>();
    readback->arena_base = arena->cpu_addr;
    readback->start = window_start;
    readback->end = window_end;
    const u64 total_size_bytes =
        CollectDownloads(arena, window_start, window_end - window_start, readback->copies);
    if (total_size_bytes == 0) {
        if (TlgStats::perf_diag_enabled)
            TlgStats::buffer_empty.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (TlgStats::perf_diag_enabled) {
        TlgStats::buffer_copies.fetch_add(1, std::memory_order_relaxed);
        TlgStats::buffer_ranges.fetch_add(readback->copies.size(), std::memory_order_relaxed);
        TlgStats::buffer_staged_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    }
    readback->staging =
        staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached, 0, true);
    for (auto& copy : readback->copies) {
        copy.dstOffset += readback->staging.offset;
    }
    runtime.CopyBuffer(arena, readback->staging.buffer, readback->copies);
    readback->tick = scheduler.CurrentTick();
    Vulkan::SubmitInfo info{};
    scheduler.Flush(info);
    {
        std::scoped_lock lock{deferred_mutex};
        deferred_readbacks.push_back(readback);
        deferred_count.store(static_cast<u32>(deferred_readbacks.size()),
                             std::memory_order_release);
    }
    if (ReadbackStatsEnabled()) {
        Readbacks().deferred.fetch_add(1);
        Readbacks().deferred_bytes.fetch_add(total_size_bytes);
    }
    return readback;
}

std::shared_ptr<BufferCache::DeferredReadback> BufferCache::PendingDeferredReadback(
    VAddr device_addr, u64 size) {
    if (!deferred_count.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const auto window = GetReadbackWindow(device_addr, size);
    const VAddr window_start = std::get<1>(window);
    const VAddr window_end = std::get<2>(window);
    std::scoped_lock lock{deferred_mutex};
    for (const auto& readback : deferred_readbacks) {
        if (!readback->Done() && !readback->stale && readback->start <= window_start &&
            window_end <= readback->end) {
            return readback;
        }
    }
    return nullptr;
}

bool BufferCache::FinishDeferredReadback(DeferredReadback& readback, bool wait) {
    if (wait) {
        WaitReadbackTick(readback.tick);
    }
    std::scoped_lock lock{readback.mutex};
    if (readback.applied.load(std::memory_order_acquire)) {
        return true;
    }
    if (readback.recovered.load(std::memory_order_acquire) || readback.stale.load()) {
        return false;
    }
    readback.staging.Invalidate();
    const u8* const mapped = readback.staging.mapped - readback.staging.offset;
    const bool applied = memory_tracker->ApplyGpuCopyIf(
        readback.start, readback.end - readback.start, [&] { return !readback.stale.load(); },
        [&](VAddr start, VAddr end) {
            for (const auto& copy : readback.copies) {
                const VAddr copy_start = readback.arena_base + copy.srcOffset;
                const VAddr lo = std::max<VAddr>(copy_start, start);
                const VAddr hi = std::min<VAddr>(copy_start + copy.size, end);
                if (lo < hi) {
                    memory->TryWriteBacking(reinterpret_cast<void*>(lo),
                                            mapped + copy.dstOffset + (lo - copy_start), hi - lo);
                }
            }
        });
    if (!applied) {
        return false;
    }
    readback.applied.store(true, std::memory_order_release);
    return true;
}

void BufferCache::RecoverDeferredReadback(DeferredReadback& readback) {
    std::scoped_lock lock{readback.mutex};
    if (readback.Done()) {
        return;
    }
    for (const auto& copy : readback.copies) {
        gpu_modified_ranges.Add(readback.arena_base + copy.srcOffset, copy.size);
    }
    readback.recovered.store(true, std::memory_order_release);
}

void BufferCache::SettleDeferredReadbacks(VAddr start, VAddr end) {
    if (!deferred_count.load(std::memory_order_acquire)) {
        return;
    }
    boost::container::small_vector<std::shared_ptr<DeferredReadback>, 8> overlapping;
    {
        std::scoped_lock lock{deferred_mutex};
        for (const auto& readback : deferred_readbacks) {
            if (!readback->Done() && readback->start < end && start < readback->end) {
                overlapping.push_back(readback);
            }
        }
    }
    for (const auto& readback : overlapping) {
        if (readback->stale.load() || !FinishDeferredReadback(*readback, true)) {
            RecoverDeferredReadback(*readback);
        }
    }
}

void BufferCache::PruneDeferredReadbacks() {
    if (!deferred_count.load(std::memory_order_acquire)) {
        return;
    }
    boost::container::small_vector<std::shared_ptr<DeferredReadback>, 8> stale;
    {
        std::scoped_lock lock{deferred_mutex};
        for (const auto& readback : deferred_readbacks) {
            if (!readback->Done() && readback->stale.load()) {
                stale.push_back(readback);
            }
        }
    }
    for (const auto& readback : stale) {
        RecoverDeferredReadback(*readback);
    }
    std::scoped_lock lock{deferred_mutex};
    std::erase_if(deferred_readbacks, [this](const std::shared_ptr<DeferredReadback>& readback) {
        if (!readback->Done()) {
            return false;
        }
        staging_pool.FreeDeferred(readback->staging);
        return true;
    });
    deferred_count.store(static_cast<u32>(deferred_readbacks.size()), std::memory_order_release);
}

void BufferCache::MarkDeferredStale(VAddr addr, u64 size, bool cpu) {
    if (!deferred_count.load(std::memory_order_acquire)) {
        return;
    }
    boost::container::small_vector<std::shared_ptr<DeferredReadback>, 4> marked;
    {
        std::scoped_lock lock{deferred_mutex};
        for (const auto& readback : deferred_readbacks) {
            if (!readback->Done() && readback->start < addr + size && addr < readback->end) {
                readback->stale.store(true);
                if (cpu) {
                    marked.push_back(readback);
                }
            }
        }
    }
    for (const auto& readback : marked) {
        std::scoped_lock lock{readback->mutex};
    }
}

namespace {
// tlg: TLG_BUFFER_STATS=1 — how buffer bindings reach the GPU, by guest region (256 MiB),
// printed every 5 s: small read-only copies into the stream buffer, arena bindings, and the
// bytes those re-upload after CPU writes. Input for engine-level short paths.
struct BufferStats {
    struct Region {
        u64 stream_count{}, stream_bytes{}, arena_count{}, arena_bytes{}, upload_bytes{};
    };
    std::map<u64, Region> regions;
    /// Hot window: frame of the last binding per 64 KiB block, and the distribution of the
    /// frames between uses (1, 2, 3, 4, 5-8, 9-16, 17+): the ring's reuse distance.
    std::unordered_map<u64, u64> last_use;
    std::array<u64, 7> reuse{};
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
    u64 calls = 0;
};
/// 256 MiB regions; 1 MiB inside the hot 0x104xxxxxxx window (the engine's frame data).
BufferStats& Stats();
void NoteHotUse(VAddr address, u32 size) {
    if ((address >> 28) != 0x104) {
        return;
    }
    auto& st = Stats();
    const u64 frame = TlgStats::gpu_frames.load(std::memory_order_relaxed);
    for (u64 block = address >> 16; block <= (address + size - 1) >> 16; ++block) {
        auto [it, inserted] = st.last_use.try_emplace(block, frame);
        if (!inserted && it->second != frame) {
            const u64 d = frame - it->second;
            ++st.reuse[d <= 4 ? d - 1 : d <= 8 ? 4 : d <= 16 ? 5 : 6];
            it->second = frame;
        }
    }
}
u64 RegionKey(VAddr address) {
    return (address >> 28) == 0x104 ? (address >> 20) | (1ull << 40) : address >> 28;
}
bool BufferStatsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("TLG_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    return enabled;
}
BufferStats& Stats() {
    static BufferStats stats;
    return stats;
}
void PrintBufferStats() {
    auto& st = Stats();
    if ((++st.calls & 4095) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - st.window).count();
    if (seconds < 5.0) {
        return;
    }
    std::printf("Buffer stats (%.1f s, per second): region, stream copies/bytes, arena bindings, "
                "re-uploaded bytes\n", seconds);
    std::printf("  hot window reuse distance in frames (1,2,3,4,5-8,9-16,17+): %llu %llu %llu %llu "
                "%llu %llu %llu\n",
                (unsigned long long)st.reuse[0], (unsigned long long)st.reuse[1],
                (unsigned long long)st.reuse[2], (unsigned long long)st.reuse[3],
                (unsigned long long)st.reuse[4], (unsigned long long)st.reuse[5],
                (unsigned long long)st.reuse[6]);
    st.reuse = {};
    for (const auto& [region, r] : st.regions) {
        const u64 base = (region >> 40) ? (region & ((1ull << 40) - 1)) << 20 : region << 28;
        if ((region >> 40) && r.stream_bytes + r.upload_bytes < 1e6 * seconds) {
            continue; // quiet MiB of the hot window
        }
        std::printf("  %#012llx: %8.0f copies %8.2f MB, %8.0f arena %8.2f MB bound, %8.2f MB uploads\n",
                    static_cast<unsigned long long>(base), r.stream_count / seconds,
                    r.stream_bytes / seconds / 1e6, r.arena_count / seconds,
                    r.arena_bytes / seconds / 1e6,
                    r.upload_bytes / seconds / 1e6);
    }
    st.regions.clear();
    st.window = now;
}
} // namespace

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer) {
    if (is_written) {
        NoteGpuWriteForEager(device_addr, size);
    }
    texture_cache.ResolveReadbacks(device_addr, size, true, ReadbackSource::BufferObtain);
    const bool stats = BufferStatsEnabled();
    if (stats) {
        PrintBufferStats();
        NoteHotUse(device_addr, size);
    }
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    if (!is_written && size <= STREAM_THRESHOLD && !IsRegionGpuModified(device_addr, size)) {
        if (stats) {
            auto& region = Stats().regions[RegionKey(device_addr)];
            ++region.stream_count;
            region.stream_bytes += size;
        }
        // tlg: the guest data is copied on a copy thread, started now; submission and
        // guest-visible fences wait for it (Scheduler::WaitHostCopies).
        if (!stream_buffer.mapped_data.empty() &&
            !TlgToggle::Disabled(TlgToggle::DeferredStreamCopies)) {
            if (const auto offset = stream_buffer.Reserve(size, instance.UniformMinAlignment())) {
                SmallGuestCopy({
                    .run = &RunGuestCopy,
                    .context = this,
                    .source = device_addr,
                    .destination = reinterpret_cast<u64>(stream_buffer.mapped_data.data() + *offset),
                    .size = size,
                    .extra = reinterpret_cast<u64>(static_cast<Buffer*>(&stream_buffer)),
                });
                return {&stream_buffer, *offset};
            }
        }
        const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        return {&stream_buffer, offset};
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    if (is_written) {
        // Before SynchronizeMemory flags the tracker pages: a write fault that sees a GPU
        // tracker bit must also see these bits, or it would skip the flush (phase 4).
        SetExactWritePages(device_addr, size);
    }
    const u64 uploaded_before = TlgStats::buffer_upload_bytes.load(std::memory_order_relaxed);
    SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    if (stats) {
        auto& region = Stats().regions[RegionKey(device_addr)];
        ++region.arena_count;
        region.arena_bytes += size;
        region.upload_bytes +=
            TlgStats::buffer_upload_bytes.load(std::memory_order_relaxed) - uploaded_before;
    }
    if (is_written) {
        gpu_modified_ranges.Add(device_addr, size);
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    texture_cache.ResolveReadbacks(device_addr, size, true, ReadbackSource::BufferForImage);
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size, false);
    }
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    if (!TlgToggle::Disabled(TlgToggle::DeferredUploads)) {
        // tlg: texture data is copied on the copy threads (streaming: 100+ MB per frame);
        // the upload reads the staging only after submission, which waits for the copies.
        constexpr u64 Chunk = 1_MB;
        for (u64 offset = 0; offset < staging.size; offset += Chunk) {
            const TlgCopy::Item item{
                .run = &RunGuestCopy,
                .context = this,
                .source = device_addr + offset,
                .destination = reinterpret_cast<u64>(staging.mapped + offset),
                .size = std::min(Chunk, staging.size - offset),
                .extra = reinterpret_cast<u64>(staging.buffer),
            };
            if (staging.size < Chunk) {
                SmallGuestCopy(item);
            } else {
                TlgCopy::Async([item] { item.run(item); });
            }
        }
        return {staging.buffer, staging.offset};
    }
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

void BufferCache::ProcessFaultBuffer() {
    fault_manager->ProcessFaultBuffer();
}

void BufferCache::SynchronizeDmaBuffers() {
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (arena_page_bits - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    // Arenas cover contiguous runs of pages: when both ends are in the same one, so is the rest.
    if (const Buffer* arena = address_space[first_page]; arena && arena == address_space[last_page]) {
        return arena;
    }
    // tlg: the pages the new arena covers: the request plus every arena it touches (an arena may
    // join several pages, up to the driver's buffer limit).
    u64 lo = first_page, hi = last_page;
    for (u64 page = first_page; page <= last_page; ++page) {
        if (const Buffer* arena = address_space[page]) {
            lo = std::min<u64>(lo, arena->cpu_addr >> arena_page_bits);
            hi = std::max<u64>(hi, ((arena->cpu_addr + arena->size_bytes) >> arena_page_bits) - 1);
        }
    }
    const u64 num_pages = hi - lo + 1;
    // Over the driver's limit: the old code built such arenas too (two merged arenas could
    // exceed it) and drivers accepted them, so warn instead of stopping.
    if (num_pages > max_arena_pages) {
        LOG_WARNING(Render, "Arena of {} pages of {} MiB exceeds the driver buffer limit "
                    "(request {:#x}+{} MiB)", num_pages, arena_page_size >> 20,
                    first_block << block_shift,
                    ((last_block - first_block + 1) << block_shift) >> 20);
    }

    bool any_arena = false;
    for (u64 page = lo; page <= hi; ++page) {
        any_arena |= address_space[page] != nullptr;
    }
    const u64 base_addr = lo << arena_page_bits;
    const u64 total_size = num_pages << arena_page_bits;
    auto* new_arena = &arenas.emplace_back(instance, base_addr, total_size, MemoryType::Sparse);
    if (any_arena) {
        LOG_WARNING(Render, "Migrating arena ({} pages of {} MiB)", num_pages, arena_page_size >> 20);
        const u64 base_block = base_addr >> block_shift;
        const u64 end_block = (base_addr + total_size) >> block_shift;
        auto* bind = BindsForArena(new_arena);
        resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
            const u64 start = std::max(base_block, backing.start);
            const u64 end = std::min(end_block, backing.end);
            bind->binds.push_back(vk::SparseMemoryBind{
                .resourceOffset = (start - base_block) << block_shift,
                .size = (end - start) << block_shift,
                .memory = backing.memory,
                .memoryOffset = backing.offset + ((start - backing.start) << block_shift),
            });
        });
    }
    for (u64 page = lo; page <= hi; ++page) {
        address_space[page] = new_arena;
    }
    return new_arena;
}

// tlg: memory used to become resident a block at a time as the game streamed data in, each range
// its own driver allocation and sparse bind: ~2400 pieces made AMD's Windows driver fail a queue
// submit with ErrorOutOfHostMemory on an RX 580 with gigabytes free. The range is widened to
// aligned granules (kept inside the arena), so far fewer, larger pieces are made. From
// tabnul/the-last-guardian-definitive cd287fb, ported there from iss_pc 662a787a (after
// shadPS4-Infamous-FixBuild 4a206865 and 0c3fada0). TLG_RESIDENCY_GRANULE_MB, 0 = per block.
void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    if (const u64 granule_blocks = residency_granule_bytes >> block_shift; granule_blocks > 1) {
        const u64 arena_first = arena->CpuAddr() >> block_shift;
        const u64 arena_end = (arena->CpuAddr() + arena->SizeBytes()) >> block_shift;
        first_block = std::max(Common::AlignDown(first_block, granule_blocks), arena_first);
        last_block = std::min(Common::AlignUp(last_block + 1, granule_blocks), arena_end) - 1;
    }
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }
    TlgStats::Timer timer{TlgStats::t_resident};

    vk::MemoryAllocateInfo alloc_info = {
        .allocationSize = u64{resident_blocks} << block_shift,
        .memoryTypeIndex = arena_memory_type_index,
    };
    auto [alloc_result, device_memory] = instance.GetDevice().allocateMemory(alloc_info);
    if (alloc_result == vk::Result::eErrorOutOfDeviceMemory && arena_fallback_memory_type_index) {
        // tlg: from the SotC port (@AjncSystem, thanks): video memory full, the exact size from
        // system memory (slower GPU access) instead of aborting.
        static bool warned = false;
        if (!std::exchange(warned, true)) {
            LOG_WARNING(Render, "Video memory exhausted, placing new buffer memory in system RAM");
        }
        alloc_info.memoryTypeIndex = *arena_fallback_memory_type_index;
        std::tie(alloc_result, device_memory) = instance.GetDevice().allocateMemory(alloc_info);
    }
    if (alloc_result != vk::Result::eSuccess) {
        LOG_CRITICAL(Render, "Out of video and system memory for {} MiB of buffer arena memory "
                             "({} MiB resident)",
                     alloc_info.allocationSize >> 20,
                     TlgStats::arena_resident_bytes.load(std::memory_order_relaxed) >> 20);
    }
    ASSERT_MSG(alloc_result == vk::Result::eSuccess, "Failed to allocate buffer arena memory: {}",
               vk::to_string(alloc_result));
    TlgStats::arena_resident_bytes.fetch_add(alloc_info.allocationSize, std::memory_order_relaxed);
    backing_blocks[static_cast<VkDeviceMemory>(device_memory)] += resident_blocks;
    backing_bytes[static_cast<VkDeviceMemory>(device_memory)] = alloc_info.allocationSize;

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    u64 memory_offset{};
    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = memory_offset;
        resident_ranges.Add(backing);

        LOG_INFO(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        });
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
    const Buffer* src_buffer{};
    memory_tracker->ForEachUploadRange(
        device_addr, size, is_written,
        [&](u64 addr, u64 size) {
            copies.emplace_back(total_size_bytes, addr, size);
            total_size_bytes += size;
        },
        [&] { src_buffer = UploadCopies(arena, copies, total_size_bytes); });

    if (src_buffer) {
        runtime.CopyBuffer(src_buffer, arena, copies);
    }
    if (is_texel_buffer && !is_written) {
        return SynchronizeMemoryFromImage(arena, device_addr, size);
    }
    return false;
}

const Buffer* BufferCache::UploadCopies(const Buffer* arena, std::span<vk::BufferCopy> copies,
                                        size_t total_size_bytes) {
    if (copies.empty()) {
        return nullptr;
    }
    // Resolve before launching host copies: a copy-thread fault could deadlock submission.
    for (const auto& copy : copies) {
        texture_cache.ResolveReadbacks(copy.dstOffset, copy.size, true, ReadbackSource::BufferUpload);
    }
    TlgStats::buffer_upload_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
    // tlg: the guest memory is copied into staging on the copy threads, started now in
    // groups of about 1 MiB; submission and guest-visible fences wait for them
    // (Scheduler::WaitHostCopies).
    if (!TlgToggle::Disabled(TlgToggle::DeferredUploads) && total_size_bytes < 1_MB) {
        // Small uploads join the calling thread's batch.
        for (auto& copy : copies) {
            SmallGuestCopy({
                .run = &RunGuestCopy,
                .context = this,
                .source = copy.dstOffset,
                .destination = reinterpret_cast<u64>(staging.mapped + copy.srcOffset),
                .size = copy.size,
                .extra = reinterpret_cast<u64>(staging.buffer),
            });
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        return staging.buffer;
    }
    if (!TlgToggle::Disabled(TlgToggle::DeferredUploads)) {
        struct HostCopy {
            VAddr source;
            u8* destination;
            u64 size;
        };
        using Group = boost::container::small_vector<HostCopy, 8>;
        auto group = std::make_shared<Group>();
        u64 group_bytes = 0;
        const auto launch = [&] {
            TlgCopy::Async([group, memory = memory, staging] {
                for (const auto& copy : *group) {
                    memory->CopySparseMemory(copy.source, copy.destination, copy.size);
                }
                staging.Flush();
            });
        };
        for (auto& copy : copies) {
            group->push_back({copy.dstOffset, staging.mapped + copy.srcOffset, copy.size});
            group_bytes += copy.size;
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
            if (group_bytes >= 1_MB) {
                launch();
                group = std::make_shared<Group>();
                group_bytes = 0;
            }
        }
        if (!group->empty()) {
            launch();
        }
        return staging.buffer;
    }
    const auto copy = [&](std::size_t i) {
        memory->CopySparseMemory(copies[i].dstOffset, staging.mapped + copies[i].srcOffset,
                                 copies[i].size);
    };
    if (total_size_bytes >= 2_MB && copies.size() > 1) {
        TlgCopy::ParallelFor(copies.size(), copy);
    } else {
        for (std::size_t i = 0; i < copies.size(); ++i) {
            copy(i);
        }
    }
    for (auto& copy : copies) {
        copy.srcOffset += staging.offset;
        copy.dstOffset -= arena->cpu_addr;
    }
    staging.Flush();
    return staging.buffer;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    if (auto type = texture_cache.IsMeta(device_addr)) {
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
    }
    // tlg: most texel buffers alias no image; remember misses until images change.
    const u64 generation = texture_cache.RegistryGeneration();
    auto& miss = image_miss_cache[((device_addr >> 6) ^ size * 0x9E3779B1u) % image_miss_cache.size()];
    if (miss.address == device_addr && miss.size == size && miss.generation == generation &&
        !TlgToggle::Disabled(TlgToggle::TextureBindingMemo)) {
        return false;
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        miss = {device_addr, size, generation};
        return false;
    }
    // tlg: the lookups above only read what the texture binding helper leaves alone; the
    // copy below changes image state, so the helper finishes first.
    runtime.BeforeImageAccess();
    Image& image = texture_cache.GetImage(image_id);
    ASSERT_MSG(device_addr == image.info.guest_address,
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.guest_address);
    const u64 arena_offset = arena->Offset(device_addr);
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

// tlg (issue #38): the sparse arenas grew to ~2.5 GB and never gave memory back. Release on
// unmap (ReleaseMemory, @AjncSystem; default on and the device-lost fix, @Oussama268), from the
// SotC port. Thanks! Cold eviction from the same port was removed again (#38): shaders reading
// through pointers did not count as use, so evicted data could read as zeros for a few frames.
void BufferCache::ReleaseMemory(VAddr device_addr, u64 size) {
    // Only whole blocks inside the unmapped range can go; partial blocks may back neighbours.
    const u64 first_block = Common::AlignUp(device_addr, u64{block_size}) >> block_shift;
    const u64 end_block = (device_addr + size) >> block_shift;
    if (first_block >= end_block) {
        return;
    }
    boost::container::small_vector<Backing, 16> released;
    const auto collect = [&] {
        released.clear();
        resident_ranges.ForEachInRange(first_block, end_block, [&](const Backing& backing) {
            const u64 start = std::max(first_block, backing.start);
            const u64 end = std::min(end_block, backing.end);
            if (start < end) {
                released.push_back(backing.SubRange(start, end));
            }
        });
    };
    collect();
    if (released.empty()) {
        return;
    }
    // Work recorded before the unmap may still use this memory, and sparse binds are not
    // ordered against earlier submissions: finish that work before unbinding, or the GPU
    // touches unbound memory (device lost while loading). Unmaps are rare, the sync is cheap.
    // tlg: a deferred readback of this range still in flight belongs to the mapping that is
    // going away (the unmap already brought the guest its data): it is never applied, so it
    // cannot overwrite what a new mapping of these addresses holds by then.
    const VAddr release_start = first_block << block_shift;
    const u64 release_size = (end_block - first_block) << block_shift;
    MarkDeferredStale(release_start, release_size, false);
    scheduler.Finish();
    SettleDeferredReadbacks(release_start, release_start + release_size);
    // The same for the eager copies of these pages: their source loses its memory.
    DropEagerPages(release_start, release_size);
    // The deferred operations Finish ran (fault buffer rebinds) may have bound more of the
    // range, and their binds must not share the unbind's sparse batch.
    collect();
    if (!pending_binds.empty()) {
        scheduler.Flush();
    }
    u64 bytes = 0;
    for (const Backing& range : released) {
        bytes += (range.end - range.start) << block_shift;
    }
    UnbindResident(released);
    TlgStats::arena_released.fetch_add(bytes, std::memory_order_relaxed);
    resident_ranges.Subtract(first_block, end_block);
    gpu_modified_ranges.Subtract(release_start, release_size);
    // A bind of the same blocks (the guest maps them again) must not share the unbind's sparse
    // bind batch: binds of one range within a batch are not ordered.
    scheduler.Flush();
    ReportArenaRelease();
}

void BufferCache::UnbindResident(std::span<const Backing> released) {
    for (const Backing& range : released) {
        // Split at arena page boundaries, each page may belong to a different arena.
        for (u64 start = range.start; start < range.end;) {
            const u64 page = start >> blocks_per_arena_page_shift;
            const u64 end = std::min<u64>(range.end, (page + 1) << blocks_per_arena_page_shift);
            if (const Buffer* arena = address_space[page]) {
                BindsForArena(arena)->binds.push_back(vk::SparseMemoryBind{
                    .resourceOffset = (start << block_shift) - arena->cpu_addr,
                    .size = (end - start) << block_shift,
                    .memory = {},
                    .memoryOffset = 0,
                });
            }
            start = end;
        }
        // Shaders reach arena memory through the BDA page table; a null entry faults the block
        // back in (fault buffer) instead of touching unbound memory.
        runtime.FillBuffer(bda_pagetable_buffer.get(), range.start * sizeof(vk::DeviceAddress),
                           (range.end - range.start) * sizeof(vk::DeviceAddress), 0u);
        const auto memory = static_cast<VkDeviceMemory>(range.memory);
        auto it = backing_blocks.find(memory);
        if (it != backing_blocks.end()) {
            it->second -= std::min(it->second, range.end - range.start);
            if (it->second == 0) {
                backing_blocks.erase(it);
                if (auto bytes = backing_bytes.find(memory); bytes != backing_bytes.end()) {
                    TlgStats::arena_resident_bytes.fetch_sub(bytes->second,
                                                             std::memory_order_relaxed);
                    backing_bytes.erase(bytes);
                }
                // The unbind is submitted before this tick's work, which waits for it.
                scheduler.DeferOperation([device = instance.GetDevice(), memory = range.memory] {
                    device.freeMemory(memory);
                });
            }
        }
    }
}

void BufferCache::ReportArenaRelease() {
    // tlg: one summary line at most every 10 s, so a user log shows the release working.
    const auto now = std::chrono::steady_clock::now();
    if (now < next_release_report) {
        return;
    }
    next_release_report = now + std::chrono::seconds(10);
    LOG_INFO(Render,
             "Buffer arenas: {} MiB resident; given back {} MiB on unmap",
             TlgStats::arena_resident_bytes.load(std::memory_order_relaxed) >> 20,
             TlgStats::arena_released.load(std::memory_order_relaxed) >> 20);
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

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    // tlg: TLG_TEST_BIND_REFUSE=<n> (test knob): every n-th batch is refused twice, as a full card.
    static const u64 refuse_every = [] {
        const char* v = std::getenv("TLG_TEST_BIND_REFUSE");
        return v ? std::strtoull(v, nullptr, 10) : 0ull;
    }();
    static u64 batches = 0;
    const bool refuse = refuse_every && ++batches % refuse_every == 0;
    auto submit_result = refuse ? vk::Result::eErrorOutOfDeviceMemory
                                : instance.GetGraphicsQueue().bindSparse(sparse_info);
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");
    // tlg: from the SotC port (@Madmer, thanks): out of video and system memory the driver may
    // refuse the bind; the semaphore the next submit waits for was then never signalled and the
    // game froze for good. Once more after the earlier binds are done, else the semaphore is
    // signalled from the host (the ranges stay unbound: shaders read zeros there).
    if (submit_result != vk::Result::eSuccess) {
        memory_semaphore.Wait(signal_tick - 1);
        submit_result = refuse ? vk::Result::eErrorOutOfDeviceMemory
                               : instance.GetGraphicsQueue().bindSparse(sparse_info);
        ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");
    }
    if (submit_result != vk::Result::eSuccess) {
        const vk::SemaphoreSignalInfo signal_info = {.semaphore = signal_sema,
                                                     .value = signal_tick};
        const auto signal_result = instance.GetDevice().signalSemaphore(signal_info);
        static u32 reported = 0;
        if (reported++ < 8) {
            LOG_CRITICAL(Render, "Sparse bind refused ({}), {} arenas left unbound; signal {}",
                         vk::to_string(submit_result), pending_binds.size(),
                         vk::to_string(signal_result));
        }
    }

    pending_binds.clear();
}

} // namespace VideoCore
