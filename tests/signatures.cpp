#include "pdf_document.h"
#include "pdf_organizer.h"

#include <cairo-pdf.h>
#include <cairo.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <glib.h>
#include <iterator>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace veilleuse;

namespace {
void require(bool condition, std::string_view message) {
  if (!condition) {
    throw std::runtime_error(std::string(message));
  }
}

void run(std::vector<std::string> command) {
  std::vector<char*> argv;
  for (auto& part : command) {
    argv.push_back(part.data());
  }
  argv.push_back(nullptr);
  int status = 0;
  GError* error = nullptr;
  const bool spawned = g_spawn_sync(nullptr, argv.data(), nullptr, G_SPAWN_STDOUT_TO_DEV_NULL, nullptr, nullptr,
                                    nullptr, nullptr, &status, &error);
  const std::string message = error ? error->message : command.front();
  g_clear_error(&error);
  require(spawned && g_spawn_check_wait_status(status, nullptr), "command failed: " + message);
}

void writeUnsigned(const fs::path& path) {
  auto* surface = cairo_pdf_surface_create(path.c_str(), 300, 400);
  auto* cr = cairo_create(surface);
  cairo_set_font_size(cr, 20);
  cairo_move_to(cr, 40, 100);
  cairo_show_text(cr, "Signed content");
  cairo_show_page(cr);
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
}

std::vector<SignatureDetails> signaturesOf(const fs::path& path) {
  auto document = PdfDocument::open(path, "");
  require(document.has_value(), "document opens");
  return document->signatures();
}
} // namespace

// Usage: signatures-test CERTUTIL PDFSIG
int main(int argc, char** argv) {
  try {
    require(argc == 3, "usage: signatures-test CERTUTIL PDFSIG");
    const std::string certutil = argv[1];
    const std::string pdfsig = argv[2];
    char* folder = g_dir_make_tmp("veilleuse-signatures-XXXXXX", nullptr);
    require(folder != nullptr, "temporary folder");
    const fs::path root(folder);
    g_free(folder);
    const auto database = root / "nss";
    fs::create_directories(database);
    const auto nss = "sql:" + database.string();
    std::ofstream(root / "noise", std::ios::binary) << std::string(64, '\x5a') << root.string();
    run({certutil, "-N", "-d", nss, "--empty-password"});
    run({certutil, "-S", "-d", nss, "-n", "tester", "-s", "CN=Veilleuse Tester,O=Night Light Org,E=tester@example.org",
         "-x", "-t", "u,u,u", "-k", "rsa", "-g", "2048", "-v", "12", "-z", (root / "noise").string(), "--keyUsage",
         "digitalSignature,nonRepudiation"});

    const auto plain = root / "plain.pdf";
    const auto signedPdf = root / "signed.pdf";
    writeUnsigned(plain);
    run({pdfsig, "-nssdir", nss, "-add-signature", "-nick", "tester", plain.string(), signedPdf.string()});
    setSignatureDatabase(nss);

    require(signaturesOf(plain).empty(), "an unsigned document has no signatures");
    auto layout = PdfDocument::open(signedPdf, "")->describe();
    require(layout.signatureCount == 1, "describe counts signatures");

    const auto valid = signaturesOf(signedPdf);
    require(valid.size() == 1, "one signature");
    const auto& signature = valid.front();
    require(signature.signature == SignatureStatus::Valid, "signature is valid");
    // A self-signed certificate is not in any trusted chain.
    require(signature.certificate == CertificateStatus::UnknownIssuer, "self-signed issuer is unknown");
    require(signature.signer == "Veilleuse Tester", "signer name");
    require(signature.signingTime > 0, "signing time");
    require(signature.details && signature.details->subjectOrganization == "Night Light Org", "subject organization");
    require(signature.details->subjectEmail == "tester@example.org", "subject email");
    require(signature.details->issuerName == "Veilleuse Tester", "issuer");
    require(signature.details->expires > signature.details->issued, "validity period");
    require(!signature.field.empty(), "field name");
    require(writePdf({{{signedPdf, ""}}, {{0, 1}}}, root / "rewritten.pdf"),
            "organizer warns that rewriting a signed document invalidates its signature");

    // Change one byte of the signed range: the binary comment after the PDF header.
    std::ifstream input(signedPdf, std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(input), {}};
    bytes[bytes.find('\n') + 2] ^= 1;
    const auto tampered = root / "tampered.pdf";
    std::ofstream(tampered, std::ios::binary) << bytes;
    const auto changed = signaturesOf(tampered);
    require(changed.size() == 1 && changed.front().signature == SignatureStatus::DigestMismatch,
            "a changed document fails verification");
    require(!changed.front().valid(), "changed signature is not valid");
    fs::remove_all(root);
  } catch (const std::exception& error) {
    std::println(stderr, "signatures-test: {}", error.what());
    return EXIT_FAILURE;
  }
}
