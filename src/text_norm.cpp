#include "faro/text_norm.hpp"

#include <algorithm>
#include <cctype>

namespace faro {

namespace {

std::uint32_t decode_utf8(const char* s, std::size_t len, std::size_t& idx) noexcept {
    const auto b0 = static_cast<std::uint8_t>(s[idx]);
    if (b0 < 0x80u) {
        ++idx;
        return b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && idx + 1 < len) {
        const auto b1 = static_cast<std::uint8_t>(s[idx + 1]);
        if ((b1 & 0xC0u) == 0x80u) {
            idx += 2;
            return ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
        }
    }
    if ((b0 & 0xF0u) == 0xE0u && idx + 2 < len) {
        const auto b1 = static_cast<std::uint8_t>(s[idx + 1]);
        const auto b2 = static_cast<std::uint8_t>(s[idx + 2]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            idx += 3;
            return ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        }
    }
    if ((b0 & 0xF8u) == 0xF0u && idx + 3 < len) {
        const auto b1 = static_cast<std::uint8_t>(s[idx + 1]);
        const auto b2 = static_cast<std::uint8_t>(s[idx + 2]);
        const auto b3 = static_cast<std::uint8_t>(s[idx + 3]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            idx += 4;
            return ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
        }
    }
    ++idx;
    return b0;
}

char fold_codepoint(std::uint32_t cp) noexcept {
    if (cp < 0x80u) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(cp)));
    }
    if ((cp >= 0xC0u && cp <= 0xC5u) || (cp >= 0xE0u && cp <= 0xE5u)) return 'a';
    if (cp == 0xC7u || cp == 0xE7u) return 'c';
    if ((cp >= 0xC8u && cp <= 0xCBu) || (cp >= 0xE8u && cp <= 0xEBu)) return 'e';
    if ((cp >= 0xCCu && cp <= 0xCFu) || (cp >= 0xECu && cp <= 0xEFu)) return 'i';
    if (cp == 0xD1u || cp == 0xF1u) return 'n';
    if ((cp >= 0xD2u && cp <= 0xD6u) || cp == 0xD8u || (cp >= 0xF2u && cp <= 0xF6u) || cp == 0xF8u) return 'o';
    if ((cp >= 0xD9u && cp <= 0xDCu) || (cp >= 0xF9u && cp <= 0xFCu)) return 'u';
    if (cp == 0xDDu || cp == 0xFDu || cp == 0xFFu) return 'y';
    if (cp == 0x0100u || cp == 0x0101u || cp == 0x0102u || cp == 0x0103u || cp == 0x0104u || cp == 0x0105u) return 'a';
    if (cp == 0x0106u || cp == 0x0107u || cp == 0x010Cu || cp == 0x010Du) return 'c';
    if (cp == 0x0112u || cp == 0x0113u || cp == 0x0118u || cp == 0x0119u) return 'e';
    if (cp == 0x0141u || cp == 0x0142u) return 'l';
    if (cp == 0x0143u || cp == 0x0144u) return 'n';
    if (cp == 0x015Au || cp == 0x015Bu || cp == 0x0160u || cp == 0x0161u) return 's';
    if (cp == 0x0179u || cp == 0x017Au || cp == 0x017Bu || cp == 0x017Cu || cp == 0x017Du || cp == 0x017Eu) return 'z';
    return ' ';
}

bool is_word_char(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9');
}

void split_code_ident(std::string_view raw, std::vector<std::string>& out) {
    std::string full;
    full.reserve(raw.size());
    std::string part;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        const char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (c == '_') {
            if (part.size() >= 2) out.push_back(part);
            part.clear();
            continue;
        }
        const bool is_up = (c >= 'A' && c <= 'Z');
        const bool prev_lo = (i > 0 && raw[i - 1] >= 'a' && raw[i - 1] <= 'z');
        const bool next_lo = (i + 1 < raw.size() && raw[i + 1] >= 'a' && raw[i + 1] <= 'z');
        const bool prev_up = (i > 0 && raw[i - 1] >= 'A' && raw[i - 1] <= 'Z');
        if (is_up && (prev_lo || (prev_up && next_lo)) && !part.empty()) {
            if (part.size() >= 2) out.push_back(part);
            part.clear();
        }
        full.push_back(lc);
        part.push_back(lc);
    }
    if (part.size() >= 2 && part != full) out.push_back(part);
    if (!full.empty()) out.push_back(full);
}

}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool is_code_extension(std::string_view ext) noexcept {
    static constexpr const char* kExts[] = {
        "c", "h", "cc", "cpp", "hpp", "cxx", "rs", "go", "py", "js", "ts",
        "tsx", "jsx", "java", "kt", "cs", "rb", "php", "sh", "sql", "lua", "zig"
    };
    for (const char* e : kExts) {
        if (ext == e) return true;
    }
    return false;
}

std::string normalize_utf8(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    std::size_t i = 0;
    while (i < input.size()) {
        const std::uint32_t cp = decode_utf8(input.data(), input.size(), i);
        out.push_back(fold_codepoint(cp));
    }
    return out;
}

void normalize_utf8_with_map(std::string_view input,
                             std::string& out_norm,
                             std::vector<std::size_t>& norm_to_orig) {
    out_norm.clear();
    norm_to_orig.clear();
    out_norm.reserve(input.size());
    norm_to_orig.reserve(input.size());
    std::size_t i = 0;
    while (i < input.size()) {
        const std::size_t orig_off = i;
        const std::uint32_t cp = decode_utf8(input.data(), input.size(), i);
        out_norm.push_back(fold_codepoint(cp));
        norm_to_orig.push_back(orig_off);
    }
}

std::string light_stem(std::string_view term) {
    if (term.size() <= 4) return std::string(term);
    static constexpr const char* kSuffixes[] = {
        "acoes", "icoes", "mente", "ando", "endo", "indo", "acao", "icao",
        "ings", "tion", "ness", "ment", "able", "ible",
        "ing", "ers", "ies", "oes", "ais", "eis",
        "ed", "es", "os", "as"
    };
    for (const char* suf : kSuffixes) {
        const std::size_t slen = std::char_traits<char>::length(suf);
        if (term.size() > slen + 3 && term.ends_with(suf)) {
            return std::string(term.substr(0, term.size() - slen));
        }
    }
    if (term.size() > 5 && term.back() == 's' && term[term.size() - 2] != 's') {
        return std::string(term.substr(0, term.size() - 1));
    }
    return std::string(term);
}

std::vector<TermPos> tokenize_with_pos(std::string_view input, bool code_aware) {
    std::vector<TermPos> out;
    std::uint32_t pos = 0;
    if (code_aware) {
        std::size_t i = 0;
        while (i < input.size()) {
            const auto ch = static_cast<unsigned char>(input[i]);
            if (ch < 0x80u) {
                if (std::isalnum(ch) || ch == '_') {
                    const std::size_t start = i;
                    while (i < input.size()) {
                        const auto c2 = static_cast<unsigned char>(input[i]);
                        if (c2 < 0x80u && (std::isalnum(c2) || c2 == '_')) ++i;
                        else break;
                    }
                    std::vector<std::string> parts;
                    split_code_ident(input.substr(start, i - start), parts);
                    std::uint32_t base_pos = pos;
                    for (std::size_t k = 0; k < parts.size(); ++k) {
                        if (!parts[k].empty() && parts[k].size() <= 64) {
                            out.push_back({light_stem(parts[k]), base_pos});
                        }
                    }
                    ++pos;
                } else {
                    ++i;
                }
            } else {
                const std::size_t start = i;
                while (i < input.size()) {
                    const auto c2 = static_cast<unsigned char>(input[i]);
                    if (c2 >= 0x80u || std::isalnum(c2)) ++i;
                    else break;
                }
                const std::string norm = normalize_utf8(input.substr(start, i - start));
                std::string tok;
                for (char c : norm) {
                    if (is_word_char(c)) tok.push_back(c);
                    else if (!tok.empty()) {
                        if (tok.size() <= 64) out.push_back({light_stem(tok), pos++});
                        tok.clear();
                    }
                }
                if (!tok.empty() && tok.size() <= 64) out.push_back({light_stem(tok), pos++});
            }
        }
        return out;
    }

    const std::string norm = normalize_utf8(input);
    std::string tok;
    tok.reserve(32);
    for (char c : norm) {
        if (is_word_char(c)) {
            tok.push_back(c);
        } else if (!tok.empty()) {
            if (tok.size() <= 64) out.push_back({light_stem(tok), pos++});
            tok.clear();
        }
    }
    if (!tok.empty() && tok.size() <= 64) out.push_back({light_stem(tok), pos++});
    return out;
}

std::vector<std::string> tokenize(std::string_view input, bool code_aware) {
    const auto tp = tokenize_with_pos(input, code_aware);
    std::vector<std::string> out;
    out.reserve(tp.size());
    for (const auto& item : tp) out.push_back(item.term);
    return out;
}

std::vector<std::uint32_t> extract_char_trigrams(std::string_view normalized_token) {
    std::vector<std::uint32_t> out;
    if (normalized_token.empty()) return out;
    std::string padded;
    padded.reserve(normalized_token.size() + 2);
    padded.push_back('^');
    padded.append(normalized_token);
    padded.push_back('$');
    if (padded.size() < 3) return out;
    out.reserve(padded.size() - 2);
    for (std::size_t i = 0; i + 2 < padded.size(); ++i) {
        const std::uint32_t g = (static_cast<std::uint32_t>(static_cast<std::uint8_t>(padded[i])) << 16) |
                                (static_cast<std::uint32_t>(static_cast<std::uint8_t>(padded[i + 1])) << 8) |
                                static_cast<std::uint32_t>(static_cast<std::uint8_t>(padded[i + 2]));
        out.push_back(g);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}
