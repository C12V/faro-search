#pragma once

#include "faro/bmw_index.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace faro {

struct ParsedQuery {
    std::vector<std::string> terms;
    std::vector<std::string> phrases;
    std::vector<std::string> neg_terms;
    std::vector<std::string> ext_filters;
    std::vector<std::string> path_filters;
};

struct RankedResult {
    std::uint32_t doc_id = 0;
    std::string path;
    std::string title;
    std::string ext;
    std::string snippet;
    std::vector<std::string> matched_terms;
    float score = 0.0f;
};

struct SearchResponse {
    std::vector<RankedResult> results;
    std::vector<std::pair<std::string, std::string>> fuzzy_corrections;
    BmwTelemetry telemetry;
    std::string mode;
};

ParsedQuery parse_query(const std::string& raw_query);

std::string build_snippet(const std::string& text,
                          const std::vector<std::string>& terms,
                          std::size_t max_len = 220);

SearchResponse hybrid_search(const BmwIndex& idx,
                             const std::string& raw_query,
                             std::size_t top_k = 10,
                             bool hybrid_mode = true);

}
