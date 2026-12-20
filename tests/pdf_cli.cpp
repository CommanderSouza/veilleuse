#include "pdf_cli.h"
#include "pdf_document.h"
#include "pdf_organizer.h"

#include <cairo-pdf.h>
#include <cairo.h>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFWriter.hh>
#include <filesystem>
#include <format>
#include <glib.h>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace veilleuse;

namespace {
void check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

int cli(std::vector<fs::path> args) {
  std::vector<std::string> strings;
  std::vector<char*> argv;
  for (const auto& arg : args) strings.push_back(arg.string());
  for (auto& arg : strings) argv.push_back(arg.data());
  return runPdfCli(static_cast<int>(argv.size()), argv.data());
}

void fixture(const fs::path& path, int count) {
  auto* surface = cairo_pdf_surface_create(path.c_str(), 200, 300);
  auto* cr = cairo_create(surface);
  cairo_set_font_size(cr, 20);
  cairo_pdf_surface_add_outline(surface, CAIRO_PDF_OUTLINE_ROOT, "First page", "page=1",
                                CAIRO_PDF_OUTLINE_FLAG_OPEN);
  for (int page = 1; page <= count; ++page) {
    cairo_move_to(cr, 20, 60);
    const auto text = std::format("Page {}", page);
    cairo_show_text(cr, text.c_str());
    cairo_show_page(cr);
  }
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
}

void encrypt(const fs::path& input, const fs::path& output, const char* user) {
  QPDF pdf;
  pdf.processFile(input.c_str());
  QPDFWriter writer(pdf, output.c_str());
  writer.setR6EncryptionParameters(user, "owner", false, false, false, false, false, false, qpdf_r3p_none, true);
  writer.write();
}

void verify(const fs::path& path, std::vector<int> numbers) {
  auto pdf = PdfDocument::open(path, "");
  check(pdf.has_value(), "output opens in poppler");
  check(pdf->pageCount() == static_cast<int>(numbers.size()), "page count");
  for (std::size_t page = 0; page < numbers.size(); ++page) {
    const auto text = std::format("Page {}", numbers[page]);
    check(!pdf->find(static_cast<int>(page), text, true).empty(), "page order/content");
  }
}
} // namespace

int main() {
  try {
    const fs::path folder = fs::path(g_get_tmp_dir()) / std::format("veilleuse-cli-{}", getpid());
    fs::create_directories(folder);
    const auto input = folder / "in.pdf";
    const auto other = folder / "other.pdf";
    fixture(input, 4);
    fixture(other, 2);
    check(cli({"veilleuse", "pdf", "extract", input, "--pages", "2-3", "-o", folder / "extract.pdf"}) == 0, "extract");
    verify(folder / "extract.pdf", {2, 3});
    check(cli({"veilleuse", "pdf", "delete", input, "--pages", "2,4", "-o", folder / "delete.pdf"}) == 0, "delete");
    verify(folder / "delete.pdf", {1, 3});
    check(cli({"veilleuse", "pdf", "rotate", input, "--pages", "2", "--angle", "90",
               "-o", folder / "rotate.pdf"}) == 0, "rotate");
    verify(folder / "rotate.pdf", {1, 2, 3, 4});
    auto rotated = PdfDocument::open(folder / "rotate.pdf", "");
    check(rotated->describe().pages[1].width == 300, "rotation changes page dimensions");
    check(!rotated->describe().outline.empty(), "bookmark retained in original catalog");
    check(cli({"veilleuse", "pdf", "reorder", input, "--pages", "4,1-3", "-o", folder / "reorder.pdf"}) == 0,
          "reorder");
    verify(folder / "reorder.pdf", {4, 1, 2, 3});
    check(cli({"veilleuse", "pdf", "merge", input, other, "--at", "2", "-o", folder / "merge.pdf"}) == 0, "merge");
    verify(folder / "merge.pdf", {1, 2, 1, 2, 3, 4});
    check(cli({"veilleuse", "pdf", "split", input, "--pages", "2,3"}) == 0, "split");
    verify(folder / "in-part-1.pdf", {1, 2});
    verify(folder / "in-part-2.pdf", {3});
    verify(folder / "in-part-3.pdf", {4});
    check(cli({"veilleuse", "pdf", "extract", input, "--pages", "3, 1 - 2", "-o", folder / "spaced.pdf"}) == 0,
          "page lists may contain spaces");
    verify(folder / "spaced.pdf", {3, 1, 2});
    const mode_t mask = umask(022);
    check(cli({"veilleuse", "pdf", "extract", input, "--pages", "1", "-o", folder / "mode.pdf"}) == 0, "mode");
    umask(mask);
    check((fs::status(folder / "mode.pdf").permissions() & fs::perms::others_read) != fs::perms::none,
          "saved PDFs follow the umask instead of staying private");
    check(cli({"veilleuse", "pdf", "rotate", input, "--pages", "1", "--angle", "ninety",
               "-o", folder / "bad-angle.pdf"}) != 0, "a non-numeric angle is rejected");
    check(cli({"veilleuse", "pdf", "extract", input, "--pages", "1", "-o", input}) != 0, "no overwrite input");

    // Unlocking: a password-protected file needs its password, restrictions alone need nothing.
    const auto locked = folder / "locked.pdf";
    const auto restricted = folder / "restricted.pdf";
    encrypt(input, locked, "secret");
    encrypt(input, restricted, "");
    bool refused = false;
    try {
      writeUnlocked({locked, ""}, folder / "unlocked.pdf");
    } catch (const std::exception&) {
      refused = true;
    }
    check(refused && !fs::exists(folder / "unlocked.pdf"), "a wrong password writes nothing");
    check(writeUnlocked({locked, "secret"}, folder / "unlocked.pdf"), "locked file reports encryption");
    verify(folder / "unlocked.pdf", {1, 2, 3, 4});
    check(writeUnlocked({restricted, ""}, folder / "unrestricted.pdf"), "restrictions are removed");
    QPDF check1;
    check1.processFile((folder / "unrestricted.pdf").c_str());
    check(!check1.isEncrypted(), "unlocked copy has no encryption");
    check(!writeUnlocked({input, ""}, folder / "plain-copy.pdf"), "a plain file reports no encryption");
    check(writeUnlocked({locked, "secret"}, folder / "unlocked.pdf"), "an existing copy may be replaced");
    refused = false;
    try {
      writeUnlocked({locked, "secret"}, locked);
    } catch (const std::exception&) {
      refused = true;
    }
    check(refused, "the source is never replaced");
    // Printing: the copy follows the on-screen order and drops the password the print service lacks.
    check(!pageOrderChanged({}) && !pageOrderChanged({0, 1, 2}), "the original order is not a change");
    check(pageOrderChanged({1, 0, 2}) && pageOrderChanged({0, 2}), "moved or missing pages are a change");
    PdfPlan printPlan;
    printPlan.sources.push_back({locked, "secret"});
    for (int page : {3, 1, 0, 2}) printPlan.pages.push_back({0, page + 1, 0});
    check(!writePdf(printPlan, folder / "print.pdf", true), "print copy of an unsigned file");
    verify(folder / "print.pdf", {4, 2, 1, 3});
    QPDF printed;
    printed.processFile((folder / "print.pdf").c_str());
    check(!printed.isEncrypted(), "print copy needs no password");
    writePdf(printPlan, folder / "kept-lock.pdf");
    QPDF kept;
    kept.processFile((folder / "kept-lock.pdf").c_str(), "secret");
    check(kept.isEncrypted(), "other saves keep the protection");
    check(cli({"veilleuse", "pdf", "extract", input, "--pages", "1", "-o", folder / "extract.pdf"}) != 0,
          "no overwrite existing output");
    check(cli({"veilleuse", "pdf", "extract", input, "--pages", "0", "-o", folder / "bad.pdf"}) != 0,
          "invalid range rejected");
    fs::remove_all(folder);
  } catch (const std::exception& error) {
    std::println(stderr, "pdf-cli-test: {}", error.what());
    return 1;
  }
}
