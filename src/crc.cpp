#include "faro/crc.hpp"

#include <array>

namespace faro {

namespace {

constexpr std::array<std::uint32_t, 256> make_crc_table() noexcept {
    std::array<std::uint32_t, 256> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        t[i] = c;
    }
    return t;
}

constexpr auto kCrcTable = make_crc_table();

}

std::uint32_t crc32_ieee(const std::uint8_t* data, std::size_t len, std::uint32_t seed) noexcept {
    std::uint32_t c = ~seed;
    for (std::size_t i = 0; i < len; ++i) {
        c = kCrcTable[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return ~c;
}

std::uint32_t adler32(const std::uint8_t* data, std::size_t len) noexcept {
    constexpr std::uint32_t kMod = 65521u;
    std::uint32_t a = 1u;
    std::uint32_t b = 0u;
    std::size_t i = 0;
    while (i < len) {
        const std::size_t chunk = (len - i > 5552u) ? 5552u : (len - i);
        for (std::size_t j = 0; j < chunk; ++j) {
            a += data[i + j];
            b += a;
        }
        a %= kMod;
        b %= kMod;
        i += chunk;
    }
    return (b << 16) | a;
}

std::uint64_t fnv1a_64(const void* data, std::size_t len) noexcept {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 0; i < len; ++i) {
        h ^= bytes[i];
        h *= 1099511628211ULL;
    }
    return h;
}

}
