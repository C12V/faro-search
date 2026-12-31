#include "faro/hybrid_ranker.hpp"
#include "faro/text_norm.hpp"

#include <algorithm>
#include <chrono>
#include <unordered_map>

namespace faro {

namespace {

constexpr float kRrfK = 60.0f;

std::vector<bool> build_filter_mask(const BmwIndex& idx, const ParsedQuery& pq) {
    const bool has_pos_filter = !pq.ext_filters.empty() || !pq.path_filters.empty();
    const bool has_neg = !pq.neg_terms.empty() || !pq.phrases.empty();
    if (!has_pos_filter && !has_neg) return {};

    std::vector<bool> mask(idx.doc_count(), true);
    for (std::size_t i = 0; i < idx.doc_count(); ++i) {
        const auto& d = idx.doc(i);
        if (d.tombstone) { mask[i] = false; continue; }
        if (!pq.ext_filters.empty()) {
            bool ok = false;
            for (const auto& ef : pq.ext_filters) {
                if (to_lower_ascii(d.ext) == ef) { ok = true; break; }
            }
            if (!ok) { mask[i] = false; continue; }
        }
        if (!pq.path_filters.empty()) {
            const std::string p_low = normalize_utf8(d.path);
            bool ok = false;
            for (const auto& pf : pq.path_filters) {
                if (p_low.find(pf) != std::string::npos) { ok = true; break; }
            }
            if (!ok) { mask[i] = false; continue; }
        }
        if (!pq.neg_terms.empty() || !pq.phrases.empty()) {
            const std::string hay = normalize_utf8(d.title + " " + d.preview);
            bool veto = false;
            for (const auto& nt : pq.neg_terms) {
                if (hay.find(nt) != std::string::npos) { veto = true; break; }
            }
            if (veto) { mask[i] = false; continue; }
            for (const auto& ph : pq.phrases) {
                if (hay.find(ph) == std::string::npos) { veto = true; break; }
            }
            if (veto) mask[i] = false;
        }
    }
    return mask;
}

}

ParsedQuery parse_query(const std::string& raw_query) {
    ParsedQuery pq;
    std::size_t i = 0;
    while (i < raw_query.size()) {
        while (i < raw_query.size() && std::isspace(static_cast<unsigned char>(raw_query[i]))) ++i;
        if (i >= raw_query.size()) break;

        if (raw_query[i] == '"') {
            const std::size_t end = raw_query.find('"', i + 1);
            const std::string ph = (end == std::string::npos)
                ? raw_query.substr(i + 1)
                : raw_query.substr(i + 1, end - i - 1);
            const std::string norm = normalize_utf8(ph);
            if (!norm.empty()) {
                pq.phrases.push_back(norm);
                for (const auto& t : tokenize(ph, false)) pq.terms.push_back(t);
            }
            i = (end == std::string::npos) ? raw_query.size() : (end + 1);
            continue;
        }

        const std::size_t start = i;
        while (i < raw_query.size() && !std::isspace(static_cast<unsigned char>(raw_query[i]))) ++i;
        const std::string tok = raw_query.substr(start, i - start);
        if (tok.starts_with("ext:") && tok.size() > 4) {
            pq.ext_filters.push_back(to_lower_ascii(tok.substr(4)));
        } else if (tok.starts_with("path:") && tok.size() > 5) {
            pq.path_filters.push_back(normalize_utf8(tok.substr(5)));
        } else if (tok.starts_with('-') && tok.size() > 2) {
            for (const auto& nt : tokenize(tok.substr(1), false)) pq.neg_terms.push_back(nt);
        } else {
            for (const auto& t : tokenize(tok, true)) pq.terms.push_back(t);
        }
    }
    std::sort(pq.terms.begin(), pq.terms.end());
    pq.terms.erase(std::unique(pq.terms.begin(), pq.terms.end()), pq.terms.end());
    return pq;
}

std::string build_snippet(const std::string& text,
                          const std::vector<std::string>& terms,
                          std::size_t max_len) {
    if (text.empty()) return {};
    std::string norm;
    std::vector<std::size_t> norm_to_orig;
    normalize_utf8_with_map(text, norm, norm_to_orig);
    std::size_t best_norm_pos = 0;
    std::size_t best_hits = 0;

    if (!terms.empty()) {
        std::vector<std::size_t> hits;
        for (const auto& t : terms) {
            if (t.size() < 2) continue;
            std::size_t p = norm.find(t);
            int cap = 0;
            while (p != std::string::npos && cap < 16) {
                hits.push_back(p);
                p = norm.find(t, p + t.size());
                ++cap;
            }
        }
        std::sort(hits.begin(), hits.end());
        std::size_t left = 0;
        for (std::size_t right = 0; right < hits.size(); ++right) {
            while (hits[right] - hits[left] > max_len / 2) ++left;
            const std::size_t span = right - left + 1;
            if (span > best_hits) {
                best_hits = span;
                best_norm_pos = hits[left] > 40 ? hits[left] - 40 : 0;
            }
        }
    }

    std::size_t best_pos = 0;
    if (best_norm_pos > 0 && best_norm_pos < norm_to_orig.size()) {
        best_pos = norm_to_orig[best_norm_pos];
    }
    if (best_pos > 0) {
        while (best_pos < text.size() && (static_cast<std::uint8_t>(text[best_pos]) & 0xC0u) == 0x80u) {
            ++best_pos;
        }
        const std::size_t sp = text.find(' ', best_pos);
        if (sp != std::string::npos && sp - best_pos < 16) best_pos = sp + 1;
    }

    std::size_t end = std::min(text.size(), best_pos + max_len);
    if (end < text.size()) {
        while (end > best_pos && (static_cast<std::uint8_t>(text[end]) & 0xC0u) == 0x80u) {
            --end;
        }
        if (end > best_pos) {
            std::size_t lead = end - 1;
            while (lead > best_pos && (static_cast<std::uint8_t>(text[lead]) & 0xC0u) == 0x80u) {
                --lead;
            }
            const auto b0 = static_cast<std::uint8_t>(text[lead]);
            std::size_t need = 1u;
            if ((b0 & 0xE0u) == 0xC0u) need = 2u;
            else if ((b0 & 0xF0u) == 0xE0u) need = 3u;
            else if ((b0 & 0xF8u) == 0xF0u) need = 4u;
            if (lead + need > end) end = lead;
        }
    }

    std::string out;
    if (best_pos > 0) out.append("...");
    for (std::size_t i = best_pos; i < end; ++i) {
        const char c = text[i];
        out.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
    }
    if (end < text.size()) out.append("...");
    return out;
}

SearchResponse hybrid_search(const BmwIndex& idx,
                             const std::string& raw_query,
                             std::size_t top_k,
                             bool hybrid_mode) {
    const auto t0 = std::chrono::steady_clock::now();
    SearchResponse resp;
    resp.mode = hybrid_mode ? "hybrid" : "bm25";
    const ParsedQuery pq = parse_query(raw_query);
    if (pq.terms.empty() && pq.phrases.empty()) return resp;

    const auto mask = build_filter_mask(idx, pq);
    const std::vector<bool>* mask_ptr = mask.empty() ? nullptr : &mask;

    std::vector<std::string> exact_terms = pq.terms;
    std::vector<std::string> expanded_terms;
    if (hybrid_mode) {
        for (const auto& t : pq.terms) {
            if (!idx.postings().count(t) && t.size() >= 3) {
                const auto suggs = idx.symspell().lookup(t, 2);
                for (const auto& s : suggs) {
                    if (s.distance > 0) {
                        resp.fuzzy_corrections.push_back({t, s.term});
                        expanded_terms.push_back(s.term);
                        break;
                    }
                }
            }
        }
    }

    std::vector<std::string> all_lex = exact_terms;
    all_lex.insert(all_lex.end(), expanded_terms.begin(), expanded_terms.end());

    const std::size_t cand_k = std::max<std::size_t>(top_k * 4, 40);
    BmwTelemetry bmw_tel;
    const auto lex_hits = idx.search_bmw(all_lex, cand_k, &bmw_tel, mask_ptr);
    resp.telemetry = bmw_tel;

    if (!hybrid_mode) {
        for (std::size_t i = 0; i < std::min(top_k, lex_hits.size()); ++i) {
            const auto& h = lex_hits[i];
            const auto& d = idx.doc(h.doc_id);
            resp.results.push_back({h.doc_id, d.path, d.title, d.ext,
                                    build_snippet(d.preview, all_lex), all_lex, h.score});
        }
        return resp;
    }

    std::unordered_map<std::uint32_t, float> rrf;
    for (std::size_t i = 0; i < lex_hits.size(); ++i) {
        rrf[lex_hits[i].doc_id] += 1.0f / (kRrfK + static_cast<float>(i + 1));
    }

    if (!expanded_terms.empty()) {
        const auto fz_hits = idx.search_bmw(expanded_terms, cand_k, nullptr, mask_ptr);
        for (std::size_t i = 0; i < fz_hits.size(); ++i) {
            rrf[fz_hits[i].doc_id] += 0.65f / (kRrfK + static_cast<float>(i + 1));
        }
    }

    std::string trig_q = raw_query;
    if (!expanded_terms.empty()) {
        for (const auto& et : expanded_terms) { trig_q.push_back(' '); trig_q.append(et); }
    }
    const auto trig_hits = idx.search_trigrams(trig_q, cand_k, mask_ptr);
    for (std::size_t i = 0; i < trig_hits.size(); ++i) {
        rrf[trig_hits[i].doc_id] += 0.45f / (kRrfK + static_cast<float>(i + 1));
    }

    std::vector<SearchHit> fused;
    fused.reserve(rrf.size());
    for (const auto& [did, sc] : rrf) fused.push_back({did, sc});
    std::sort(fused.begin(), fused.end(), [](const SearchHit& a, const SearchHit& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.doc_id < b.doc_id;
    });
    if (fused.size() > top_k) fused.resize(top_k);

    for (const auto& h : fused) {
        const auto& d = idx.doc(h.doc_id);
        std::vector<std::string> matched;
        const std::string hay = normalize_utf8(d.title + " " + d.preview);
        for (const auto& t : all_lex) {
            if (hay.find(t) != std::string::npos) matched.push_back(t);
        }
        resp.results.push_back({h.doc_id, d.path, d.title, d.ext,
                                build_snippet(d.preview, all_lex), std::move(matched), h.score});
    }

    const auto t1 = std::chrono::steady_clock::now();
    resp.telemetry.query_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
    return resp;
}

}
