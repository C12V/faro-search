#include "faro/deflate.hpp"
#include "faro/crc.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace faro {

namespace {

constexpr int kMaxBits = 15;

constexpr std::array<std::uint16_t, 29> kLenBase = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
constexpr std::array<std::uint8_t, 29> kLenExtra = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
constexpr std::array<std::uint16_t, 30> kDistBase = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
constexpr std::array<std::uint8_t, 30> kDistExtra = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
constexpr std::array<std::uint8_t, 19> kClenOrder = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

struct BitReader {
    const std::uint8_t* data = nullptr;
    std::size_t len = 0;
    std::size_t pos = 0;
    std::uint64_t buf = 0;
    int bits = 0;

    bool ensure(int n) noexcept {
        while (bits < n && pos < len) {
            buf |= static_cast<std::uint64_t>(data[pos++]) << bits;
            bits += 8;
        }
        return bits >= n;
    }

    bool read(int n, std::uint32_t& out) noexcept {
        if (n == 0) { out = 0; return true; }
        if (!ensure(n)) return false;
        out = static_cast<std::uint32_t>(buf & ((1ULL << n) - 1ULL));
        buf >>= n;
        bits -= n;
        return true;
    }

    void align_byte() noexcept {
        const int drop = bits & 7;
        buf >>= drop;
        bits -= drop;
    }

    bool read_bytes_aligned(std::uint8_t* dst, std::size_t n) noexcept {
        align_byte();
        std::size_t i = 0;
        while (i < n && bits >= 8) {
            dst[i++] = static_cast<std::uint8_t>(buf & 0xFFu);
            buf >>= 8;
            bits -= 8;
        }
        if (i < n) {
            const std::size_t rem = n - i;
            if (pos + rem > len) return false;
            std::memcpy(dst + i, data + pos, rem);
            pos += rem;
        }
        return true;
    }
};

struct BitWriter {
    std::vector<std::uint8_t> out;
    std::uint64_t buf = 0;
    int bits = 0;

    void write(std::uint32_t val, int n) {
        buf |= static_cast<std::uint64_t>(val) << bits;
        bits += n;
        while (bits >= 8) {
            out.push_back(static_cast<std::uint8_t>(buf & 0xFFu));
            buf >>= 8;
            bits -= 8;
        }
    }

    void write_rev(std::uint32_t code, int len) {
        std::uint32_t rev = 0;
        for (int i = 0; i < len; ++i) {
            rev = (rev << 1) | ((code >> i) & 1u);
        }
        write(rev, len);
    }

    void align_byte() {
        if (bits > 0) {
            out.push_back(static_cast<std::uint8_t>(buf & 0xFFu));
            buf = 0;
            bits = 0;
        }
    }
};

struct HuffTable {
    std::array<int, kMaxBits + 1> count{};
    std::vector<std::uint16_t> symbols;

    bool build(const std::uint8_t* lengths, std::size_t n) {
        count.fill(0);
        for (std::size_t i = 0; i < n; ++i) {
            if (lengths[i] > kMaxBits) return false;
            count[lengths[i]]++;
        }
        if (count[0] == static_cast<int>(n)) {
            symbols.clear();
            return true;
        }
        int left = 1;
        for (int b = 1; b <= kMaxBits; ++b) {
            left <<= 1;
            left -= count[b];
            if (left < 0) return false;
        }
        std::array<int, kMaxBits + 1> offs{};
        for (int b = 1; b < kMaxBits; ++b) {
            offs[b + 1] = offs[b] + count[b];
        }
        symbols.assign(n, 0);
        for (std::size_t s = 0; s < n; ++s) {
            if (lengths[s] != 0) {
                symbols[static_cast<std::size_t>(offs[lengths[s]]++)] = static_cast<std::uint16_t>(s);
            }
        }
        return true;
    }

    bool decode(BitReader& br, std::uint32_t& sym) const noexcept {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            std::uint32_t bit = 0;
            if (!br.read(1, bit)) return false;
            code |= static_cast<int>(bit);
            const int cnt = count[len];
            if (code - cnt < first) {
                const std::size_t si = static_cast<std::size_t>(index + (code - first));
                if (si >= symbols.size()) return false;
                sym = symbols[si];
                return true;
            }
            index += cnt;
            first += cnt;
            first <<= 1;
            code <<= 1;
        }
        return false;
    }
};

const HuffTable& fixed_litlen_table() {
    static HuffTable t = []() {
        std::array<std::uint8_t, 288> l{};
        for (int i = 0; i <= 143; ++i) l[i] = 8;
        for (int i = 144; i <= 255; ++i) l[i] = 9;
        for (int i = 256; i <= 279; ++i) l[i] = 7;
        for (int i = 280; i <= 287; ++i) l[i] = 8;
        HuffTable tbl;
        tbl.build(l.data(), l.size());
        return tbl;
    }();
    return t;
}

const HuffTable& fixed_dist_table() {
    static HuffTable t = []() {
        std::array<std::uint8_t, 32> l{};
        l.fill(5);
        HuffTable tbl;
        tbl.build(l.data(), l.size());
        return tbl;
    }();
    return t;
}

bool decode_huff_block(BitReader& br, const HuffTable& ll, const HuffTable& dt,
                       std::vector<std::uint8_t>& out, std::size_t max_out, std::string* err) {
    while (true) {
        std::uint32_t sym = 0;
        if (!ll.decode(br, sym)) {
            if (err) *err = "invalid Huffman literal/length symbol";
            return false;
        }
        if (sym < 256) {
            if (out.size() >= max_out) {
                if (err) *err = "decompressed output exceeds limit";
                return false;
            }
            out.push_back(static_cast<std::uint8_t>(sym));
        } else if (sym == 256) {
            return true;
        } else if (sym <= 285) {
            const std::size_t li = sym - 257;
            std::uint32_t extra = 0;
            if (!br.read(kLenExtra[li], extra)) {
                if (err) *err = "truncated length extra bits";
                return false;
            }
            const std::size_t length = kLenBase[li] + extra;
            std::uint32_t dsym = 0;
            if (!dt.decode(br, dsym) || dsym >= 30) {
                if (err) *err = "invalid distance symbol";
                return false;
            }
            std::uint32_t dextra = 0;
            if (!br.read(kDistExtra[dsym], dextra)) {
                if (err) *err = "truncated distance extra bits";
                return false;
            }
            const std::size_t dist = kDistBase[dsym] + dextra;
            if (dist == 0 || dist > out.size()) {
                if (err) *err = "back-reference distance out of bounds";
                return false;
            }
            if (out.size() + length > max_out) {
                if (err) *err = "decompressed output exceeds limit";
                return false;
            }
            for (std::size_t k = 0; k < length; ++k) {
                const std::uint8_t b = out[out.size() - dist];
                out.push_back(b);
            }
        } else {
            if (err) *err = "reserved literal/length symbol";
            return false;
        }
    }
}

bool decode_dynamic_tables(BitReader& br, HuffTable& ll, HuffTable& dt, std::string* err) {
    std::uint32_t hlit_r = 0, hdist_r = 0, hclen_r = 0;
    if (!br.read(5, hlit_r) || !br.read(5, hdist_r) || !br.read(4, hclen_r)) {
        if (err) *err = "truncated dynamic Huffman header";
        return false;
    }
    const std::size_t hlit = hlit_r + 257;
    const std::size_t hdist = hdist_r + 1;
    const std::size_t hclen = hclen_r + 4;
    if (hlit > 286 || hdist > 30) {
        if (err) *err = "dynamic Huffman alphabet too large";
        return false;
    }
    std::array<std::uint8_t, 19> cl_lens{};
    for (std::size_t i = 0; i < hclen; ++i) {
        std::uint32_t v = 0;
        if (!br.read(3, v)) {
            if (err) *err = "truncated code-length alphabet";
            return false;
        }
        cl_lens[kClenOrder[i]] = static_cast<std::uint8_t>(v);
    }
    HuffTable cl_tbl;
    if (!cl_tbl.build(cl_lens.data(), cl_lens.size())) {
        if (err) *err = "invalid code-length Huffman tree";
        return false;
    }
    std::vector<std::uint8_t> lens(hlit + hdist, 0);
    std::size_t idx = 0;
    while (idx < lens.size()) {
        std::uint32_t sym = 0;
        if (!cl_tbl.decode(br, sym)) {
            if (err) *err = "invalid dynamic code-length symbol";
            return false;
        }
        if (sym < 16) {
            lens[idx++] = static_cast<std::uint8_t>(sym);
        } else if (sym == 16) {
            std::uint32_t rep = 0;
            if (idx == 0 || !br.read(2, rep)) {
                if (err) *err = "invalid repeat-last code length";
                return false;
            }
            const std::uint8_t prev = lens[idx - 1];
            const std::size_t count = 3 + rep;
            if (idx + count > lens.size()) return false;
            for (std::size_t k = 0; k < count; ++k) lens[idx++] = prev;
        } else if (sym == 17) {
            std::uint32_t rep = 0;
            if (!br.read(3, rep)) return false;
            const std::size_t count = 3 + rep;
            if (idx + count > lens.size()) return false;
            idx += count;
        } else if (sym == 18) {
            std::uint32_t rep = 0;
            if (!br.read(7, rep)) return false;
            const std::size_t count = 11 + rep;
            if (idx + count > lens.size()) return false;
            idx += count;
        } else {
            return false;
        }
    }
    if (!ll.build(lens.data(), hlit) || !dt.build(lens.data() + hlit, hdist)) {
        if (err) *err = "invalid dynamic Huffman trees";
        return false;
    }
    return true;
}

void write_fixed_lit(BitWriter& bw, std::uint32_t sym) {
    if (sym <= 143) {
        bw.write_rev(0x30u + sym, 8);
    } else if (sym <= 255) {
        bw.write_rev(0x190u + (sym - 144), 9);
    } else if (sym <= 279) {
        bw.write_rev(sym - 256, 7);
    } else {
        bw.write_rev(0xC0u + (sym - 280), 8);
    }
}

void write_fixed_match(BitWriter& bw, std::size_t len, std::size_t dist) {
    std::size_t li = 28;
    for (std::size_t i = 0; i < 29; ++i) {
        const std::size_t hi = kLenBase[i] + ((1u << kLenExtra[i]) - 1u);
        if (len >= kLenBase[i] && len <= hi) { li = i; break; }
    }
    write_fixed_lit(bw, static_cast<std::uint32_t>(257 + li));
    if (kLenExtra[li] > 0) {
        bw.write(static_cast<std::uint32_t>(len - kLenBase[li]), kLenExtra[li]);
    }
    std::size_t di = 29;
    for (std::size_t i = 0; i < 30; ++i) {
        const std::size_t hi = kDistBase[i] + ((1u << kDistExtra[i]) - 1u);
        if (dist >= kDistBase[i] && dist <= hi) { di = i; break; }
    }
    bw.write_rev(static_cast<std::uint32_t>(di), 5);
    if (kDistExtra[di] > 0) {
        bw.write(static_cast<std::uint32_t>(dist - kDistBase[di]), kDistExtra[di]);
    }
}

bool deflate_inflate_ex(const std::uint8_t* src, std::size_t src_len,
                        std::vector<std::uint8_t>& out, std::size_t max_out,
                        std::size_t* consumed, std::string* err) {
    out.clear();
    BitReader br{src, src_len, 0, 0, 0};
    std::uint32_t bfinal = 0;
    do {
        std::uint32_t btype = 0;
        if (!br.read(1, bfinal) || !br.read(2, btype)) {
            if (err) *err = "truncated deflate block header";
            return false;
        }
        if (btype == 0) {
            std::uint8_t hdr[4]{};
            if (!br.read_bytes_aligned(hdr, 4)) {
                if (err) *err = "truncated stored block header";
                return false;
            }
            const std::uint16_t len = static_cast<std::uint16_t>(hdr[0] | (hdr[1] << 8));
            const std::uint16_t nlen = static_cast<std::uint16_t>(hdr[2] | (hdr[3] << 8));
            if (static_cast<std::uint16_t>(len ^ 0xFFFFu) != nlen) {
                if (err) *err = "stored block length check failed";
                return false;
            }
            if (out.size() + len > max_out) {
                if (err) *err = "decompressed output exceeds limit";
                return false;
            }
            const std::size_t old_sz = out.size();
            out.resize(old_sz + len);
            if (!br.read_bytes_aligned(out.data() + old_sz, len)) {
                if (err) *err = "truncated stored block payload";
                return false;
            }
        } else if (btype == 1) {
            if (!decode_huff_block(br, fixed_litlen_table(), fixed_dist_table(), out, max_out, err)) {
                return false;
            }
        } else if (btype == 2) {
            HuffTable ll, dt;
            if (!decode_dynamic_tables(br, ll, dt, err) ||
                !decode_huff_block(br, ll, dt, out, max_out, err)) {
                return false;
            }
        } else {
            if (err) *err = "reserved deflate block type";
            return false;
        }
    } while (!bfinal);
    if (consumed) {
        br.align_byte();
        *consumed = br.pos - static_cast<std::size_t>(br.bits / 8);
    }
    return true;
}

}

bool deflate_inflate(const std::uint8_t* src, std::size_t src_len,
                     std::vector<std::uint8_t>& out, std::size_t max_out, std::string* err) {
    return deflate_inflate_ex(src, src_len, out, max_out, nullptr, err);
}

bool zlib_inflate(const std::uint8_t* src, std::size_t src_len,
                  std::vector<std::uint8_t>& out, std::size_t max_out, std::string* err) {
    if (src_len < 6) {
        if (err) *err = "zlib stream too short";
        return false;
    }
    const std::uint8_t cmf = src[0];
    const std::uint8_t flg = src[1];
    if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u) {
        if (err) *err = "unsupported zlib compression method/window";
        return false;
    }
    if (((static_cast<std::uint32_t>(cmf) << 8) | flg) % 31u != 0u) {
        if (err) *err = "invalid zlib header checksum";
        return false;
    }
    if ((flg & 0x20u) != 0u) {
        if (err) *err = "preset zlib dictionary not supported";
        return false;
    }
    std::size_t consumed = 0;
    if (!deflate_inflate_ex(src + 2, src_len - 2, out, max_out, &consumed, err)) {
        return false;
    }
    if (2u + consumed + 4u > src_len) {
        if (err) *err = "truncated zlib Adler-32 trailer";
        return false;
    }
    const std::size_t t = 2u + consumed;
    const std::uint32_t expected =
        (static_cast<std::uint32_t>(src[t]) << 24) |
        (static_cast<std::uint32_t>(src[t + 1]) << 16) |
        (static_cast<std::uint32_t>(src[t + 2]) << 8) |
        static_cast<std::uint32_t>(src[t + 3]);
    if (adler32(out.data(), out.size()) != expected) {
        if (err) *err = "zlib Adler-32 checksum mismatch";
        return false;
    }
    return true;
}

std::vector<std::uint8_t> deflate_compress_stored(const std::uint8_t* src, std::size_t src_len) {
    std::vector<std::uint8_t> out;
    if (src_len == 0) {
        out.insert(out.end(), {0x01u, 0x00u, 0x00u, 0xFFu, 0xFFu});
        return out;
    }
    std::size_t pos = 0;
    while (pos < src_len) {
        const std::size_t chunk = std::min<std::size_t>(65535u, src_len - pos);
        const bool last = (pos + chunk == src_len);
        const std::uint16_t len = static_cast<std::uint16_t>(chunk);
        const std::uint16_t nlen = static_cast<std::uint16_t>(~len);
        out.push_back(last ? 0x01u : 0x00u);
        out.push_back(static_cast<std::uint8_t>(len & 0xFFu));
        out.push_back(static_cast<std::uint8_t>(len >> 8));
        out.push_back(static_cast<std::uint8_t>(nlen & 0xFFu));
        out.push_back(static_cast<std::uint8_t>(nlen >> 8));
        out.insert(out.end(), src + pos, src + pos + chunk);
        pos += chunk;
    }
    return out;
}

std::vector<std::uint8_t> deflate_compress_fixed(const std::uint8_t* src, std::size_t src_len) {
    BitWriter bw;
    bw.write(1u, 1);
    bw.write(1u, 2);

    std::vector<int> head(4096, -1);
    auto hash3 = [&](std::size_t p) noexcept -> std::size_t {
        const std::uint32_t v = static_cast<std::uint32_t>(src[p]) |
                                (static_cast<std::uint32_t>(src[p + 1]) << 8) |
                                (static_cast<std::uint32_t>(src[p + 2]) << 16);
        return ((v * 2654435761u) >> 20) & 0xFFFu;
    };

    std::size_t pos = 0;
    while (pos < src_len) {
        std::size_t best_len = 0;
        std::size_t best_dist = 0;
        if (pos + 3 <= src_len) {
            const std::size_t h = hash3(pos);
            const int prev = head[h];
            head[h] = static_cast<int>(pos);
            if (prev >= 0 && pos - static_cast<std::size_t>(prev) <= 32768u) {
                const std::size_t p = static_cast<std::size_t>(prev);
                const std::size_t max_l = std::min<std::size_t>(258u, src_len - pos);
                std::size_t l = 0;
                while (l < max_l && src[p + l] == src[pos + l]) ++l;
                if (l >= 3) {
                    best_len = l;
                    best_dist = pos - p;
                }
            }
        }
        if (best_len >= 3) {
            write_fixed_match(bw, best_len, best_dist);
            for (std::size_t k = 1; k < best_len && pos + k + 3 <= src_len; ++k) {
                head[hash3(pos + k)] = static_cast<int>(pos + k);
            }
            pos += best_len;
        } else {
            write_fixed_lit(bw, src[pos++]);
        }
    }
    write_fixed_lit(bw, 256u);
    bw.align_byte();
    return std::move(bw.out);
}

std::vector<std::uint8_t> zlib_compress_fixed(const std::uint8_t* src, std::size_t src_len) {
    const auto def = deflate_compress_fixed(src, src_len);
    std::vector<std::uint8_t> out(def.size() + 6u);
    out[0] = 0x78u;
    out[1] = 0x9Cu;
    std::memcpy(out.data() + 2, def.data(), def.size());
    const std::uint32_t ad = adler32(src, src_len);
    const std::size_t t = def.size() + 2u;
    out[t + 0] = static_cast<std::uint8_t>((ad >> 24) & 0xFFu);
    out[t + 1] = static_cast<std::uint8_t>((ad >> 16) & 0xFFu);
    out[t + 2] = static_cast<std::uint8_t>((ad >> 8) & 0xFFu);
    out[t + 3] = static_cast<std::uint8_t>(ad & 0xFFu);
    return out;
}

}
