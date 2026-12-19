#include "pdf_cli.h"

#include "pdf_organizer.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <iostream>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace veilleuse;

namespace {
int integer(std::string_view option, const std::string& value) {
  int result = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
  if (value.empty() || error != std::errc{} || end != value.data() + value.size()) {
    throw std::runtime_error(std::format("{} needs a whole number, not \"{}\".", option, value));
  }
  return result;
}

constexpr auto signatureWarning = "Warning: rewriting a digitally signed PDF invalidates its signature.";
} // namespace

int runPdfCli(int argc, char* argv[]) {
  try {
    if (argc < 4) {
      throw std::runtime_error("Usage: veilleuse pdf extract|delete|rotate|reorder|merge|split INPUT... "
                               "[--pages 2-5,9] [--angle 90] [--at 3] [-o OUTPUT] [--password-file FILE]");
    }
    const std::string_view command = argv[2];
    std::vector<std::string> inputs;
    std::string selection;
    std::filesystem::path output;
    std::filesystem::path passwordFile;
    int angle = 90;
    int at = 0;
    for (int i = 3; i < argc; ++i) {
      const std::string_view arg = argv[i];
      if (arg == "-o" || arg == "--pages" || arg == "--angle" || arg == "--at" || arg == "--password-file") {
        if (++i >= argc) {
          throw std::runtime_error(std::format("Missing value for {}.", arg));
        }
        const std::string value = argv[i];
        if (arg == "-o") output = value;
        else if (arg == "--pages") selection = value;
        else if (arg == "--angle") angle = integer(arg, value);
        else if (arg == "--at") at = integer(arg, value);
        else passwordFile = value;
      } else if (arg.starts_with('-')) {
        throw std::runtime_error(std::format("Unknown option: {}.", arg));
      } else {
        inputs.emplace_back(arg);
      }
    }
    if (inputs.empty() || (command != "merge" && inputs.size() != 1)
        || (command != "split" && output.empty()) || (command == "merge" && inputs.size() < 2)) {
      throw std::runtime_error("Invalid input or output arguments.");
    }
    std::string password;
    if (!passwordFile.empty()) {
      if (passwordFile != "-") {
        throw std::runtime_error("Use --password-file - to read the password from stdin.");
      }
      std::getline(std::cin, password);
    }
    PdfPlan plan;
    for (const auto& input : inputs) {
      plan.sources.push_back({input, password});
    }
    const int count = pdfPageCount(plan.sources.front());
    const auto all = [&] {
      std::vector<int> result;
      for (int page = 1; page <= count; ++page) result.push_back(page);
      return result;
    };
    const auto selected = selection.empty() ? all() : parsePages(selection, count);
    if (command == "extract" || command == "reorder") {
      if (command == "reorder" && selected.size() != static_cast<std::size_t>(count)) {
        throw std::runtime_error("Reorder must list every page exactly once.");
      }
      for (int page : selected) plan.pages.push_back({0, page});
    } else if (command == "delete" || command == "rotate") {
      if (command == "rotate" && angle % 90 != 0) {
        throw std::runtime_error("Rotation must be a multiple of 90 degrees.");
      }
      for (int page : all()) {
        const bool chosen = std::ranges::find(selected, page) != selected.end();
        if (command == "rotate" || !chosen) plan.pages.push_back({0, page, chosen ? angle : 0});
      }
    } else if (command == "merge") {
      if (!selection.empty() || at < 0 || at > count) {
        throw std::runtime_error("Invalid merge position or page selection.");
      }
      for (int page = 0; page <= count; ++page) {
        if (page == at) {
          for (std::size_t other = 1; other < plan.sources.size(); ++other) {
            for (int n = 1, total = pdfPageCount(plan.sources[other]); n <= total; ++n) plan.pages.push_back({other, n});
          }
        }
        if (page < count) plan.pages.push_back({0, page + 1});
      }
    } else if (command == "split") {
      if (selection.empty() || !output.empty()) {
        throw std::runtime_error("Split needs --pages (end pages of each part), without -o.");
      }
      int start = 1;
      auto ends = parsePages(selection, count);
      if (!std::ranges::is_sorted(ends) || ends.back() >= count) {
        throw std::runtime_error("Split boundaries must increase and precede the final page.");
      }
      ends.push_back(count);
      for (std::size_t i = 0; i < ends.size(); ++i) {
        plan.pages.clear();
        for (int page = start; page <= ends[i]; ++page) plan.pages.push_back({0, page});
        const auto target = std::format("{}-part-{}.pdf", std::filesystem::path(inputs[0]).stem().string(), i + 1);
        const auto path = std::filesystem::path(inputs[0]).parent_path() / target;
        if (std::filesystem::exists(path)) throw std::runtime_error("A split output already exists.");
        start = ends[i] + 1;
      }
      start = 1;
      bool signedInput = false;
      for (std::size_t i = 0; i < ends.size(); ++i) {
        plan.pages.clear();
        for (int page = start; page <= ends[i]; ++page) plan.pages.push_back({0, page});
        const auto target = std::format("{}-part-{}.pdf", std::filesystem::path(inputs[0]).stem().string(), i + 1);
        const auto path = std::filesystem::path(inputs[0]).parent_path() / target;
        signedInput |= writePdf(plan, path);
        std::println("{}", path.string());
        start = ends[i] + 1;
      }
      if (signedInput) std::println(stderr, "{}", signatureWarning);
      return 0;
    } else {
      throw std::runtime_error("Unknown PDF operation.");
    }
    if (plan.pages.empty()) throw std::runtime_error("Cannot create a PDF with no pages.");
    if (writePdf(plan, output)) {
      std::println(stderr, "{}", signatureWarning);
    }
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "veilleuse pdf: {}", error.what());
    return 1;
  }
}
