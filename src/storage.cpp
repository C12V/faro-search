#include "faro/storage.hpp"
#include "faro/crc.hpp"

#include <cmath>
#include <cstring>
#include <fstream>
#include <vector>

namespace faro {

namespace {

constexpr char kMagic[8] = {'F', 'A', 'R', 'O', 'I', 'D', 'X', '1'};

void wr_u8(std::vector<std::uint8_t>& b, std::uint8_t v) { b.push_back(v); }
void wr_u32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    const std::size_t p = b.size();
    b.resize(p + 4);
    std::memcpy(b.data() + p, &v, 4);
}
void wr_u64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    const std::size_t p = b.size();
    b.resize(p + 8);
    std::memcpy(b.data() + p, &v, 8);
}
void wr_f32(std::vector<std::uint8_t>& b, float v) {
    const std::size_t p = b.size();
    b.resize(p + 4);
    std::memcpy(b.data() + p, &v, 4);
}
void wr_bytes(std::vector<std::uint8_t>& b, const void* ptr, std::size_t n) {
    wr_u32(b, static_cast<std::uint32_t>(n));
    if (n > 0) {
        const auto* u8 = static_cast<const std::uint8_t*>(ptr);
        b.insert(b.end(), u8, u8 + n);
    }
}
void wr_str(std::vector<std::uint8_t>& b, const std::string& s) {
    wr_bytes(b, s.data(), s.size());
}

struct Reader {
    const std::uint8_t* data = nullptr;
    std::size_t len = 0;
    std::size_t pos = 0;

    std::size_t remaining() const noexcept { return pos <= len ? (len - pos) : 0u; }
    bool need(std::size_t n) const noexcept { return pos <= len && n <= len - pos; }
    bool rd_u8(std::uint8_t& v) noexcept { if (!need(1)) return false; v = data[pos++]; return true; }
    bool rd_u32(std::uint32_t& v) noexcept { if (!need(4)) return false; std::memcpy(&v, data + pos, 4); pos += 4; return true; }
    bool rd_u64(std::uint64_t& v) noexcept { if (!need(8)) return false; std::memcpy(&v, data + pos, 8); pos += 8; return true; }
    bool rd_f32(float& v) noexcept { if (!need(4)) return false; std::memcpy(&v, data + pos, 4); pos += 4; return true; }
    bool rd_bytes(std::vector<std::uint8_t>& out) {
        std::uint32_t n = 0;
        if (!rd_u32(n) || !need(n)) return false;
        out.assign(data + pos, data + pos + n);
        pos += n;
        return true;
    }
    bool rd_str(std::string& out) {
        std::uint32_t n = 0;
        if (!rd_u32(n) || !need(n)) return false;
        out.assign(reinterpret_cast<const char*>(data + pos), n);
        pos += n;
        return true;
    }
};

}

bool save_faro_index(const BmwIndex& idx, const std::string& path, std::string* err) {
    std::vector<std::uint8_t> buf;
    buf.reserve(65536);
    buf.insert(buf.end(), kMagic, kMagic + 8);
    wr_u32(buf, kFaroVersion);
    wr_u32(buf, idx.live_docs());
    wr_f32(buf, idx.avg_doc_len());

    const auto& docs = idx.docs();
    wr_u32(buf, static_cast<std::uint32_t>(docs.size()));
    for (const auto& d : docs) {
        wr_str(buf, d.path);
        wr_str(buf, d.title);
        wr_str(buf, d.ext);
        wr_str(buf, d.preview);
        wr_u64(buf, d.mtime);
        wr_u64(buf, d.file_size);
        wr_u64(buf, d.content_hash);
        wr_u32(buf, d.weighted_len);
        wr_u8(buf, d.tombstone ? 1u : 0u);
    }

    const auto& postings = idx.postings();
    wr_u32(buf, static_cast<std::uint32_t>(postings.size()));
    for (const auto& [term, pl] : postings) {
        wr_str(buf, term);
        wr_u32(buf, pl.df);
        wr_f32(buf, pl.idf);
        wr_f32(buf, pl.term_max_score);
        wr_u32(buf, static_cast<std::uint32_t>(pl.blocks.size()));
        for (const auto& blk : pl.blocks) {
            wr_u32(buf, blk.max_doc_id);
            wr_u32(buf, blk.count);
            wr_f32(buf, blk.block_max_score);
            wr_u32(buf, blk.doc_keys_off);
            wr_u32(buf, blk.doc_keys_len);
            wr_u32(buf, blk.doc_data_off);
            wr_u32(buf, blk.doc_data_len);
            wr_u32(buf, blk.tf_keys_off);
            wr_u32(buf, blk.tf_keys_len);
            wr_u32(buf, blk.tf_data_off);
            wr_u32(buf, blk.tf_data_len);
        }
        wr_bytes(buf, pl.doc_keys.data(), pl.doc_keys.size());
        wr_bytes(buf, pl.doc_data.data(), pl.doc_data.size());
        wr_bytes(buf, pl.tf_keys.data(), pl.tf_keys.size());
        wr_bytes(buf, pl.tf_data.data(), pl.tf_data.size());
    }

    const auto& trigs = idx.trigrams();
    wr_u32(buf, static_cast<std::uint32_t>(trigs.size()));
    for (const auto& [g, ids] : trigs) {
        wr_u32(buf, g);
        wr_u32(buf, static_cast<std::uint32_t>(ids.size()));
        for (std::uint32_t did : ids) wr_u32(buf, did);
    }

    const std::uint32_t crc = crc32_ieee(buf.data(), buf.size());
    wr_u32(buf, crc);

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (err) *err = "failed to open index file for writing";
        return false;
    }
    out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    if (!out) {
        if (err) *err = "failed to write index file";
        return false;
    }
    return true;
}

bool load_faro_index(const std::string& path, BmwIndex& idx, std::string* err) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        if (err) *err = "failed to open index file";
        return false;
    }
    const auto sz = in.tellg();
    if (sz < 24) {
        if (err) *err = "index file truncated";
        return false;
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(buf.data()), sz)) {
        if (err) *err = "failed to read index file";
        return false;
    }

    const std::size_t pay_len = buf.size() - 4;
    std::uint32_t stored_crc = 0;
    std::memcpy(&stored_crc, buf.data() + pay_len, 4);
    if (crc32_ieee(buf.data(), pay_len) != stored_crc) {
        if (err) *err = "index CRC-32 checksum mismatch";
        return false;
    }

    Reader r{buf.data(), pay_len, 0};
    if (!r.need(8) || std::memcmp(r.data, kMagic, 8) != 0) {
        if (err) *err = "invalid .faro magic header";
        return false;
    }
    r.pos += 8;
    std::uint32_t version = 0, live = 0, doc_cnt = 0;
    float avg_dl = 1.0f;
    if (!r.rd_u32(version) || version != kFaroVersion || !r.rd_u32(live) ||
        !r.rd_f32(avg_dl) || !r.rd_u32(doc_cnt) ||
        !std::isfinite(avg_dl) || avg_dl < 0.0f) {
        if (err) *err = "invalid .faro header or version";
        return false;
    }
    if (doc_cnt > r.remaining() / 45u) {
        if (err) *err = "invalid document count exceeds file size";
        return false;
    }

    std::vector<DocMeta> docs(doc_cnt);
    for (std::uint32_t i = 0; i < doc_cnt; ++i) {
        std::uint8_t tomb = 0;
        if (!r.rd_str(docs[i].path) || !r.rd_str(docs[i].title) || !r.rd_str(docs[i].ext) ||
            !r.rd_str(docs[i].preview) || !r.rd_u64(docs[i].mtime) || !r.rd_u64(docs[i].file_size) ||
            !r.rd_u64(docs[i].content_hash) || !r.rd_u32(docs[i].weighted_len) || !r.rd_u8(tomb)) {
            if (err) *err = "corrupted document table";
            return false;
        }
        docs[i].tombstone = (tomb != 0u);
    }

    std::uint32_t vocab_cnt = 0;
    if (!r.rd_u32(vocab_cnt) || vocab_cnt > r.remaining() / 32u) {
        if (err) *err = "corrupted postings count";
        return false;
    }
    std::unordered_map<std::string, PostingList> postings;
    postings.reserve(vocab_cnt);
    for (std::uint32_t i = 0; i < vocab_cnt; ++i) {
        std::string term;
        PostingList pl;
        std::uint32_t bcnt = 0;
        if (!r.rd_str(term) || !r.rd_u32(pl.df) || !r.rd_f32(pl.idf) ||
            !r.rd_f32(pl.term_max_score) || !r.rd_u32(bcnt) ||
            !std::isfinite(pl.idf) || pl.idf < 0.0f ||
            !std::isfinite(pl.term_max_score) || pl.term_max_score < 0.0f ||
            bcnt > r.remaining() / 44u) {
            if (err) *err = "corrupted posting list header";
            return false;
        }
        pl.blocks.resize(bcnt);
        for (std::uint32_t j = 0; j < bcnt; ++j) {
            auto& blk = pl.blocks[j];
            if (!r.rd_u32(blk.max_doc_id) || !r.rd_u32(blk.count) || !r.rd_f32(blk.block_max_score) ||
                !r.rd_u32(blk.doc_keys_off) || !r.rd_u32(blk.doc_keys_len) ||
                !r.rd_u32(blk.doc_data_off) || !r.rd_u32(blk.doc_data_len) ||
                !r.rd_u32(blk.tf_keys_off) || !r.rd_u32(blk.tf_keys_len) ||
                !r.rd_u32(blk.tf_data_off) || !r.rd_u32(blk.tf_data_len)) {
                if (err) *err = "corrupted BMW block header";
                return false;
            }
            const std::uint32_t min_keys = (blk.count + 3u) / 4u;
            if (blk.max_doc_id >= doc_cnt || blk.count == 0 || blk.count > kBmwBlockSize ||
                !std::isfinite(blk.block_max_score) || blk.block_max_score < 0.0f ||
                blk.doc_keys_len < min_keys || blk.tf_keys_len < min_keys) {
                if (err) *err = "BMW block metadata out of range";
                return false;
            }
        }
        if (!r.rd_bytes(pl.doc_keys) || !r.rd_bytes(pl.doc_data) ||
            !r.rd_bytes(pl.tf_keys) || !r.rd_bytes(pl.tf_data)) {
            if (err) *err = "corrupted StreamVByte posting payload";
            return false;
        }
        for (const auto& blk : pl.blocks) {
            const auto fits = [](std::uint32_t off, std::uint32_t len, std::size_t sz) noexcept {
                return static_cast<std::size_t>(off) <= sz &&
                       static_cast<std::size_t>(len) <= sz - static_cast<std::size_t>(off);
            };
            if (!fits(blk.doc_keys_off, blk.doc_keys_len, pl.doc_keys.size()) ||
                !fits(blk.doc_data_off, blk.doc_data_len, pl.doc_data.size()) ||
                !fits(blk.tf_keys_off, blk.tf_keys_len, pl.tf_keys.size()) ||
                !fits(blk.tf_data_off, blk.tf_data_len, pl.tf_data.size())) {
                if (err) *err = "BMW block slice exceeds buffer";
                return false;
            }
        }
        postings.emplace(std::move(term), std::move(pl));
    }

    std::uint32_t trig_cnt = 0;
    if (!r.rd_u32(trig_cnt) || trig_cnt > r.remaining() / 8u) {
        if (err) *err = "corrupted trigram table count";
        return false;
    }
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> trigs;
    trigs.reserve(trig_cnt);
    for (std::uint32_t i = 0; i < trig_cnt; ++i) {
        std::uint32_t g = 0, icnt = 0;
        if (!r.rd_u32(g) || !r.rd_u32(icnt) || !r.need(static_cast<std::size_t>(icnt) * 4u)) {
            if (err) *err = "corrupted trigram entry";
            return false;
        }
        std::vector<std::uint32_t> ids(icnt);
        for (std::uint32_t j = 0; j < icnt; ++j) {
            r.rd_u32(ids[j]);
            if (ids[j] >= doc_cnt) {
                if (err) *err = "trigram doc_id out of range";
                return false;
            }
        }
        trigs.emplace(g, std::move(ids));
    }

    if (r.pos != r.len) {
        if (err) *err = "unexpected trailing bytes in .faro file";
        return false;
    }

    idx.restore_state(std::move(docs), std::move(postings), std::move(trigs), avg_dl, live);
    return true;
}

}
