#include "faro/http_server.hpp"
#include "faro/hybrid_ranker.hpp"

#include <arpa/inet.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <netinet/in.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <unordered_map>

namespace faro {

namespace {

constexpr const char* kIndexHtml = R"HTML(<!doctype html>
<html lang="pt-BR">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>Faro — Busca Local Instantânea</title>
  <link rel="stylesheet" href="/app.css">
</head>
<body>
  <div class="shell">
    <header class="masthead">
      <div class="brand">
        <span class="mark">FARO</span>
        <span class="tagline">Índice Local · Block-Max WAND + StreamVByte</span>
      </div>
      <div class="controls">
        <select id="mode" aria-label="Modo de busca">
          <option value="hybrid">Híbrida (RRF)</option>
          <option value="bm25">BM25F Exato</option>
        </select>
        <button id="theme-toggle" type="button">Tema</button>
      </div>
    </header>

    <section class="search-panel">
      <label class="search-hint" for="q">Buscar documentos, "frase exata", ext:pdf, path:docs/, -rascunho</label>
      <input id="q" type="search" aria-label="Consulta de busca" autocomplete="off" autofocus>
      <div class="chips" id="chips"></div>
      <div class="telemetry" id="telemetry">Carregando estatísticas do índice...</div>
    </section>

    <main class="layout">
      <section class="results" id="results"></main>
      <aside class="preview" id="preview">
        <div class="preview-empty">Selecione um resultado para inspecionar o documento indexado.</div>
      </aside>
    </main>
  </div>
  <script src="/app.js"></script>
</body>
</html>
)HTML";

constexpr const char* kAppCss = R"CSS(:root {
  --bg: #f6f4ee;
  --surface: #fffdf8;
  --ink: #141412;
  --muted: #5c5850;
  --line: #d8d2c5;
  --accent: #9a3412;
  --accent-soft: #f5e6df;
}
:root.dark {
  --bg: #141412;
  --surface: #1d1c19;
  --ink: #f2efe8;
  --muted: #a6a095;
  --line: #32302b;
  --accent: #ea580c;
  --accent-soft: #312018;
}
* { box-sizing: border-box; }
body {
  margin: 0;
  background: var(--bg);
  color: var(--ink);
  font-family: "Inter", "Liberation Sans", system-ui, -apple-system, sans-serif;
  line-height: 1.5;
}
.shell { max-width: 1200px; margin: 0 auto; padding: 24px 20px 48px; }
.masthead {
  display: flex; align-items: baseline; justify-content: space-between;
  border-bottom: 2px solid var(--ink); padding-bottom: 12px; margin-bottom: 20px; gap: 16px;
}
.brand { display: flex; align-items: baseline; gap: 14px; flex-wrap: wrap; }
.mark { font-family: Georgia, "Liberation Serif", serif; font-size: 28px; font-weight: 700; letter-spacing: 0.08em; }
.tagline { color: var(--muted); font-size: 13px; text-transform: uppercase; letter-spacing: 0.06em; }
.controls { display: flex; gap: 8px; }
button, select {
  background: var(--surface); color: var(--ink); border: 1px solid var(--line);
  padding: 6px 12px; font-size: 13px; cursor: pointer;
}
button:hover, select:hover { border-color: var(--accent); }
.search-panel { margin-bottom: 20px; }
.search-hint { display: block; font-size: 12px; color: var(--muted); margin-bottom: 6px; letter-spacing: 0.01em; }
#q {
  width: 100%; font-size: 18px; padding: 14px 16px;
  border: 1.5px solid var(--ink); background: var(--surface); color: var(--ink);
  outline: none;
}
#q:focus { border-color: var(--accent); }
.chips { display: flex; flex-wrap: wrap; gap: 6px; margin-top: 10px; }
.chip {
  font-size: 12px; padding: 3px 9px; border: 1px solid var(--line);
  background: var(--surface); color: var(--muted); cursor: pointer;
}
.chip.active { border-color: var(--accent); color: var(--accent); background: var(--accent-soft); }
.telemetry {
  margin-top: 10px; font-family: ui-monospace, "Liberation Mono", monospace;
  font-size: 12px; color: var(--muted); padding: 6px 10px;
  background: var(--surface); border-left: 3px solid var(--accent);
}
.layout { display: grid; grid-template-columns: minmax(0, 1.35fr) minmax(280px, 0.9fr); gap: 20px; }
@media (max-width: 860px) { .layout { grid-template-columns: 1fr; } }
.hit {
  background: var(--surface); border: 1px solid var(--line);
  padding: 14px 16px; margin-bottom: 10px; cursor: pointer;
}
.hit:hover, .hit.selected { border-color: var(--accent); }
.hit-head { display: flex; justify-content: space-between; align-items: baseline; gap: 10px; }
.hit-title { font-family: Georgia, serif; font-size: 17px; font-weight: 600; color: var(--ink); }
.hit-ext { font-family: ui-monospace, monospace; font-size: 11px; color: var(--accent); text-transform: uppercase; }
.hit-path { font-family: ui-monospace, monospace; font-size: 11px; color: var(--muted); margin: 3px 0 6px; word-break: break-all; }
.hit-snippet { font-size: 14px; color: var(--ink); }
mark { background: var(--accent-soft); color: var(--accent); padding: 0 2px; }
.preview {
  background: var(--surface); border: 1px solid var(--line);
  padding: 16px; position: sticky; top: 16px; max-height: 75vh; overflow: auto;
}
.preview-empty { color: var(--muted); font-size: 14px; }
.preview h2 { font-family: Georgia, serif; font-size: 18px; margin: 0 0 6px; }
.preview pre {
  white-space: pre-wrap; word-break: break-word; font-family: ui-monospace, monospace;
  font-size: 12px; color: var(--ink); margin: 12px 0 0;
}
)CSS";

constexpr const char* kAppJs = R"JS((() => {
  const qEl = document.getElementById("q");
  const modeEl = document.getElementById("mode");
  const chipsEl = document.getElementById("chips");
  const telEl = document.getElementById("telemetry");
  const resEl = document.getElementById("results");
  const prevEl = document.getElementById("preview");
  const themeBtn = document.getElementById("theme-toggle");

  let activeExt = "";
  let statsText = "";
  let timer = null;

  themeBtn.addEventListener("click", () => {
    document.documentElement.classList.toggle("dark");
  });

  function appendHighlighted(container, text, terms) {
    const src = String(text || "");
    const uniq = Array.from(new Set(terms || [])).filter((t) => t && t.length >= 2);
    if (uniq.length === 0) {
      container.appendChild(document.createTextNode(src));
      return;
    }
    uniq.sort((a, b) => b.length - a.length);
    const escaped = uniq.map((t) => t.replace(/[.*+?^${}()|[\]\\]/g, "\\$&"));
    const re = new RegExp("(" + escaped.join("|") + ")", "ig");
    let last = 0;
    let m;
    while ((m = re.exec(src)) !== null) {
      if (m.index > last) {
        container.appendChild(document.createTextNode(src.slice(last, m.index)));
      }
      const mark = document.createElement("mark");
      mark.textContent = m[0];
      container.appendChild(mark);
      last = m.index + m[0].length;
      if (m[0].length === 0) re.lastIndex++;
    }
    if (last < src.length) {
      container.appendChild(document.createTextNode(src.slice(last)));
    }
  }

  async function loadStats() {
    const r = await fetch("/api/stats");
    const st = await r.json();
    statsText = `${st.live_docs} docs · ${st.vocab_size} termos · ${st.total_blocks} blocos BMW · StreamVByte ${st.compression_ratio.toFixed(2)}x`;
    telEl.textContent = statsText;
    const all = document.createElement("button");
    all.className = "chip active";
    all.textContent = `todos (${st.live_docs})`;
    all.onclick = () => { activeExt = ""; updateChips(all); runSearch(); };
    const frag = document.createDocumentFragment();
    frag.appendChild(all);
    for (const [ext, cnt] of Object.entries(st.exts || {})) {
      const b = document.createElement("button");
      b.className = "chip";
      b.textContent = `${ext} (${cnt})`;
      b.onclick = () => { activeExt = ext; updateChips(b); runSearch(); };
      frag.appendChild(b);
    }
    chipsEl.replaceChildren(frag);
  }

  function updateChips(selected) {
    for (const c of chipsEl.querySelectorAll(".chip")) c.classList.remove("active");
    selected.classList.add("active");
  }

  async function openDoc(id, node) {
    for (const h of resEl.querySelectorAll(".hit")) h.classList.remove("selected");
    if (node) node.classList.add("selected");
    const r = await fetch(`/api/doc?id=${encodeURIComponent(id)}`);
    if (!r.ok) return;
    const d = await r.json();
    const h2 = document.createElement("h2");
    h2.textContent = d.title;
    const pathDiv = document.createElement("div");
    pathDiv.className = "hit-path";
    pathDiv.textContent = d.path;
    const pre = document.createElement("pre");
    pre.textContent = d.preview;
    prevEl.replaceChildren(h2, pathDiv, pre);
  }

  async function runSearch() {
    const raw = qEl.value.trim();
    if (!raw) {
      resEl.replaceChildren();
      telEl.textContent = statsText;
      return;
    }
    const q = activeExt ? `${raw} ext:${activeExt}` : raw;
    const url = `/api/search?q=${encodeURIComponent(q)}&k=20&mode=${encodeURIComponent(modeEl.value)}`;
    const r = await fetch(url);
    const data = await r.json();
    const t = data.telemetry;
    const fz = (data.fuzzy_corrections || []).map((p) => `${p.from}->${p.to}`).join(", ");
    telEl.textContent =
      `${data.results.length} resultados em ${t.query_us.toFixed(1)} us · ` +
      `BMW blocos ${t.blocks_decoded}/${t.blocks_total} (${t.skip_ratio_pct.toFixed(1)}% pulados)` +
      (fz ? ` · correções: ${fz}` : "");

    const frag = document.createDocumentFragment();
    let firstNode = null;
    data.results.forEach((hit, idx) => {
      const div = document.createElement("article");
      div.className = "hit";
      const head = document.createElement("div");
      head.className = "hit-head";
      const title = document.createElement("span");
      title.className = "hit-title";
      title.textContent = hit.title;
      const ext = document.createElement("span");
      ext.className = "hit-ext";
      ext.textContent = `${hit.ext} · ${hit.score.toFixed(4)}`;
      head.appendChild(title);
      head.appendChild(ext);
      const pathDiv = document.createElement("div");
      pathDiv.className = "hit-path";
      pathDiv.textContent = hit.path;
      const snip = document.createElement("div");
      snip.className = "hit-snippet";
      appendHighlighted(snip, hit.snippet, hit.matched_terms);
      div.appendChild(head);
      div.appendChild(pathDiv);
      div.appendChild(snip);
      div.onclick = () => openDoc(hit.doc_id, div);
      frag.appendChild(div);
      if (idx === 0) firstNode = { id: hit.doc_id, node: div };
    });
    resEl.replaceChildren(frag);
    if (firstNode) openDoc(firstNode.id, firstNode.node);
  }

  qEl.addEventListener("input", () => {
    clearTimeout(timer);
    timer = setTimeout(runSearch, 70);
  });
  modeEl.addEventListener("change", runSearch);
  loadStats();
})();
)JS";

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out.push_back(' ');
        } else if (s[i] == '%' && i + 2 < s.size() &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            const int v = std::stoi(s.substr(i + 1, 2), nullptr, 16);
            out.push_back(static_cast<char>(v));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::unordered_map<std::string, std::string> parse_query_params(const std::string& qs) {
    std::unordered_map<std::string, std::string> out;
    std::size_t pos = 0;
    while (pos < qs.size()) {
        const std::size_t amp = qs.find('&', pos);
        const std::string pair = (amp == std::string::npos) ? qs.substr(pos) : qs.substr(pos, amp - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            out[url_decode(pair.substr(0, eq))] = url_decode(pair.substr(eq + 1));
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return out;
}

void write_all(int fd, const char* data, std::size_t len) {
    std::size_t sent = 0;
    while (sent < len) {
        const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += static_cast<std::size_t>(n);
    }
}

const char* status_text(int code) noexcept {
    if (code == 200) return "OK";
    if (code == 400) return "Bad Request";
    if (code == 404) return "Not Found";
    if (code == 405) return "Method Not Allowed";
    return "Internal Server Error";
}

}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') out.append("\\\"");
        else if (c == '\\') out.append("\\\\");
        else if (c == '\b') out.append("\\b");
        else if (c == '\f') out.append("\\f");
        else if (c == '\n') out.append("\\n");
        else if (c == '\r') out.append("\\r");
        else if (c == '\t') out.append("\\t");
        else if (c < 0x20u) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out.append(buf);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

HttpServer::HttpServer(const BmwIndex& idx, std::string index_path)
    : idx_(idx), index_path_(std::move(index_path)) {}

HttpServer::~HttpServer() {
    stop();
}

bool HttpServer::start(std::uint16_t port, std::string* err) {
    stop();
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        if (err) *err = "socket() failed";
        return false;
    }
    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        if (err) *err = "bind(127.0.0.1) failed";
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    if (::listen(listen_fd_, 32) < 0) {
        if (err) *err = "listen() failed";
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    socklen_t alen = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &alen) == 0) {
        bound_port_ = ntohs(addr.sin_port);
    }
    running_.store(true);
    return true;
}

void HttpServer::stop() noexcept {
    running_.store(false);
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    q_cv_.notify_all();
}

void HttpServer::serve_forever() {
    constexpr std::size_t kWorkers = 4;
    constexpr std::size_t kMaxQueue = 64;
    std::vector<std::thread> workers;
    workers.reserve(kWorkers);
    for (std::size_t i = 0; i < kWorkers; ++i) {
        workers.emplace_back([this]() {
            while (true) {
                int cfd = -1;
                {
                    std::unique_lock<std::mutex> lk(q_mtx_);
                    q_cv_.wait(lk, [this]() { return !running_.load() || !conn_q_.empty(); });
                    if (conn_q_.empty() && !running_.load()) return;
                    cfd = conn_q_.front();
                    conn_q_.pop();
                }
                handle_client(cfd);
                ::close(cfd);
            }
        });
    }

    while (running_.load()) {
        sockaddr_in caddr{};
        socklen_t clen = sizeof(caddr);
        const int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&caddr), &clen);
        if (cfd < 0) {
            if (!running_.load()) break;
            continue;
        }
        timeval tv{2, 0};
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        bool queued = false;
        {
            std::lock_guard<std::mutex> lk(q_mtx_);
            if (running_.load() && conn_q_.size() < kMaxQueue) {
                conn_q_.push(cfd);
                queued = true;
            }
        }
        if (queued) q_cv_.notify_one();
        else ::close(cfd);
    }

    q_cv_.notify_all();
    for (auto& w : workers) {
        if (w.joinable()) w.join();
    }
    std::lock_guard<std::mutex> lk(q_mtx_);
    while (!conn_q_.empty()) {
        ::close(conn_q_.front());
        conn_q_.pop();
    }
}

std::string HttpServer::route_get(const std::string& target, std::string& content_type, int& status) {
    const std::size_t qm = target.find('?');
    const std::string path = (qm == std::string::npos) ? target : target.substr(0, qm);
    const std::string qs = (qm == std::string::npos) ? std::string{} : target.substr(qm + 1);
    const auto params = parse_query_params(qs);

    status = 200;
    if (path == "/" || path == "/index.html") {
        content_type = "text/html; charset=utf-8";
        return kIndexHtml;
    }
    if (path == "/app.css") {
        content_type = "text/css; charset=utf-8";
        return kAppCss;
    }
    if (path == "/app.js") {
        content_type = "application/javascript; charset=utf-8";
        return kAppJs;
    }
    if (path == "/api/stats") {
        content_type = "application/json; charset=utf-8";
        const auto st = idx_.stats();
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(4)
            << "{\"live_docs\":" << st.live_docs
            << ",\"total_docs\":" << st.total_docs
            << ",\"vocab_size\":" << st.vocab_size
            << ",\"total_blocks\":" << st.total_blocks
            << ",\"raw_postings_bytes\":" << st.raw_postings_bytes
            << ",\"compressed_postings_bytes\":" << st.compressed_postings_bytes
            << ",\"compression_ratio\":" << st.compression_ratio
            << ",\"index_path\":\"" << json_escape(index_path_) << "\""
            << ",\"exts\":{";
        bool first = true;
        for (const auto& [ext, cnt] : st.ext_counts) {
            if (!first) oss << ",";
            first = false;
            oss << "\"" << json_escape(ext) << "\":" << cnt;
        }
        oss << "}}";
        return oss.str();
    }
    if (path == "/api/search") {
        content_type = "application/json; charset=utf-8";
        const auto qit = params.find("q");
        const std::string q = (qit == params.end()) ? std::string{} : qit->second;
        std::size_t k = 10;
        if (auto kit = params.find("k"); kit != params.end()) {
            const int kv = std::atoi(kit->second.c_str());
            if (kv > 0 && kv <= 100) k = static_cast<std::size_t>(kv);
        }
        bool hybrid = true;
        if (auto mit = params.find("mode"); mit != params.end() && mit->second == "bm25") {
            hybrid = false;
        }
        const auto resp = hybrid_search(idx_, q, k, hybrid);
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(5)
            << "{\"mode\":\"" << resp.mode << "\""
            << ",\"telemetry\":{\"query_us\":" << resp.telemetry.query_us
            << ",\"blocks_total\":" << resp.telemetry.blocks_total
            << ",\"blocks_decoded\":" << resp.telemetry.blocks_decoded
            << ",\"blocks_skipped\":" << resp.telemetry.blocks_skipped
            << ",\"skip_ratio_pct\":" << resp.telemetry.skip_ratio_pct << "}"
            << ",\"fuzzy_corrections\":[";
        for (std::size_t i = 0; i < resp.fuzzy_corrections.size(); ++i) {
            if (i > 0) oss << ",";
            oss << "{\"from\":\"" << json_escape(resp.fuzzy_corrections[i].first)
                << "\",\"to\":\"" << json_escape(resp.fuzzy_corrections[i].second) << "\"}";
        }
        oss << "],\"results\":[";
        for (std::size_t i = 0; i < resp.results.size(); ++i) {
            const auto& r = resp.results[i];
            if (i > 0) oss << ",";
            oss << "{\"doc_id\":" << r.doc_id
                << ",\"title\":\"" << json_escape(r.title) << "\""
                << ",\"path\":\"" << json_escape(r.path) << "\""
                << ",\"ext\":\"" << json_escape(r.ext) << "\""
                << ",\"score\":" << r.score
                << ",\"snippet\":\"" << json_escape(r.snippet) << "\""
                << ",\"matched_terms\":[";
            for (std::size_t j = 0; j < r.matched_terms.size(); ++j) {
                if (j > 0) oss << ",";
                oss << "\"" << json_escape(r.matched_terms[j]) << "\"";
            }
            oss << "]}";
        }
        oss << "]}";
        return oss.str();
    }
    if (path == "/api/doc") {
        content_type = "application/json; charset=utf-8";
        const auto it = params.find("id");
        if (it == params.end() || it->second.empty()) {
            status = 400;
            return "{\"error\":\"missing id\"}";
        }
        const std::string& s_id = it->second;
        bool valid_digits = true;
        std::size_t id = 0;
        for (char c : s_id) {
            if (c < '0' || c > '9') { valid_digits = false; break; }
            const std::size_t d = static_cast<std::size_t>(c - '0');
            if (id > (static_cast<std::size_t>(-1) - d) / 10u) { valid_digits = false; break; }
            id = id * 10u + d;
        }
        if (!valid_digits) {
            status = 400;
            return "{\"error\":\"invalid id\"}";
        }
        if (id >= idx_.doc_count() || idx_.doc(id).tombstone) {
            status = 404;
            return "{\"error\":\"document not found\"}";
        }
        const auto& d = idx_.doc(id);
        std::ostringstream oss;
        oss << "{\"doc_id\":" << id
            << ",\"title\":\"" << json_escape(d.title) << "\""
            << ",\"path\":\"" << json_escape(d.path) << "\""
            << ",\"ext\":\"" << json_escape(d.ext) << "\""
            << ",\"file_size\":" << d.file_size
            << ",\"preview\":\"" << json_escape(d.preview) << "\"}";
        return oss.str();
    }

    status = 404;
    content_type = "application/json; charset=utf-8";
    return "{\"error\":\"not found\"}";
}

void HttpServer::handle_client(int fd) {
    char buf[8192];
    std::size_t got = 0;
    std::size_t hdr_end = std::string::npos;
    std::string req;
    while (got < sizeof(buf) - 1) {
        const ssize_t n = ::recv(fd, buf + got, sizeof(buf) - 1 - got, 0);
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
        buf[got] = '\0';
        req.assign(buf, got);
        hdr_end = req.find("\r\n\r\n");
        if (hdr_end != std::string::npos) break;
    }
    if (got == 0) return;

    int status = 200;
    std::string ctype = "application/json; charset=utf-8";
    std::string body;
    const std::size_t eol = req.find("\r\n");
    if (eol == std::string::npos || hdr_end == std::string::npos) {
        status = 400;
        body = "{\"error\":\"malformed request\"}";
    } else {
        const std::string line = req.substr(0, eol);
        std::istringstream iss(line);
        std::string method, target, version;
        iss >> method >> target >> version;
        if (method.empty() || target.empty() || version.empty() || !version.starts_with("HTTP/1.")) {
            status = 400;
            body = "{\"error\":\"malformed request line\"}";
        } else if (method != "GET") {
            status = 405;
            body = "{\"error\":\"method not allowed\"}";
        } else {
            body = route_get(target, ctype, status);
        }
    }

    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << status << " " << status_text(status) << "\r\n"
        << "Content-Type: " << ctype << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n"
        << "Content-Security-Policy: default-src 'self'; script-src 'self'; style-src 'self'; object-src 'none'; frame-ancestors 'none'; base-uri 'self'\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "X-Frame-Options: DENY\r\n"
        << "Referrer-Policy: no-referrer\r\n"
        << "Cache-Control: no-store\r\n\r\n";
    const std::string h = hdr.str();
    write_all(fd, h.data(), h.size());
    write_all(fd, body.data(), body.size());
}

}
