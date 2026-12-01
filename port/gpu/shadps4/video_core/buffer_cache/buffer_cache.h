// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "tlg_copy.h"

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <tuple>
#include <unordered_map>
#include <boost/container/small_vector.hpp>

#include "common/interval_set.h"
#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/fault_manager.h"
#include "video_core/buffer_cache/range_set.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {
class GraphicsPipeline;
struct SubmitInfo;
class Runtime;
class StagingBufferPool;
} // namespace Vulkan

namespace VideoCore {

class TextureCache;
class MemoryTracker;
class PageManager;

class BufferCache {
    static constexpr u64 ADDRESS_SPACE_BITS = 40;
    // tlg: arena pages are 4 GiB unless the driver's buffer size limit is lower (AMD's
    // Windows driver: 2 GiB); an arena spans up to two pages, so they shrink to half the limit.
    static constexpr u64 MAX_ARENA_PAGE_BITS = 32;
    static constexpr u64 MIN_ARENA_PAGE_BITS = 29;
    static constexpr u64 MAX_ARENA_PAGES = u64{1} << (ADDRESS_SPACE_BITS - MIN_ARENA_PAGE_BITS);
    static constexpr u64 MIN_BLOCK_SIZE = 16_KB;

public:
    /// Read-only bindings up to this size are copied into a stream buffer (tlg: public for
    /// the draw pipeline's constant ring).
    static constexpr u64 STREAM_THRESHOLD = 16_KB;

    explicit BufferCache(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                         Vulkan::Runtime& runtime, AmdGpu::Liverpool* liverpool,
                         TextureCache& texture_cache, PageManager& tracker);
    ~BufferCache();

    /// Returns a pointer to GDS device local buffer.
    [[nodiscard]] const Buffer* GetGdsBuffer() const noexcept {
        return &gds_buffer;
    }

    /// Retrieves the device local DBA page table buffer.
    [[nodiscard]] Buffer* GetBdaPageTableBuffer() noexcept {
        return bda_pagetable_buffer.get();
    }

    /// Retrieves the fault buffer.
    [[nodiscard]] Buffer* GetFaultBuffer() noexcept {
        return fault_manager->GetFaultBuffer();
    }

    /// Retrieves the stream buffer.
    StreamBuffer& GetStreamBuffer() noexcept {
        return stream_buffer;
    }

    /// Returns minimum granularity of a sparse memory bind.
    u32 GetSparsePageShift() const noexcept {
        return block_shift;
    }

    /// Invalidates any buffer in the logical page range.
    void InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks = false);

    /// tlg: a guest write fault at `device_addr` was handled; unprotect its neighbourhood.
    void ExtendWriteFault(VAddr device_addr);

    /// Flushes any GPU modified buffer in the logical page range back to CPU memory.
    void ReadMemory(VAddr device_addr, u64 size, bool is_write = false, bool assume_locks = false);
    /// tlg: a CPU read fault on pages with no GPU-modified data: lift the read protection on the
    /// faulting thread instead of a round trip through the GPU command thread.
    void ReleaseReadProtection(VAddr device_addr, u64 size);

    /// tlg: TLG_EAGER_READBACK=1 (default on in precise mode): pages the guest reads/writes after
    /// GPU writes are learnt (NoteReadback), copied at fences (EagerCopyAtFence), and served on
    /// the faulting thread (TryEagerRead) without waking the GPU command thread.
    bool TryEagerRead(VAddr addr, u64 size);
    void NoteReadback(VAddr addr, u64 size);
    void EagerCopyAtFence();
    /// tlg: a fence packet writes [addr, addr+size) after EagerCopyAtFence: older copies lack it.
    void MarkFenceWrite(VAddr addr, u64 size) {
        MarkEagerStale(addr, size);
    }

    /// Finds a buffer for the specified region.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBuffer(VAddr device_addr, u32 size,
                                                             bool is_written,
                                                             bool is_texel_buffer = false);

    /// Attempts to obtain a buffer without modifying the cache contents.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBufferForImage(VAddr device_addr, u32 size);

    /// Return true when a region is modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(VAddr addr, size_t size);

    /// Return true when a region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr addr, size_t size);

    /// True when GPU writes to these exact bytes have not been downloaded yet.
    [[nodiscard]] bool HasPendingGpuWrite(VAddr addr, size_t size) const {
        return gpu_modified_ranges.Intersects(addr, size);
    }

    /// Processes the fault buffer.
    void ProcessFaultBuffer();

    /// Synchronizes all buffers needed for DMA.
    void SynchronizeDmaBuffers();

    /// Commits pending sparse buffer memory binds. Must be called before every scheduler submit.
    void SubmitPendingArenaBinds(Vulkan::SubmitInfo& info);

    /// tlg (issue #38): releases the arena memory backing a range the guest unmapped. From the
    /// SotC port (@AjncSystem, @Oussama268, thanks). GPU thread only.
    void ReleaseMemory(VAddr device_addr, u64 size);

private:
    struct ArenaBinds {
        const Buffer* arena;
        boost::container::small_vector<vk::SparseMemoryBind, 32> binds;
    };

    ArenaBinds* BindsForArena(const Buffer* arena) {
        auto it = std::ranges::find(pending_binds, arena, &ArenaBinds::arena);
        if (it != pending_binds.end()) {
            return std::addressof(*it);
        }
        return &pending_binds.emplace_back(arena);
    }

    const Buffer* GetArena(u64 first_block, u64 last_block);

    void EnsureResident(const Buffer* arena, u64 first_block, u64 last_block);

    void DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size);

    struct EagerPage {
        u64 offset;
        u64 tick;
        bool dirty;
        bool valid;
        u32 idle;
        u8 backoff;
        u8 skip;
    };
    static bool EagerEnabled();
    void NoteGpuWriteForEager(VAddr addr, u64 size);
    void MarkEagerStale(VAddr addr, u64 size);
    void ApplyEagerSubtractsLocked();
    /// tlg: forgets the eager copies of pages whose arena memory is released.
    void DropEagerPages(VAddr addr, u64 size);
    std::mutex eager_mutex;
    std::map<VAddr, EagerPage> eager_pages;
    std::vector<VAddr> eager_free_offsets;
    u64 eager_next_offset = 0;
    std::atomic<u32> eager_count{0};
    std::vector<VAddr> eager_subtracts;
    std::unique_ptr<Buffer> eager_buffer;

    struct DeferredReadback {
        Vulkan::StagingBufferRef staging;
        boost::container::small_vector<vk::BufferCopy, 8> copies;
        VAddr arena_base{};
        VAddr start{};
        VAddr end{};
        u64 tick{};
        std::atomic<bool> stale{};
        std::atomic<bool> applied{};
        std::atomic<bool> recovered{};
        std::mutex mutex;
        bool Done() const noexcept {
            return applied.load(std::memory_order_acquire) ||
                   recovered.load(std::memory_order_acquire);
        }
    };
    static bool DeferredReadbackEnabled();
    static bool LocalReadbackJoin();
    void WaitReadbackTick(u64 tick);
    std::tuple<const Buffer*, VAddr, VAddr> GetReadbackWindow(VAddr device_addr, u64 size,
                                                                  bool is_write = false);
    u64 CollectDownloads(const Buffer* arena, VAddr device_addr, u64 size,
                         boost::container::small_vector<vk::BufferCopy, 8>& copies,
                         u64* stale_out = nullptr);
    std::shared_ptr<DeferredReadback> StartDeferredReadback(VAddr device_addr, u64 size);
    std::shared_ptr<DeferredReadback> PendingDeferredReadback(VAddr device_addr, u64 size);
    bool FinishDeferredReadback(DeferredReadback& readback, bool wait);
    void RecoverDeferredReadback(DeferredReadback& readback);
    void SettleDeferredReadbacks(VAddr start, VAddr end);
    void PruneDeferredReadbacks();
    void MarkDeferredStale(VAddr addr, u64 size, bool cpu);
    std::mutex deferred_mutex;
    std::vector<std::shared_ptr<DeferredReadback>> deferred_readbacks;
    std::atomic<u32> deferred_count{0};

    bool SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size, bool is_written,
                           bool is_texel_buffer);

    /// tlg: batched small copies on the copy threads (TlgCopy::QueueCopy).
    static void RunGuestCopy(const TlgCopy::Item& item);
    void SmallGuestCopy(const TlgCopy::Item& item);

    const Buffer* UploadCopies(const Buffer* arena, std::span<vk::BufferCopy> copies,
                               size_t total_size_bytes);

    bool SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size);

    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    // tlg: texel buffer ranges known not to alias an image, per image registry generation.
    struct ImageMiss {
        VAddr address = 0;
        u32 size = 0;
        u64 generation = ~0ULL;
    };
    std::array<ImageMiss, 256> image_miss_cache{};
    Vulkan::Runtime& runtime;
    Vulkan::StagingBufferPool& staging_pool;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    TextureCache& texture_cache;
    std::unique_ptr<MemoryTracker> memory_tracker;

    StreamBuffer stream_buffer;
    Buffer gds_buffer;
    RangeSet gpu_modified_ranges;


    /// tlg: one bit per 4 KiB guest page that really holds not-yet-downloaded GPU buffer
    /// bytes. The page tracker's GPU bits cover whole pages and whole download windows, so
    /// they stay set on pages with nothing left to download; a guest write fault on such a
    /// page can skip the round trip through the GPU thread (default off, no measured gain;
    /// TLG_RB_FALSESHARE=1 enables).
    /// Kept conservative: set (whole pages, before the tracker flags them) at every written
    /// binding, cleared only for pages fully inside a downloaded or dropped range.
    static constexpr u64 ExactPageShift = 12;
    static constexpr u64 ExactPageWords = (u64{1} << (ADDRESS_SPACE_BITS - ExactPageShift)) / 64;
    std::unique_ptr<std::atomic<u64>[]> exact_write_pages;
    void SetExactWritePages(VAddr addr, u64 size);
    void ClearExactWritePagesInner(VAddr addr, u64 size);
    [[nodiscard]] bool AnyExactWritePage(VAddr addr, u64 size) const;

    /// tlg: copies GPU data whose last write has finished on the second queue, without
    /// submitting or waiting for the open GPU queue. False when there is no second queue.
    bool CopyOnReadbackQueue(const Buffer* arena, const Buffer* dst,
                             std::span<const vk::BufferCopy> copies, u64 last_write);
    vk::UniqueCommandPool readback_pool;
    vk::CommandBuffer readback_cmdbuf;
    vk::UniqueFence readback_fence;

    std::unique_ptr<FaultManager> fault_manager;
    std::unique_ptr<Buffer> bda_pagetable_buffer;

    std::array<const Buffer*, MAX_ARENA_PAGES> address_space{};
    u64 arena_page_bits{MAX_ARENA_PAGE_BITS};
    /// tlg: pages one arena may join (the driver's buffer size limit / the page size, >= 2).
    u64 max_arena_pages{2};
    u64 arena_page_size{u64{1} << MAX_ARENA_PAGE_BITS};
    u64 num_arena_pages{u64{1} << (ADDRESS_SPACE_BITS - MAX_ARENA_PAGE_BITS)};
    std::deque<Buffer> arenas;
    /// tlg: memory becomes resident in aligned granules of this size (0 = per block).
    u64 residency_granule_bytes{16_MB};
    std::vector<ArenaBinds> pending_binds;
    Vulkan::Semaphore memory_semaphore;

    struct Backing : public Interval {
        vk::DeviceMemory memory;
        u64 offset;
        constexpr bool CanMergeWith(const Backing& other) const noexcept {
            return memory == other.memory && offset + (end - start) == other.offset;
        }
        constexpr Backing SubRange(u64 a, u64 b) const noexcept {
            return {{a, b}, memory, offset + (a - start)};
        }
    };
    IntervalList<Backing> resident_ranges;

    // tlg (issue #38): arena memory release, from the SotC port.
    /// Number of resident blocks still bound to each backing allocation, and its size.
    std::unordered_map<VkDeviceMemory, u64> backing_blocks;
    std::unordered_map<VkDeviceMemory, u64> backing_bytes;
    /// Unbinds resident block ranges (zeroing their page table entries) and frees the
    /// allocations left without blocks. The GPU must no longer use them.
    void UnbindResident(std::span<const Backing> released);
    /// Logs a rate-limited summary of released arena memory.
    void ReportArenaRelease();
    std::chrono::steady_clock::time_point next_release_report{};
    /// tlg: system-memory type for arena blocks when video memory is full (@AjncSystem).
    std::optional<u32> arena_fallback_memory_type_index;

    u32 arena_memory_type_index{};
    u32 block_size{};
    u32 block_shift{};
    u32 blocks_per_arena_page{};
    u32 blocks_per_arena_page_shift{};
};

} // namespace VideoCore
