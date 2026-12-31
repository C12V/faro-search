#pragma once

#include "faro/symspell.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace faro {

inline constexpr std::size_t kBmwBlockSize = 128;
inline constexpr float kBm25K1 = 1.2f;
inline constexpr float kBm25B = 0.75f;
inline constexpr float kWeightTitle = 3.0f;
inline constexpr float kWeightHeadings = 2.0f;
inline constexpr float kWeightBody = 1.0f;

struct DocMeta {
    std::string path;
    std::string title;
    std::string ext;
    std::string preview;
    std::uint64_t mtime = 0;
    std::uint64_t file_size = 0;
    std::uint64_t content_hash = 0;
    std::uint32_t weighted_len = 0;
    bool tombstone = false;
};

struct BmwBlock {
    std::uint32_t max_doc_id = 0;
    std::uint32_t count = 0;
    float block_max_score = 0.0f;
    std::uint32_t doc_keys_off = 0;
    std::uint32_t doc_keys_len = 0;
    std::uint32_t doc_data_off = 0;
    std::uint32_t doc_data_len = 0;
    std::uint32_t tf_keys_off = 0;
    std::uint32_t tf_keys_len = 0;
    std::uint32_t tf_data_off = 0;
    std::uint32_t tf_data_len = 0;
};

struct PostingList {
    std::uint32_t df = 0;
    float idf = 0.0f;
    float term_max_score = 0.0f;
    std::vector<BmwBlock> blocks;
    std::vector<std::uint8_t> doc_keys;
    std::vector<std::uint8_t> doc_data;
    std::vector<std::uint8_t> tf_keys;
    std::vector<std::uint8_t> tf_data;
};

struct SearchHit {
    std::uint32_t doc_id = 0;
    float score = 0.0f;
};

struct BmwTelemetry {
    std::size_t blocks_total = 0;
    std::size_t blocks_decoded = 0;
    std::size_t blocks_skipped = 0;
    double skip_ratio_pct = 0.0;
    double query_us = 0.0;
};

struct RawDocInput {
    std::string path;
    std::string title;
    std::string headings;
    std::string body;
    std::string ext;
    std::uint64_t mtime = 0;
    std::uint64_t file_size = 0;
    std::uint64_t content_hash = 0;
};

struct IndexStats {
    std::size_t live_docs = 0;
    std::size_t total_docs = 0;
    std::size_t tombstones = 0;
    std::size_t vocab_size = 0;
    std::size_t total_blocks = 0;
    std::size_t raw_postings_bytes = 0;
    std::size_t compressed_postings_bytes = 0;
    double compression_ratio = 1.0;
    std::unordered_map<std::string, std::size_t> ext_counts;
};

class BmwIndex {
public:
    void clear();
    void build_from_raw(std::vector<RawDocInput> docs);
    void update_incremental(const std::vector<RawDocInput>& touched_or_new,
                            const std::vector<std::string>& removed_paths);
    void compact();

    std::vector<SearchHit> search_bmw(const std::vector<std::string>& query_terms,
                                      std::size_t top_k,
                                      BmwTelemetry* telemetry = nullptr,
                                      const std::vector<bool>* allowed_mask = nullptr) const;

    std::vector<SearchHit> search_exhaustive(const std::vector<std::string>& query_terms,
                                             std::size_t top_k,
                                             BmwTelemetry* telemetry = nullptr,
                                             const std::vector<bool>* allowed_mask = nullptr) const;

    std::vector<SearchHit> search_trigrams(const std::string& query_norm,
                                           std::size_t top_k,
                                           const std::vector<bool>* allowed_mask = nullptr) const;

    IndexStats stats() const;
    std::size_t doc_count() const noexcept { return docs_.size(); }
    const DocMeta& doc(std::size_t id) const noexcept { return docs_[id]; }
    const std::vector<DocMeta>& docs() const noexcept { return docs_; }
    const std::unordered_map<std::string, PostingList>& postings() const noexcept { return postings_; }
    const std::unordered_map<std::uint32_t, std::vector<std::uint32_t>>& trigrams() const noexcept { return trigrams_; }
    const SymSpell& symspell() const noexcept { return symspell_; }
    float avg_doc_len() const noexcept { return avg_doc_len_; }
    std::uint32_t live_docs() const noexcept { return live_docs_; }

    void restore_state(std::vector<DocMeta> docs,
                       std::unordered_map<std::string, PostingList> postings,
                       std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> trigrams,
                       float avg_dl,
                       std::uint32_t live);

private:
    float bm25_score(std::uint32_t wtf, std::uint32_t doc_wlen, float idf) const noexcept;
    void rebuild_from_doc_maps(const std::vector<std::unordered_map<std::string, std::uint32_t>>& tfs,
                               const std::vector<std::vector<std::uint32_t>>& doc_trigs);

    std::vector<DocMeta> docs_;
    std::unordered_map<std::string, PostingList> postings_;
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> trigrams_;
    SymSpell symspell_{2};
    float avg_doc_len_ = 1.0f;
    std::uint32_t live_docs_ = 0;
};

}
