#pragma once

#include <cstddef>
#include <cstdint>

namespace faro {

std::uint32_t crc32_ieee(const std::uint8_t* data, std::size_t len, std::uint32_t seed = 0u) noexcept;
std::uint32_t adler32(const std::uint8_t* data, std::size_t len) noexcept;
std::uint64_t fnv1a_64(const void* data, std::size_t len) noexcept;

}
