// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/path_util.h"
#include "common/singleton.h"
#include "common/types.h"

// spartanport: exit hooks observe startup safely and bound cache-drain waits.
#include <atomic>
#include <chrono>
#include <functional>
#include <thread>
#include <vector>

namespace Storage {

enum class BlobType : u32 {
    ShaderMeta,
    ShaderBinary,
    PipelineKey,
    ShaderProfile,
};

/// tlg: this game's shader cache folder: <gpu user>/cache/<serial>-<recompiler key>
/// (TLG_SHADER_CACHE_KEY), or <serial> without a key. Pipeline binaries go in it too.
[[nodiscard]] std::filesystem::path GameCacheDir();

class DataBase {
public:
    static DataBase& Instance() {
        // spartanport: window close may race the first cache access during renderer startup.
        static auto* const database = Common::Singleton<DataBase>::Instance();
        return *database;
    }

    void Open();
    void Close();
    /// tlg: the damaged files found by loads since the last call.
    u32 TakeDamaged() {
        return damaged.exchange(0, std::memory_order_relaxed);
    }
    // spartanport: wait for queued and active writes; false if the timeout expires first.
    bool Flush(std::chrono::milliseconds timeout);
    [[nodiscard]] bool IsOpened() const {
        return opened;
    }
    void FinishPreload();
    /// tlg: removes every cached blob (an incompatible cache is rebuilt, not ignored).
    void Clear();

    bool Save(BlobType type, const std::string& name, std::vector<u8>&& data);
    bool Save(BlobType type, const std::string& name, std::vector<u32>&& data);

    void Load(BlobType type, const std::string& name, std::vector<u8>& data);
    void Load(BlobType type, const std::string& name, std::vector<u32>& data);

    /// tlg: `stop` returning true ends the walk early (background warm-up at exit).
    void ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func,
                     const std::function<bool()>& stop = {});
    /// tlg: blobs are plain files written beside and renamed into place, so other threads
    /// may read them while the IO thread saves (the zip archive cannot).
    [[nodiscard]] bool ConcurrentReads() const;
    /// tlg: number of blobs ForEachBlob visits (the loading screen's total).
    size_t CountBlobs(BlobType type);

private:
    std::jthread io_worker{};
    std::filesystem::path cache_path{};
    std::atomic<u32> damaged{}; ///< tlg: files loaded without a matching checksum
    // spartanport: publish initialization safely to an exit hook on another thread.
    std::atomic<bool> opened{};
};

} // namespace Storage
