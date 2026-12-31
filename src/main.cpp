#include "faro/bmw_index.hpp"
#include "faro/crc.hpp"
#include "faro/doc_extract.hpp"
#include "faro/http_server.hpp"
#include "faro/hybrid_ranker.hpp"
#include "faro/storage.hpp"
#include "faro/streamvbyte.hpp"
#include "faro/text_norm.hpp"
#include "faro/thread_pool.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <random>
#include <string>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace {

faro::HttpServer* g_server = nullptr;

void on_signal(int) {
    if (g_server) g_server->stop();
}

bool is_supported_ext(const std::string& ext) noexcept {
    static constexpr const char* kExts[] = {
        "pdf", "docx", "odt", "epub", "md", "markdown", "txt", "csv", "tsv",
        "json", "html", "htm", "xml", "rst", "log", "yaml", "yml", "toml",
        "c", "h", "cc", "cpp", "hpp", "cxx", "rs", "go", "py", "js", "ts",
        "tsx", "jsx", "java", "kt", "cs", "rb", "php", "sh", "sql", "lua", "zig"
    };
    for (const char* e : kExts) {
        if (ext == e) return true;
    }
    return false;
}

int cmd_index(const std::string& dir, const std::string& out_path, std::size_t threads) {
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<fs::path> files;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); ++it) {
        if (ec) { ec.clear(); continue; }
        if (!it->is_regular_file(ec)) continue;
        std::string ext = it->path().extension().string();
        if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
        ext = faro::to_lower_ascii(ext);
        if (is_supported_ext(ext)) files.push_back(it->path());
    }

    std::vector<faro::RawDocInput> docs(files.size());
    std::vector<std::uint8_t> ok(files.size(), 0u);
    faro::parallel_for_chunks(files.size(), threads, [&](std::size_t i, std::size_t) {
        const auto& p = files[i];
        auto ext_doc = faro::extract_document_file(p.string());
        if (!ext_doc.ok) return;
        std::error_code fec;
        const auto fsz = fs::file_size(p, fec);
        const auto ftime = fs::last_write_time(p, fec);
        const auto mtime = static_cast<std::uint64_t>(ftime.time_since_epoch().count());
        docs[i].path = p.string();
        docs[i].title = ext_doc.title;
        docs[i].headings = ext_doc.headings;
        docs[i].body = ext_doc.body;
        docs[i].ext = ext_doc.ext;
        docs[i].file_size = fsz;
        docs[i].mtime = mtime;
        docs[i].content_hash = faro::fnv1a_64(ext_doc.body.data(), ext_doc.body.size());
        ok[i] = 1u;
    });

    std::vector<faro::RawDocInput> valid;
    valid.reserve(files.size());
    for (std::size_t i = 0; i < files.size(); ++i) {
        if (ok[i]) valid.push_back(std::move(docs[i]));
    }

    faro::BmwIndex idx;
    idx.build_from_raw(std::move(valid));
    std::string err;
    if (!faro::save_faro_index(idx, out_path, &err)) {
        std::cerr << "error saving index: " << err << "\n";
        return 1;
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const auto st = idx.stats();
    std::cout << std::fixed << std::setprecision(2)
              << "Indexed " << st.live_docs << " documents (" << st.vocab_size << " terms, "
              << st.total_blocks << " BMW blocks) -> " << out_path
              << " | StreamVByte ratio=" << st.compression_ratio << "x"
              << " | time=" << ms << " ms\n";
    return 0;
}

int cmd_search(const std::string& idx_path, const std::string& query, std::size_t top_k,
               bool hybrid, bool as_json) {
    faro::BmwIndex idx;
    std::string err;
    if (!faro::load_faro_index(idx_path, idx, &err)) {
        std::cerr << "error loading index: " << err << "\n";
        return 1;
    }
    const auto resp = faro::hybrid_search(idx, query, top_k, hybrid);
    if (as_json) {
        std::cout << std::fixed << std::setprecision(4)
                  << "{\"mode\":\"" << resp.mode << "\",\"query_us\":" << resp.telemetry.query_us
                  << ",\"blocks_total\":" << resp.telemetry.blocks_total
                  << ",\"blocks_decoded\":" << resp.telemetry.blocks_decoded
                  << ",\"skip_ratio_pct\":" << resp.telemetry.skip_ratio_pct
                  << ",\"results\":[";
        for (std::size_t i = 0; i < resp.results.size(); ++i) {
            const auto& r = resp.results[i];
            if (i > 0) std::cout << ",";
            std::cout << "{\"doc_id\":" << r.doc_id
                      << ",\"title\":\"" << faro::json_escape(r.title) << "\""
                      << ",\"path\":\"" << faro::json_escape(r.path) << "\""
                      << ",\"score\":" << r.score
                      << ",\"snippet\":\"" << faro::json_escape(r.snippet) << "\"}";
        }
        std::cout << "]}\n";
        return 0;
    }

    std::cout << std::fixed << std::setprecision(1)
              << "[" << resp.mode << "] " << resp.results.size() << " results in "
              << resp.telemetry.query_us << " us | BMW blocks "
              << resp.telemetry.blocks_decoded << "/" << resp.telemetry.blocks_total
              << " (" << resp.telemetry.skip_ratio_pct << "% skipped)\n";
    if (!resp.fuzzy_corrections.empty()) {
        std::cout << "Corrections:";
        for (const auto& [from, to] : resp.fuzzy_corrections) std::cout << " " << from << "->" << to;
        std::cout << "\n";
    }
    for (std::size_t i = 0; i < resp.results.size(); ++i) {
        const auto& r = resp.results[i];
        std::cout << std::setprecision(4) << (i + 1) << ". [" << r.ext << "] "
                  << r.title << " (score=" << r.score << ")\n"
                  << "   " << r.path << "\n"
                  << "   " << r.snippet << "\n";
    }
    return 0;
}

int cmd_bench(std::size_t num_docs) {
    std::mt19937 rng(2026);

    const std::size_t svb_n = 1'000'000;
    std::vector<std::uint32_t> vals(svb_n);
    std::uniform_int_distribution<int> bucket(0, 99);
    for (std::size_t i = 0; i < svb_n; ++i) {
        const int b = bucket(rng);
        if (b < 70) vals[i] = rng() % 128u;
        else if (b < 92) vals[i] = rng() % 16384u;
        else if (b < 98) vals[i] = rng() % (1u << 22);
        else vals[i] = rng();
    }
    std::vector<std::uint8_t> keys, data;
    faro::streamvbyte_encode(vals.data(), vals.size(), keys, data);
    std::vector<std::uint32_t> out_s(svb_n), out_v(svb_n);

    const auto ts0 = std::chrono::steady_clock::now();
    for (int it = 0; it < 20; ++it) {
        faro::streamvbyte_decode_scalar(keys.data(), data.data(), data.size(), svb_n, out_s.data());
    }
    const auto ts1 = std::chrono::steady_clock::now();
    const double s_ms = std::chrono::duration<double, std::milli>(ts1 - ts0).count() / 20.0;

    const auto tv0 = std::chrono::steady_clock::now();
    for (int it = 0; it < 20; ++it) {
        faro::streamvbyte_decode_avx2(keys.data(), data.data(), data.size(), svb_n, out_v.data());
    }
    const auto tv1 = std::chrono::steady_clock::now();
    const double v_ms = std::chrono::duration<double, std::milli>(tv1 - tv0).count() / 20.0;

    if (out_s != out_v || out_s != vals) {
        std::cerr << "StreamVByte parity check failed!\n";
        return 1;
    }
    const double raw_mb = static_cast<double>(svb_n * 4) / (1024.0 * 1024.0);
    const double ratio = static_cast<double>(svb_n * 4) / static_cast<double>(keys.size() + data.size());

    std::cout << std::fixed << std::setprecision(2)
              << "[StreamVByte 1M uint32 | avx2=" << (faro::has_streamvbyte_avx2() ? "true" : "false") << "]\n"
              << "  ratio=" << ratio << "x | scalar=" << (raw_mb / (s_ms / 1000.0)) << " MB/s"
              << " | simd=" << (raw_mb / (v_ms / 1000.0)) << " MB/s"
              << " | speedup=" << (s_ms / v_ms) << "x\n";

    static constexpr const char* kVocab[] = {
        "algoritmo", "criptografia", "vulkan", "memoria", "indice", "compressao",
        "paralelo", "arquitetura", "sistema", "documento", "protocolo", "rede",
        "otimizacao", "pesquisa", "tabela", "arvore", "grafo", "latencia",
        "largura", "banda", "cache", "vetor", "matriz", "shader",
        "pipeline", "compilador", "kernel", "thread", "sincronizacao", "mutex",
        "arquivo", "bloco", "pagina", "stream", "huffman", "deflate",
        "zlib", "pdf", "docx", "markdown", "codigo", "parser",
        "lexer", "token", "consulta", "ranking", "bm25", "tfidf",
        "precisao", "cobertura", "fator", "escala", "metrica", "perfil",
        "cluster", "replica", "consenso", "raft", "paxos", "socket",
        "http", "tcp", "udp", "tls", "hash", "crc32",
        "assinatura", "chave", "cifra", "bloco128", "simd", "avx2",
        "neon", "riscv", "fpga", "asic", "gpu", "cpu"
    };
    const std::size_t vsz = sizeof(kVocab) / sizeof(kVocab[0]);
    std::uniform_int_distribution<std::size_t> wpick(0, vsz - 1);
    std::vector<std::string> vocab;
    vocab.reserve(1000);
    for (std::size_t k = 0; k < vsz; ++k) vocab.emplace_back(kVocab[k]);
    for (std::size_t k = vsz; k < 1000; ++k) vocab.push_back("termo" + std::to_string(k));
    const std::size_t full_vsz = vocab.size();

    std::vector<double> zipf_w(full_vsz);
    for (std::size_t k = 0; k < full_vsz; ++k) zipf_w[k] = 1.0 / std::pow(static_cast<double>(k + 1), 1.10);
    std::discrete_distribution<std::size_t> zpick(zipf_w.begin(), zipf_w.end());
    std::vector<faro::RawDocInput> corpus(num_docs);
    for (std::size_t i = 0; i < num_docs; ++i) {
        corpus[i].path = "docs/doc_" + std::to_string(i) + ((i % 3 == 0) ? ".pdf" : (i % 3 == 1) ? ".md" : ".cpp");
        corpus[i].title = vocab[zpick(rng)] + " " + vocab[zpick(rng)];
        corpus[i].ext = (i % 3 == 0) ? "pdf" : (i % 3 == 1) ? "md" : "cpp";
        std::string body;
        body.reserve(420);
        for (int w = 0; w < 45; ++w) {
            body.append(vocab[zpick(rng)]);
            body.push_back(' ');
        }
        corpus[i].body = std::move(body);
    }

    const auto ti0 = std::chrono::steady_clock::now();
    faro::BmwIndex idx;
    idx.build_from_raw(std::move(corpus));
    const auto ti1 = std::chrono::steady_clock::now();
    const double idx_ms = std::chrono::duration<double, std::milli>(ti1 - ti0).count();
    const auto st = idx.stats();

    std::vector<std::vector<std::string>> queries(100);
    for (auto& q : queries) {
        const int nterms = 2 + static_cast<int>(rng() % 3);
        q.push_back(faro::light_stem(vocab[400 + (rng() % (full_vsz - 400))]));
        for (int k = 1; k < nterms; ++k) q.push_back(faro::light_stem(vocab[rng() % 12]));
    }

    double sum_bmw_us = 0.0, sum_ex_us = 0.0, sum_skip = 0.0;
    std::vector<double> bmw_lats;
    bmw_lats.reserve(queries.size());
    std::size_t mismatches = 0;
    for (const auto& q : queries) {
        faro::BmwTelemetry tb, te;
        const auto hb = idx.search_bmw(q, 10, &tb);
        const auto he = idx.search_exhaustive(q, 10, &te);
        sum_bmw_us += tb.query_us;
        sum_ex_us += te.query_us;
        sum_skip += tb.skip_ratio_pct;
        bmw_lats.push_back(tb.query_us);
        if (hb.size() != he.size()) ++mismatches;
        else {
            for (std::size_t i = 0; i < hb.size(); ++i) {
                if (hb[i].doc_id != he[i].doc_id || std::abs(hb[i].score - he[i].score) > 1e-4f) {
                    ++mismatches;
                    break;
                }
            }
        }
    }
    std::sort(bmw_lats.begin(), bmw_lats.end());
    const double p50 = bmw_lats[bmw_lats.size() / 2];
    const double p99 = bmw_lats[(bmw_lats.size() * 99) / 100];

    const auto tf0 = std::chrono::steady_clock::now();
    std::size_t found_fuzzy = 0;
    const char* typos[] = {"criptgrafia", "algortimo", "otimzacao", "arquitetra", "latncia"};
    for (int i = 0; i < 200; ++i) {
        if (!idx.symspell().lookup(typos[i % 5], 3).empty()) ++found_fuzzy;
    }
    const auto tf1 = std::chrono::steady_clock::now();
    const double fz_us = std::chrono::duration<double, std::micro>(tf1 - tf0).count() / 200.0;

    std::cout << "\n[BMW vs Exhaustive BM25F | " << num_docs << " docs, 100 multi-term queries]\n"
              << "  index_time=" << idx_ms << " ms (" << (num_docs / (idx_ms / 1000.0)) << " docs/s)\n"
              << "  postings_compression=" << st.compression_ratio << "x ("
              << st.compressed_postings_bytes << " / " << st.raw_postings_bytes << " bytes)\n"
              << "  exact_topk_mismatches=" << mismatches << "/100\n"
              << "  avg_block_skip=" << (sum_skip / queries.size()) << "%\n"
              << "  avg_exhaustive=" << (sum_ex_us / queries.size()) << " us"
              << " | avg_bmw=" << (sum_bmw_us / queries.size()) << " us"
              << " | speedup=" << (sum_ex_us / std::max(sum_bmw_us, 1e-6)) << "x\n"
              << "  bmw_p50=" << p50 << " us | bmw_p99=" << p99 << " us\n"
              << "  symspell_avg=" << fz_us << " us (hits=" << found_fuzzy << "/200)\n";
    return mismatches == 0 ? 0 : 1;
}

int cmd_serve(const std::string& idx_path, std::uint16_t port) {
    faro::BmwIndex idx;
    std::string err;
    if (!faro::load_faro_index(idx_path, idx, &err)) {
        std::cerr << "error loading index: " << err << "\n";
        return 1;
    }
    faro::HttpServer server(idx, idx_path);
    g_server = &server;
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    if (!server.start(port, &err)) {
        std::cerr << "error starting server: " << err << "\n";
        return 1;
    }
    std::cout << "Faro listening at http://127.0.0.1:" << server.bound_port()
              << " (" << idx.live_docs() << " docs)\n";
    server.serve_forever();
    return 0;
}

}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage:\n"
                  << "  faro index <dir> --out <index.faro> [--threads N]\n"
                  << "  faro search <index.faro> <query> [--top K] [--mode hybrid|bm25] [--json]\n"
                  << "  faro bench [--docs N]\n"
                  << "  faro serve <index.faro> [--port 8080]\n";
        return 1;
    }
    const std::string cmd = argv[1];
    if (cmd == "index") {
        if (argc < 3) { std::cerr << "missing directory\n"; return 1; }
        const std::string dir = argv[2];
        std::string out = "index.faro";
        std::size_t threads = std::max<std::size_t>(1, std::thread::hardware_concurrency());
        for (int i = 3; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--out" && i + 1 < argc) out = argv[++i];
            else if (a == "--threads" && i + 1 < argc) threads = std::stoull(argv[++i]);
        }
        return cmd_index(dir, out, threads);
    }
    if (cmd == "search") {
        if (argc < 4) { std::cerr << "usage: faro search <index.faro> <query>\n"; return 1; }
        const std::string idx = argv[2];
        const std::string q = argv[3];
        std::size_t top_k = 10;
        bool hybrid = true, as_json = false;
        for (int i = 4; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--top" && i + 1 < argc) top_k = std::stoull(argv[++i]);
            else if (a == "--mode" && i + 1 < argc) hybrid = (std::string(argv[++i]) != "bm25");
            else if (a == "--json") as_json = true;
        }
        return cmd_search(idx, q, top_k, hybrid, as_json);
    }
    if (cmd == "bench") {
        std::size_t docs = 10000;
        for (int i = 2; i < argc; ++i) {
            if (std::string(argv[i]) == "--docs" && i + 1 < argc) docs = std::stoull(argv[++i]);
        }
        return cmd_bench(docs);
    }
    if (cmd == "serve") {
        if (argc < 3) { std::cerr << "usage: faro serve <index.faro> [--port 8080]\n"; return 1; }
        const std::string idx = argv[2];
        std::uint16_t port = 8080;
        for (int i = 3; i < argc; ++i) {
            if (std::string(argv[i]) == "--port" && i + 1 < argc) port = static_cast<std::uint16_t>(std::stoul(argv[++i]));
        }
        return cmd_serve(idx, port);
    }
    std::cerr << "unknown command: " << cmd << "\n";
    return 1;
}
