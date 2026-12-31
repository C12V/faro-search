#include "faro/bmw_index.hpp"
#include "faro/streamvbyte.hpp"
#include "faro/text_norm.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <queue>
#include <unordered_set>

namespace faro {

namespace {

constexpr float kTieEps = 1e-6f;
constexpr std::size_t kMaxPreviewBytes = 16384;

std::uint32_t accumulate_field_tf(const std::string& text, bool code_aware,
                                  std::uint32_t weight,
                                  std::unordered_map<std::string, std::uint32_t>& tf,
                                  std::unordered_set<std::uint32_t>* trig_out,
                                  std::size_t max_trigs) {
    const auto toks = tokenize(text, code_aware);
    for (const auto& t : toks) {
        if (t.empty()) continue;
        tf[t] += weight;
        if (trig_out && trig_out->size() < max_trigs && t.size() >= 2) {
            const auto gs = extract_char_trigrams(t);
            for (std::uint32_t g : gs) {
                if (trig_out->size() >= max_trigs) break;
                trig_out->insert(g);
            }
        }
    }
    return static_cast<std::uint32_t>(toks.size()) * weight;
}

struct HitGreater {
    bool operator()(const SearchHit& a, const SearchHit& b) const noexcept {
        if (a.score != b.score) return a.score > b.score;
        return a.doc_id < b.doc_id;
    }
};

struct HitBetter {
    bool operator()(const SearchHit& a, const SearchHit& b) const noexcept {
        if (a.score != b.score) return a.score > b.score;
        return a.doc_id < b.doc_id;
    }
};

struct BmwCursor {
    const PostingList* list = nullptr;
    std::size_t block_idx = 0;
    std::size_t elem_idx = 0;
    bool decoded_cur = false;
    bool exhausted = false;
    std::uint32_t cur_doc = 0;
    std::uint32_t cur_tf = 0;
    std::uint32_t doc_buf[kBmwBlockSize]{};
    std::uint32_t tf_buf[kBmwBlockSize]{};
    std::size_t decoded_count = 0;

    void init(const PostingList* pl) {
        list = pl;
        block_idx = 0;
        elem_idx = 0;
        decoded_cur = false;
        decoded_count = 0;
        if (!pl || pl->blocks.empty()) {
            exhausted = true;
            cur_doc = std::numeric_limits<std::uint32_t>::max();
            return;
        }
        exhausted = false;
        decode_current_block();
    }

    void decode_current_block() {
        const BmwBlock& b = list->blocks[block_idx];
        if (b.count == 0 || b.count > kBmwBlockSize) {
            exhausted = true;
            cur_doc = std::numeric_limits<std::uint32_t>::max();
            return;
        }
        const std::uint32_t prev_base = (block_idx == 0) ? 0u : list->blocks[block_idx - 1].max_doc_id;
        streamvbyte_decode_delta(
            list->doc_keys.data() + b.doc_keys_off,
            list->doc_data.data() + b.doc_data_off,
            b.doc_data_len, b.count, prev_base, doc_buf);
        streamvbyte_decode(
            list->tf_keys.data() + b.tf_keys_off,
            list->tf_data.data() + b.tf_data_off,
            b.tf_data_len, b.count, tf_buf);
        decoded_cur = true;
        elem_idx = 0;
        ++decoded_count;
        cur_doc = doc_buf[0];
        cur_tf = tf_buf[0];
    }

    void next() {
        if (exhausted) return;
        if (!decoded_cur) {
            decode_current_block();
            return;
        }
        ++elem_idx;
        if (elem_idx < list->blocks[block_idx].count) {
            cur_doc = doc_buf[elem_idx];
            cur_tf = tf_buf[elem_idx];
            return;
        }
        ++block_idx;
        if (block_idx >= list->blocks.size()) {
            exhausted = true;
            cur_doc = std::numeric_limits<std::uint32_t>::max();
            return;
        }
        decode_current_block();
    }

    void skip_to_geq(std::uint32_t target) {
        if (exhausted || cur_doc >= target) return;
        if (list->blocks[block_idx].max_doc_id < target) {
            while (block_idx < list->blocks.size() && list->blocks[block_idx].max_doc_id < target) {
                ++block_idx;
            }
            if (block_idx >= list->blocks.size()) {
                exhausted = true;
                cur_doc = std::numeric_limits<std::uint32_t>::max();
                return;
            }
            decode_current_block();
        }
        const std::uint32_t cnt = list->blocks[block_idx].count;
        while (elem_idx < cnt && doc_buf[elem_idx] < target) ++elem_idx;
        if (elem_idx < cnt) {
            cur_doc = doc_buf[elem_idx];
            cur_tf = tf_buf[elem_idx];
        } else {
            ++block_idx;
            if (block_idx >= list->blocks.size()) {
                exhausted = true;
                cur_doc = std::numeric_limits<std::uint32_t>::max();
            } else {
                decode_current_block();
            }
        }
    }

    float block_max_at(std::uint32_t target, std::uint32_t& out_block_end) const noexcept {
        std::size_t bi = block_idx;
        while (bi < list->blocks.size() && list->blocks[bi].max_doc_id < target) {
            ++bi;
        }
        if (bi >= list->blocks.size()) {
            out_block_end = std::numeric_limits<std::uint32_t>::max();
            return 0.0f;
        }
        out_block_end = list->blocks[bi].max_doc_id;
        return list->blocks[bi].block_max_score;
    }
};

std::string make_preview(const RawDocInput& raw) {
    std::string p;
    if (!raw.headings.empty()) {
        p.append(raw.headings);
        p.push_back('\n');
    }
    p.append(raw.body);
    if (p.size() > kMaxPreviewBytes) {
        std::size_t cut = kMaxPreviewBytes;
        while (cut > 0 && (static_cast<std::uint8_t>(p[cut]) & 0xC0u) == 0x80u) {
            --cut;
        }
        if (cut > 0) {
            std::size_t lead = cut - 1;
            while (lead > 0 && (static_cast<std::uint8_t>(p[lead]) & 0xC0u) == 0x80u) {
                --lead;
            }
            const auto b0 = static_cast<std::uint8_t>(p[lead]);
            std::size_t need = 1u;
            if ((b0 & 0xE0u) == 0xC0u) need = 2u;
            else if ((b0 & 0xF0u) == 0xE0u) need = 3u;
            else if ((b0 & 0xF8u) == 0xF0u) need = 4u;
            if (lead + need > cut) cut = lead;
        }
        p.resize(cut);
    }
    return p;
}

}

void BmwIndex::clear() {
    docs_.clear();
    postings_.clear();
    trigrams_.clear();
    symspell_.clear();
    avg_doc_len_ = 1.0f;
    live_docs_ = 0;
}

float BmwIndex::bm25_score(std::uint32_t wtf, std::uint32_t doc_wlen, float idf) const noexcept {
    const float tf = static_cast<float>(wtf);
    const float dl = static_cast<float>(doc_wlen);
    const float denom = tf + kBm25K1 * (1.0f - kBm25B + kBm25B * (dl / avg_doc_len_));
    return idf * (tf * (kBm25K1 + 1.0f)) / denom;
}

void BmwIndex::rebuild_from_doc_maps(const std::vector<std::unordered_map<std::string, std::uint32_t>>& tfs,
                                     const std::vector<std::vector<std::uint32_t>>& doc_trigs) {
    postings_.clear();
    trigrams_.clear();
    symspell_.clear();

    double total_len = 0.0;
    live_docs_ = 0;
    for (const auto& d : docs_) {
        if (!d.tombstone) {
            total_len += static_cast<double>(d.weighted_len);
            ++live_docs_;
        }
    }
    avg_doc_len_ = live_docs_ > 0 ? std::max(1.0f, static_cast<float>(total_len / live_docs_)) : 1.0f;

    struct RawPost {
        std::uint32_t doc_id;
        std::uint32_t tf;
    };
    std::unordered_map<std::string, std::vector<RawPost>> raw_lists;
    for (std::size_t doc_id = 0; doc_id < docs_.size(); ++doc_id) {
        if (docs_[doc_id].tombstone) continue;
        for (const auto& [term, tf] : tfs[doc_id]) {
            raw_lists[term].push_back({static_cast<std::uint32_t>(doc_id), tf});
        }
        for (std::uint32_t g : doc_trigs[doc_id]) {
            trigrams_[g].push_back(static_cast<std::uint32_t>(doc_id));
        }
    }

    const float n_docs = static_cast<float>(std::max<std::uint32_t>(live_docs_, 1u));
    std::vector<std::uint8_t> kd, dd, kt, dt;
    std::vector<std::uint32_t> ids, wtf_vals;

    for (auto& [term, list] : raw_lists) {
        std::sort(list.begin(), list.end(), [](const RawPost& a, const RawPost& b) {
            return a.doc_id < b.doc_id;
        });
        PostingList pl;
        pl.df = static_cast<std::uint32_t>(list.size());
        pl.idf = std::log(1.0f + (n_docs - static_cast<float>(pl.df) + 0.5f) /
                                 (static_cast<float>(pl.df) + 0.5f));
        symspell_.add_term(term, pl.df);

        std::uint32_t prev_base = 0;
        for (std::size_t off = 0; off < list.size(); off += kBmwBlockSize) {
            const std::size_t cnt = std::min(kBmwBlockSize, list.size() - off);
            ids.resize(cnt);
            wtf_vals.resize(cnt);
            float bmax = 0.0f;
            for (std::size_t i = 0; i < cnt; ++i) {
                ids[i] = list[off + i].doc_id;
                wtf_vals[i] = list[off + i].tf;
                const float sc = bm25_score(wtf_vals[i], docs_[ids[i]].weighted_len, pl.idf);
                if (sc > bmax) bmax = sc;
            }

            streamvbyte_encode_delta(ids.data(), cnt, prev_base, kd, dd);
            streamvbyte_encode(wtf_vals.data(), cnt, kt, dt);

            BmwBlock blk;
            blk.max_doc_id = ids.back();
            blk.count = static_cast<std::uint32_t>(cnt);
            blk.block_max_score = bmax;
            blk.doc_keys_off = static_cast<std::uint32_t>(pl.doc_keys.size());
            blk.doc_keys_len = static_cast<std::uint32_t>(kd.size());
            blk.doc_data_off = static_cast<std::uint32_t>(pl.doc_data.size());
            blk.doc_data_len = static_cast<std::uint32_t>(dd.size());
            blk.tf_keys_off = static_cast<std::uint32_t>(pl.tf_keys.size());
            blk.tf_keys_len = static_cast<std::uint32_t>(kt.size());
            blk.tf_data_off = static_cast<std::uint32_t>(pl.tf_data.size());
            blk.tf_data_len = static_cast<std::uint32_t>(dt.size());

            pl.doc_keys.insert(pl.doc_keys.end(), kd.begin(), kd.end());
            pl.doc_data.insert(pl.doc_data.end(), dd.begin(), dd.end());
            pl.tf_keys.insert(pl.tf_keys.end(), kt.begin(), kt.end());
            pl.tf_data.insert(pl.tf_data.end(), dt.begin(), dt.end());
            pl.blocks.push_back(blk);
            if (bmax > pl.term_max_score) pl.term_max_score = bmax;
            prev_base = ids.back();
        }
        postings_.emplace(term, std::move(pl));
    }
}

void BmwIndex::build_from_raw(std::vector<RawDocInput> raw_docs) {
    clear();
    docs_.resize(raw_docs.size());
    std::vector<std::unordered_map<std::string, std::uint32_t>> tfs(raw_docs.size());
    std::vector<std::vector<std::uint32_t>> doc_trigs(raw_docs.size());

    for (std::size_t i = 0; i < raw_docs.size(); ++i) {
        const auto& r = raw_docs[i];
        const bool code = is_code_extension(r.ext);
        std::unordered_set<std::uint32_t> trig_set;
        std::uint32_t wlen = 0;
        wlen += accumulate_field_tf(r.title, code, 3u, tfs[i], &trig_set, 160);
        wlen += accumulate_field_tf(r.path, true, 1u, tfs[i], &trig_set, 160);
        wlen += accumulate_field_tf(r.headings, code, 2u, tfs[i], &trig_set, 200);
        wlen += accumulate_field_tf(r.body, code, 1u, tfs[i], &trig_set, 256);

        docs_[i].path = r.path;
        docs_[i].title = r.title;
        docs_[i].ext = r.ext;
        docs_[i].preview = make_preview(r);
        docs_[i].mtime = r.mtime;
        docs_[i].file_size = r.file_size;
        docs_[i].content_hash = r.content_hash;
        docs_[i].weighted_len = std::max<std::uint32_t>(wlen, 1u);
        docs_[i].tombstone = false;

        doc_trigs[i].assign(trig_set.begin(), trig_set.end());
    }
    rebuild_from_doc_maps(tfs, doc_trigs);
}

void BmwIndex::update_incremental(const std::vector<RawDocInput>& touched_or_new,
                                  const std::vector<std::string>& removed_paths) {
    std::unordered_map<std::string, std::size_t> by_path;
    for (std::size_t i = 0; i < docs_.size(); ++i) {
        if (!docs_[i].tombstone) by_path[docs_[i].path] = i;
    }
    std::vector<RawDocInput> all_raw;
    all_raw.reserve(docs_.size() + touched_or_new.size());

    std::unordered_set<std::string> removed(removed_paths.begin(), removed_paths.end());
    std::unordered_map<std::string, RawDocInput> updated;
    for (const auto& r : touched_or_new) updated[r.path] = r;

    for (const auto& d : docs_) {
        if (d.tombstone || removed.count(d.path)) continue;
        auto it = updated.find(d.path);
        if (it != updated.end()) {
            all_raw.push_back(it->second);
            updated.erase(it);
        } else {
            RawDocInput kept;
            kept.path = d.path;
            kept.title = d.title;
            kept.body = d.preview;
            kept.ext = d.ext;
            kept.mtime = d.mtime;
            kept.file_size = d.file_size;
            kept.content_hash = d.content_hash;
            all_raw.push_back(std::move(kept));
        }
    }
    for (auto& [p, r] : updated) {
        (void)p;
        all_raw.push_back(std::move(r));
    }
    build_from_raw(std::move(all_raw));
}

void BmwIndex::compact() {
    std::vector<RawDocInput> live;
    for (const auto& d : docs_) {
        if (d.tombstone) continue;
        RawDocInput r;
        r.path = d.path;
        r.title = d.title;
        r.body = d.preview;
        r.ext = d.ext;
        r.mtime = d.mtime;
        r.file_size = d.file_size;
        r.content_hash = d.content_hash;
        live.push_back(std::move(r));
    }
    build_from_raw(std::move(live));
}

void BmwIndex::restore_state(std::vector<DocMeta> docs,
                             std::unordered_map<std::string, PostingList> postings,
                             std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> trigrams,
                             float avg_dl,
                             std::uint32_t live) {
    docs_ = std::move(docs);
    postings_ = std::move(postings);
    trigrams_ = std::move(trigrams);
    avg_doc_len_ = std::max(1.0f, avg_dl);
    live_docs_ = live;
    symspell_.clear();
    for (const auto& [term, pl] : postings_) {
        symspell_.add_term(term, pl.df);
    }
}

std::vector<SearchHit> BmwIndex::search_bmw(const std::vector<std::string>& query_terms,
                                            std::size_t top_k,
                                            BmwTelemetry* telemetry,
                                            const std::vector<bool>* allowed_mask) const {
    const auto t0 = std::chrono::steady_clock::now();
    BmwTelemetry tel;
    std::vector<std::string> uniq;
    uniq.reserve(query_terms.size());
    for (const auto& qt : query_terms) {
        if (postings_.count(qt) && std::find(uniq.begin(), uniq.end(), qt) == uniq.end()) {
            uniq.push_back(qt);
        }
    }
    if (uniq.empty() || top_k == 0) {
        if (telemetry) *telemetry = tel;
        return {};
    }

    std::vector<BmwCursor> cursors(uniq.size());
    for (std::size_t i = 0; i < uniq.size(); ++i) {
        const PostingList& pl = postings_.at(uniq[i]);
        tel.blocks_total += pl.blocks.size();
        cursors[i].init(&pl);
    }

    float seed_theta = 0.0f;
    if (uniq.size() >= 2 && !allowed_mask) {
        std::size_t best_c = 0;
        for (std::size_t i = 1; i < cursors.size(); ++i) {
            if (cursors[i].list->idf > cursors[best_c].list->idf) best_c = i;
        }
        const auto& c = cursors[best_c];
        if (!c.exhausted && c.list->blocks[0].count >= top_k) {
            std::vector<float> sscores;
            sscores.reserve(c.list->blocks[0].count);
            for (std::uint32_t j = 0; j < c.list->blocks[0].count; ++j) {
                const std::uint32_t did = c.doc_buf[j];
                if (did >= docs_.size()) continue;
                if (!docs_[did].tombstone) {
                    sscores.push_back(bm25_score(c.tf_buf[j], docs_[did].weighted_len, c.list->idf));
                }
            }
            if (sscores.size() >= top_k) {
                std::nth_element(sscores.begin(), sscores.begin() + static_cast<std::ptrdiff_t>(top_k - 1),
                                 sscores.end(), std::greater<float>{});
                seed_theta = sscores[top_k - 1];
            }
        }
    }

    std::priority_queue<SearchHit, std::vector<SearchHit>, HitGreater> heap;
    auto push_hit = [&](std::uint32_t doc_id, float score) {
        if (doc_id >= docs_.size() || docs_[doc_id].tombstone) return;
        if (allowed_mask && (doc_id >= allowed_mask->size() || !(*allowed_mask)[doc_id])) return;
        if (heap.size() < top_k) {
            heap.push({doc_id, score});
        } else if (HitBetter{}({doc_id, score}, heap.top())) {
            heap.pop();
            heap.push({doc_id, score});
        }
    };

    while (true) {
        std::sort(cursors.begin(), cursors.end(), [](const BmwCursor& a, const BmwCursor& b) {
            if (a.exhausted != b.exhausted) return !a.exhausted;
            return a.cur_doc < b.cur_doc;
        });
        std::size_t active = 0;
        while (active < cursors.size() && !cursors[active].exhausted) ++active;
        if (active == 0) break;

        const float theta = (heap.size() >= top_k) ? std::max(heap.top().score, seed_theta) : seed_theta;
        const bool can_prune = (heap.size() >= top_k) || (seed_theta > 0.0f);
        float ub = 0.0f;
        std::size_t pivot = active;
        for (std::size_t i = 0; i < active; ++i) {
            ub += cursors[i].list->term_max_score;
            if (!can_prune || ub >= theta - kTieEps) {
                pivot = i;
                break;
            }
        }
        if (pivot == active) break;

        const std::uint32_t pivot_doc = cursors[pivot].cur_doc;
        while (pivot + 1 < active && cursors[pivot + 1].cur_doc == pivot_doc) ++pivot;
        if (cursors[0].cur_doc == pivot_doc) {
            float block_ub = 0.0f;
            std::uint32_t min_block_end = std::numeric_limits<std::uint32_t>::max();
            for (std::size_t i = 0; i < active && cursors[i].cur_doc == pivot_doc; ++i) {
                std::uint32_t bend = 0;
                block_ub += cursors[i].block_max_at(pivot_doc, bend);
                if (bend < min_block_end) min_block_end = bend;
            }
            if (can_prune && block_ub < theta - kTieEps) {
                cursors[0].skip_to_geq(pivot_doc + 1);
                continue;
            }
            if (pivot_doc >= docs_.size()) {
                for (std::size_t i = 0; i < active && cursors[i].cur_doc == pivot_doc; ++i) {
                    cursors[i].next();
                }
                continue;
            }
            double score = 0.0;
            const std::uint32_t wlen = docs_[pivot_doc].weighted_len;
            for (std::size_t i = 0; i < active && cursors[i].cur_doc == pivot_doc; ++i) {
                score += static_cast<double>(bm25_score(cursors[i].cur_tf, wlen, cursors[i].list->idf));
                cursors[i].next();
            }
            push_hit(pivot_doc, static_cast<float>(score));
        } else {
            float block_ub = 0.0f;
            std::uint32_t min_block_end = std::numeric_limits<std::uint32_t>::max();
            for (std::size_t i = 0; i <= pivot; ++i) {
                std::uint32_t bend = 0;
                block_ub += cursors[i].block_max_at(pivot_doc, bend);
                if (bend < min_block_end) min_block_end = bend;
            }
            if (can_prune && block_ub < theta - kTieEps) {
                std::uint32_t next_doc = (min_block_end < std::numeric_limits<std::uint32_t>::max())
                    ? (min_block_end + 1u)
                    : std::numeric_limits<std::uint32_t>::max();
                if (pivot + 1 < active && cursors[pivot + 1].cur_doc < next_doc) {
                    next_doc = cursors[pivot + 1].cur_doc;
                }
                if (next_doc <= pivot_doc) next_doc = pivot_doc + 1u;
                std::size_t pick = 0;
                for (std::size_t i = 1; i <= pivot; ++i) {
                    if (cursors[i].list->term_max_score > cursors[pick].list->term_max_score) pick = i;
                }
                if (cursors[pick].cur_doc < next_doc) cursors[pick].skip_to_geq(next_doc);
                else cursors[0].skip_to_geq(pivot_doc);
            } else {
                cursors[0].skip_to_geq(pivot_doc);
            }
        }
    }

    for (const auto& c : cursors) tel.blocks_decoded += c.decoded_count;
    tel.blocks_skipped = tel.blocks_total > tel.blocks_decoded ? (tel.blocks_total - tel.blocks_decoded) : 0;
    tel.skip_ratio_pct = tel.blocks_total > 0
        ? (100.0 * static_cast<double>(tel.blocks_skipped) / static_cast<double>(tel.blocks_total))
        : 0.0;

    std::vector<SearchHit> out;
    out.reserve(heap.size());
    while (!heap.empty()) { out.push_back(heap.top()); heap.pop(); }
    std::sort(out.begin(), out.end(), HitBetter{});

    const auto t1 = std::chrono::steady_clock::now();
    tel.query_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
    if (telemetry) *telemetry = tel;
    return out;
}

std::vector<SearchHit> BmwIndex::search_exhaustive(const std::vector<std::string>& query_terms,
                                                   std::size_t top_k,
                                                   BmwTelemetry* telemetry,
                                                   const std::vector<bool>* allowed_mask) const {
    const auto t0 = std::chrono::steady_clock::now();
    BmwTelemetry tel;
    std::vector<std::string> uniq;
    for (const auto& qt : query_terms) {
        if (postings_.count(qt) && std::find(uniq.begin(), uniq.end(), qt) == uniq.end()) {
            uniq.push_back(qt);
        }
    }
    std::unordered_map<std::uint32_t, double> acc;
    std::uint32_t ids[kBmwBlockSize]{};
    std::uint32_t tfs[kBmwBlockSize]{};
    for (const auto& qt : uniq) {
        const PostingList& pl = postings_.at(qt);
        tel.blocks_total += pl.blocks.size();
        std::uint32_t prev_base = 0;
        for (const auto& b : pl.blocks) {
            streamvbyte_decode_delta(pl.doc_keys.data() + b.doc_keys_off,
                                     pl.doc_data.data() + b.doc_data_off,
                                     b.doc_data_len, b.count, prev_base, ids);
            streamvbyte_decode(pl.tf_keys.data() + b.tf_keys_off,
                               pl.tf_data.data() + b.tf_data_off,
                               b.tf_data_len, b.count, tfs);
            ++tel.blocks_decoded;
            for (std::uint32_t i = 0; i < b.count; ++i) {
                const std::uint32_t did = ids[i];
                if (did >= docs_.size() || docs_[did].tombstone) continue;
                if (allowed_mask && (did >= allowed_mask->size() || !(*allowed_mask)[did])) continue;
                acc[did] += static_cast<double>(bm25_score(tfs[i], docs_[did].weighted_len, pl.idf));
            }
            prev_base = b.max_doc_id;
        }
    }
    std::vector<SearchHit> out;
    out.reserve(acc.size());
    for (const auto& [did, sc] : acc) out.push_back({did, static_cast<float>(sc)});
    std::sort(out.begin(), out.end(), HitBetter{});
    if (out.size() > top_k) out.resize(top_k);
    const auto t1 = std::chrono::steady_clock::now();
    tel.query_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
    tel.blocks_skipped = 0;
    tel.skip_ratio_pct = 0.0;
    if (telemetry) *telemetry = tel;
    return out;
}

std::vector<SearchHit> BmwIndex::search_trigrams(const std::string& query_norm,
                                                 std::size_t top_k,
                                                 const std::vector<bool>* allowed_mask) const {
    const auto toks = tokenize(query_norm, false);
    std::unordered_set<std::uint32_t> qg;
    for (const auto& t : toks) {
        const auto gs = extract_char_trigrams(t);
        qg.insert(gs.begin(), gs.end());
    }
    if (qg.empty() || top_k == 0) return {};

    std::unordered_map<std::uint32_t, std::uint32_t> overlap;
    for (std::uint32_t g : qg) {
        auto it = trigrams_.find(g);
        if (it == trigrams_.end()) continue;
        if (it->second.size() > docs_.size() / 2 + 128) continue;
        for (std::uint32_t did : it->second) {
            if (did >= docs_.size() || docs_[did].tombstone) continue;
            if (allowed_mask && (did >= allowed_mask->size() || !(*allowed_mask)[did])) continue;
            overlap[did]++;
        }
    }
    const float qnorm = std::sqrt(static_cast<float>(qg.size()));
    std::vector<SearchHit> out;
    out.reserve(overlap.size());
    for (const auto& [did, ov] : overlap) {
        const float score = static_cast<float>(ov) / qnorm;
        if (score >= 0.45f) out.push_back({did, score});
    }
    std::sort(out.begin(), out.end(), HitBetter{});
    if (out.size() > top_k) out.resize(top_k);
    return out;
}

IndexStats BmwIndex::stats() const {
    IndexStats st;
    st.total_docs = docs_.size();
    for (const auto& d : docs_) {
        if (d.tombstone) ++st.tombstones;
        else {
            ++st.live_docs;
            st.ext_counts[d.ext.empty() ? "txt" : d.ext]++;
        }
    }
    st.vocab_size = postings_.size();
    for (const auto& [t, pl] : postings_) {
        (void)t;
        st.total_blocks += pl.blocks.size();
        st.raw_postings_bytes += static_cast<std::size_t>(pl.df) * 8u;
        st.compressed_postings_bytes += pl.doc_keys.size() + pl.doc_data.size() +
                                        pl.tf_keys.size() + pl.tf_data.size();
    }
    st.compression_ratio = st.compressed_postings_bytes > 0
        ? static_cast<double>(st.raw_postings_bytes) / static_cast<double>(st.compressed_postings_bytes)
        : 1.0;
    return st;
}

}
