#pragma once

#include "faro/bmw_index.hpp"

#include <cstdint>
#include <string>

namespace faro {

inline constexpr std::uint32_t kFaroVersion = 1u;

bool save_faro_index(const BmwIndex& idx, const std::string& path, std::string* err = nullptr);
bool load_faro_index(const std::string& path, BmwIndex& idx, std::string* err = nullptr);

}
