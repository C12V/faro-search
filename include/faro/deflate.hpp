#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace faro {

bool deflate_inflate(const std::uint8_t* src, std::size_t src_len,
                     std::vector<std::uint8_t>& out,
                     std::size_t max_out = 64u * 1024u * 1024u,
                     std::string* err = nullptr);

bool zlib_inflate(const std::uint8_t* src, std::size_t src_len,
                  std::vector<std::uint8_t>& out,
                  std::size_t max_out = 64u * 1024u * 1024u,
                  std::string* err = nullptr);

std::vector<std::uint8_t> deflate_compress_stored(const std::uint8_t* src, std::size_t src_len);
std::vector<std::uint8_t> deflate_compress_fixed(const std::uint8_t* src, std::size_t src_len);
std::vector<std::uint8_t> zlib_compress_fixed(const std::uint8_t* src, std::size_t src_len);

}
