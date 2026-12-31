# faro-search

[![CI](https://github.com/C12V/faro-search/actions/workflows/ci.yml/badge.svg)](https://github.com/C12V/faro-search/actions/workflows/ci.yml)

Motor local de busca híbrida em documentos pessoais escrito em C++20 puro, sem dependências externas de compilação ou execução. Indexa e consulta arquivos PDF, DOCX, ODT, EPUB, Markdown, HTML, CSV, JSON, texto plano e código-fonte com latência na casa de dezenas a centenas de microssegundos, tolerância a erros de digitação, correspondência exata de frases e interface web local servida exclusivamente em loopback (`127.0.0.1`).

## Arquitetura

O projeto organiza extração binária, compressão SIMD, poda dinâmica exata, ranqueamento híbrido e servidor HTTP em módulos independentes:

- **Deflate e Zlib nativos (`deflate.hpp`, `deflate.cpp`, `crc.hpp`, `crc.cpp`)**: implementação própria de RFC 1951 (blocos stored, Huffman fixo e Huffman dinâmico canônico, referências LZ77) e RFC 1950 (Zlib com verificação Adler-32), além de CRC-32 IEEE e FNV-1a 64-bit e encoder stored/fixed para geração de fixtures binárias.
- **Extratores de documentos sem bibliotecas externas (`doc_extract.hpp`, `doc_extract.cpp`)**:
  - **ZIP / DOCX / ODT / EPUB**: leitura de EOCD, Central Directory e Local File Headers, descompressão de `word/document.xml`, `content.xml` e entradas XHTML/HTML, remoção de tags XML preservando limites de parágrafo e decodificação de entidades nomeadas e numéricas.
  - **PDF**: varredura de objetos e streams `/FlateDecode`, interpretação de blocos `BT ... ET` (`Tj`, `TJ`, `'`, `"`), strings literais e hexadecimais e mapeamento `ToUnicode` CMap (`beginbfchar` e `beginbfrange`).
  - **Markdown, HTML, CSV/TSV, JSON, TXT e código-fonte**: separação de título e cabeçalhos (`H1`-`H3`) para reforço BM25F, além de divisão de identificadores `camelCase` e `snake_case` preservando o símbolo completo.
- **StreamVByte com AVX2/SSSE3 (`streamvbyte.hpp`, `streamvbyte.cpp`)**: codificação de inteiros em 2 bits de controle por elemento (4 por byte) e fluxo separado de dados de 1 a 4 bytes, com decodificação vetorizada via `_mm_shuffle_epi8` e tabela de 256 entradas (`16 bytes` cada), além de fallback escalar bit a bit idêntico (`-DNO_AVX2`).
- **Índice invertido Block-Max WAND (`bmw_index.hpp`, `bmw_index.cpp`)**: listas de postings divididas em blocos de 128 documentos comprimidos por delta + StreamVByte, mantendo `{ max_doc_id, block_max_score, doc_offset, tf_offset, count }` por bloco e pontuação exata BM25F (`k1 = 1.2`, `b = 0.75`, pesos: título `3.0`, cabeçalhos `2.0`, corpo `1.0`). O algoritmo acumula somas em `double` antes do arredondamento para `float`, estende o pivô para incluir cursores no mesmo `doc_id` e inicializa o limiar `theta` com um limite inferior exato derivado do bloco 0 do termo mais raro, preservando paridade absoluta de top-K frente à busca exaustiva.
- **Normalização e SymSpell (`text_norm.hpp`, `symspell.hpp`)**: dobra UTF-8 de diacríticos do português e latim (`ç -> c`, `á/à/â/ã -> a`, `é/ê -> e`, `í -> i`, `ó/ô/õ -> o`, `ú -> u`), sufixação leve PT-BR/EN e índice SymSpell O(1) (distância máxima 2) validado por Damerau-Levenshtein OSA.
- **Ranqueamento híbrido (`hybrid_ranker.hpp`, `hybrid_ranker.cpp`)**: parser com suporte a frases exatas (`"termo a termo"`), negação (`-rascunho`), filtros estruturados (`ext:pdf`, `path:docs/`), sinal lexical BMW BM25F, expansão SymSpell e similaridade por cosseno de trigramas de caracteres, fundidos via Reciprocal Rank Fusion (`k = 60`). Inclui extrator de trechos contextuais por janela mínima com limites seguros em UTF-8.
- **Persistência `.faro` v1 (`storage.hpp`, `storage.cpp`)**: formato binário único com cabeçalho `FAROIDX1`, versão de schema, tabela de documentos (caminho, extensão, `mtime`, tamanho, hash FNV-1a e tombstone), postings StreamVByte, metadados BMW, dicionário SymSpell, trigramas e checksum final CRC-32 IEEE. Suporta atualização incremental e compactação (`compact()`).
- **Servidor HTTP/1.1 e interface web (`http_server.hpp`, `http_server.cpp`)**: servidor POSIX multithread restrito a `127.0.0.1` com cabeçalhos `Content-Security-Policy`, `X-Content-Type-Options: nosniff`, `X-Frame-Options: DENY`, `Referrer-Policy: no-referrer` e `Cache-Control: no-store`. Expõe `GET /api/stats`, `GET /api/search?q=...&k=10&mode=hybrid|bm25` e `GET /api/doc?id=...` (restrito a documentos indexados). A interface editorial em `/`, `/app.css` e `/app.js` não usa scripts ou estilos inline, oferece alternância de tema claro/escuro, filtros por extensão e telemetria de blocos BMW em tempo real.

## Compilação e Testes

Requisitos: `g++` com suporte a C++20 e `make` em Linux/POSIX. Nenhuma biblioteca externa é necessária.

```bash
make all
make test
make test-scalar
make bench
```

- `make all` compila `build/faro` com `-std=c++20 -O3 -Wall -Wextra -Wpedantic -pthread` (habilita `-mavx2` quando disponível em `/proc/cpuinfo`).
- `make test` executa as 41 verificações com caminho AVX2 ativo (incluindo integração TCP real contra o servidor HTTP em porta efêmera e regressões de segurança/UTF-8).
- `make test-scalar` recompila e executa as mesmas 41 verificações com `-DNO_AVX2`, confirmando equivalência do caminho escalar.
- `make clean` remove o diretório `build/`.

## Uso pela Linha de Comando

```bash
./build/faro index ~/Documentos --out docs.faro --threads 4
./build/faro search docs.faro "criptografia assimetrica ext:pdf" --top 10 --mode hybrid
./build/faro search docs.faro "\"janela minima\" -rascunho" --top 5 --json
./build/faro bench --docs 10000
./build/faro serve docs.faro --port 8080
```

O subcomando `serve` escuta apenas em `http://127.0.0.1:<porta>` e aceita `--port 0` para alocação automática pelo sistema operacional.

## Benchmarks Medidos

Resultados obtidos localmente (`g++ 14.2.0`, x86_64 com AVX2, 0 avisos de compilação):

### StreamVByte (1.000.000 de inteiros `uint32_t`)

| Métrica | Valor |
| --- | --- |
| Taxa de compressão | `2.43x` |
| Vazão de decodificação escalar | `1548.28 MB/s` |
| Vazão de decodificação AVX2/SSSE3 | `22151.89 MB/s` |
| Ganho SIMD sobre escalar | `14.31x` |

### Block-Max WAND vs BM25F Exaustivo (10.000 documentos, 100 consultas multi-termo)

| Métrica | Valor |
| --- | --- |
| Tempo de indexação | `451.80 ms` (`22133.72 docs/s`) |
| Compressão de postings | `3.00x` (`938508` / `2818464` bytes) |
| Divergências no top-K exato | `0 / 100` |
| Média de blocos pulados (corpus sintético) | `26.90%` (`59.8%` na suíte seletiva de 5.000 docs) |
| Latência média exaustiva | `829.80 us` |
| Latência média BMW | `186.46 us` (`4.45x` mais rápido) |
| BMW `p50` / `p99` | `149.43 us` / `955.14 us` |
| SymSpell médio (200 consultas com erro) | `8.91 us` (`160/200` acertos) |

### Suíte de Testes

- `make test` (AVX2): `41/41` aprovados (`220/220` paridade exata BMW vs BM25F, `avg_skip_ratio=59.8%`).
- `make test-scalar` (`-DNO_AVX2`): `41/41` aprovados (`220/220` paridade exata BMW vs BM25F, `avg_skip_ratio=59.8%`).
- Build com `-fsanitize=address,undefined`: `41/41` aprovados sem erros de memória ou comportamento indefinido.

## Licença

Apache License 2.0 — Copyright (c) 2026 Carlos (C12V). Consulte [LICENSE](LICENSE) e [NOTICE](NOTICE).
