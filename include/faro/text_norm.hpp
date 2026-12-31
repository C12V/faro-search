#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace faro {

struct TermPos {
    std::string term;
    std::uint32_t pos = 0;
};

std::string normalize_utf8(std::string_view input);
void normalize_utf8_with_map(std::string_view input,
                             std::string& out_norm,
                             std::vector<std::size_t>& norm_to_orig);
std::string light_stem(std::string_view term);
std::vector<std::string> tokenize(std::string_view input, bool code_aware = false);
std::vector<TermPos> tokenize_with_pos(std::string_view input, bool code_aware = false);
std::vector<std::uint32_t> extract_char_trigrams(std::string_view normalized_token);
bool is_code_extension(std::string_view ext) noexcept;
std::string to_lower_ascii(std::string_view s);

}
