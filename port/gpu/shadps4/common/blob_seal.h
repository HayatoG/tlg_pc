// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#include <xxhash.h>

namespace Serialization {

/// tlg: every shader cache file ends with a checksum of what precedes it. A file cut short, one
/// whose tail never reached the disk (zeros) or one with changed bytes is a damaged entry, not
/// data: a record of zeros reads "successfully" and crashed the warm-up.
inline constexpr std::size_t SealBytes = sizeof(std::uint64_t);

inline std::uint64_t BlobSeal(const void* data, std::size_t size) {
    constexpr std::uint64_t Seed = 0x544c47434143484bULL; // "TLGCACHK"
    return XXH3_64bits_withSeed(data, size, Seed);
}

/// The file contents for `size` bytes of `data`: the bytes, then their seal.
inline std::vector<std::uint8_t> Sealed(const void* data, std::size_t size) {
    std::vector<std::uint8_t> file(size + SealBytes);
    if (size) {
        std::memcpy(file.data(), data, size);
    }
    const std::uint64_t seal = BlobSeal(data, size);
    std::memcpy(file.data() + size, &seal, SealBytes);
    return file;
}

/// Removes the seal from the contents of a file; false, and `file` empty, when it does not match.
inline bool Unseal(std::vector<std::uint8_t>& file) {
    if (file.size() >= SealBytes) {
        const std::size_t size = file.size() - SealBytes;
        std::uint64_t seal{};
        std::memcpy(&seal, file.data() + size, SealBytes);
        if (seal == BlobSeal(file.data(), size)) {
            file.resize(size);
            return true;
        }
    }
    file.clear();
    return false;
}

} // namespace Serialization
