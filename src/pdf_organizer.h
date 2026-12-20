#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace veilleuse {

// Page numbers in the public API are one-based. A plan can mix pages from several PDFs.
struct PdfSource {
  std::filesystem::path path;
  std::string password;
};

struct PdfPage {
  std::size_t source = 0;
  int number = 1;
  int rotation = 0; // clockwise degrees relative to the source

  bool operator==(const PdfPage&) const = default;
};

struct PdfPlan {
  std::vector<PdfSource> sources;
  std::vector<PdfPage> pages;
};

std::vector<int> parsePages(const std::string& specification, int count);
int pdfPageCount(const PdfSource& source);
// True when the pages are no longer in their original order (order holds zero-based source pages).
bool pageOrderChanged(const std::vector<int>& order);

// Returns true if any input contains a signature; rewriting invalidates it. With decrypt the
// output carries no password or restrictions (for handing to a printer service).
bool writePdf(const PdfPlan& plan, const std::filesystem::path& output, bool decrypt = false);

// Writes a copy of source without its password and restrictions. The output may replace an
// existing file (never the source). Returns false when the source was not encrypted at all.
bool writeUnlocked(const PdfSource& source, const std::filesystem::path& output);

} // namespace veilleuse
