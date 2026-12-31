#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace faro {

struct StreamVByteEncoded {
    std::uint32_t count = 0;
    std::vector<std::uint8_t> keys;
    std::vector<std::uint8_t> data;
};

bool has_streamvbyte_avx2() noexcept;

void streamvbyte_encode_scalar(const std::uint32_t* in, std::size_t count,
                               std::vector<std::uint8_t>& keys,
                               std::vector<std::uint8_t>& data);

void streamvbyte_decode_scalar(const std::uint8_t* keys, const std::uint8_t* data,
                               std::size_t data_len, std::size_t count,
                               std::uint32_t* out) noexcept;

void streamvbyte_decode_avx2(const std::uint8_t* keys, const std::uint8_t* data,
                             std::size_t data_len, std::size_t count,
                             std::uint32_t* out) noexcept;

void streamvbyte_encode(const std::uint32_t* in, std::size_t count,
                        std::vector<std::uint8_t>& keys,
                        std::vector<std::uint8_t>& data);

void streamvbyte_decode(const std::uint8_t* keys, const std::uint8_t* data,
                        std::size_t data_len, std::size_t count,
                        std::uint32_t* out) noexcept;

void streamvbyte_encode_delta(const std::uint32_t* sorted_ids, std::size_t count,
                              std::uint32_t base_id,
                              std::vector<std::uint8_t>& keys,
                              std::vector<std::uint8_t>& data);

void streamvbyte_decode_delta(const std::uint8_t* keys, const std::uint8_t* data,
                              std::size_t data_len, std::size_t count,
                              std::uint32_t base_id,
                              std::uint32_t* out_ids) noexcept;

}
