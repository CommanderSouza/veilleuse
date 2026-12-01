#include "pdf_document.h"

#include <algorithm>
#include <cairo.h>
#include <cmath>
#include <memory>
#include <numbers>
#include <poppler.h>
#include <utility>

namespace veilleuse {
namespace {
constexpr int maxOutlineItems = 20000;
constexpr int maxOutlineDepth = 32;
// Selection regions come back in whole units; render them finely and scale back to points.
constexpr double regionScale = 8.0;

using PagePtr = std::unique_ptr<PopplerPage, decltype(&g_object_unref)>;

PagePtr fetchPage(PopplerDocument* document, int index) {
  return {index >= 0 && index < poppler_document_get_n_pages(document) ? poppler_document_get_page(document, index)
                                                                       : nullptr,
          g_object_unref};
}

std::string takeString(gchar* text) {
  std::string result = text ? text : "";
  g_free(text);
  return result;
}

std::int64_t takeTime(GDateTime* time) {
  if (!time) {
    return 0;
  }
  const auto stamp = g_date_time_to_unix(time);
  g_date_time_unref(time);
  return stamp;
}

double pageHeight(PopplerDocument* document, int index) {
  double width = 0.0;
  double height = 0.0;
  if (const auto page = fetchPage(document, index)) {
    poppler_page_get_size(page.get(), &width, &height);
  }
  return height;
}

LinkTarget destinationTarget(PopplerDocument* document, PopplerDest* dest) {
  std::unique_ptr<PopplerDest, decltype(&poppler_dest_free)> named(nullptr, poppler_dest_free);
  if (dest && dest->type == POPPLER_DEST_NAMED) {
    named.reset(poppler_document_find_dest(document, dest->named_dest));
    dest = named.get();
  }
  LinkTarget target;
  if (!dest || dest->page_num < 1 || dest->page_num > poppler_document_get_n_pages(document)) {
    return target;
  }
  target.page = dest->page_num - 1;
  const bool hasTop = dest->type == POPPLER_DEST_XYZ || dest->type == POPPLER_DEST_FITH
      || dest->type == POPPLER_DEST_FITBH || dest->type == POPPLER_DEST_FITR;
  if (hasTop && dest->change_top) {
    target.top = std::max(0.0, pageHeight(document, target.page) - dest->top);
  }
  return target;
}

LinkTarget actionTarget(PopplerDocument* document, PopplerAction* action) {
  if (!action) {
    return {};
  }
  switch (action->type) {
  case POPPLER_ACTION_GOTO_DEST: return destinationTarget(document, action->goto_dest.dest);
  case POPPLER_ACTION_URI: return {.uri = action->uri.uri ? action->uri.uri : ""};
  default: return {};
  }
}

void walkOutline(PopplerDocument* document, PopplerIndexIter* iter, int depth, std::vector<OutlineItem>& items) {
  do {
    if (std::cmp_greater_equal(items.size(), maxOutlineItems)) {
      return;
    }
    if (auto* action = poppler_index_iter_get_action(iter)) {
      items.push_back({.title = action->any.title ? action->any.title : "", .depth = depth,
                       .target = actionTarget(document, action)});
      poppler_action_free(action);
    }
    if (depth + 1 < maxOutlineDepth) {
      if (auto* child = poppler_index_iter_get_child(iter)) {
        walkOutline(document, child, depth + 1, items);
        poppler_index_iter_free(child);
      }
    }
  } while (poppler_index_iter_next(iter));
}

// Poppler reports search and link areas with the origin at the bottom of the page.
PageRect flipped(const PopplerRectangle& rect, double height) {
  return {std::min(rect.x1, rect.x2), height - std::max(rect.y1, rect.y2),
          std::max(rect.x1, rect.x2), height - std::min(rect.y1, rect.y2)};
}

PopplerRectangle popplerRect(const PageRect& area) {
  return {area.x1, area.y1, area.x2, area.y2};
}

std::string copyString(const char* text) {
  return text ? text : "";
}

SignatureStatus signatureStatus(PopplerSignatureStatus status) {
  switch (status) {
  case POPPLER_SIGNATURE_VALID: return SignatureStatus::Valid;
  case POPPLER_SIGNATURE_INVALID: return SignatureStatus::Invalid;
  case POPPLER_SIGNATURE_DIGEST_MISMATCH: return SignatureStatus::DigestMismatch;
  case POPPLER_SIGNATURE_DECODING_ERROR: return SignatureStatus::DecodingError;
  case POPPLER_SIGNATURE_NOT_FOUND: return SignatureStatus::NotFound;
  case POPPLER_SIGNATURE_NOT_VERIFIED: return SignatureStatus::NotVerified;
  default: return SignatureStatus::GenericError;
  }
}

CertificateStatus certificateStatus(PopplerCertificateStatus status) {
  switch (status) {
  case POPPLER_CERTIFICATE_TRUSTED: return CertificateStatus::Trusted;
  case POPPLER_CERTIFICATE_UNTRUSTED_ISSUER: return CertificateStatus::UntrustedIssuer;
  case POPPLER_CERTIFICATE_UNKNOWN_ISSUER: return CertificateStatus::UnknownIssuer;
  case POPPLER_CERTIFICATE_REVOKED: return CertificateStatus::Revoked;
  case POPPLER_CERTIFICATE_EXPIRED: return CertificateStatus::Expired;
  case POPPLER_CERTIFICATE_NOT_VERIFIED: return CertificateStatus::NotVerified;
  default: return CertificateStatus::GenericError;
  }
}

// Poppler keeps ownership of the times a certificate reports.
std::int64_t borrowedTime(GDateTime* time) {
  return time ? g_date_time_to_unix(time) : 0;
}

CertificateDetails certificateDetails(const PopplerCertificateInfo* info) {
  return {
      .subjectName = copyString(poppler_certificate_info_get_subject_common_name(info)),
      .subjectOrganization = copyString(poppler_certificate_info_get_subject_organization(info)),
      .subjectEmail = copyString(poppler_certificate_info_get_subject_email(info)),
      .issuerName = copyString(poppler_certificate_info_get_issuer_common_name(info)),
      .issuerOrganization = copyString(poppler_certificate_info_get_issuer_organization(info)),
      .issuerEmail = copyString(poppler_certificate_info_get_issuer_email(info)),
      .issued = borrowedTime(poppler_certificate_info_get_issuance_time(info)),
      .expires = borrowedTime(poppler_certificate_info_get_expiration_time(info)),
  };
}
} // namespace

std::expected<PdfDocument, OpenFailure> PdfDocument::open(const std::filesystem::path& path,
                                                          const std::string& password) {
  auto* file = g_file_new_for_path(path.c_str());
  GError* error = nullptr;
  auto* document = poppler_document_new_from_gfile(file, password.empty() ? nullptr : password.c_str(), nullptr,
                                                   &error);
  g_object_unref(file);
  if (document) {
    return PdfDocument(document);
  }
  OpenFailure failure{.message = error ? error->message : "The document could not be read."};
  if (error && error->domain == POPPLER_ERROR && error->code == POPPLER_ERROR_ENCRYPTED) {
    failure.kind = password.empty() ? OpenError::NeedsPassword : OpenError::WrongPassword;
  }
  g_clear_error(&error);
  return std::unexpected(std::move(failure));
}

PdfDocument::PdfDocument(PdfDocument&& other) noexcept : m_document(std::exchange(other.m_document, nullptr)) {}

PdfDocument& PdfDocument::operator=(PdfDocument&& other) noexcept {
  if (this != &other) {
    if (m_document) {
      g_object_unref(m_document);
    }
    m_document = std::exchange(other.m_document, nullptr);
  }
  return *this;
}

PdfDocument::~PdfDocument() {
  if (m_document) {
    g_object_unref(m_document);
  }
}

int PdfDocument::pageCount() const {
  return poppler_document_get_n_pages(m_document);
}

PageSize PdfDocument::pageSize(int page) const {
  PageSize size;
  if (const auto handle = fetchPage(m_document, page)) {
    poppler_page_get_size(handle.get(), &size.width, &size.height);
  }
  return size;
}

DocumentLayout PdfDocument::describe() const {
  DocumentLayout layout;
  const int count = pageCount();
  layout.pages.reserve(static_cast<std::size_t>(count));
  layout.labels.reserve(static_cast<std::size_t>(count));
  for (int i = 0; i < count; ++i) {
    PageSize size;
    std::string label;
    if (const auto page = fetchPage(m_document, i)) {
      poppler_page_get_size(page.get(), &size.width, &size.height);
      label = takeString(poppler_page_get_label(page.get()));
    }
    layout.pages.push_back(size);
    layout.labels.push_back(std::move(label));
  }
  if (auto* iter = poppler_index_iter_new(m_document)) {
    walkOutline(m_document, iter, 0, layout.outline);
    poppler_index_iter_free(iter);
  }
  auto& info = layout.info;
  info.title = takeString(poppler_document_get_title(m_document));
  info.author = takeString(poppler_document_get_author(m_document));
  info.subject = takeString(poppler_document_get_subject(m_document));
  info.keywords = takeString(poppler_document_get_keywords(m_document));
  info.creator = takeString(poppler_document_get_creator(m_document));
  info.producer = takeString(poppler_document_get_producer(m_document));
  info.version = takeString(poppler_document_get_pdf_version_string(m_document));
  info.created = takeTime(poppler_document_get_creation_date_time(m_document));
  info.modified = takeTime(poppler_document_get_modification_date_time(m_document));
  info.linearized = poppler_document_is_linearized(m_document);
  layout.signatureCount = std::max(0, signatureCount());
  return layout;
}

RenderedPixels PdfDocument::render(const RenderRequest& request) const {
  RenderedPixels pixels{.width = std::max(1, request.width), .height = std::max(1, request.height)};
  pixels.bytes.assign(static_cast<std::size_t>(pixels.stride()) * static_cast<std::size_t>(pixels.height), 0xFF);
  const auto page = fetchPage(m_document, request.page);
  if (!page) {
    return pixels;
  }
  double width = 0.0;
  double height = 0.0;
  poppler_page_get_size(page.get(), &width, &height);
  auto* surface = cairo_image_surface_create_for_data(pixels.bytes.data(), CAIRO_FORMAT_ARGB32, pixels.width,
                                                      pixels.height, pixels.stride());
  auto* cr = cairo_create(surface);
  cairo_translate(cr, -request.x, -request.y);
  cairo_scale(cr, request.scale, request.scale);
  switch (request.quarterTurns & 3) {
  case 1:
    cairo_translate(cr, height, 0.0);
    cairo_rotate(cr, std::numbers::pi / 2);
    break;
  case 2:
    cairo_translate(cr, width, height);
    cairo_rotate(cr, std::numbers::pi);
    break;
  case 3:
    cairo_translate(cr, 0.0, width);
    cairo_rotate(cr, std::numbers::pi * 1.5);
    break;
  default: break;
  }
  poppler_page_render(page.get(), cr);
  cairo_destroy(cr);
  cairo_surface_flush(surface);
  cairo_surface_destroy(surface);
  if (request.night) {
    applyNightMode(pixels);
  }
  return pixels;
}

std::vector<TextMatch> PdfDocument::find(int page, std::string_view text, bool matchCase) const {
  std::vector<TextMatch> matches;
  const auto handle = fetchPage(m_document, page);
  if (!handle || text.empty()) {
    return matches;
  }
  double width = 0.0;
  double height = 0.0;
  poppler_page_get_size(handle.get(), &width, &height);
  const std::string needle(text);
  auto options = static_cast<unsigned>(POPPLER_FIND_MULTILINE);
  if (matchCase) {
    options |= POPPLER_FIND_CASE_SENSITIVE;
  }
  GList* found = poppler_page_find_text_with_options(handle.get(), needle.c_str(),
                                                     static_cast<PopplerFindFlags>(options));
  bool continues = false;
  for (GList* item = found; item; item = item->next) {
    auto* rect = static_cast<PopplerRectangle*>(item->data);
    if (!continues || matches.empty()) {
      matches.emplace_back();
    }
    matches.back().push_back(flipped(*rect, height));
    continues = poppler_rectangle_find_get_match_continued(rect);
    poppler_rectangle_free(rect);
  }
  g_list_free(found);
  return matches;
}

std::vector<PageLink> PdfDocument::links(int page) const {
  std::vector<PageLink> links;
  const auto handle = fetchPage(m_document, page);
  if (!handle) {
    return links;
  }
  double width = 0.0;
  double height = 0.0;
  poppler_page_get_size(handle.get(), &width, &height);
  GList* mapping = poppler_page_get_link_mapping(handle.get());
  for (GList* item = mapping; item; item = item->next) {
    const auto* link = static_cast<PopplerLinkMapping*>(item->data);
    auto target = actionTarget(m_document, link->action);
    if (target.page >= 0 || !target.uri.empty()) {
      links.push_back({flipped(link->area, height), std::move(target)});
    }
  }
  poppler_page_free_link_mapping(mapping);
  return links;
}

std::vector<PageRect> PdfDocument::selectionRegion(int page, const PageRect& area) const {
  std::vector<PageRect> rects;
  const auto handle = fetchPage(m_document, page);
  if (!handle) {
    return rects;
  }
  auto selection = popplerRect(area);
  auto* region = poppler_page_get_selected_region(handle.get(), regionScale, POPPLER_SELECTION_GLYPH, &selection);
  if (!region) {
    return rects;
  }
  const int count = cairo_region_num_rectangles(region);
  rects.reserve(static_cast<std::size_t>(count));
  for (int i = 0; i < count; ++i) {
    cairo_rectangle_int_t rect;
    cairo_region_get_rectangle(region, i, &rect);
    rects.push_back({rect.x / regionScale, rect.y / regionScale, (rect.x + rect.width) / regionScale,
                     (rect.y + rect.height) / regionScale});
  }
  cairo_region_destroy(region);
  return rects;
}

std::string PdfDocument::selectedText(int page, const PageRect& area) const {
  const auto handle = fetchPage(m_document, page);
  if (!handle) {
    return {};
  }
  auto selection = popplerRect(area);
  return takeString(poppler_page_get_selected_text(handle.get(), POPPLER_SELECTION_GLYPH, &selection));
}

int PdfDocument::signatureCount() const {
  return poppler_document_get_n_signatures(m_document);
}

std::vector<SignatureDetails> PdfDocument::signatures() const {
  std::vector<SignatureDetails> result;
  if (signatureCount() <= 0) {
    return result;
  }
  const auto flags = static_cast<PopplerSignatureValidationFlags>(
      POPPLER_SIGNATURE_VALIDATION_FLAG_VALIDATE_CERTIFICATE
      | POPPLER_SIGNATURE_VALIDATION_FLAG_WITHOUT_OCSP_REVOCATION_CHECK);
  GList* fields = poppler_document_get_signature_fields(m_document);
  std::vector<int> ids;
  for (GList* item = fields; item; item = item->next) {
    auto* field = static_cast<PopplerFormField*>(item->data);
    SignatureDetails details{.field = takeString(poppler_form_field_get_name(field))};
    GError* error = nullptr;
    if (auto* info = poppler_form_field_signature_validate_sync(field, flags, nullptr, &error)) {
      details.signer = copyString(poppler_signature_info_get_signer_name(info));
      details.signingTime = borrowedTime(poppler_signature_info_get_local_signing_time(info));
      details.signature = signatureStatus(poppler_signature_info_get_signature_status(info));
      details.certificate = certificateStatus(poppler_signature_info_get_certificate_status(info));
      if (const auto* certificate = poppler_signature_info_get_certificate_info(info)) {
        details.details = certificateDetails(certificate);
      }
      poppler_signature_info_free(info);
    } else {
      details.signature = SignatureStatus::GenericError;
      g_clear_error(&error);
    }
    if (details.signer.empty() && details.details) {
      details.signer = details.details->subjectName;
    }
    ids.push_back(poppler_form_field_get_id(field));
    result.push_back(std::move(details));
  }
  g_list_free_full(fields, g_object_unref);

  // Locate each signature's widget so the view can point at it.
  const int count = pageCount();
  for (int index = 0; index < count; ++index) {
    const auto page = fetchPage(m_document, index);
    if (!page) {
      continue;
    }
    double width = 0.0;
    double height = 0.0;
    poppler_page_get_size(page.get(), &width, &height);
    GList* mapping = poppler_page_get_form_field_mapping(page.get());
    for (GList* item = mapping; item; item = item->next) {
      const auto* entry = static_cast<PopplerFormFieldMapping*>(item->data);
      if (poppler_form_field_get_field_type(entry->field) != POPPLER_FORM_FIELD_SIGNATURE) {
        continue;
      }
      const auto it = std::ranges::find(ids, poppler_form_field_get_id(entry->field));
      const auto area = flipped(entry->area, height);
      if (it != ids.end() && area.x2 - area.x1 > 1.0 && area.y2 - area.y1 > 1.0) {
        auto& details = result[static_cast<std::size_t>(it - ids.begin())];
        if (details.page < 0) {
          details.page = index;
          details.area = area;
        }
      }
    }
    poppler_page_free_form_field_mapping(mapping);
  }
  return result;
}

void setSignatureDatabase(const std::filesystem::path& folder) {
  poppler_set_nss_dir(folder.c_str());
}

void applyNightMode(RenderedPixels& pixels) {
  auto* data = pixels.bytes.data();
  const auto size = pixels.bytes.size();
  for (std::size_t i = 0; i + 3 < size; i += 4) {
    const int b = data[i];
    const int g = data[i + 1];
    const int r = data[i + 2];
    const int shift = 255 - (std::max({r, g, b}) + std::min({r, g, b}));
    data[i] = static_cast<std::uint8_t>(std::clamp(b + shift, 0, 255));
    data[i + 1] = static_cast<std::uint8_t>(std::clamp(g + shift, 0, 255));
    data[i + 2] = static_cast<std::uint8_t>(std::clamp(r + shift, 0, 255));
  }
}

} // namespace veilleuse
