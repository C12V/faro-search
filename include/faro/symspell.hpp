#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace faro {

struct FuzzySuggestion {
    std::string term;
    int distance = 0;
    std::uint32_t frequency = 0;
};

int damerau_levenshtein_osa(std::string_view a, std::string_view b, int max_dist) noexcept;

class SymSpell {
public:
    explicit SymSpell(int max_edit_distance = 2);

    void clear();
    void add_term(const std::string& term, std::uint32_t freq);
    std::vector<FuzzySuggestion> lookup(const std::string& query, std::size_t max_results = 5) const;

    const std::unordered_map<std::string, std::uint32_t>& words() const noexcept { return words_; }
    int max_edit_distance() const noexcept { return max_dist_; }

private:
    void collect_deletes(const std::string& term, int depth, std::vector<std::string>& out) const;

    int max_dist_ = 2;
    std::unordered_map<std::string, std::uint32_t> words_;
    std::unordered_map<std::string, std::vector<std::string>> deletes_;
};

}
