#include "faro/doc_extract.hpp"
#include "faro/crc.hpp"
#include "faro/deflate.hpp"
#include "faro/text_norm.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_map>

namespace faro {

namespace {

std::uint16_t rd16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t rd32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

void wr16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void wr32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

void append_utf8_cp(std::string& out, std::uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string decode_xml_entities(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '&') {
            const std::size_t semi = in.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 12) {
                const std::string ent = in.substr(i + 1, semi - i - 1);
                if (ent == "amp") { out.push_back('&'); i = semi; continue; }
                if (ent == "lt") { out.push_back('<'); i = semi; continue; }
                if (ent == "gt") { out.push_back('>'); i = semi; continue; }
                if (ent == "quot") { out.push_back('"'); i = semi; continue; }
                if (ent == "apos") { out.push_back('\''); i = semi; continue; }
                if (ent == "nbsp") { out.push_back(' '); i = semi; continue; }
                if (ent.size() >= 2 && ent[0] == '#') {
                    std::uint32_t cp = 0;
                    bool ok = true;
                    if (ent[1] == 'x' || ent[1] == 'X') {
                        for (std::size_t k = 2; k < ent.size(); ++k) {
                            const char c = ent[k];
                            cp <<= 4;
                            if (c >= '0' && c <= '9') cp |= static_cast<std::uint32_t>(c - '0');
                            else if (c >= 'a' && c <= 'f') cp |= static_cast<std::uint32_t>(c - 'a' + 10);
                            else if (c >= 'A' && c <= 'F') cp |= static_cast<std::uint32_t>(c - 'A' + 10);
                            else { ok = false; break; }
                        }
                    } else {
                        for (std::size_t k = 1; k < ent.size(); ++k) {
                            if (ent[k] < '0' || ent[k] > '9') { ok = false; break; }
                            cp = cp * 10u + static_cast<std::uint32_t>(ent[k] - '0');
                        }
                    }
                    if (ok && cp > 0) { append_utf8_cp(out, cp); i = semi; continue; }
                }
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string strip_xml_preserve_breaks(const std::string& xml, bool skip_style_script) {
    std::string raw;
    raw.reserve(xml.size());
    bool in_tag = false;
    bool skip_block = false;
    std::string tag;
    for (std::size_t i = 0; i < xml.size(); ++i) {
        const char c = xml[i];
        if (!in_tag && c == '<') {
            in_tag = true;
            tag.clear();
            continue;
        }
        if (in_tag) {
            if (c == '>') {
                in_tag = false;
                const std::string tl = to_lower_ascii(tag);
                if (skip_style_script) {
                    if (tl.starts_with("script") || tl.starts_with("style")) skip_block = true;
                    else if (tl.starts_with("/script") || tl.starts_with("/style")) skip_block = false;
                }
                if (!skip_block && (tl == "/w:p" || tl == "w:br/" || tl == "w:br" ||
                                    tl == "/text:p" || tl == "/text:h" || tl == "/p" ||
                                    tl == "/div" || tl == "br" || tl == "br/" ||
                                    tl == "/li" || tl == "/h1" || tl == "/h2" || tl == "/h3")) {
                    raw.push_back('\n');
                } else if (!skip_block && (tl == "/w:tc" || tl == "w:tab/" || tl == "w:tab")) {
                    raw.push_back(' ');
                }
            } else if (tag.size() < 32) {
                tag.push_back(c);
            }
            continue;
        }
        if (!skip_block) raw.push_back(c);
    }
    return decode_xml_entities(raw);
}

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::uint32_t parse_hex_u32(const std::string& h) noexcept {
    std::uint32_t v = 0;
    for (char c : h) {
        const int d = hex_val(c);
        if (d >= 0) v = (v << 4) | static_cast<std::uint32_t>(d);
    }
    return v;
}

std::string decode_pdf_hex(const std::string& hex,
                           const std::unordered_map<std::uint32_t, std::string>& cmap,
                           int code_bytes) {
    std::string clean;
    for (char c : hex) {
        if (hex_val(c) >= 0) clean.push_back(c);
    }
    if (clean.size() % 2 == 1) clean.push_back('0');
    std::vector<std::uint8_t> bytes;
    bytes.reserve(clean.size() / 2);
    for (std::size_t i = 0; i < clean.size(); i += 2) {
        bytes.push_back(static_cast<std::uint8_t>((hex_val(clean[i]) << 4) | hex_val(clean[i + 1])));
    }
    if (!cmap.empty()) {
        std::string out;
        const std::size_t step = (code_bytes == 2 && bytes.size() >= 2) ? 2u : 1u;
        for (std::size_t i = 0; i + step <= bytes.size(); i += step) {
            std::uint32_t code = bytes[i];
            if (step == 2) code = (code << 8) | bytes[i + 1];
            const auto it = cmap.find(code);
            if (it != cmap.end()) out.append(it->second);
            else if (code >= 0x20u && code < 0x7Fu) out.push_back(static_cast<char>(code));
        }
        return out;
    }
    if (bytes.size() >= 2 && bytes[0] == 0xFEu && bytes[1] == 0xFFu) {
        std::string out;
        for (std::size_t i = 2; i + 1 < bytes.size(); i += 2) {
            append_utf8_cp(out, (static_cast<std::uint32_t>(bytes[i]) << 8) | bytes[i + 1]);
        }
        return out;
    }
    std::string out;
    for (std::uint8_t b : bytes) {
        if (b >= 0x20u) append_utf8_cp(out, b);
    }
    return out;
}

std::string decode_pdf_literal(const std::string& s, std::size_t& pos) {
    std::string out;
    int depth = 1;
    ++pos;
    while (pos < s.size() && depth > 0) {
        char c = s[pos++];
        if (c == '\\' && pos < s.size()) {
            char e = s[pos++];
            if (e == 'n') out.push_back('\n');
            else if (e == 'r') out.push_back('\r');
            else if (e == 't') out.push_back('\t');
            else if (e == 'b') out.push_back('\b');
            else if (e == 'f') out.push_back('\f');
            else if (e == '(' || e == ')' || e == '\\') out.push_back(e);
            else if (e == '\r' || e == '\n') {
                if (e == '\r' && pos < s.size() && s[pos] == '\n') ++pos;
            } else if (e >= '0' && e <= '7') {
                int val = e - '0';
                for (int k = 0; k < 2 && pos < s.size() && s[pos] >= '0' && s[pos] <= '7'; ++k) {
                    val = val * 8 + (s[pos++] - '0');
                }
                append_utf8_cp(out, static_cast<std::uint32_t>(val & 0xFF));
            } else {
                out.push_back(e);
            }
        } else if (c == '(') {
            ++depth;
            out.push_back(c);
        } else if (c == ')') {
            --depth;
            if (depth > 0) out.push_back(c);
        } else {
            append_utf8_cp(out, static_cast<std::uint8_t>(c));
        }
    }
    return out;
}

std::string utf16be_hex_to_utf8(const std::string& hex) {
    std::string clean;
    for (char c : hex) if (hex_val(c) >= 0) clean.push_back(c);
    std::string out;
    if (clean.size() >= 4 && clean.size() % 4 == 0) {
        for (std::size_t i = 0; i < clean.size(); i += 4) {
            append_utf8_cp(out, parse_hex_u32(clean.substr(i, 4)));
        }
    } else if (clean.size() >= 2) {
        append_utf8_cp(out, parse_hex_u32(clean));
    }
    return out;
}

void parse_tounicode_cmap(const std::string& text,
                          std::unordered_map<std::uint32_t, std::string>& cmap,
                          int& code_bytes) {
    auto next_hex = [&](std::size_t& p, std::string& out) {
        const std::size_t a = text.find('<', p);
        if (a == std::string::npos) return false;
        const std::size_t b = text.find('>', a + 1);
        if (b == std::string::npos) return false;
        out = text.substr(a + 1, b - a - 1);
        p = b + 1;
        return true;
    };

    std::size_t pos = 0;
    while ((pos = text.find("beginbfchar", pos)) != std::string::npos) {
        const std::size_t end = text.find("endbfchar", pos);
        if (end == std::string::npos) break;
        std::size_t p = pos + 11;
        std::string src, dst;
        while (p < end && cmap.size() < 65536u && next_hex(p, src) && p <= end && next_hex(p, dst)) {
            if (src.size() >= 4) code_bytes = 2;
            cmap[parse_hex_u32(src)] = utf16be_hex_to_utf8(dst);
        }
        pos = end + 9;
    }

    pos = 0;
    while ((pos = text.find("beginbfrange", pos)) != std::string::npos) {
        const std::size_t end = text.find("endbfrange", pos);
        if (end == std::string::npos) break;
        std::size_t p = pos + 12;
        std::string lo_s, hi_s;
        while (p < end && next_hex(p, lo_s) && p <= end && next_hex(p, hi_s)) {
            const std::uint32_t lo = parse_hex_u32(lo_s);
            const std::uint32_t hi = parse_hex_u32(hi_s);
            if (lo_s.size() >= 4) code_bytes = 2;
            while (p < end && std::isspace(static_cast<unsigned char>(text[p]))) ++p;
            if (hi < lo || cmap.size() >= 65536u) {
                if (p < end && text[p] == '[') {
                    const std::size_t arr_end = text.find(']', p);
                    if (arr_end == std::string::npos) break;
                    p = arr_end + 1;
                } else {
                    std::string skip_d;
                    if (!next_hex(p, skip_d)) break;
                }
                continue;
            }
            if (p < end && text[p] == '[') {
                const std::size_t arr_end = text.find(']', p);
                if (arr_end == std::string::npos) break;
                std::size_t ap = p + 1;
                std::string d;
                for (std::uint32_t c = lo; c <= hi && ap < arr_end && cmap.size() < 65536u && next_hex(ap, d); ++c) {
                    cmap[c] = utf16be_hex_to_utf8(d);
                }
                p = arr_end + 1;
            } else {
                std::string d_s;
                if (!next_hex(p, d_s)) break;
                const std::uint32_t base = parse_hex_u32(d_s);
                const std::uint32_t span = std::min<std::uint32_t>(hi - lo, 4096u);
                for (std::uint32_t off = 0; off <= span && cmap.size() < 65536u; ++off) {
                    std::string u;
                    append_utf8_cp(u, base + off);
                    cmap[lo + off] = std::move(u);
                }
            }
        }
        pos = end + 10;
    }
}

void extract_bt_et(const std::string& content,
                   const std::unordered_map<std::uint32_t, std::string>& cmap,
                   int code_bytes,
                   std::string& out) {
    std::size_t pos = 0;
    while ((pos = content.find("BT", pos)) != std::string::npos) {
        const bool ok_l = (pos == 0) || !std::isalpha(static_cast<unsigned char>(content[pos - 1]));
        const bool ok_r = (pos + 2 >= content.size()) || !std::isalpha(static_cast<unsigned char>(content[pos + 2]));
        if (!ok_l || !ok_r) { pos += 2; continue; }
        const std::size_t end = content.find("ET", pos + 2);
        if (end == std::string::npos) break;
        std::size_t p = pos + 2;
        while (p < end) {
            const char c = content[p];
            if (c == '(') {
                const std::string t = decode_pdf_literal(content, p);
                if (!t.empty()) out.append(t);
            } else if (c == '<' && (p + 1 >= end || content[p + 1] != '<')) {
                const std::size_t cl = content.find('>', p + 1);
                if (cl == std::string::npos || cl > end) break;
                const std::string t = decode_pdf_hex(content.substr(p + 1, cl - p - 1), cmap, code_bytes);
                if (!t.empty()) out.append(t);
                p = cl + 1;
            } else if (c == 'T' && p + 1 < end && (content[p + 1] == 'd' || content[p + 1] == 'D' || content[p + 1] == '*')) {
                if (!out.empty() && out.back() != '\n' && out.back() != ' ') out.push_back(' ');
                p += 2;
            } else if (c == '\'') {
                if (!out.empty() && out.back() != '\n') out.push_back('\n');
                ++p;
            } else if (c == ']') {
                ++p;
            } else if (c == '-' && p + 1 < end && std::isdigit(static_cast<unsigned char>(content[p + 1]))) {
                ++p;
                int val = 0;
                while (p < end && std::isdigit(static_cast<unsigned char>(content[p]))) {
                    if (val < 1000000) val = val * 10 + (content[p] - '0');
                    ++p;
                }
                if (val >= 120 && !out.empty() && out.back() != ' ' && out.back() != '\n') out.push_back(' ');
            } else {
                ++p;
            }
        }
        if (!out.empty() && out.back() != '\n') out.push_back('\n');
        pos = end + 2;
    }
}

std::string read_file_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return {};
    const auto sz = in.tellg();
    if (sz <= 0 || sz > 64LL * 1024LL * 1024LL) return {};
    std::string data(static_cast<std::size_t>(sz), '\0');
    in.seekg(0);
    in.read(data.data(), sz);
    return data;
}

}

std::vector<ZipEntry> zip_list_entries(const std::uint8_t* data, std::size_t len) {
    std::vector<ZipEntry> entries;
    if (len < 22) return entries;
    const std::size_t max_back = std::min<std::size_t>(len, 65557u);
    std::size_t eocd = std::string::npos;
    for (std::size_t off = 22; off <= max_back; ++off) {
        const std::size_t i = len - off;
        if (rd32(data + i) == 0x06054B50u) {
            eocd = i;
            break;
        }
    }
    if (eocd == std::string::npos) return entries;
    const std::uint16_t count = rd16(data + eocd + 10);
    const std::size_t cd_off = rd32(data + eocd + 16);
    std::size_t p = cd_off;
    entries.reserve(count);
    for (std::uint16_t i = 0; i < count && p <= len && len - p >= 46u; ++i) {
        if (rd32(data + p) != 0x02014B50u) break;
        ZipEntry e;
        e.method = rd16(data + p + 10);
        e.crc32 = rd32(data + p + 16);
        e.comp_size = rd32(data + p + 20);
        e.uncomp_size = rd32(data + p + 24);
        const std::uint16_t name_len = rd16(data + p + 28);
        const std::uint16_t extra_len = rd16(data + p + 30);
        const std::uint16_t comm_len = rd16(data + p + 32);
        e.local_offset = rd32(data + p + 42);
        if (name_len > len - p - 46u) break;
        e.name.assign(reinterpret_cast<const char*>(data + p + 46), name_len);
        entries.push_back(std::move(e));
        const std::size_t step = 46u + name_len + extra_len + comm_len;
        if (step > len - p) break;
        p += step;
    }
    return entries;
}

bool zip_extract_entry(const std::uint8_t* data, std::size_t len,
                       const ZipEntry& entry, std::vector<std::uint8_t>& out, std::string* err) {
    out.clear();
    const std::size_t loff = entry.local_offset;
    if (loff > len || len - loff < 30u) {
        if (err) *err = "invalid ZIP local header offset";
        return false;
    }
    const std::uint8_t* lh = data + loff;
    if (rd32(lh) != 0x04034B50u) {
        if (err) *err = "invalid ZIP local header signature";
        return false;
    }
    const std::size_t name_len = rd16(lh + 26);
    const std::size_t extra_len = rd16(lh + 28);
    if (len - loff - 30u < name_len + extra_len) {
        if (err) *err = "truncated ZIP local header";
        return false;
    }
    const std::size_t pay_off = loff + 30u + name_len + extra_len;
    if (entry.comp_size > len - pay_off) {
        if (err) *err = "truncated ZIP entry payload";
        return false;
    }
    if (entry.method == 0) {
        out.assign(data + pay_off, data + pay_off + entry.comp_size);
    } else if (entry.method == 8) {
        if (!deflate_inflate(data + pay_off, entry.comp_size, out, 32u * 1024u * 1024u, err)) {
            return false;
        }
    } else {
        if (err) *err = "unsupported ZIP compression method";
        return false;
    }
    if (entry.crc32 != 0 && crc32_ieee(out.data(), out.size()) != entry.crc32) {
        if (err) *err = "ZIP entry CRC-32 mismatch";
        return false;
    }
    return true;
}

std::vector<std::uint8_t> zip_build_archive(
    const std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& files, bool compress) {
    std::vector<std::uint8_t> out;
    struct Rec {
        std::string name;
        std::uint16_t method;
        std::uint32_t crc, csz, usz, off;
    };
    std::vector<Rec> recs;
    recs.reserve(files.size());
    for (const auto& [name, content] : files) {
        const std::uint32_t crc = crc32_ieee(content.data(), content.size());
        std::vector<std::uint8_t> payload = compress
            ? deflate_compress_fixed(content.data(), content.size())
            : content;
        const std::uint16_t method = compress ? 8u : 0u;
        const std::uint32_t off = static_cast<std::uint32_t>(out.size());
        wr32(out, 0x04034B50u);
        wr16(out, 20u);
        wr16(out, 0u);
        wr16(out, method);
        wr16(out, 0u); wr16(out, 0u);
        wr32(out, crc);
        wr32(out, static_cast<std::uint32_t>(payload.size()));
        wr32(out, static_cast<std::uint32_t>(content.size()));
        wr16(out, static_cast<std::uint16_t>(name.size()));
        wr16(out, 0u);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), payload.begin(), payload.end());
        recs.push_back({name, method, crc, static_cast<std::uint32_t>(payload.size()),
                        static_cast<std::uint32_t>(content.size()), off});
    }
    const std::uint32_t cd_off = static_cast<std::uint32_t>(out.size());
    for (const auto& r : recs) {
        wr32(out, 0x02014B50u);
        wr16(out, 20u); wr16(out, 20u);
        wr16(out, 0u);
        wr16(out, r.method);
        wr16(out, 0u); wr16(out, 0u);
        wr32(out, r.crc);
        wr32(out, r.csz);
        wr32(out, r.usz);
        wr16(out, static_cast<std::uint16_t>(r.name.size()));
        wr16(out, 0u); wr16(out, 0u);
        wr16(out, 0u); wr16(out, 0u);
        wr32(out, 0u);
        wr32(out, r.off);
        out.insert(out.end(), r.name.begin(), r.name.end());
    }
    const std::uint32_t cd_sz = static_cast<std::uint32_t>(out.size()) - cd_off;
    wr32(out, 0x06054B50u);
    wr16(out, 0u); wr16(out, 0u);
    wr16(out, static_cast<std::uint16_t>(recs.size()));
    wr16(out, static_cast<std::uint16_t>(recs.size()));
    wr32(out, cd_sz);
    wr32(out, cd_off);
    wr16(out, 0u);
    return out;
}

ExtractedDocument extract_docx_bytes(const std::uint8_t* data, std::size_t len) {
    ExtractedDocument doc;
    doc.ext = "docx";
    const auto entries = zip_list_entries(data, len);
    for (const auto& e : entries) {
        if (e.name == "word/document.xml") {
            std::vector<std::uint8_t> xml;
            if (zip_extract_entry(data, len, e, xml, nullptr)) {
                doc.body = strip_xml_preserve_breaks(
                    std::string(reinterpret_cast<const char*>(xml.data()), xml.size()), false);
                doc.ok = true;
            }
        } else if (e.name == "docProps/core.xml") {
            std::vector<std::uint8_t> xml;
            if (zip_extract_entry(data, len, e, xml, nullptr)) {
                const std::string s(reinterpret_cast<const char*>(xml.data()), xml.size());
                const std::size_t a = s.find("<dc:title>");
                const std::size_t b = s.find("</dc:title>");
                if (a != std::string::npos && b != std::string::npos && b > a + 10) {
                    doc.title = decode_xml_entities(s.substr(a + 10, b - a - 10));
                }
            }
        }
    }
    return doc;
}

ExtractedDocument extract_odt_bytes(const std::uint8_t* data, std::size_t len) {
    ExtractedDocument doc;
    doc.ext = "odt";
    const auto entries = zip_list_entries(data, len);
    for (const auto& e : entries) {
        if (e.name == "content.xml") {
            std::vector<std::uint8_t> xml;
            if (zip_extract_entry(data, len, e, xml, nullptr)) {
                doc.body = strip_xml_preserve_breaks(
                    std::string(reinterpret_cast<const char*>(xml.data()), xml.size()), false);
                doc.ok = true;
            }
        }
    }
    return doc;
}

ExtractedDocument extract_epub_bytes(const std::uint8_t* data, std::size_t len) {
    ExtractedDocument doc;
    doc.ext = "epub";
    constexpr std::size_t kMaxTotalBytes = 32u * 1024u * 1024u;
    std::size_t total_bytes = 0;
    const auto entries = zip_list_entries(data, len);
    for (const auto& e : entries) {
        if (total_bytes >= kMaxTotalBytes) break;
        const std::string nl = to_lower_ascii(e.name);
        if (nl.ends_with(".xhtml") || nl.ends_with(".html") || nl.ends_with(".htm")) {
            std::vector<std::uint8_t> html;
            if (zip_extract_entry(data, len, e, html, nullptr)) {
                const auto part = extract_html_text(
                    std::string(reinterpret_cast<const char*>(html.data()), html.size()), {});
                if (!part.body.empty()) {
                    const std::size_t room = kMaxTotalBytes - total_bytes;
                    const std::size_t take = std::min(room, part.body.size());
                    if (!doc.body.empty() && take > 0) doc.body.push_back('\n');
                    doc.body.append(part.body, 0, take);
                    total_bytes += take;
                }
                if (doc.title.empty() && !part.title.empty()) doc.title = part.title;
                if (!part.headings.empty() && doc.headings.size() < 65536u) {
                    doc.headings.append(part.headings);
                    doc.headings.push_back(' ');
                }
                doc.ok = true;
            }
        }
    }
    return doc;
}

ExtractedDocument extract_pdf_bytes(const std::uint8_t* data, std::size_t len) {
    ExtractedDocument doc;
    doc.ext = "pdf";
    const std::string pdf(reinterpret_cast<const char*>(data), len);
    if (pdf.find("%PDF-") == std::string::npos) return doc;

    std::vector<std::string> streams;
    std::unordered_map<std::uint32_t, std::string> cmap;
    int code_bytes = 1;

    constexpr std::size_t kMaxTotalBytes = 32u * 1024u * 1024u;
    std::size_t total_decoded = 0;
    std::size_t pos = 0;
    while ((pos = pdf.find("stream", pos)) != std::string::npos) {
        if (total_decoded >= kMaxTotalBytes) break;
        if (pos > 0 && std::isalpha(static_cast<unsigned char>(pdf[pos - 1]))) {
            pos += 6;
            continue;
        }
        std::size_t start = pos + 6;
        if (start < pdf.size() && pdf[start] == '\r' && start + 1 < pdf.size() && pdf[start + 1] == '\n') {
            start += 2;
        } else if (start < pdf.size() && (pdf[start] == '\n' || pdf[start] == '\r')) {
            start += 1;
        } else {
            pos += 6;
            continue;
        }
        const std::size_t end = pdf.find("endstream", start);
        if (end == std::string::npos) break;
        std::size_t slen = end - start;
        while (slen > 0 && (pdf[start + slen - 1] == '\n' || pdf[start + slen - 1] == '\r')) --slen;

        const std::size_t dict_start = (pos > 512) ? pos - 512 : 0;
        const std::string dict = pdf.substr(dict_start, pos - dict_start);
        const bool is_flate = dict.find("/FlateDecode") != std::string::npos;
        const std::size_t budget = std::min<std::size_t>(16u * 1024u * 1024u, kMaxTotalBytes - total_decoded);
        std::string decoded;
        if (is_flate) {
            std::vector<std::uint8_t> infl;
            if (zlib_inflate(reinterpret_cast<const std::uint8_t*>(pdf.data() + start), slen, infl, budget)) {
                decoded.assign(reinterpret_cast<const char*>(infl.data()), infl.size());
            } else if (deflate_inflate(reinterpret_cast<const std::uint8_t*>(pdf.data() + start), slen, infl, budget)) {
                decoded.assign(reinterpret_cast<const char*>(infl.data()), infl.size());
            }
        } else if (slen <= budget) {
            decoded = pdf.substr(start, slen);
        }
        if (!decoded.empty()) {
            total_decoded += decoded.size();
            if (decoded.find("beginbfchar") != std::string::npos ||
                decoded.find("beginbfrange") != std::string::npos) {
                parse_tounicode_cmap(decoded, cmap, code_bytes);
            } else if (decoded.find("BT") != std::string::npos && decoded.find("ET") != std::string::npos) {
                streams.push_back(std::move(decoded));
            }
        }
        pos = end + 9;
    }

    for (const auto& s : streams) {
        if (doc.body.size() >= kMaxTotalBytes) break;
        extract_bt_et(s, cmap, code_bytes, doc.body);
    }
    doc.ok = !doc.body.empty();
    return doc;
}

ExtractedDocument extract_markdown_text(const std::string& text, const std::string& fallback_title) {
    ExtractedDocument doc;
    doc.ext = "md";
    doc.title = fallback_title;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t nl = text.find('\n', i);
        const std::string line = (nl == std::string::npos) ? text.substr(i) : text.substr(i, nl - i);
        if (line.starts_with("# ")) {
            const std::string h = line.substr(2);
            if (doc.title == fallback_title || doc.title.empty()) doc.title = h;
            doc.headings.append(h);
            doc.headings.push_back('\n');
        } else if (line.starts_with("## ") || line.starts_with("### ")) {
            const std::size_t off = line.find(' ') + 1;
            doc.headings.append(line.substr(off));
            doc.headings.push_back('\n');
        }
        doc.body.append(line);
        doc.body.push_back('\n');
        if (nl == std::string::npos) break;
        i = nl + 1;
    }
    doc.ok = true;
    return doc;
}

ExtractedDocument extract_html_text(const std::string& text, const std::string& fallback_title) {
    ExtractedDocument doc;
    doc.ext = "html";
    doc.title = fallback_title;
    const std::string low = to_lower_ascii(text);
    const std::size_t ta = low.find("<title");
    if (ta != std::string::npos) {
        const std::size_t gt = low.find('>', ta);
        const std::size_t tb = low.find("</title>", gt == std::string::npos ? ta : gt);
        if (gt != std::string::npos && tb != std::string::npos && tb > gt + 1) {
            doc.title = decode_xml_entities(text.substr(gt + 1, tb - gt - 1));
        }
    }
    doc.body = strip_xml_preserve_breaks(text, true);
    doc.ok = true;
    return doc;
}

ExtractedDocument extract_document_file(const std::string& path) {
    namespace fs = std::filesystem;
    const fs::path p(path);
    std::string ext = p.extension().string();
    if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
    ext = to_lower_ascii(ext);
    const std::string stem = p.stem().string();
    const std::string bytes = read_file_bytes(path);
    if (bytes.empty()) {
        ExtractedDocument bad;
        bad.ext = ext;
        return bad;
    }

    const auto* u8 = reinterpret_cast<const std::uint8_t*>(bytes.data());
    ExtractedDocument doc;
    if (ext == "docx") doc = extract_docx_bytes(u8, bytes.size());
    else if (ext == "odt") doc = extract_odt_bytes(u8, bytes.size());
    else if (ext == "epub") doc = extract_epub_bytes(u8, bytes.size());
    else if (ext == "pdf") doc = extract_pdf_bytes(u8, bytes.size());
    else if (ext == "md" || ext == "markdown") doc = extract_markdown_text(bytes, stem);
    else if (ext == "html" || ext == "htm" || ext == "xhtml") doc = extract_html_text(bytes, stem);
    else {
        doc.title = stem;
        doc.body = bytes;
        doc.ok = true;
    }
    doc.ext = ext;
    if (doc.title.empty()) doc.title = stem;
    return doc;
}

}
