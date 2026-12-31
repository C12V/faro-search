#include "faro/streamvbyte.hpp"

#include <array>
#include <cstring>

#if defined(__AVX2__) && !defined(NO_AVX2)
#include <immintrin.h>
#endif

namespace faro {

namespace {

constexpr std::array<std::uint8_t, 256> make_len_lut() noexcept {
    std::array<std::uint8_t, 256> t{};
    for (std::size_t k = 0; k < 256; ++k) {
        const std::uint8_t l0 = static_cast<std::uint8_t>((k & 3u) + 1u);
        const std::uint8_t l1 = static_cast<std::uint8_t>(((k >> 2) & 3u) + 1u);
        const std::uint8_t l2 = static_cast<std::uint8_t>(((k >> 4) & 3u) + 1u);
        const std::uint8_t l3 = static_cast<std::uint8_t>(((k >> 6) & 3u) + 1u);
        t[k] = static_cast<std::uint8_t>(l0 + l1 + l2 + l3);
    }
    return t;
}

constexpr auto kLenLut = make_len_lut();

constexpr std::array<std::array<std::int8_t, 16>, 256> make_shuffle_lut() noexcept {
    std::array<std::array<std::int8_t, 16>, 256> t{};
    for (std::size_t k = 0; k < 256; ++k) {
        std::int8_t src_off = 0;
        for (int i = 0; i < 4; ++i) {
            const int len = static_cast<int>((k >> (i * 2)) & 3u) + 1;
            for (int b = 0; b < 4; ++b) {
                t[k][static_cast<std::size_t>(i * 4 + b)] = (b < len)
                    ? static_cast<std::int8_t>(src_off + b)
                    : static_cast<std::int8_t>(-1);
            }
            src_off = static_cast<std::int8_t>(src_off + len);
        }
    }
    return t;
}

alignas(16) constexpr auto kShuffleLut = make_shuffle_lut();

inline std::uint8_t code_for_u32(std::uint32_t v) noexcept {
    if (v < (1u << 8)) return 0u;
    if (v < (1u << 16)) return 1u;
    if (v < (1u << 24)) return 2u;
    return 3u;
}

inline std::uint32_t decode_one_scalar(const std::uint8_t* p, std::uint8_t code) noexcept {
    if (code == 0u) return p[0];
    if (code == 1u) return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8);
    if (code == 2u) {
        return static_cast<std::uint32_t>(p[0]) |
               (static_cast<std::uint32_t>(p[1]) << 8) |
               (static_cast<std::uint32_t>(p[2]) << 16);
    }
    std::uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

}

bool has_streamvbyte_avx2() noexcept {
#if defined(__AVX2__) && !defined(NO_AVX2)
    return true;
#else
    return false;
#endif
}

void streamvbyte_encode_scalar(const std::uint32_t* in, std::size_t count,
                               std::vector<std::uint8_t>& keys,
                               std::vector<std::uint8_t>& data) {
    keys.clear();
    data.clear();
    const std::size_t klen = (count + 3) / 4;
    keys.assign(klen, 0u);
    data.reserve(count * 2 + 16);

    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t v = in[i];
        const std::uint8_t code = code_for_u32(v);
        keys[i >> 2] |= static_cast<std::uint8_t>(code << ((i & 3u) * 2u));
        const std::size_t nbytes = static_cast<std::size_t>(code) + 1u;
        for (std::size_t b = 0; b < nbytes; ++b) {
            data.push_back(static_cast<std::uint8_t>((v >> (b * 8u)) & 0xFFu));
        }
    }
}

void streamvbyte_decode_scalar(const std::uint8_t* keys, const std::uint8_t* data,
                               std::size_t data_len, std::size_t count,
                               std::uint32_t* out) noexcept {
    std::size_t dp = 0;
    std::size_t i = 0;
    const std::size_t full_groups = count >> 2;
    for (std::size_t g = 0; g < full_groups; ++g) {
        const std::uint8_t k = keys[g];
        if (dp + kLenLut[k] > data_len) return;
        for (int j = 0; j < 4; ++j) {
            const std::uint8_t c = static_cast<std::uint8_t>((k >> (j * 2)) & 3u);
            out[i++] = decode_one_scalar(data + dp, c);
            dp += static_cast<std::size_t>(c) + 1u;
        }
    }
    if (i < count) {
        const std::uint8_t k = keys[full_groups];
        for (int j = 0; i < count; ++j) {
            const std::uint8_t c = static_cast<std::uint8_t>((k >> (j * 2)) & 3u);
            const std::size_t nb = static_cast<std::size_t>(c) + 1u;
            if (dp + nb > data_len) return;
            out[i++] = decode_one_scalar(data + dp, c);
            dp += nb;
        }
    }
}

void streamvbyte_decode_avx2(const std::uint8_t* keys, const std::uint8_t* data,
                             std::size_t data_len, std::size_t count,
                             std::uint32_t* out) noexcept {
#if defined(__AVX2__) && !defined(NO_AVX2)
    std::size_t dp = 0;
    std::size_t g = 0;
    const std::size_t full_groups = count >> 2;
    while (g < full_groups && dp + 16 <= data_len) {
        const std::uint8_t k = keys[g];
        const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + dp));
        const __m128i mask = _mm_load_si128(reinterpret_cast<const __m128i*>(kShuffleLut[k].data()));
        const __m128i decoded = _mm_shuffle_epi8(chunk, mask);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + (g << 2)), decoded);
        dp += kLenLut[k];
        ++g;
    }
    std::size_t i = g << 2;
    while (g < full_groups) {
        const std::uint8_t k = keys[g++];
        if (dp + kLenLut[k] > data_len) return;
        for (int j = 0; j < 4; ++j) {
            const std::uint8_t c = static_cast<std::uint8_t>((k >> (j * 2)) & 3u);
            out[i++] = decode_one_scalar(data + dp, c);
            dp += static_cast<std::size_t>(c) + 1u;
        }
    }
    if (i < count) {
        const std::uint8_t k = keys[full_groups];
        for (int j = 0; i < count; ++j) {
            const std::uint8_t c = static_cast<std::uint8_t>((k >> (j * 2)) & 3u);
            const std::size_t nb = static_cast<std::size_t>(c) + 1u;
            if (dp + nb > data_len) return;
            out[i++] = decode_one_scalar(data + dp, c);
            dp += nb;
        }
    }
#else
    streamvbyte_decode_scalar(keys, data, data_len, count, out);
#endif
}

void streamvbyte_encode(const std::uint32_t* in, std::size_t count,
                        std::vector<std::uint8_t>& keys,
                        std::vector<std::uint8_t>& data) {
    streamvbyte_encode_scalar(in, count, keys, data);
}

void streamvbyte_decode(const std::uint8_t* keys, const std::uint8_t* data,
                        std::size_t data_len, std::size_t count,
                        std::uint32_t* out) noexcept {
#if defined(__AVX2__) && !defined(NO_AVX2)
    streamvbyte_decode_avx2(keys, data, data_len, count, out);
#else
    streamvbyte_decode_scalar(keys, data, data_len, count, out);
#endif
}

void streamvbyte_encode_delta(const std::uint32_t* sorted_ids, std::size_t count,
                              std::uint32_t base_id,
                              std::vector<std::uint8_t>& keys,
                              std::vector<std::uint8_t>& data) {
    std::vector<std::uint32_t> deltas(count);
    std::uint32_t prev = base_id;
    for (std::size_t i = 0; i < count; ++i) {
        deltas[i] = sorted_ids[i] - prev;
        prev = sorted_ids[i];
    }
    streamvbyte_encode(deltas.data(), count, keys, data);
}

void streamvbyte_decode_delta(const std::uint8_t* keys, const std::uint8_t* data,
                              std::size_t data_len, std::size_t count,
                              std::uint32_t base_id,
                              std::uint32_t* out_ids) noexcept {
    streamvbyte_decode(keys, data, data_len, count, out_ids);
    std::uint32_t acc = base_id;
    for (std::size_t i = 0; i < count; ++i) {
        acc += out_ids[i];
        out_ids[i] = acc;
    }
}

}
