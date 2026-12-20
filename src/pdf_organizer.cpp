#include "pdf_organizer.h"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFWriter.hh>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>

namespace veilleuse {
namespace fs = std::filesystem;
namespace {
std::string_view trimmed(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
  return value;
}

int number(std::string_view value) {
  value = trimmed(value);
  int result = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
  if (value.empty() || error != std::errc{} || end != value.data() + value.size() || result <= 0) {
    throw std::runtime_error("Invalid page number.");
  }
  return result;
}

std::unique_ptr<QPDF> open(const PdfSource& source) {
  auto pdf = std::make_unique<QPDF>();
  pdf->processFile(source.path.c_str(), source.password.c_str());
  return pdf;
}

bool signedFields(QPDFObjectHandle fields) {
  if (!fields.isArray()) {
    return false;
  }
  for (int i = 0; i < fields.getArrayNItems(); ++i) {
    const auto field = fields.getArrayItem(i);
    if (field.isDictionary() && ((field.hasKey("/FT") && field.getKey("/FT").isName()
                                   && field.getKey("/FT").getName() == "/Sig")
                                  || signedFields(field.getKey("/Kids")))) {
      return true;
    }
  }
  return false;
}

// Writes the document beside target and moves it into place, so a failed write never leaves
// a half-written PDF. Without replace, an existing target is refused even if another process
// created it in the meantime.
void writeAtomically(QPDF& pdf, const fs::path& target, bool replace, bool decrypt = false) {
  auto temporary = target.string() + ".tmp-XXXXXX";
  const int fd = mkstemp(temporary.data());
  if (fd < 0) {
    throw std::system_error(errno, std::generic_category(), "Could not create temporary PDF");
  }
  // mkstemp creates the file for its owner only; give the PDF the usual permissions instead.
  const mode_t mask = umask(0);
  umask(mask);
  fchmod(fd, 0666 & ~mask);
  close(fd);
  struct Cleanup {
    fs::path path;
    ~Cleanup() { std::error_code ignored; fs::remove(path, ignored); }
  } cleanup{temporary};
  QPDFWriter writer(pdf, temporary.c_str());
  if (decrypt) {
    writer.setPreserveEncryption(false);
  }
  writer.write();
  const int status = replace ? ::rename(temporary.c_str(), target.c_str()) : ::link(temporary.c_str(), target.c_str());
  if (status != 0) {
    throw std::system_error(errno, std::generic_category(), "Could not save PDF");
  }
}
} // namespace

std::vector<int> parsePages(const std::string& specification, int count) {
  if (count <= 0 || specification.empty()) {
    throw std::runtime_error("Choose at least one page.");
  }
  std::vector<int> pages;
  for (std::size_t start = 0; start < specification.size();) {
    const auto comma = specification.find(',', start);
    const auto part = std::string_view(specification).substr(start, comma == std::string::npos ? comma : comma - start);
    const auto dash = part.find('-');
    const int first = number(part.substr(0, dash));
    const int last = dash == std::string::npos ? first : number(part.substr(dash + 1));
    if (first > last || last > count) {
      throw std::runtime_error("Page range is outside the document.");
    }
    for (int page = first; page <= last; ++page) {
      if (std::ranges::find(pages, page) != pages.end()) {
        throw std::runtime_error("Page selection contains duplicates.");
      }
      pages.push_back(page);
    }
    if (comma == std::string::npos) {
      break;
    }
    if (comma + 1 == specification.size()) {
      throw std::runtime_error("Page selection cannot end with a comma.");
    }
    start = comma + 1;
  }
  return pages;
}

int pdfPageCount(const PdfSource& source) {
  auto pdf = open(source);
  return static_cast<int>(QPDFPageDocumentHelper(*pdf).getAllPages().size());
}

bool pageOrderChanged(const std::vector<int>& order) {
  for (std::size_t i = 0; i < order.size(); ++i) {
    if (order[i] != static_cast<int>(i)) return true;
  }
  return false;
}

bool writePdf(const PdfPlan& plan, const fs::path& output, bool decrypt) {
  if (plan.sources.empty() || plan.pages.empty() || output.empty()) {
    throw std::runtime_error("Choose input pages and an output file.");
  }
  const auto target = fs::absolute(output).lexically_normal();
  if (fs::exists(target)) {
    throw std::runtime_error("Output already exists; choose a new filename.");
  }
  // Refuse a source even when the target is a symlink or a different spelling.
  for (const auto& source : plan.sources) {
    if (fs::absolute(source.path).lexically_normal() == target) {
      throw std::runtime_error("The original PDF cannot be overwritten.");
    }
  }
  std::vector<std::unique_ptr<QPDF>> inputs;
  std::vector<std::vector<QPDFPageObjectHelper>> pages;
  bool signedInput = false;
  for (const auto& source : plan.sources) {
    inputs.push_back(open(source));
    auto& pdf = *inputs.back();
    // Ask with hasKey first: getKey on a missing dictionary makes qpdf print a warning.
    if (auto root = pdf.getRoot(); root.hasKey("/AcroForm")) {
      if (auto form = root.getKey("/AcroForm"); form.isDictionary() && form.hasKey("/Fields")) {
        signedInput |= signedFields(form.getKey("/Fields"));
      }
    }
    auto& helper = QPDFPageDocumentHelper::get(pdf);
    helper.pushInheritedAttributesToPage();
    pages.push_back(helper.getAllPages());
  }
  for (const auto& page : plan.pages) {
    if (page.source >= pages.size() || page.number < 1 || page.number > static_cast<int>(pages[page.source].size())
        || page.rotation % 90 != 0) {
      throw std::runtime_error("Invalid page or rotation in PDF plan.");
    }
  }
  // Retain the first source's catalog (including its outline) whenever possible.
  QPDF& result = *inputs.front();
  auto& destination = QPDFPageDocumentHelper::get(result);
  for (const auto& page : pages.front()) {
    destination.removePage(page);
  }
  for (const auto& page : plan.pages) {
    destination.addPage(pages[page.source][static_cast<std::size_t>(page.number - 1)], false);
    if (page.rotation != 0) {
      destination.getAllPages().back().rotatePage(page.rotation, true);
    }
  }

  writeAtomically(result, target, false, decrypt);
  return signedInput;
}

bool writeUnlocked(const PdfSource& source, const fs::path& output) {
  if (output.empty()) {
    throw std::runtime_error("Choose an output file.");
  }
  const auto target = fs::absolute(output).lexically_normal();
  std::error_code error;
  if (fs::absolute(source.path).lexically_normal() == target || fs::equivalent(source.path, target, error)) {
    throw std::runtime_error("The original PDF cannot be overwritten.");
  }
  auto pdf = std::make_unique<QPDF>();
  try {
    pdf->processFile(source.path.c_str(), source.password.c_str());
  } catch (const QPDFExc& failure) {
    if (failure.getErrorCode() == qpdf_e_password) {
      throw std::runtime_error("The password is needed to unlock this PDF; open it with its password first.");
    }
    throw;
  }
  const bool encrypted = pdf->isEncrypted();
  writeAtomically(*pdf, target, true, true);
  return encrypted;
}

} // namespace veilleuse
