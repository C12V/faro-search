#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace faro {

struct ExtractedDocument {
    std::string title;
    std::string headings;
    std::string body;
    std::string ext;
    bool ok = false;
};

struct ZipEntry {
    std::string name;
    std::uint16_t method = 0;
    std::uint32_t crc32 = 0;
    std::uint32_t comp_size = 0;
    std::uint32_t uncomp_size = 0;
    std::uint32_t local_offset = 0;
};

std::vector<ZipEntry> zip_list_entries(const std::uint8_t* data, std::size_t len);
bool zip_extract_entry(const std::uint8_t* data, std::size_t len,
                       const ZipEntry& entry,
                       std::vector<std::uint8_t>& out,
                       std::string* err = nullptr);

std::vector<std::uint8_t> zip_build_archive(
    const std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& files,
    bool compress = true);

ExtractedDocument extract_docx_bytes(const std::uint8_t* data, std::size_t len);
ExtractedDocument extract_odt_bytes(const std::uint8_t* data, std::size_t len);
ExtractedDocument extract_epub_bytes(const std::uint8_t* data, std::size_t len);
ExtractedDocument extract_pdf_bytes(const std::uint8_t* data, std::size_t len);
ExtractedDocument extract_markdown_text(const std::string& text, const std::string& fallback_title);
ExtractedDocument extract_html_text(const std::string& text, const std::string& fallback_title);
ExtractedDocument extract_document_file(const std::string& path);

}
