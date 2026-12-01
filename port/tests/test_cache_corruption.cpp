// Damaged shader cache data is reported, not trusted: a file that lost or changed bytes fails its
// checksum (common/blob_seal.h) and a truncated record throws CorruptData (common/serdes.h).
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include "common/blob_seal.h"
#include "common/serdes.h"

namespace {
template <typename F>
bool Throws(F&& read) {
    try {
        read();
    } catch (const Serialization::CorruptData&) {
        return true;
    }
    return false;
}
} // namespace

int main() {
    using Serialization::Sealed;
    using Serialization::Unseal;
    std::vector<std::uint8_t> blob(300);
    for (std::size_t i = 0; i < blob.size(); ++i) {
        blob[i] = static_cast<std::uint8_t>(i * 7 + 1);
    }
    const auto file = Sealed(blob.data(), blob.size());
    auto copy = file;
    assert(Unseal(copy) && copy == blob);
    // Every cut of the file, every zeroed tail and every changed byte is refused.
    for (std::size_t size = 0; size < file.size(); ++size) {
        copy.assign(file.begin(), file.begin() + size);
        assert(!Unseal(copy) && copy.empty());
        copy = file;
        std::fill(copy.begin() + size, copy.end(), std::uint8_t{0});
        assert(!Unseal(copy));
        copy = file;
        copy[size] ^= 0x40;
        assert(!Unseal(copy));
    }
    copy.assign(64, 0); // a file of zeros
    assert(!Unseal(copy));
    copy = Sealed(nullptr, 0); // an empty record is whole
    assert(Unseal(copy) && copy.empty());

    // Records: a value, a vector count or a string length past the end throws.
    {
        Serialization::Archive ar{std::vector<std::uint8_t>{1, 2}};
        Serialization::Reader reader{ar};
        std::uint32_t value{};
        assert(Throws([&] { reader.Read(value); }));
    }
    {
        std::vector<std::uint8_t> huge(sizeof(std::size_t), 0xff);
        Serialization::Archive ar{std::move(huge)};
        Serialization::Reader reader{ar};
        std::vector<std::uint32_t> values;
        assert(Throws([&] { reader.Read(values); }));
        assert(values.empty());
    }
    {
        std::vector<std::uint8_t> huge(sizeof(std::size_t), 0xff);
        Serialization::Archive ar{std::move(huge)};
        Serialization::Reader reader{ar};
        std::string text;
        assert(Throws([&] { reader.Read(text); }));
    }
    std::printf("cache-corruption-test ok\n");
    return 0;
}
