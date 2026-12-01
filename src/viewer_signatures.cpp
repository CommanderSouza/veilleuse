#include "viewer.h"

#include "panel_widgets.h"
#include "ui/controls/collapsible.h"
#include "ui/controls/scroll_view.h"

#include <algorithm>
#include <format>
#include <gio/gio.h>

namespace veilleuse {
using namespace widgets;

namespace {
struct SignatureCheck {
  std::filesystem::path path;
  std::string password;
  std::vector<SignatureDetails> signatures;
};

void checkSignatures(GTask* task, gpointer, gpointer data, GCancellable*) {
  auto& check = *static_cast<SignatureCheck*>(data);
  if (auto document = PdfDocument::open(check.path, check.password)) {
    check.signatures = document->signatures();
  }
  g_task_return_boolean(task, true);
}

struct StatusLine {
  const char* glyph;
  ColorRole role;
  std::string text;
};

StatusLine signatureLine(SignatureStatus status) {
  switch (status) {
  case SignatureStatus::Valid: return {"check", ColorRole::Primary, "Signature is valid."};
  case SignatureStatus::Invalid: return {"x", ColorRole::Error, "Signature is invalid."};
  case SignatureStatus::DigestMismatch: return {"x", ColorRole::Error, "Document was changed after it was signed."};
  case SignatureStatus::DecodingError: return {"x", ColorRole::Error, "Signature data is damaged."};
  case SignatureStatus::NotFound: return {"x", ColorRole::Error, "Signature was not found."};
  case SignatureStatus::NotVerified: return {"alert-triangle", ColorRole::Tertiary, "Signature was not verified."};
  default: return {"x", ColorRole::Error, "Signature could not be verified."};
  }
}

StatusLine certificateLine(CertificateStatus status) {
  switch (status) {
  case CertificateStatus::Trusted: return {"check", ColorRole::Primary, "Certificate is trusted."};
  case CertificateStatus::UntrustedIssuer:
    return {"alert-triangle", ColorRole::Tertiary, "Certificate issuer is not trusted."};
  case CertificateStatus::UnknownIssuer:
    return {"alert-triangle", ColorRole::Tertiary, "Certificate issuer is unknown."};
  case CertificateStatus::Revoked: return {"x", ColorRole::Error, "Certificate was revoked."};
  case CertificateStatus::Expired: return {"alert-triangle", ColorRole::Tertiary, "Signed with expired certificate."};
  case CertificateStatus::NotVerified:
    return {"alert-triangle", ColorRole::Tertiary, "Certificate was not verified."};
  default: return {"alert-triangle", ColorRole::Tertiary, "Certificate could not be verified."};
  }
}

std::unique_ptr<Flex> statusRow(const StatusLine& line) {
  return ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm},
                 ui::glyph({.glyph = line.glyph, .glyphSize = Style::baseGlyphSize,
                            .color = colorSpecFromRole(line.role)}),
                 ui::label({.text = line.text, .fontSize = Style::fontSizeBody,
                            .color = colorSpecFromRole(ColorRole::OnSurface), .maxLines = 3, .flexGrow = 1.0F}));
}

std::string signerName(const SignatureDetails& signature) {
  return signature.signer.empty() ? std::string("an unknown signer") : signature.signer;
}
} // namespace

void Viewer::buildSignatureBar() {
  auto bar = ui::box({.out = &m_signatureBar, .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow),
                      .visible = false});
  bar->addChild(ui::row(
      {.out = &m_signatureRow, .align = FlexAlign::Center, .gap = Style::spaceSm},
      ui::glyph({.out = &m_signatureGlyph, .glyph = "signature", .glyphSize = Style::baseGlyphSize}),
      ui::label({.out = &m_signatureText, .fontSize = Style::fontSizeBody,
                 .color = colorSpecFromRole(ColorRole::OnSurface), .maxLines = 1, .ellipsize = TextEllipsize::End,
                 .flexGrow = 1.0F}),
      ui::button({.out = &m_signatureButton, .text = "View Signature…", .controlHeight = Style::controlHeightSm,
                  .onClick = [this] { showSignatures(); }}),
      iconButton("x", "Hide", [this] {
        m_signatureBarDismissed = true;
        syncSignatureBar();
      })));
  m_root->addChild(std::move(bar));
}

void Viewer::startSignatureCheck() {
  m_signatures.clear();
  m_checkingSignatures = m_layout.signatureCount > 0;
  syncSignatureBar();
  if (!m_checkingSignatures) {
    return;
  }
  auto* task = g_task_new(nullptr, nullptr, +[](GObject*, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<Callback> callback(static_cast<Callback*>(data));
    if (callback->lifetime.expired()) {
      return;
    }
    auto& viewer = *callback->viewer;
    if (callback->generation != viewer.m_generation) {
      return;
    }
    auto& check = *static_cast<SignatureCheck*>(g_task_get_task_data(G_TASK(result)));
    viewer.m_signatures = std::move(check.signatures);
    viewer.m_checkingSignatures = false;
    viewer.syncSignatureBar();
    if (viewer.m_panel == Panel::Properties) {
      viewer.updateProperties();
    }
  }, new Callback{this, m_lifetime, m_generation});
  g_task_set_task_data(task, new SignatureCheck{m_path, m_password, {}},
                       +[](gpointer data) { delete static_cast<SignatureCheck*>(data); });
  g_task_run_in_thread(task, checkSignatures);
  g_object_unref(task);
}

void Viewer::syncSignatureBar() {
  const bool show = m_layout.signatureCount > 0 && !m_signatureBarDismissed;
  m_signatureBar->setVisible(show);
  if (show) {
    const auto valid = std::ranges::count_if(m_signatures, &SignatureDetails::valid);
    const auto trusted = std::ranges::count_if(m_signatures, [](const SignatureDetails& signature) {
      return signature.valid() && signature.trusted();
    });
    const auto count = static_cast<std::ptrdiff_t>(m_signatures.size());
    StatusLine line{"signature", ColorRole::OnSurfaceVariant, "Checking digital signature…"};
    if (!m_checkingSignatures && count == 0) {
      line = {"alert-triangle", ColorRole::Tertiary, "The digital signature could not be read."};
    } else if (!m_checkingSignatures && valid < count) {
      line = {"alert-triangle", ColorRole::Error,
              count == 1 ? "Digital signature is invalid." : "A digital signature is invalid."};
    } else if (!m_checkingSignatures) {
      const auto who = count == 1 ? std::format("Signed by {}", signerName(m_signatures.front()))
                                  : std::format("Signed {} times", count);
      line = trusted == count ? StatusLine{"rosette-discount-check", ColorRole::Primary, who + "."}
                              : StatusLine{"alert-triangle", ColorRole::Tertiary, who + ". The certificate needs review."};
    }
    m_signatureGlyph->setGlyph(line.glyph);
    m_signatureGlyph->setColor(colorSpecFromRole(line.role));
    m_signatureText->setText(line.text);
    m_signatureButton->setText(m_layout.signatureCount > 1 ? "View Signatures…" : "View Signature…");
  }
  m_geometryDirty = true;
  m_surface.requestLayout();
}

void Viewer::buildSignatureSections(Flex& content) {
  if (m_checkingSignatures) {
    content.addChild(caption("Checking signatures…"));
    return;
  }
  if (m_signatures.empty()) {
    content.addChild(caption("The signatures in this document could not be read."));
    return;
  }
  for (const auto& signature : m_signatures) {
    content.addChild(heading(std::format("Signed by {}", signerName(signature))));
    auto status = card();
    status->addChild(statusRow(signatureLine(signature.signature)));
    if (signature.valid()) {
      status->addChild(statusRow(certificateLine(signature.certificate)));
    }
    content.addChild(std::move(status));

    auto facts = card();
    if (signature.details) {
      addFact(*facts, "Organization", signature.details->subjectOrganization);
      addFact(*facts, "Email", signature.details->subjectEmail);
    }
    addFact(*facts, "Date and Time", dateText(signature.signingTime, "%x  %X"));
    if (signature.details) {
      const auto& certificate = *signature.details;
      auto body = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceSm, .paddingV = Style::spaceXs});
      addFact(*body, "Certificate Issuer", certificate.issuerName);
      addFact(*body, "Certificate Issuer's Organization", certificate.issuerOrganization);
      addFact(*body, "Certificate Issued", dateText(certificate.issued, "%x  %X"));
      addFact(*body, "Certificate Expires", dateText(certificate.expires, "%x  %X"));
      addFact(*body, "Signature Field", signature.field);
      auto details = std::make_unique<Collapsible>();
      details->setHeaderPadding(Style::spaceXs, 0.0F);
      details->setHeader(ui::label({.text = "Details", .fontSize = Style::fontSizeBody,
                                    .color = colorSpecFromRole(ColorRole::OnSurface)}));
      details->setBody(std::move(body));
      details->setOnToggle([this](bool) { m_surface.requestLayout(); });
      facts->addChild(std::move(details));
    }
    if (signature.page >= 0) {
      const int page = signature.page;
      const double top = signature.area.y1;
      facts->addChild(ui::button({.text = std::format("Show on Page {}", page + 1), .glyph = "file-certificate",
                                  .controlHeight = Style::controlHeightSm, .variant = ButtonVariant::Ghost,
                                  .onClick = [this, page, top] { goToPage(page, top, true); }}));
    }
    content.addChild(std::move(facts));
  }
}

void Viewer::showSignatures() {
  if (m_layout.signatureCount <= 0) {
    return;
  }
  m_propertiesTab = PropertiesTab::Signatures;
  setPanel(Panel::Properties);
}

const SignatureDetails* Viewer::signatureAt(const PagePoint& point) const {
  for (const auto& signature : m_signatures) {
    if (signature.page == point.page && signature.area.contains(point.x, point.y)) {
      return &signature;
    }
  }
  return nullptr;
}

} // namespace veilleuse
