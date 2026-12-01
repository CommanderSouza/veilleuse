#include "pdf_document.h"

#include <cairo-pdf.h>
#include <cairo.h>
#include <cstdlib>
#include <filesystem>
#include <glib.h>
#include <print>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;
using namespace veilleuse;

namespace {
void require(bool condition, std::string_view message) {
  if (!condition) {
    throw std::runtime_error(std::string(message));
  }
}

void text(cairo_t* cr, double x, double y, const char* value) {
  cairo_move_to(cr, x, y);
  cairo_show_text(cr, value);
}

// Page 1 (300 x 400 pt): a greeting, a web link and a link to page 2.
// Page 2 (420 x 400 pt): two "needle" words. Pages share a height because Cairo places
// link annotations using the size of the page that follows.
void writeFixture(const fs::path& path) {
  auto* surface = cairo_pdf_surface_create(path.c_str(), 300, 400);
  cairo_pdf_surface_set_metadata(surface, CAIRO_PDF_METADATA_TITLE, "Fixture Title");
  cairo_pdf_surface_set_metadata(surface, CAIRO_PDF_METADATA_AUTHOR, "Veilleuse Tests");
  auto* cr = cairo_create(surface);
  cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr, 20);
  cairo_set_source_rgb(cr, 0, 0, 0);
  text(cr, 40, 100, "Hello Veilleuse");
  cairo_tag_begin(cr, CAIRO_TAG_LINK, "uri='https://example.org/'");
  text(cr, 40, 200, "Website");
  cairo_tag_end(cr, CAIRO_TAG_LINK);
  cairo_tag_begin(cr, CAIRO_TAG_LINK, "dest='second'");
  text(cr, 40, 300, "Go to page two");
  cairo_tag_end(cr, CAIRO_TAG_LINK);
  cairo_pdf_surface_add_outline(surface, CAIRO_PDF_OUTLINE_ROOT, "Introduction", "page=1", CAIRO_PDF_OUTLINE_FLAG_OPEN);
  cairo_show_page(cr);

  cairo_pdf_surface_set_size(surface, 420, 400);
  cairo_tag_begin(cr, CAIRO_TAG_DEST, "name='second'");
  text(cr, 40, 60, "Second page");
  cairo_tag_end(cr, CAIRO_TAG_DEST);
  text(cr, 40, 150, "needle and another needle");
  cairo_pdf_surface_add_outline(surface, CAIRO_PDF_OUTLINE_ROOT, "Needles", "page=2", static_cast<cairo_pdf_outline_flags_t>(0));
  cairo_show_page(cr);
  cairo_destroy(cr);
  cairo_surface_finish(surface);
  require(cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS, "fixture PDF was written");
  cairo_surface_destroy(surface);
}

bool hasInk(const RenderedPixels& pixels, bool night) {
  for (std::size_t i = 0; i + 3 < pixels.bytes.size(); i += 4) {
    const int value = pixels.bytes[i + 1];
    if (night ? value > 128 : value < 128) {
      return true;
    }
  }
  return false;
}

void checkOpenAndDescribe(const fs::path& fixture) {
  const auto missing = PdfDocument::open(fixture.parent_path() / "missing.pdf", "");
  require(!missing && missing.error().kind == OpenError::Failed, "a missing file fails to open");

  auto document = PdfDocument::open(fixture, "");
  require(document.has_value(), "fixture opens");
  require(document->pageCount() == 2, "two pages");
  const auto layout = document->describe();
  require(layout.pages.size() == 2 && layout.labels.size() == 2, "layout lists every page");
  require(layout.pages[0].width == 300 && layout.pages[0].height == 400, "portrait first page");
  require(layout.pages[1].width == 420 && layout.pages[1].height == 400, "wider second page");
  require(layout.info.title == "Fixture Title" && layout.info.author == "Veilleuse Tests", "metadata");
  require(!layout.info.version.empty(), "PDF version");
  require(layout.outline.size() == 2, "outline entries");
  require(layout.outline[0].title == "Introduction" && layout.outline[0].target.page == 0, "first outline entry");
  require(layout.outline[1].title == "Needles" && layout.outline[1].target.page == 1, "second outline entry");
}

void checkRender(const PdfDocument& document) {
  const auto page = document.render({.page = 0, .scale = 1.0, .width = 300, .height = 400});
  require(page.width == 300 && page.height == 400 && page.bytes.size() == 300U * 400U * 4U, "page pixels");
  require(page.bytes[0] == 0xFF && page.bytes[3] == 0xFF, "paper is opaque white");
  require(hasInk(page, false), "text is drawn");

  const auto tile = document.render({.page = 0, .scale = 2.0, .x = 512, .y = 512, .width = 88, .height = 288});
  require(tile.width == 88 && tile.height == 288, "a tile has the requested size");

  const auto turned = document.render({.page = 0, .scale = 1.0, .quarterTurns = 1, .width = 400, .height = 300});
  require(hasInk(turned, false), "rotated page has text");
  // Clockwise rotation moves the text near the top of the page to the right edge.
  bool rightInk = false;
  for (int y = 0; y < 300 && !rightInk; ++y) {
    for (int x = 280; x < 320; ++x) {
      rightInk = rightInk || turned.bytes[static_cast<std::size_t>(y * turned.stride() + x * 4 + 1)] < 128;
    }
  }
  require(rightInk, "rotated text lands on the right");

  const auto night = document.render({.page = 0, .scale = 1.0, .width = 300, .height = 400, .night = true});
  require(night.bytes[0] == 0 && night.bytes[1] == 0 && night.bytes[2] == 0 && night.bytes[3] == 0xFF,
          "night mode turns paper black");
  require(hasInk(night, true), "night mode keeps text readable");

  RenderedPixels red{.width = 1, .height = 1, .bytes = {0, 0, 255, 255}};
  applyNightMode(red);
  require(red.bytes[2] == 255 && red.bytes[1] == 0 && red.bytes[0] == 0, "night mode keeps saturated colors");
}

void checkText(const PdfDocument& document) {
  const auto matches = document.find(1, "needle", false);
  require(matches.size() == 2, "two matches on page 2");
  for (const auto& match : matches) {
    require(match.size() == 1, "single-line match has one rectangle");
    const auto& rect = match.front();
    require(rect.x1 < rect.x2 && rect.y1 < rect.y2, "normalized rectangle");
    require(rect.y1 > 110 && rect.y2 < 160, "match is near its baseline, measured from the top");
  }
  require(matches[0].front().x1 < matches[1].front().x1, "matches in reading order");
  require(document.find(1, "NEEDLE", true).empty(), "case-sensitive search");
  require(document.find(1, "NEEDLE", false).size() == 2, "case-insensitive search");
  require(document.find(0, "needle", false).empty(), "no match on page 1");

  const auto links = document.links(0);
  require(links.size() == 2, "two links");
  bool web = false;
  bool internal = false;
  for (const auto& link : links) {
    require(link.area.y1 < link.area.y2, "link area is normalized");
    if (link.target.uri == "https://example.org/") {
      web = link.area.contains(60, 195);
    } else if (link.target.page == 1) {
      internal = link.area.contains(60, 295);
    }
  }
  require(web, "web link covers its text");
  require(internal, "internal link points to page 2");

  const PageRect whole{0, 0, 300, 400};
  const auto selected = document.selectedText(0, whole);
  require(selected.find("Hello Veilleuse") != std::string::npos, "selected text");
  const auto region = document.selectionRegion(0, {30, 70, 260, 110});
  require(!region.empty(), "selection region");
  for (const auto& rect : region) {
    require(rect.y1 >= 60 && rect.y2 <= 120, "selection region is in page points");
  }
}
} // namespace

int main() {
  try {
    char* folder = g_dir_make_tmp("veilleuse-test-XXXXXX", nullptr);
    require(folder != nullptr, "temporary folder");
    const fs::path root(folder);
    g_free(folder);
    const auto fixture = root / "fixture.pdf";
    writeFixture(fixture);
    checkOpenAndDescribe(fixture);
    auto document = PdfDocument::open(fixture, "");
    require(document.has_value(), "fixture opens again");
    checkRender(*document);
    checkText(*document);
    fs::remove_all(root);
  } catch (const std::exception& error) {
    std::println(stderr, "pdf-document-test: {}", error.what());
    return EXIT_FAILURE;
  }
}
