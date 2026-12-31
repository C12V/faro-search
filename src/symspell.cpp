#include "faro/symspell.hpp"

#include <algorithm>
#include <unordered_set>

namespace faro {

int damerau_levenshtein_osa(std::string_view a, std::string_view b, int max_dist) noexcept {
    const int n = static_cast<int>(a.size());
    const int m = static_cast<int>(b.size());
    if (std::abs(n - m) > max_dist) return max_dist + 1;
    if (n == 0) return m;
    if (m == 0) return n;

    constexpr int kMaxLen = 64;
    if (n >= kMaxLen || m >= kMaxLen) return max_dist + 1;

    int prev2[kMaxLen + 1]{};
    int prev1[kMaxLen + 1]{};
    int curr[kMaxLen + 1]{};
    for (int j = 0; j <= m; ++j) prev1[j] = j;

    for (int i = 1; i <= n; ++i) {
        curr[0] = i;
        int row_min = curr[0];
        for (int j = 1; j <= m; ++j) {
            const int cost = (a[static_cast<std::size_t>(i - 1)] == b[static_cast<std::size_t>(j - 1)]) ? 0 : 1;
            int v = std::min({prev1[j] + 1, curr[j - 1] + 1, prev1[j - 1] + cost});
            if (i > 1 && j > 1 &&
                a[static_cast<std::size_t>(i - 1)] == b[static_cast<std::size_t>(j - 2)] &&
                a[static_cast<std::size_t>(i - 2)] == b[static_cast<std::size_t>(j - 1)]) {
                v = std::min(v, prev2[j - 2] + 1);
            }
            curr[j] = v;
            if (v < row_min) row_min = v;
        }
        if (row_min > max_dist) return max_dist + 1;
        for (int j = 0; j <= m; ++j) {
            prev2[j] = prev1[j];
            prev1[j] = curr[j];
        }
    }
    return prev1[m];
}

SymSpell::SymSpell(int max_edit_distance) : max_dist_(std::clamp(max_edit_distance, 1, 2)) {}

void SymSpell::clear() {
    words_.clear();
    deletes_.clear();
}

void SymSpell::collect_deletes(const std::string& term, int depth, std::vector<std::string>& out) const {
    if (depth <= 0 || term.size() <= 1) return;
    for (std::size_t i = 0; i < term.size(); ++i) {
        std::string del;
        del.reserve(term.size() - 1);
        del.append(term, 0, i);
        del.append(term, i + 1, std::string::npos);
        out.push_back(del);
        if (depth > 1) collect_deletes(del, depth - 1, out);
    }
}

void SymSpell::add_term(const std::string& term, std::uint32_t freq) {
    if (term.size() < 3 || term.size() > 28) return;
    auto it = words_.find(term);
    if (it != words_.end()) {
        it->second += freq;
        return;
    }
    words_.emplace(term, freq);
    std::vector<std::string> dels;
    collect_deletes(term, max_dist_, dels);
    std::sort(dels.begin(), dels.end());
    dels.erase(std::unique(dels.begin(), dels.end()), dels.end());
    for (const auto& d : dels) {
        auto& bucket = deletes_[d];
        if (bucket.size() < 24) bucket.push_back(term);
    }
}

std::vector<FuzzySuggestion> SymSpell::lookup(const std::string& query, std::size_t max_results) const {
    std::vector<FuzzySuggestion> results;
    if (query.size() < 3 || query.size() > 28) return results;

    std::unordered_set<std::string> seen;
    if (auto it = words_.find(query); it != words_.end()) {
        results.push_back({it->first, 0, it->second});
        seen.insert(it->first);
    }

    auto consider = [&](const std::string& cand) {
        if (seen.count(cand)) return;
        const auto wit = words_.find(cand);
        if (wit == words_.end()) return;
        const int d = damerau_levenshtein_osa(query, cand, max_dist_);
        if (d <= max_dist_) {
            seen.insert(cand);
            results.push_back({cand, d, wit->second});
        }
    };

    if (auto it = deletes_.find(query); it != deletes_.end()) {
        for (const auto& c : it->second) consider(c);
    }

    std::vector<std::string> qdels;
    collect_deletes(query, max_dist_, qdels);
    std::sort(qdels.begin(), qdels.end());
    qdels.erase(std::unique(qdels.begin(), qdels.end()), qdels.end());
    for (const auto& d : qdels) {
        consider(d);
        if (auto it = deletes_.find(d); it != deletes_.end()) {
            for (const auto& c : it->second) consider(c);
        }
    }

    std::sort(results.begin(), results.end(), [](const FuzzySuggestion& a, const FuzzySuggestion& b) {
        if (a.distance != b.distance) return a.distance < b.distance;
        if (a.frequency != b.frequency) return a.frequency > b.frequency;
        return a.term < b.term;
    });
    if (results.size() > max_results) results.resize(max_results);
    return results;
}

}
