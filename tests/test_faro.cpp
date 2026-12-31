#include "faro/bmw_index.hpp"
#include "faro/crc.hpp"
#include "faro/deflate.hpp"
#include "faro/doc_extract.hpp"
#include "faro/http_server.hpp"
#include "faro/hybrid_ranker.hpp"
#include "faro/storage.hpp"
#include "faro/streamvbyte.hpp"
#include "faro/symspell.hpp"
#include "faro/text_norm.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <netinet/in.h>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_passed = 0;

void require(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

template <typename Fn>
void run_test(const char* name, Fn&& fn) {
    try {
        fn();
        ++g_passed;
        std::cout << "[PASS] " << name << "\n";
    } catch (const std::exception& ex) {
        std::cerr << "[FAIL] " << name << ": " << ex.what() << "\n";
        std::exit(1);
    }
}

std::vector<std::uint8_t> to_bytes(const std::string& s) {
    return std::vector<std::uint8_t>(s.begin(), s.end());
}

std::string http_raw_req(std::uint16_t port, const std::string& raw) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "client socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "client connect failed");
    const ssize_t sn = ::send(fd, raw.data(), raw.size(), 0);
    require(sn == static_cast<ssize_t>(raw.size()), "client send failed");
    std::string resp;
    char buf[4096];
    while (true) {
        const ssize_t rn = ::recv(fd, buf, sizeof(buf), 0);
        if (rn <= 0) break;
        resp.append(buf, static_cast<std::size_t>(rn));
    }
    ::close(fd);
    return resp;
}

void test_crc32_known_vector() {
    const char* s = "123456789";
    require(faro::crc32_ieee(reinterpret_cast<const std::uint8_t*>(s), 9) == 0xCBF43926u, "CRC32 mismatch");
}

void test_adler32_known_vector() {
    const char* s = "Wikipedia";
    require(faro::adler32(reinterpret_cast<const std::uint8_t*>(s), 9) == 0x11E60398u, "Adler32 mismatch");
}

void test_fnv1a_determinism() {
    const char* a = "faro-search";
    const char* b = "faro-searcH";
    require(faro::fnv1a_64(a, 11) == faro::fnv1a_64(a, 11), "FNV1a non-deterministic");
    require(faro::fnv1a_64(a, 11) != faro::fnv1a_64(b, 11), "FNV1a collision");
}

void test_deflate_stored_roundtrip() {
    std::vector<std::uint8_t> empty;
    auto c0 = faro::deflate_compress_stored(empty.data(), 0);
    std::vector<std::uint8_t> out;
    require(faro::deflate_inflate(c0.data(), c0.size(), out) && out.empty(), "empty stored failed");

    std::string big(70000, 'A');
    for (std::size_t i = 0; i < big.size(); i += 17) big[i] = static_cast<char>('A' + (i % 26));
    auto c1 = faro::deflate_compress_stored(reinterpret_cast<const std::uint8_t*>(big.data()), big.size());
    require(faro::deflate_inflate(c1.data(), c1.size(), out), "multi-block stored inflate failed");
    require(std::string(out.begin(), out.end()) == big, "stored payload mismatch");
}

void test_deflate_fixed_huffman_roundtrip() {
    std::string src;
    for (int i = 0; i < 80; ++i) src += "Busca local rapida com compressao StreamVByte e Block-Max WAND! ";
    auto comp = faro::deflate_compress_fixed(reinterpret_cast<const std::uint8_t*>(src.data()), src.size());
    require(comp.size() < src.size() / 3, "fixed deflate did not compress repetitive text");
    std::vector<std::uint8_t> out;
    require(faro::deflate_inflate(comp.data(), comp.size(), out), "fixed inflate failed");
    require(std::string(out.begin(), out.end()) == src, "fixed roundtrip mismatch");
}

void test_deflate_dynamic_huffman_inflate() {
    static constexpr std::uint8_t dyn_zlib[] = {
        0x78, 0xda, 0xed, 0xd0, 0xcd, 0x4e, 0x83, 0x40, 0x14, 0x05, 0xe0, 0x57, 0xb9, 0xdd, 0x69, 0x82,
        0xa2, 0xf5, 0x5f, 0x17, 0x06, 0x4a, 0xb1, 0x5a, 0x29, 0x08, 0x94, 0xa2, 0xc6, 0xc5, 0x30, 0x5c,
        0xe3, 0x84, 0x9f, 0x21, 0x33, 0x43, 0x53, 0x6a, 0x7c, 0x77, 0x07, 0x1f, 0xc0, 0x27, 0x98, 0xdd,
        0xbd, 0x67, 0x71, 0x72, 0xf2, 0x05, 0x5c, 0x71, 0x01, 0x25, 0x42, 0xd1, 0x4b, 0x4a, 0xa0, 0xe6,
        0x94, 0xd4, 0x40, 0x79, 0x03, 0xae, 0x3e, 0xab, 0xa3, 0x80, 0xec, 0x60, 0xe3, 0xac, 0x3c, 0x6b,
        0xcc, 0x3a, 0x81, 0x52, 0x12, 0x0e, 0x89, 0x12, 0x48, 0x9a, 0xcc, 0x1d, 0x14, 0x82, 0x93, 0xe5,
        0x53, 0x0b, 0x70, 0xa7, 0x04, 0xd1, 0x45, 0x28, 0xa1, 0x25, 0x8a, 0x6d, 0xb9, 0x1c, 0x2b, 0x23,
        0xcf, 0xb7, 0xbd, 0x70, 0x96, 0xdb, 0xa1, 0x97, 0xda, 0xf3, 0x68, 0xed, 0x5a, 0x20, 0x90, 0xf6,
        0x1d, 0x0a, 0x42, 0x75, 0xcd, 0x67, 0xbf, 0xdf, 0x0f, 0x90, 0x0c, 0x4d, 0xd2, 0x61, 0x5d, 0x5b,
        0xfa, 0x1f, 0xcb, 0xbf, 0x58, 0x21, 0x58, 0x49, 0x20, 0x46, 0xca, 0x3a, 0xf1, 0x37, 0x27, 0x26,
        0x6d, 0x05, 0x7e, 0x2f, 0x19, 0x6f, 0x01, 0x41, 0xa2, 0xd8, 0xb2, 0x52, 0x8f, 0x5e, 0xa4, 0x69,
        0xa4, 0x07, 0xf3, 0xae, 0x20, 0xb4, 0x02, 0x6c, 0x8a, 0x5e, 0xe9, 0x7c, 0x02, 0x8e, 0x3b, 0xf3,
        0xe6, 0xfe, 0xc3, 0xe2, 0xf1, 0x69, 0xf9, 0x1c, 0xac, 0xc2, 0xe8, 0x25, 0x4e, 0xd2, 0x75, 0xb6,
        0xc9, 0xdf, 0x5e, 0xe1, 0xe4, 0x74, 0x7a, 0x76, 0x7e, 0x71, 0x79, 0x75, 0x7d, 0x03, 0xc7, 0xd6,
        0xdd, 0xed, 0xe4, 0xfe, 0xe0, 0xf0, 0xfd, 0xe3, 0xfb, 0x07, 0x02, 0xa3, 0x60, 0x14, 0x8c, 0x82,
        0x51, 0x30, 0x0a, 0x46, 0xc1, 0x28, 0xfc, 0xa3, 0xf0, 0x0b, 0xb8, 0xe1, 0xbb, 0xd7
    };
    require(((dyn_zlib[2] >> 1) & 3u) == 2u, "fixture must use BTYPE=10 dynamic Huffman");
    std::string expected;
    const std::string unit =
        "Motor de busca local com Block-Max WAND, compressao StreamVByte AVX2, "
        "extratores nativos de PDF/DOCX/ODT/EPUB, recuperacao fuzzy SymSpell, "
        "fusao hibrida Reciprocal Rank Fusion e servidor HTTP loopback embutido! "
        "ABCDEFGHIJKLMNOPQRSTUVWXZY 0123456789 .,;:!?()[]{} ";
    for (int i = 0; i < 8; ++i) expected += unit;
    std::vector<std::uint8_t> out;
    std::string err;
    require(faro::zlib_inflate(dyn_zlib, sizeof(dyn_zlib), out, 65536, &err), err.c_str());
    require(std::string(out.begin(), out.end()) == expected, "dynamic Huffman content mismatch");
}

void test_zlib_roundtrip_and_adler_reject() {
    const std::string src = "Criptografia pos-quantica e recuperacao de informacao com verificacao Adler-32.";
    auto z = faro::zlib_compress_fixed(reinterpret_cast<const std::uint8_t*>(src.data()), src.size());
    std::vector<std::uint8_t> out;
    require(faro::zlib_inflate(z.data(), z.size(), out), "zlib inflate failed");
    require(std::string(out.begin(), out.end()) == src, "zlib roundtrip mismatch");

    z.back() ^= 0xFFu;
    require(!faro::zlib_inflate(z.data(), z.size(), out), "corrupted Adler-32 must fail");
}

void test_deflate_malformed_rejected() {
    std::vector<std::uint8_t> out;
    const std::uint8_t bad_btype[] = {0x07u};
    require(!faro::deflate_inflate(bad_btype, 1, out), "reserved btype=11 must fail");
    const std::uint8_t bad_nlen[] = {0x01u, 0x05u, 0x00u, 0x00u, 0x00u};
    require(!faro::deflate_inflate(bad_nlen, sizeof(bad_nlen), out), "bad NLEN must fail");
    const std::uint8_t bad_hdr[] = {0x78u, 0x01u};
    require(!faro::zlib_inflate(bad_hdr, sizeof(bad_hdr), out), "short zlib must fail");
}

void test_zip_roundtrip_and_crc_reject() {
    auto arch = faro::zip_build_archive({
        {"hello.txt", to_bytes("Ola mundo comprimido com Deflate!")},
        {"sub/data.json", to_bytes("{\"key\":\"value\",\"repeat\":\"abcdefabcdefabcdef\"}")}
    }, true);
    auto entries = faro::zip_list_entries(arch.data(), arch.size());
    require(entries.size() == 2, "expected 2 zip entries");
    std::vector<std::uint8_t> out;
    require(faro::zip_extract_entry(arch.data(), arch.size(), entries[0], out), "zip extract failed");
    require(std::string(out.begin(), out.end()) == "Ola mundo comprimido com Deflate!", "zip text mismatch");

    auto bad = arch;
    bad[entries[0].local_offset + 30 + entries[0].name.size()] ^= 0x55u;
    require(!faro::zip_extract_entry(bad.data(), bad.size(), entries[0], out), "tampered zip must fail CRC");
}

void test_docx_compressed_extraction() {
    const std::string core = "<cp:coreProperties><dc:title>Relat&#xF3;rio de Seguran&#xE7;a</dc:title></cp:coreProperties>";
    const std::string doc_xml =
        "<w:document><w:body>"
        "<w:p><w:r><w:t>Criptografia &amp; Autentica&#xE7;&#xE3;o</w:t></w:r></w:p>"
        "<w:p><w:r><w:t>An&#xE1;lise de algoritmos p&#xF3;s-qu&#xE2;nticos em 2026.</w:t></w:r></w:p>"
        "</w:body></w:document>";
    auto docx = faro::zip_build_archive({
        {"docProps/core.xml", to_bytes(core)},
        {"word/document.xml", to_bytes(doc_xml)}
    }, true);
    auto ex = faro::extract_docx_bytes(docx.data(), docx.size());
    require(ex.ok && ex.ext == "docx", "docx extraction failed");
    require(faro::normalize_utf8(ex.title).find("relatorio") != std::string::npos, "docx title mismatch");
    const std::string norm = faro::normalize_utf8(ex.body);
    require(norm.find("criptografia & autenticacao") != std::string::npos, "docx entity/UTF-8 mismatch");
    require(norm.find("pos-quanticos") != std::string::npos, "docx second paragraph missing");
}

void test_odt_compressed_extraction() {
    const std::string xml = "<office:body><text:p>Or&#xE7;amento anual e m&#xE9;tricas</text:p></office:body>";
    auto odt = faro::zip_build_archive({{"content.xml", to_bytes(xml)}}, true);
    auto ex = faro::extract_odt_bytes(odt.data(), odt.size());
    require(ex.ok && faro::normalize_utf8(ex.body).find("orcamento anual") != std::string::npos, "odt extraction failed");
}

void test_epub_compressed_extraction() {
    const std::string ch = "<html><head><title>Manual Rust</title><script>var secret=1;</script></head>"
                           "<body><h1>Cap&#xED;tulo Um</h1><p>Mem&#xF3;ria segura sem GC.</p></body></html>";
    auto epub = faro::zip_build_archive({{"OEBPS/ch1.xhtml", to_bytes(ch)}}, true);
    auto ex = faro::extract_epub_bytes(epub.data(), epub.size());
    require(ex.ok && ex.title == "Manual Rust", "epub title mismatch");
    const std::string nb = faro::normalize_utf8(ex.body);
    require(nb.find("memoria segura") != std::string::npos && nb.find("secret") == std::string::npos, "epub body/script failed");
}

void test_pdf_flate_extraction() {
    const std::string stream_plain =
        "BT /F1 12 Tf 72 720 Td (Algoritmo de \\(compressao\\) StreamVByte) Tj "
        "0 -14 Td [(Block) -200 (Max) -200 (WAND) -200 (2026)] TJ ET";
    auto z = faro::zlib_compress_fixed(reinterpret_cast<const std::uint8_t*>(stream_plain.data()), stream_plain.size());
    std::string pdf = "%PDF-1.7\n1 0 obj << /Length " + std::to_string(z.size()) +
                      " /Filter /FlateDecode >>\nstream\n";
    pdf.append(reinterpret_cast<const char*>(z.data()), z.size());
    pdf += "\nendstream\nendobj\n%%EOF\n";

    auto ex = faro::extract_pdf_bytes(reinterpret_cast<const std::uint8_t*>(pdf.data()), pdf.size());
    require(ex.ok, "pdf flate extraction failed");
    require(ex.body.find("Algoritmo de (compressao) StreamVByte") != std::string::npos, "pdf Tj escaped text missing");
    require(ex.body.find("Block Max WAND 2026") != std::string::npos, "pdf TJ kerning text missing");
}

void test_pdf_tounicode_cmap() {
    const std::string cmap =
        "/CIDInit /ProcSet findresource begin\n"
        "2 beginbfchar\n"
        "<01> <00E7>\n"
        "<02> <00E3>\n"
        "endbfchar\n"
        "1 beginbfrange\n"
        "<03> <05> <0061>\n"
        "endbfrange\n"
        "endcmap\n";
    const std::string content = "BT /F1 12 Tf <0305010204> Tj ET";
    auto z1 = faro::zlib_compress_fixed(reinterpret_cast<const std::uint8_t*>(cmap.data()), cmap.size());
    auto z2 = faro::zlib_compress_fixed(reinterpret_cast<const std::uint8_t*>(content.data()), content.size());

    std::string pdf = "%PDF-1.7\n1 0 obj << /Filter /FlateDecode >>\nstream\n";
    pdf.append(reinterpret_cast<const char*>(z1.data()), z1.size());
    pdf += "\nendstream\nendobj\n2 0 obj << /Filter /FlateDecode >>\nstream\n";
    pdf.append(reinterpret_cast<const char*>(z2.data()), z2.size());
    pdf += "\nendstream\nendobj\n%%EOF\n";

    auto ex = faro::extract_pdf_bytes(reinterpret_cast<const std::uint8_t*>(pdf.data()), pdf.size());
    require(ex.ok, "pdf cmap extraction failed");
    // 03->a, 05->c, 01->c(cedilla), 02->a(tilde), 04->b => folded "accab"
    require(faro::normalize_utf8(ex.body).find("accab") != std::string::npos, "pdf ToUnicode CMap mapping mismatch");
}

void test_markdown_and_html_extract() {
    auto md = faro::extract_markdown_text("# Titulo Principal\n## Subsecao BMW\nCorpo do artigo.", "fallback");
    require(md.title == "Titulo Principal" && md.headings.find("Subsecao BMW") != std::string::npos, "md headings failed");

    auto html = faro::extract_html_text("<html><head><title>Doc &amp; Teste</title><style>a{color:red}</style></head><body><p>Linha 1</p></body></html>", "fb");
    require(html.title == "Doc & Teste" && html.body.find("color:red") == std::string::npos && html.body.find("Linha 1") != std::string::npos, "html extract failed");
}

void test_utf8_diacritic_folding() {
    const std::string s = "Ação, Coração, Pão, Café, Ciência, Ônibus, Último, Sábado";
    const std::string n = faro::normalize_utf8(s);
    require(n == "acao, coracao, pao, cafe, ciencia, onibus, ultimo, sabado", "PT-BR folding mismatch");
}

void test_code_identifier_splitting() {
    auto toks = faro::tokenize("parseHttpHeader stream_vbyte_decode XMLHttpRequest", true);
    auto has = [&](const std::string& t) { return std::find(toks.begin(), toks.end(), t) != toks.end(); };
    require(has("parse") && has("http") && has("header") && has("parsehttpheader"), "camelCase split failed");
    require(has("stream") && has("vbyte") && has("decode") && has("streamvbytedecode"), "snake_case split failed");
    require(has("xml") && has("request"), "acronym split failed");
}

void test_char_trigrams() {
    auto g = faro::extract_char_trigrams("faro");
    require(g.size() == 4, "expected 4 trigrams for ^faro$");
    auto g2 = faro::extract_char_trigrams("aaaa");
    require(g2.size() < 4, "trigrams must be deduplicated");
}

void test_streamvbyte_avx2_vs_scalar_bitexact() {
    std::mt19937 rng(42);
    for (std::size_t n : {0u, 1u, 2u, 3u, 4u, 5u, 15u, 16u, 17u, 127u, 128u, 100000u}) {
        std::vector<std::uint32_t> vals(n);
        for (std::size_t i = 0; i < n; ++i) {
            const int b = static_cast<int>(rng() % 4);
            if (b == 0) vals[i] = rng() & 0xFFu;
            else if (b == 1) vals[i] = rng() & 0xFFFFu;
            else if (b == 2) vals[i] = rng() & 0xFFFFFFu;
            else vals[i] = rng();
        }
        std::vector<std::uint8_t> keys, data;
        faro::streamvbyte_encode(vals.data(), n, keys, data);
        std::vector<std::uint32_t> os(n), ov(n);
        faro::streamvbyte_decode_scalar(keys.data(), data.data(), data.size(), n, os.data());
        faro::streamvbyte_decode_avx2(keys.data(), data.data(), data.size(), n, ov.data());
        require(os == vals && ov == vals, "StreamVByte AVX2 vs scalar mismatch");
    }
}

void test_streamvbyte_delta_compression() {
    std::vector<std::uint32_t> ids(128);
    std::uint32_t cur = 10;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        ids[i] = cur;
        cur += static_cast<std::uint32_t>(1 + (i % 7));
    }
    std::vector<std::uint8_t> k, d;
    faro::streamvbyte_encode_delta(ids.data(), ids.size(), 0, k, d);
    const double ratio = static_cast<double>(ids.size() * 4) / static_cast<double>(k.size() + d.size());
    require(ratio > 2.5, "expected >2.5x delta compression ratio");
    std::vector<std::uint32_t> out(ids.size());
    faro::streamvbyte_decode_delta(k.data(), d.data(), d.size(), ids.size(), 0, out.data());
    require(out == ids, "delta decode mismatch");
}

void test_damerau_levenshtein_osa() {
    require(faro::damerau_levenshtein_osa("algoritmo", "algortimo", 2) == 1, "transposition must be dist 1");
    require(faro::damerau_levenshtein_osa("criptografia", "criptgrafia", 2) == 1, "deletion must be dist 1");
    require(faro::damerau_levenshtein_osa("busca", "buxza", 2) == 2, "2 subs must be dist 2");
    require(faro::damerau_levenshtein_osa("abcdef", "xyz123", 2) > 2, "bound check failed");
}

void test_symspell_typo_recovery() {
    faro::SymSpell ss(2);
    ss.add_term("criptografia", 50);
    ss.add_term("algoritmo", 80);
    ss.add_term("arquitetura", 40);
    ss.add_term("otimizacao", 30);

    auto r1 = ss.lookup("criptgrafia", 3);
    require(!r1.empty() && r1[0].term == "criptografia" && r1[0].distance == 1, "dist-1 recovery failed");
    auto r2 = ss.lookup("algortimo", 3);
    require(!r2.empty() && r2[0].term == "algoritmo" && r2[0].distance == 1, "transposition recovery failed");
    auto r3 = ss.lookup("otmzacao", 3);
    require(!r3.empty() && r3[0].term == "otimizacao" && r3[0].distance == 2, "dist-2 recovery failed");
}

void test_bmw_exact_topk_parity_and_skipping() {
    std::mt19937 rng(777);
    const std::size_t n_docs = 5000;
    static constexpr const char* kVocab[] = {
        "alfa", "beta", "gama", "delta", "epsilon", "zeta", "theta", "kappa",
        "lambda", "sigma", "omega", "cripto", "grafo", "arvore", "indice", "bloco",
        "vulkan", "shader", "cache", "pilha", "fila", "tabela", "matriz", "vetor",
        "huffman", "deflate", "stream", "socket", "thread", "mutex", "kernel", "pagina",
        "rede", "pacote", "cifra", "chave", "hash", "busca", "motor", "parser"
    };
    const std::size_t vsz = sizeof(kVocab) / sizeof(kVocab[0]);
    std::uniform_int_distribution<std::size_t> pick(0, vsz - 1);

    std::vector<faro::RawDocInput> docs(n_docs);
    for (std::size_t i = 0; i < n_docs; ++i) {
        docs[i].path = "d/" + std::to_string(i) + ".md";
        docs[i].title = kVocab[pick(rng)];
        docs[i].ext = "md";
        std::string body;
        for (int w = 0; w < 28; ++w) {
            body += kVocab[pick(rng)];
            body.push_back(' ');
        }
        if (i % 700 == 13) body += " rarissimo";
        if (i % 900 == 17) body += " especial";
        docs[i].body = std::move(body);
    }

    faro::BmwIndex idx;
    idx.build_from_raw(std::move(docs));

    for (int qi = 0; qi < 220; ++qi) {
        std::vector<std::string> q;
        const int nt = 1 + static_cast<int>(rng() % 4);
        for (int t = 0; t < nt; ++t) q.push_back(faro::light_stem(kVocab[pick(rng)]));
        const auto hb = idx.search_bmw(q, 10);
        const auto he = idx.search_exhaustive(q, 10);
        require(hb.size() == he.size(), "BMW result size mismatch");
        for (std::size_t i = 0; i < hb.size(); ++i) {
            require(hb[i].doc_id == he[i].doc_id, "BMW doc_id mismatch vs exhaustive BM25F");
            require(std::abs(hb[i].score - he[i].score) < 1e-4f, "BMW score mismatch vs exhaustive BM25F");
        }
    }

    double sum_skip = 0.0;
    for (int qi = 0; qi < 30; ++qi) {
        faro::BmwTelemetry tel;
        const std::vector<std::string> q = {
            faro::light_stem("rarissimo"),
            faro::light_stem(kVocab[pick(rng)]),
            faro::light_stem(kVocab[pick(rng)])
        };
        auto hb = idx.search_bmw(q, 5, &tel);
        auto he = idx.search_exhaustive(q, 5);
        require(hb.size() == he.size() && (hb.empty() || hb[0].doc_id == he[0].doc_id), "selective BMW mismatch");
        sum_skip += tel.skip_ratio_pct;
    }
    const double avg_skip = sum_skip / 30.0;
    std::cout << std::fixed << std::setprecision(1) << "  [BMW 5k] avg_skip_ratio=" << avg_skip << "%\n";
    require(avg_skip > 50.0, "BMW failed to skip >50% of blocks on selective multi-term queries");
}

void test_bmw_edge_cases() {
    faro::BmwIndex idx;
    idx.build_from_raw({
        {"a.txt", "alpha", "", "common word", "txt", 0, 0, 0},
        {"b.txt", "beta", "", "common word", "txt", 0, 0, 0}
    });
    require(idx.search_bmw({}, 10).empty(), "empty query must return empty");
    require(idx.search_bmw({"nonexistent"}, 10).empty(), "OOV query must return empty");
    require(idx.search_bmw({"common"}, 50).size() == 2, "top_k > df must return all matches");
}

void test_bm25f_field_boost() {
    faro::BmwIndex idx;
    idx.build_from_raw({
        {"body.md", "other", "", "vulkan graphics pipeline tutorial notes", "md", 0, 0, 0},
        {"head.md", "other", "vulkan", "graphics pipeline tutorial notes", "md", 0, 0, 0},
        {"title.md", "vulkan", "", "graphics pipeline tutorial notes", "md", 0, 0, 0}
    });
    auto hits = idx.search_bmw({"vulkan"}, 3);
    require(hits.size() == 3 && hits[0].doc_id == 2 && hits[1].doc_id == 1 && hits[2].doc_id == 0,
            "BM25F field boost ordering mismatch (title > headings > body)");
}

void test_phrase_negation_and_filters() {
    faro::BmwIndex idx;
    idx.build_from_raw({
        {"docs/final.pdf", "Guia Final", "", "busca semantica local rapida", "pdf", 0, 0, 0},
        {"docs/draft.pdf", "Rascunho", "", "busca semantica local draft", "pdf", 0, 0, 0},
        {"notes/other.md", "Nota", "", "local rapida semantica busca", "md", 0, 0, 0},
        {"src/app.cpp", "App", "", "busca semantica local", "cpp", 0, 0, 0}
    });
    auto r1 = faro::hybrid_search(idx, "\"busca semantica\" ext:pdf path:docs/ -draft", 10, true);
    require(r1.results.size() == 1 && r1.results[0].path == "docs/final.pdf", "phrase/filter/negation failed");
}

void test_hybrid_fuzzy_and_trigrams() {
    faro::BmwIndex idx;
    idx.build_from_raw({
        {"sec.pdf", "Criptografia Moderna", "", "Chaves assimetricas e curvas elipticas", "pdf", 0, 0, 0},
        {"code.cpp", "Parser", "", "void computeStreamVByteBlock(int n);", "cpp", 0, 0, 0}
    });
    auto r1 = faro::hybrid_search(idx, "criptgrafia", 5, true);
    require(!r1.results.empty() && r1.results[0].path == "sec.pdf", "hybrid fuzzy failed");
    require(!r1.fuzzy_corrections.empty(), "missing fuzzy correction metadata");

    auto r2 = faro::hybrid_search(idx, "streamvbyte", 5, true);
    require(!r2.results.empty() && r2.results[0].path == "code.cpp", "subword/code search failed");
}

void test_snippet_window_and_utf8() {
    const std::string text = std::string(120, 'a') + " início do trecho relevante com criptografia e busca " + std::string(120, 'z');
    const std::string sn = faro::build_snippet(text, {"criptografia", "busca"}, 80);
    require(sn.find("criptografia") != std::string::npos && sn.find("busca") != std::string::npos, "snippet missed terms");
    require(sn.size() <= 96, "snippet exceeded length budget");
}

void test_faro_storage_roundtrip_and_tamper() {
    const std::string p = "/tmp/test_faro_rt.faro";
    faro::BmwIndex orig;
    orig.build_from_raw({
        {"a.pdf", "Segurança", "Cifra", "criptografia pos-quantica", "pdf", 123, 456, 789},
        {"b.md", "Motor", "BMW", "Block-Max WAND e StreamVByte", "md", 321, 654, 987}
    });
    std::string err;
    require(faro::save_faro_index(orig, p, &err), "save_faro_index failed");

    faro::BmwIndex loaded;
    require(faro::load_faro_index(p, loaded, &err), "load_faro_index failed");
    auto h1 = orig.search_bmw({"criptografia"}, 5);
    auto h2 = loaded.search_bmw({"criptografia"}, 5);
    require(h1.size() == h2.size() && h1[0].doc_id == h2[0].doc_id &&
            std::abs(h1[0].score - h2[0].score) < 1e-6f, "storage roundtrip score mismatch");

    std::ifstream in(p, std::ios::binary | std::ios::ate);
    const auto sz = in.tellg();
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(sz));
    in.seekg(0); in.read(reinterpret_cast<char*>(raw.data()), sz); in.close();

    auto write_tmp = [&](const std::vector<std::uint8_t>& b) {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
    };
    { auto b = raw; b[12] ^= 0xAAu; write_tmp(b); faro::BmwIndex t; require(!faro::load_faro_index(p, t), "bit flip must fail"); }
    { auto b = raw; b.resize(b.size() - 5); write_tmp(b); faro::BmwIndex t; require(!faro::load_faro_index(p, t), "truncated must fail"); }
    { auto b = raw; b[0] = 'X'; const auto c = faro::crc32_ieee(b.data(), b.size() - 4); std::memcpy(b.data() + b.size() - 4, &c, 4); write_tmp(b); faro::BmwIndex t; require(!faro::load_faro_index(p, t), "bad magic must fail"); }
    std::remove(p.c_str());
}

void test_incremental_update_and_compact() {
    faro::BmwIndex idx;
    idx.build_from_raw({
        {"a.md", "Alpha", "", "primeiro documento", "md", 1, 10, 11},
        {"b.md", "Beta", "", "segundo documento", "md", 2, 20, 22}
    });
    idx.update_incremental(
        {{"b.md", "Beta", "", "segundo atualizado exclusivo", "md", 3, 30, 33},
         {"c.md", "Gamma", "", "terceiro novo", "md", 4, 40, 44}},
        {"a.md"});
    require(idx.stats().live_docs == 2, "expected 2 live docs after incremental update");
    require(idx.search_bmw({"primeiro"}, 5).empty(), "deleted doc still matched");
    require(idx.search_bmw({"exclusivo"}, 5).size() == 1, "updated doc missing");
    require(idx.search_bmw({"terceiro"}, 5).size() == 1, "added doc missing");
    idx.compact();
    require(idx.stats().live_docs == 2 && idx.stats().tombstones == 0, "compact mismatch");
}

void test_json_escape() {
    require(faro::json_escape("a\"b\\c\nd\t") == "a\\\"b\\\\c\\nd\\t", "json_escape mismatch");
}

void test_zip_stored_roundtrip() {
    auto arch = faro::zip_build_archive({{"raw.txt", to_bytes("stored content 1234")}}, false);
    auto entries = faro::zip_list_entries(arch.data(), arch.size());
    require(entries.size() == 1 && entries[0].method == 0, "expected stored zip entry");
    std::vector<std::uint8_t> out;
    require(faro::zip_extract_entry(arch.data(), arch.size(), entries[0], out), "stored zip extract failed");
    require(std::string(out.begin(), out.end()) == "stored content 1234", "stored zip content mismatch");
}

void test_csv_and_json_file_extraction() {
    const std::string p_csv = "/tmp/faro_test.csv";
    const std::string p_json = "/tmp/faro_test.json";
    { std::ofstream o(p_csv); o << "nome,cidade\nCarlos,Curitiba\n"; }
    { std::ofstream o(p_json); o << "{\"engine\":\"faro\",\"codec\":\"streamvbyte\"}\n"; }
    auto d1 = faro::extract_document_file(p_csv);
    auto d2 = faro::extract_document_file(p_json);
    std::remove(p_csv.c_str());
    std::remove(p_json.c_str());
    require(d1.ok && d1.ext == "csv" && d1.body.find("Curitiba") != std::string::npos, "csv extract failed");
    require(d2.ok && d2.ext == "json" && d2.body.find("streamvbyte") != std::string::npos, "json extract failed");
}

void test_phrase_rejects_non_adjacent_terms() {
    faro::BmwIndex idx;
    idx.build_from_raw({
        {"hit.md", "A", "", "alpha beta gamma", "md", 0, 0, 0},
        {"miss.md", "B", "", "alpha delta beta gamma", "md", 0, 0, 0}
    });
    auto r = faro::hybrid_search(idx, "\"alpha beta\"", 10, true);
    require(r.results.size() == 1 && r.results[0].path == "hit.md", "phrase matched non-adjacent words");
}

void test_symspell_boundary_safety() {
    faro::SymSpell ss(2);
    ss.add_term("ab", 10);
    ss.add_term(std::string(40, 'z'), 10);
    require(ss.lookup("ab", 5).empty(), "short term should be skipped");
    require(ss.lookup(std::string(40, 'z'), 5).empty(), "long term should be skipped");
}

void test_http_loopback_server_integration() {
    faro::BmwIndex idx;
    idx.build_from_raw({
        {"docs/guia.pdf", "Guia Vulkan", "Pipeline", "U-Net temporal em alta velocidade", "pdf", 1, 100, 111},
        {"notes/busca.md", "Faro Search", "BMW", "Block-Max WAND e StreamVByte AVX2", "md", 2, 200, 222}
    });
    faro::HttpServer srv(idx, "mem.faro");
    require(srv.start(0), "ephemeral port start failed");
    const std::uint16_t port = srv.bound_port();
    require(port > 0, "expected non-zero ephemeral port");
    std::thread th([&]() { srv.serve_forever(); });

    const std::string r_html = http_raw_req(port, "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_html.find("200 OK") != std::string::npos, "GET / failed");
    require(r_html.find("Content-Security-Policy: default-src 'self'; script-src 'self'; style-src 'self'; object-src 'none'; frame-ancestors 'none'; base-uri 'self'") != std::string::npos, "incomplete CSP");
    require(r_html.find("X-Content-Type-Options: nosniff") != std::string::npos, "missing nosniff");
    require(r_html.find("X-Frame-Options: DENY") != std::string::npos, "missing X-Frame-Options");
    require(r_html.find("Referrer-Policy: no-referrer") != std::string::npos, "missing Referrer-Policy");
    require(r_html.find("Cache-Control: no-store") != std::string::npos, "missing Cache-Control");

    const std::string r_css = http_raw_req(port, "GET /app.css HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_css.find("200 OK") != std::string::npos && r_css.find("text/css") != std::string::npos, "GET /app.css failed");
    const std::string r_js = http_raw_req(port, "GET /app.js HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_js.find("200 OK") != std::string::npos && r_js.find("application/javascript") != std::string::npos, "GET /app.js failed");
    require(r_js.find("innerHTML") == std::string::npos, "/app.js must not use innerHTML");

    const std::string r_stats = http_raw_req(port, "GET /api/stats HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_stats.find("\"live_docs\":2") != std::string::npos, "/api/stats mismatch");

    const std::string r_srch = http_raw_req(port, "GET /api/search?q=vulkan&k=5&mode=hybrid HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_srch.find("Guia Vulkan") != std::string::npos && r_srch.find("\"skip_ratio_pct\"") != std::string::npos, "/api/search mismatch");

    const std::string r_doc = http_raw_req(port, "GET /api/doc?id=0 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_doc.find("U-Net temporal") != std::string::npos, "/api/doc?id=0 mismatch");
    const std::string r_neg = http_raw_req(port, "GET /api/doc?id=-0 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_neg.find("400 Bad Request") != std::string::npos, "/api/doc?id=-0 must 400");
    const std::string r_garb = http_raw_req(port, "GET /api/doc?id=0abc HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_garb.find("400 Bad Request") != std::string::npos, "/api/doc?id=0abc must 400");
    const std::string r_404 = http_raw_req(port, "GET /api/doc?id=99999 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_404.find("404 Not Found") != std::string::npos, "/api/doc out-of-range must 404");
    const std::string r_bad_ver = http_raw_req(port, "GET / HTTP/0.9\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_bad_ver.find("400 Bad Request") != std::string::npos, "bad HTTP version must 400");
    const std::string r_405 = http_raw_req(port, "POST /api/search HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    require(r_405.find("405 Method Not Allowed") != std::string::npos, "POST must return 405");

    srv.stop();
    th.join();
}

void write_le32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    const std::size_t p = b.size();
    b.resize(p + 4);
    std::memcpy(b.data() + p, &v, 4);
}

void write_le64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    const std::size_t p = b.size();
    b.resize(p + 8);
    std::memcpy(b.data() + p, &v, 8);
}

void write_str_bin(std::vector<std::uint8_t>& b, const std::string& s) {
    write_le32(b, static_cast<std::uint32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}

void write_file_and_expect_reject(const std::string& path, std::vector<std::uint8_t> buf) {
    const std::uint32_t crc = faro::crc32_ieee(buf.data(), buf.size());
    write_le32(buf, crc);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    out.close();
    faro::BmwIndex idx;
    std::string err;
    const bool ok = faro::load_faro_index(path, idx, &err);
    std::remove(path.c_str());
    const std::string msg = "crafted .faro must be rejected: " + path;
    require(!ok, msg.c_str());
}

void test_zip_wraparound_offset_rejected() {
    std::uint8_t dummy[64]{};
    faro::ZipEntry e;
    e.local_offset = 0xFFFFFFF0u;
    e.comp_size = 0x20u;
    std::vector<std::uint8_t> out;
    std::string err;
    require(!faro::zip_extract_entry(dummy, sizeof(dummy), e, out, &err), "wraparound local_offset must fail");
}

void test_faro_oom_and_wraparound_rejected() {
    {
        std::vector<std::uint8_t> b = {'F','A','R','O','I','D','X','1'};
        write_le32(b, faro::kFaroVersion);
        write_le32(b, 1u);
        const float avg = 1.0f;
        std::uint32_t avg_u = 0;
        std::memcpy(&avg_u, &avg, 4);
        write_le32(b, avg_u);
        write_le32(b, 0xFFFFFFFFu);
        write_le32(b, 0u);
        write_le32(b, 0u);
        write_file_and_expect_reject("/tmp/faro_oom.faro", std::move(b));
    }
    auto make_one_doc_header = []() {
        std::vector<std::uint8_t> b = {'F','A','R','O','I','D','X','1'};
        write_le32(b, faro::kFaroVersion);
        write_le32(b, 1u);
        const float avg = 1.0f;
        std::uint32_t avg_u = 0;
        std::memcpy(&avg_u, &avg, 4);
        write_le32(b, avg_u);
        write_le32(b, 1u);
        write_str_bin(b, "a.txt");
        write_str_bin(b, "a");
        write_str_bin(b, "txt");
        write_str_bin(b, "body");
        write_le64(b, 0);
        write_le64(b, 4);
        write_le64(b, 1);
        write_le32(b, 1);
        b.push_back(0u);
        return b;
    };
    {
        auto b = make_one_doc_header();
        write_le32(b, 1u);
        write_str_bin(b, "tok");
        write_le32(b, 1u);
        write_le32(b, 0x3F800000u);
        write_le32(b, 0x3F800000u);
        write_le32(b, 1u);
        write_le32(b, 0u);
        write_le32(b, 1u);
        write_le32(b, 0x3F800000u);
        write_le32(b, 0xFFFFFF00u);
        write_le32(b, 0x00000100u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u); write_le32(b, 1u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u);
        write_file_and_expect_reject("/tmp/faro_wrap.faro", std::move(b));
    }
    {
        auto b = make_one_doc_header();
        write_le32(b, 1u);
        write_str_bin(b, "tok");
        write_le32(b, 1u);
        write_le32(b, 0x3F800000u);
        write_le32(b, 0x3F800000u);
        write_le32(b, 1u);
        write_le32(b, 0u);
        write_le32(b, 128u);
        write_le32(b, 0x3F800000u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u); write_le32(b, 0u);
        write_le32(b, 0u);
        write_file_and_expect_reject("/tmp/faro_shortkeys.faro", std::move(b));
    }
}

void test_pdf_overflow_and_cmap_inverted_range() {
    const std::string pdf =
        "%PDF-1.4\n"
        "1 0 obj << /Length 90 >> stream\n"
        "beginbfrange\n<0020> <0010> <0041>\nendbfrange\n"
        "endstream endobj\n"
        "2 0 obj << /Length 90 >> stream\n"
        "BT (ok) -999999999999999999999 (fim) Tj ET\n"
        "endstream endobj\n%%EOF\n";
    const auto doc = faro::extract_pdf_bytes(
        reinterpret_cast<const std::uint8_t*>(pdf.data()), pdf.size());
    require(doc.ok && doc.body.find("ok") != std::string::npos && doc.body.find("fim") != std::string::npos,
            "malformed PDF numeric/cmap must not crash");
}

bool is_valid_utf8(const std::string& s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b0 = static_cast<std::uint8_t>(s[i]);
        if (b0 < 0x80u) { ++i; continue; }
        std::size_t need = 0;
        if ((b0 & 0xE0u) == 0xC0u) need = 2;
        else if ((b0 & 0xF0u) == 0xE0u) need = 3;
        else if ((b0 & 0xF8u) == 0xF0u) need = 4;
        else return false;
        if (i + need > s.size()) return false;
        for (std::size_t k = 1; k < need; ++k) {
            if ((static_cast<std::uint8_t>(s[i + k]) & 0xC0u) != 0x80u) return false;
        }
        i += need;
    }
    return true;
}

void test_utf8_preview_and_snippet_mapping() {
    std::string big_utf8(16383, 'a');
    big_utf8.append("\xC3\xA3\xC3\xA7xyz");
    faro::BmwIndex idx;
    idx.build_from_raw({{"u.txt", "u", "", big_utf8, "txt", 1, 1, 1}});
    require(is_valid_utf8(idx.doc(0).preview), "preview truncated inside UTF-8 codepoint");

    std::string repeated;
    for (int i = 0; i < 150; ++i) repeated.append("ação ");
    repeated.append("ALVO_UNICO_AQUI");
    const std::string snip = faro::build_snippet(repeated, {"alvo_unico_aqui"}, 120);
    require(snip.find("ALVO_UNICO_AQUI") != std::string::npos, "snippet missed UTF-8 target term");
    require(is_valid_utf8(snip), "snippet contains invalid UTF-8");
}

void test_zlib_trailing_padding_accepted() {
    const std::string msg = "payload com padding de pdf flatedecode";
    auto z = faro::zlib_compress_fixed(
        reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size());
    z.push_back('\r');
    z.push_back('\n');
    z.push_back(' ');
    std::vector<std::uint8_t> out;
    std::string err;
    require(faro::zlib_inflate(z.data(), z.size(), out, 1024, &err), "zlib with trailing padding must succeed");
    require(std::string(out.begin(), out.end()) == msg, "zlib trailing padding payload mismatch");
}

}

int main() {
    run_test("crc32_known_vector", test_crc32_known_vector);
    run_test("adler32_known_vector", test_adler32_known_vector);
    run_test("fnv1a_determinism", test_fnv1a_determinism);
    run_test("deflate_stored_roundtrip", test_deflate_stored_roundtrip);
    run_test("deflate_fixed_huffman_roundtrip", test_deflate_fixed_huffman_roundtrip);
    run_test("deflate_dynamic_huffman_inflate", test_deflate_dynamic_huffman_inflate);
    run_test("zlib_roundtrip_and_adler_reject", test_zlib_roundtrip_and_adler_reject);
    run_test("deflate_malformed_rejected", test_deflate_malformed_rejected);
    run_test("zip_roundtrip_and_crc_reject", test_zip_roundtrip_and_crc_reject);
    run_test("docx_compressed_extraction", test_docx_compressed_extraction);
    run_test("odt_compressed_extraction", test_odt_compressed_extraction);
    run_test("epub_compressed_extraction", test_epub_compressed_extraction);
    run_test("pdf_flate_extraction", test_pdf_flate_extraction);
    run_test("pdf_tounicode_cmap", test_pdf_tounicode_cmap);
    run_test("markdown_and_html_extract", test_markdown_and_html_extract);
    run_test("utf8_diacritic_folding", test_utf8_diacritic_folding);
    run_test("code_identifier_splitting", test_code_identifier_splitting);
    run_test("char_trigrams", test_char_trigrams);
    run_test("streamvbyte_avx2_vs_scalar_bitexact", test_streamvbyte_avx2_vs_scalar_bitexact);
    run_test("streamvbyte_delta_compression", test_streamvbyte_delta_compression);
    run_test("damerau_levenshtein_osa", test_damerau_levenshtein_osa);
    run_test("symspell_typo_recovery", test_symspell_typo_recovery);
    run_test("bmw_exact_topk_parity_and_skipping", test_bmw_exact_topk_parity_and_skipping);
    run_test("bmw_edge_cases", test_bmw_edge_cases);
    run_test("bm25f_field_boost", test_bm25f_field_boost);
    run_test("phrase_negation_and_filters", test_phrase_negation_and_filters);
    run_test("hybrid_fuzzy_and_trigrams", test_hybrid_fuzzy_and_trigrams);
    run_test("snippet_window_and_utf8", test_snippet_window_and_utf8);
    run_test("faro_storage_roundtrip_and_tamper", test_faro_storage_roundtrip_and_tamper);
    run_test("incremental_update_and_compact", test_incremental_update_and_compact);
    run_test("json_escape", test_json_escape);
    run_test("zip_stored_roundtrip", test_zip_stored_roundtrip);
    run_test("csv_and_json_file_extraction", test_csv_and_json_file_extraction);
    run_test("phrase_rejects_non_adjacent_terms", test_phrase_rejects_non_adjacent_terms);
    run_test("symspell_boundary_safety", test_symspell_boundary_safety);
    run_test("http_loopback_server_integration", test_http_loopback_server_integration);
    run_test("zip_wraparound_offset_rejected", test_zip_wraparound_offset_rejected);
    run_test("faro_oom_and_wraparound_rejected", test_faro_oom_and_wraparound_rejected);
    run_test("pdf_overflow_and_cmap_inverted_range", test_pdf_overflow_and_cmap_inverted_range);
    run_test("utf8_preview_and_snippet_mapping", test_utf8_preview_and_snippet_mapping);
    run_test("zlib_trailing_padding_accepted", test_zlib_trailing_padding_accepted);
    std::cout << "Passed " << g_passed << " tests.\n";
    return 0;
}
