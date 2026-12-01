#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct _PopplerDocument;

namespace veilleuse {

// Page coordinates are PDF points with the origin at the top left of the page
// as poppler displays it (the page's own /Rotate already applied).
struct PageRect {
  double x1 = 0.0;
  double y1 = 0.0;
  double x2 = 0.0;
  double y2 = 0.0;

  bool contains(double x, double y) const noexcept { return x >= x1 && x <= x2 && y >= y1 && y <= y2; }
  bool operator==(const PageRect&) const = default;
};

struct PageSize {
  double width = 0.0;
  double height = 0.0;
};

struct LinkTarget {
  int page = -1;               // zero-based destination page, or -1
  std::optional<double> top;   // destination offset from the page top, in points
  std::string uri;             // external destination
};

struct PageLink {
  PageRect area;
  LinkTarget target;
};

struct OutlineItem {
  std::string title;
  int depth = 0;
  LinkTarget target;
};

// A search hit. A match that wraps across lines covers several rectangles.
using TextMatch = std::vector<PageRect>;

struct DocumentInfo {
  std::string title;
  std::string author;
  std::string subject;
  std::string keywords;
  std::string creator;
  std::string producer;
  std::string version;
  std::int64_t created = 0;
  std::int64_t modified = 0;
  bool linearized = false;
};

struct DocumentLayout {
  std::vector<PageSize> pages;
  std::vector<std::string> labels;
  std::vector<OutlineItem> outline;
  DocumentInfo info;
  int signatureCount = 0;
};

enum class SignatureStatus : std::uint8_t { Valid, Invalid, DigestMismatch, DecodingError, GenericError, NotFound,
                                            NotVerified };
enum class CertificateStatus : std::uint8_t { Trusted, UntrustedIssuer, UnknownIssuer, Revoked, Expired, GenericError,
                                              NotVerified };

struct CertificateDetails {
  std::string subjectName;
  std::string subjectOrganization;
  std::string subjectEmail;
  std::string issuerName;
  std::string issuerOrganization;
  std::string issuerEmail;
  std::int64_t issued = 0;
  std::int64_t expires = 0;
};

struct SignatureDetails {
  std::string field;
  std::string signer;
  std::int64_t signingTime = 0;
  SignatureStatus signature = SignatureStatus::NotVerified;
  CertificateStatus certificate = CertificateStatus::NotVerified;
  std::optional<CertificateDetails> details;
  int page = -1; // page that shows the signature field, or -1 when it has no visible area
  PageRect area;

  bool valid() const noexcept { return signature == SignatureStatus::Valid; }
  bool trusted() const noexcept { return certificate == CertificateStatus::Trusted; }
};

enum class OpenError : std::uint8_t { NeedsPassword, WrongPassword, Failed };

struct OpenFailure {
  OpenError kind = OpenError::Failed;
  std::string message;
};

// Opaque BGRA pixels in Cairo's native ARGB32 layout.
struct RenderedPixels {
  int width = 0;
  int height = 0;
  std::vector<std::uint8_t> bytes;
  int stride() const noexcept { return width * 4; }
};

// Rotation is a clockwise quarter-turn count (0 to 3) added to the page's own rotation.
struct RenderRequest {
  int page = 0;
  double scale = 1.0; // device pixels per point
  int quarterTurns = 0;
  int x = 0;          // region in rotated device pixels
  int y = 0;
  int width = 0;
  int height = 0;
  bool night = false;
};

// A poppler document used by a single thread. Open one per thread that needs it.
class PdfDocument {
public:
  static std::expected<PdfDocument, OpenFailure> open(const std::filesystem::path& path, const std::string& password);

  PdfDocument(PdfDocument&& other) noexcept;
  PdfDocument& operator=(PdfDocument&& other) noexcept;
  PdfDocument(const PdfDocument&) = delete;
  PdfDocument& operator=(const PdfDocument&) = delete;
  ~PdfDocument();

  int pageCount() const;
  PageSize pageSize(int page) const;
  DocumentLayout describe() const;
  RenderedPixels render(const RenderRequest& request) const;
  std::vector<TextMatch> find(int page, std::string_view text, bool matchCase) const;
  std::vector<PageLink> links(int page) const;
  std::vector<PageRect> selectionRegion(int page, const PageRect& area) const;
  std::string selectedText(int page, const PageRect& area) const;
  int signatureCount() const;
  // Verifies each signature and its certificate against the NSS database, offline:
  // no OCSP revocation check and no certificate fetching.
  std::vector<SignatureDetails> signatures() const;

private:
  explicit PdfDocument(_PopplerDocument* document) : m_document(document) {}
  _PopplerDocument* m_document = nullptr;
};

// Points signature checks at an NSS database folder instead of poppler's default.
void setSignatureDatabase(const std::filesystem::path& folder);

// Inverts lightness and keeps hue, so dark text turns light and colors stay recognizable.
void applyNightMode(RenderedPixels& pixels);

} // namespace veilleuse
